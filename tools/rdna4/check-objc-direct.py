#!/usr/bin/env python3
"""Verify that no GM_OBJC_DIRECT / objc_direct method collides with dynamic ObjC dispatch.

Fails closed (exit 1) if any method annotated with GM_OBJC_DIRECT or
__attribute__((objc_direct)):
  1. Appears inside a @protocol declaration.
  2. Matches any @selector(...), sel_registerName("..."), or
     NSSelectorFromString(@"...") reference anywhere under the scanned root.
  3. Matches any method selector declared in any @protocol under the scanned root.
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


def strip_comments_preserve_lines(text: str) -> str:
    def _repl_block(match: re.Match[str]) -> str:
        return "\n" * match.group(0).count("\n")

    no_block = BLOCK_COMMENT_RE.sub(_repl_block, text)
    return LINE_COMMENT_RE.sub("", no_block)


def extract_selector_from_method(decl: str) -> str | None:
    """Extract an ObjC selector string from a method declaration/signature."""
    body = re.sub(r"^\s*[-+]\s*\([^)]*\)\s*", "", decl, count=1)
    # Remove attribute tokens and trailing terminator.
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


def scan_tree(root: pathlib.Path) -> tuple[list[tuple[str, int, str, bool]], dict[str, list[str]], dict[str, list[str]]]:
    direct_methods: list[tuple[str, int, str, bool]] = []
    dynamic_selectors: dict[str, list[str]] = {}
    protocol_selectors: dict[str, list[str]] = {}

    files = sorted(p for p in root.rglob("*") if p.is_file() and p.suffix in SCAN_EXTS)
    for path in files:
        rel = path.relative_to(root).as_posix()
        raw = path.read_text(encoding="utf-8", errors="ignore")
        cleaned = strip_comments_preserve_lines(raw)
        lines = cleaned.splitlines()

        for lineno, line in enumerate(lines, 1):
            for pat in (SELECTOR_RE, SEL_REG_RE, NS_SEL_RE):
                for m in pat.finditer(line):
                    sel = re.sub(r"\s+", "", m.group(1))
                    if sel:
                        dynamic_selectors.setdefault(sel, []).append(f"{rel}:{lineno}")

        in_protocol = False
        pending_decl = ""
        pending_start = 0
        for lineno, line in enumerate(lines, 1):
            stripped = line.strip()
            if stripped.startswith("#"):
                continue
            if re.match(r"@protocol\b", stripped) and not stripped.endswith(";"):
                in_protocol = True
                pending_decl = ""
                continue
            if stripped.startswith("@end"):
                in_protocol = False
                pending_decl = ""
                continue

            if not pending_decl:
                if re.match(r"^[-+]\s*\(", stripped):
                    pending_decl = stripped
                    pending_start = lineno
                else:
                    continue
            else:
                pending_decl += " " + stripped

            if ";" in pending_decl or "{" in pending_decl:
                sel = extract_selector_from_method(pending_decl)
                if sel:
                    if in_protocol:
                        protocol_selectors.setdefault(sel, []).append(f"{rel}:{pending_start}")
                    if DIRECT_RE.search(pending_decl):
                        direct_methods.append((rel, pending_start, sel, in_protocol))
                pending_decl = ""

    return direct_methods, dynamic_selectors, protocol_selectors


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

    direct_methods, dynamic_selectors, protocol_selectors = scan_tree(root)
    violations: list[str] = []

    if not direct_methods and not allow_empty:
        violations.append(f"no GM_OBJC_DIRECT / objc_direct methods found under {root}")

    for rel, lineno, sel, in_protocol in direct_methods:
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

    if violations:
        for v in violations:
            sys.stderr.write(f"check-objc-direct: FAIL: {v}\n")
        return 1

    print(
        f"check-objc-direct: PASS ({len(direct_methods)} direct methods verified against "
        f"{len(dynamic_selectors)} dynamic selectors and {len(protocol_selectors)} protocol selectors)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
