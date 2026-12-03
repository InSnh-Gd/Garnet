#!/usr/bin/env python3
"""Verify that no GM_OBJC_DIRECT / objc_direct method violates Apple Clang direct-dispatch rules.

Fails closed (exit 1) if any method annotated with GM_OBJC_DIRECT or
__attribute__((objc_direct)):
  1. Appears inside a @protocol declaration.
  2. Matches any @selector(...), sel_registerName("..."), or
     NSSelectorFromString(@"...") reference anywhere under the scanned root.
  3. Matches any method selector declared in any @protocol under the scanned root.
  4. Is declared or implemented on more than one distinct class across source or tests
     (catches subclass overrides and test mock/probe classes).
  5. Is invoked on a subscript receiver ([arr[i] directMethod]) or explicit (id) cast
     receiver ([(id)obj directMethod]).
"""
from __future__ import annotations

import pathlib
import re
import sys

SCAN_EXTS = {".h", ".m", ".mm", ".c"}
DIRECT_RE = re.compile(r"\bGM_OBJC_DIRECT\b|\bobjc_direct\b")
SELECTOR_RE = re.compile(r"@selector\(\s*([^)]+?)\s*\)")
SEL_REG_RE = re.compile(r'sel_registerName\(\s*"([^"]+)"\s*\)')
NS_SEL_RE = re.compile(r'NSSelectorFromString\(\s*@"([^"]+)"\s*\)')
BLOCK_COMMENT_RE = re.compile(r"/\*.*?\*/", re.S)
LINE_COMMENT_RE = re.compile(r"//[^\n]*")
CONTAINER_RE = re.compile(r"^@(interface|implementation|protocol)\s+([A-Za-z_][A-Za-z0-9_]*)")
METHOD_START_RE = re.compile(r"^[-+]\s*\(")
INLINE_METHOD_SPLIT_RE = re.compile(r";\s*(?=[-+]\s*\()")


def strip_comments_preserve_lines(text: str) -> str:
    def _repl_block(match: re.Match[str]) -> str:
        return "\n" * match.group(0).count("\n")

    no_block = BLOCK_COMMENT_RE.sub(_repl_block, text)
    return LINE_COMMENT_RE.sub("", no_block)


def extract_selector_from_method(decl: str) -> str | None:
    """Extract an ObjC selector string from a method declaration/signature."""
    body = re.sub(r"^\s*[-+]\s*\([^)]*\)\s*", "", decl, count=1)
    body = re.sub(r"__attribute__\s*\(\([^)]*\)\)", "", body)
    body = re.sub(r"\bGM_OBJC_DIRECT\b", "", body)
    body = re.sub(r"\bAPI_AVAILABLE\s*\([^)]*\)", "", body)
    body = body.split("{", 1)[0].split(";", 1)[0].strip()
    if not body:
        return None
    if ":" in body:
        parts = re.findall(r"([A-Za-z_][A-Za-z0-9_]*)\s*:", body)
        return "".join(p + ":" for p in parts) if parts else None
    m = re.match(r"([A-Za-z_][A-Za-z0-9_]*)", body)
    return m.group(1) if m else None


def scan_tree(root: pathlib.Path):
    direct_methods: list[tuple[str, int, str, str, bool]] = []
    dynamic_selectors: dict[str, list[str]] = {}
    protocol_selectors: dict[str, list[str]] = {}
    class_methods: dict[str, dict[str, list[str]]] = {}
    cleaned_files: list[tuple[str, list[str]]] = []

    files = sorted(p for p in root.rglob("*") if p.is_file() and p.suffix in SCAN_EXTS)
    for path in files:
        rel = path.relative_to(root).as_posix()
        raw = path.read_text(encoding="utf-8", errors="ignore")
        cleaned = strip_comments_preserve_lines(raw)
        lines = cleaned.splitlines()
        cleaned_files.append((rel, lines))

        for lineno, line in enumerate(lines, 1):
            for pat in (SELECTOR_RE, SEL_REG_RE, NS_SEL_RE):
                for m in pat.finditer(line):
                    sel = re.sub(r"\s+", "", m.group(1))
                    if sel:
                        dynamic_selectors.setdefault(sel, []).append(f"{rel}:{lineno}")

        in_protocol = False
        current_class: str | None = None
        pending_decl = ""
        pending_start = 0

        def record_decl(decl: str, start_line: int) -> None:
            sel = extract_selector_from_method(decl)
            if not sel:
                return
            if in_protocol:
                protocol_selectors.setdefault(sel, []).append(f"{rel}:{start_line}")
            elif current_class:
                class_methods.setdefault(sel, {}).setdefault(current_class, []).append(f"{rel}:{start_line}")
            if DIRECT_RE.search(decl):
                direct_methods.append((rel, start_line, sel, current_class or "<unknown>", in_protocol))

        for lineno, line in enumerate(lines, 1):
            stripped = line.strip()
            if stripped.startswith("#"):
                continue
            cm = CONTAINER_RE.match(stripped)
            if cm:
                kind, name = cm.group(1), cm.group(2)
                if kind == "protocol":
                    if not stripped.endswith(";"):
                        in_protocol = True
                        current_class = None
                        pending_decl = ""
                else:
                    in_protocol = False
                    current_class = name
                    pending_decl = ""
                continue
            if stripped.startswith("@end"):
                in_protocol = False
                current_class = None
                pending_decl = ""
                continue

            if not pending_decl:
                if METHOD_START_RE.match(stripped):
                    # Handle multiple one-line declarations like `- (void)a; - (void)b;`
                    parts = INLINE_METHOD_SPLIT_RE.split(stripped)
                    for idx, part in enumerate(parts):
                        seg = part.strip()
                        if idx < len(parts) - 1:
                            record_decl(seg + ";", lineno)
                        elif ";" in seg or "{" in seg:
                            record_decl(seg, lineno)
                        else:
                            pending_decl = seg
                            pending_start = lineno
                continue

            pending_decl += " " + stripped
            if ";" in pending_decl or "{" in pending_decl:
                record_decl(pending_decl, pending_start)
                pending_decl = ""

    # Check callsites of every direct selector for subscript or (id) receivers.
    bad_calls: list[str] = []
    direct_heads = {sel.split(":")[0]: sel for _, _, sel, _, _ in direct_methods}
    if direct_heads:
        # Match subscript `[expr[idx] directMethod` or explicit `[(id)... directMethod`
        head_alt = "|".join(sorted((re.escape(h) for h in direct_heads), key=len, reverse=True))
        subscript_call_re = re.compile(
            r"\[\s*[^\[\]\n]+\[[^\[\]\n]+\]\s+(" + head_alt + r")(?:\s*[:\]])"
        )
        id_cast_call_re = re.compile(
            r"\[\s*\(\s*id(?:\s*<[^>]+>)?\s*\)[^\[\]\n]*\s+(" + head_alt + r")(?:\s*[:\]])"
        )
        for rel, lines in cleaned_files:
            for lineno, line in enumerate(lines, 1):
                for m in subscript_call_re.finditer(line):
                    head = m.group(1)
                    bad_calls.append(
                        f"{rel}:{lineno}: direct method '{direct_heads[head]}' called on subscript/id receiver: {line.strip()}"
                    )
                for m in id_cast_call_re.finditer(line):
                    head = m.group(1)
                    bad_calls.append(
                        f"{rel}:{lineno}: direct method '{direct_heads[head]}' called on (id) receiver: {line.strip()}"
                    )

    return direct_methods, dynamic_selectors, protocol_selectors, class_methods, bad_calls


def main(argv: list[str]) -> int:
    allow_empty = False
    args = [a for a in argv[1:] if a != "--allow-empty"]
    if len(args) != len(argv[1:]):
        allow_empty = True
    if len(args) != 1:
        sys.stderr.write("Usage: check-objc-direct.py [--allow-empty] <dir>\n")
        return 2

    root = pathlib.Path(args[0]).resolve()
    if not root.is_dir():
        sys.stderr.write(f"check-objc-direct: directory not found: {root}\n")
        return 2

    direct_methods, dynamic_selectors, protocol_selectors, class_methods, bad_calls = scan_tree(root)
    violations: list[str] = []

    if not direct_methods and not allow_empty:
        violations.append(f"no GM_OBJC_DIRECT / objc_direct methods found under {root}")

    for rel, lineno, sel, cls, in_protocol in direct_methods:
        if in_protocol:
            violations.append(f"{rel}:{lineno}: direct method '{sel}' declared inside @protocol")
        if sel in dynamic_selectors:
            refs = ", ".join(dynamic_selectors[sel][:3])
            violations.append(
                f"{rel}:{lineno}: direct method '{sel}' is dynamically referenced via selector ({refs})"
            )
        if sel in protocol_selectors:
            refs = ", ".join(protocol_selectors[sel][:3])
            violations.append(
                f"{rel}:{lineno}: direct method '{sel}' collides with @protocol selector ({refs})"
            )
        classes = class_methods.get(sel, {})
        if len(classes) > 1:
            other = ", ".join(
                f"{c} ({locs[0]})" for c, locs in sorted(classes.items()) if c != cls
            )
            violations.append(
                f"{rel}:{lineno}: direct method '{sel}' on {cls} is also declared/implemented on other class(es): {other}"
            )

    violations.extend(bad_calls)

    if violations:
        for v in violations:
            sys.stderr.write(f"check-objc-direct: FAIL: {v}\n")
        return 1

    print(
        f"check-objc-direct: PASS ({len(direct_methods)} direct methods verified against "
        f"{len(dynamic_selectors)} dynamic selectors, {len(protocol_selectors)} protocol selectors, "
        f"multi-class overrides/mocks, and subscript/id receivers)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
