#!/usr/bin/env python3
"""Offline static completeness check for Garnet-internal Objective-C selectors.

Scans Objective-C headers and sources (default: src/garnet-metal/*.{h,m}) for
Garnet-internal selectors (rdna4*, gm*, icb*) declared in @interface/@protocol
or called via ObjC message sends / unguarded @selector(...) references, and
verifies every unguarded called selector has a matching @implementation
definition.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path
from typing import Iterable, NamedTuple

INTERNAL_SEL_RE = re.compile(r"^(?:rdna4[A-Z0-9]|gm[A-Z]|icb[A-Z])")
IDENT_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")

TOKEN_RE = re.compile(
    r"""
    @[A-Za-z_][A-Za-z0-9_]* |
    [A-Za-z_][A-Za-z0-9_]*  |
    ->                      |
    ::                      |
    \.\.\.                  |
    [()\[\]{}:;,.?*&=!<>+\-/%|^~]
    """,
    re.VERBOSE,
)

# Keywords that can immediately precede an ObjC message send `[recv sel]`
# (whereas a plain identifier followed by `[` is a C array subscript).
EXPR_PREFIX_KEYWORDS = frozenset({
    "return", "if", "else", "for", "while", "do", "switch", "case",
    "sizeof", "typeof", "in", "goto", "new", "delete", "throw", "try",
})

# Macros/annotations that can appear between a method signature and `{` or `;`.
SIG_QUALIFIERS = frozenset({
    "GM_OBJC_DIRECT", "GM_OBJC_EXT_RETAINED", "NS_RETURNS_RETAINED",
    "NS_RETURNS_NOT_RETAINED", "NS_RETURNS_AUTORELEASED", "OBJC_DIRECT",
    "__attribute__", "API_AVAILABLE", "API_DEPRECATED", "DEPRECATED_ATTRIBUTE",
})


class Tok(NamedTuple):
    text: str
    line: int
    pos: int


class SelectorRef(NamedTuple):
    selector: str
    path: str
    line: int
    guarded: bool


class ScanResult(NamedTuple):
    defined: dict[str, list[tuple[str, int]]]
    declared: dict[str, list[tuple[str, int]]]
    called: list[SelectorRef]
    missing: list[SelectorRef]


def strip_comments_and_strings(src: str) -> str:
    """Replace comments and string/char literals with spaces, preserving newlines."""
    out: list[str] = []
    n = len(src)
    i = 0
    while i < n:
        ch = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            while i < n and src[i] != "\n":
                out.append(" ")
                i += 1
        elif ch == "/" and nxt == "*":
            out.append("  ")
            i += 2
            while i < n:
                if src[i] == "*" and i + 1 < n and src[i + 1] == "/":
                    out.append("  ")
                    i += 2
                    break
                out.append("\n" if src[i] == "\n" else " ")
                i += 1
        elif ch == "@" and nxt == '"':
            out.append("  ")
            i += 2
            while i < n:
                if src[i] == "\\" and i + 1 < n:
                    out.append("\n" if src[i + 1] == "\n" else "  ")
                    i += 2
                elif src[i] == '"':
                    out.append(" ")
                    i += 1
                    break
                else:
                    out.append("\n" if src[i] == "\n" else " ")
                    i += 1
        elif ch in ('"', "'"):
            quote = ch
            out.append(" ")
            i += 1
            while i < n:
                if src[i] == "\\" and i + 1 < n:
                    out.append("\n" if src[i + 1] == "\n" else "  ")
                    i += 2
                elif src[i] == quote:
                    out.append(" ")
                    i += 1
                    break
                else:
                    out.append("\n" if src[i] == "\n" else " ")
                    i += 1
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def tokenize(stripped: str) -> list[Tok]:
    """Tokenize comment/string-stripped ObjC source with 1-based line numbers."""
    line_starts = [0]
    for m in re.finditer(r"\n", stripped):
        line_starts.append(m.end())

    import bisect

    tokens: list[Tok] = []
    for m in TOKEN_RE.finditer(stripped):
        pos = m.start()
        line = bisect.bisect_right(line_starts, pos)
        tokens.append(Tok(m.group(0), line, pos))
    return tokens


def skip_balanced(tokens: list[Tok], idx: int, open_ch: str, close_ch: str) -> int:
    """Return index just past matching close_ch, starting at open_ch."""
    depth = 0
    n = len(tokens)
    while idx < n:
        t = tokens[idx].text
        if t == open_ch:
            depth += 1
        elif t == close_ch:
            depth -= 1
            if depth == 0:
                return idx + 1
        idx += 1
    return n


def parse_method_signature(tokens: list[Tok], idx: int, terminator: str) -> tuple[str | None, int]:
    """Parse an ObjC method signature starting at `-` or `+` up to `{` or `;`."""
    n = len(tokens)
    if idx + 1 >= n or tokens[idx + 1].text != "(":
        return None, idx + 1
    i = skip_balanced(tokens, idx + 1, "(", ")")
    if i >= n:
        return None, i

    parts: list[str] = []
    while i < n:
        t = tokens[i].text
        if t == terminator:
            if not parts:
                return None, i + 1
            return "".join(parts), i
        if t in ("{", ";", "@end", "@implementation", "@interface", "@protocol"):
            return None, i
        if t in SIG_QUALIFIERS:
            i += 1
            if i < n and tokens[i].text == "(":
                i = skip_balanced(tokens, i, "(", ")")
            continue
        if t == ",":
            # Variadic parameter `, ...`
            i += 1
            while i < n and tokens[i].text not in (terminator, "{", ";"):
                i += 1
            continue
        if IDENT_RE.fullmatch(t):
            if i + 1 < n and tokens[i + 1].text == ":":
                parts.append(t + ":")
                i += 2
                if i < n and tokens[i].text == "(":
                    i = skip_balanced(tokens, i, "(", ")")
                # Skip parameter name and any qualifiers before it.
                while i < n and IDENT_RE.fullmatch(tokens[i].text):
                    i += 1
                    break
                continue
            if not parts:
                parts.append(t)
                i += 1
                continue
        i += 1
    return None, i


def extract_block_methods(
    tokens: list[Tok],
    path: str,
    defined: dict[str, list[tuple[str, int]]],
    declared: dict[str, list[tuple[str, int]]],
) -> None:
    """Extract method definitions from @implementation and declarations from @interface/@protocol."""
    n = len(tokens)
    i = 0
    mode: str | None = None  # "impl" | "decl" | None
    brace_depth = 0
    while i < n:
        t = tokens[i].text
        if t == "@implementation" and brace_depth == 0:
            mode = "impl"
            i += 1
            # Skip class name, optional (category), and optional ivar `{ ... }` block.
            while i < n and tokens[i].text not in ("{", "-", "+", "@end", "@property", "@synthesize", "@dynamic"):
                if tokens[i].text == "(":
                    i = skip_balanced(tokens, i, "(", ")")
                else:
                    i += 1
            if i < n and tokens[i].text == "{":
                i = skip_balanced(tokens, i, "{", "}")
            continue
        if t in ("@interface", "@protocol") and brace_depth == 0:
            # Skip forward declarations like `@protocol Foo;`
            j = i + 1
            while j < n and tokens[j].text not in (";", "{", "-", "+", "@end", "@property", "@optional", "@required"):
                if tokens[j].text == "(":
                    j = skip_balanced(tokens, j, "(", ")")
                else:
                    j += 1
            if j < n and tokens[j].text == ";":
                i = j + 1
                continue
            mode = "decl"
            i = j
            if i < n and tokens[i].text == "{":
                i = skip_balanced(tokens, i, "{", "}")
            continue
        if t == "@end" and brace_depth == 0:
            mode = None
            i += 1
            continue
        if mode is not None and brace_depth == 0 and t == "@property":
            # Parse simple `@property (...) Type [*]name;`
            i += 1
            readonly = False
            if i < n and tokens[i].text == "(":
                end_p = skip_balanced(tokens, i, "(", ")")
                for k in range(i + 1, end_p - 1):
                    if tokens[k].text == "readonly":
                        readonly = True
                i = end_p
            prop_name = None
            prop_line = tokens[i].line if i < n else 1
            while i < n and tokens[i].text != ";":
                if IDENT_RE.fullmatch(tokens[i].text):
                    prop_name = tokens[i].text
                    prop_line = tokens[i].line
                i += 1
            if prop_name and INTERNAL_SEL_RE.match(prop_name):
                declared.setdefault(prop_name, []).append((path, prop_line))
                # Objective-C auto-synthesizes getters/setters for @interface properties.
                defined.setdefault(prop_name, []).append((path, prop_line))
                if not readonly:
                    setter = "set" + prop_name[0].upper() + prop_name[1:] + ":"
                    declared.setdefault(setter, []).append((path, prop_line))
                    defined.setdefault(setter, []).append((path, prop_line))
            i += 1
            continue
        if mode == "impl" and brace_depth == 0 and t in ("-", "+"):
            line = tokens[i].line
            sel, next_i = parse_method_signature(tokens, i, "{")
            if sel:
                defined.setdefault(sel, []).append((path, line))
                if next_i < n and tokens[next_i].text == "{":
                    i = skip_balanced(tokens, next_i, "{", "}")
                    continue
            i = max(next_i, i + 1)
            continue
        if mode == "decl" and brace_depth == 0 and t in ("-", "+"):
            line = tokens[i].line
            sel, next_i = parse_method_signature(tokens, i, ";")
            if sel and INTERNAL_SEL_RE.match(sel):
                declared.setdefault(sel, []).append((path, line))
            i = max(next_i, i + 1)
            continue
        if t == "{":
            brace_depth += 1
        elif t == "}" and brace_depth > 0:
            brace_depth -= 1
        i += 1


def is_message_open(tokens: list[Tok], idx: int) -> bool:
    """Return True if `[` at idx can start an ObjC message send (not a C subscript)."""
    if idx == 0:
        return True
    prev = tokens[idx - 1].text
    if prev in (")", "]"):
        return False
    if IDENT_RE.fullmatch(prev) and prev not in EXPR_PREFIX_KEYWORDS:
        return False
    return True


def parse_message_selector(tokens: list[Tok], open_idx: int, close_idx: int) -> str | None:
    """Extract selector from tokens[open_idx+1 : close_idx] of `[recv sel...]`."""
    i = open_idx + 1
    if i >= close_idx:
        return None

    # Skip receiver expression (handles casts, nested messages, deref/addr, member chains).
    while i < close_idx and tokens[i].text in ("*", "&", "+", "-", "!", "~"):
        i += 1
    if i >= close_idx:
        return None
    if tokens[i].text == "(":
        # Leading `(Type)recv` cast or parenthesized expression.
        i = skip_balanced(tokens, i, "(", ")")
        if i < close_idx and tokens[i].text in ("(", "[", "*", "&") or (
            i < close_idx and IDENT_RE.fullmatch(tokens[i].text)
        ):
            # Look ahead: if next token is a cast target (another expr before selector), consume it.
            # Heuristic: if the token after `)` is `[` or `(`, it's definitely a cast target.
            if tokens[i].text == "[":
                i = skip_balanced(tokens, i, "[", "]")
            elif tokens[i].text == "(":
                i = skip_balanced(tokens, i, "(", ")")
            elif tokens[i].text in ("*", "&"):
                while i < close_idx and tokens[i].text in ("*", "&"):
                    i += 1
                if i < close_idx and IDENT_RE.fullmatch(tokens[i].text):
                    i += 1
            elif IDENT_RE.fullmatch(tokens[i].text):
                # Distinguish `(Type)var sel` vs `(expr) sel`:
                # if followed by `->`, `.`, `[`, or another identifier/keyword:`, it's a cast target.
                if i + 1 < close_idx and (
                    tokens[i + 1].text in ("->", ".", "[")
                    or (IDENT_RE.fullmatch(tokens[i + 1].text) and tokens[i + 1].text != ":")
                ):
                    i += 1
    elif tokens[i].text == "[":
        i = skip_balanced(tokens, i, "[", "]")
    elif IDENT_RE.fullmatch(tokens[i].text):
        i += 1
    else:
        return None

    # Follow postfix receiver operators: `->field`, `.field`, `[idx]`, `(args)`.
    while i < close_idx:
        t = tokens[i].text
        if t in ("->", ".") and i + 1 < close_idx and IDENT_RE.fullmatch(tokens[i + 1].text):
            i += 2
        elif t == "[":
            i = skip_balanced(tokens, i, "[", "]")
        elif t == "(":
            i = skip_balanced(tokens, i, "(", ")")
        else:
            break

    if i >= close_idx:
        return None

    # Now scan top-level tokens in [i, close_idx) for either `kw1: ... kw2: ...` or a unary ident.
    keywords: list[str] = []
    first_ident: str | None = None
    j = i
    ternary_depth = 0
    while j < close_idx:
        t = tokens[j].text
        if t == "(":
            j = skip_balanced(tokens, j, "(", ")")
            continue
        if t == "[":
            j = skip_balanced(tokens, j, "[", "]")
            continue
        if t == "{":
            j = skip_balanced(tokens, j, "{", "}")
            continue
        if t == "?":
            ternary_depth += 1
            j += 1
            continue
        if t == ":":
            if ternary_depth > 0:
                ternary_depth -= 1
                j += 1
                continue
            # Keyword selector piece if preceded by an identifier at this level.
            if j > i and IDENT_RE.fullmatch(tokens[j - 1].text):
                keywords.append(tokens[j - 1].text + ":")
            j += 1
            continue
        if j == i and IDENT_RE.fullmatch(t):
            first_ident = t
        j += 1

    if keywords:
        return "".join(keywords)
    if first_ident and i + 1 == close_idx:
        return first_ident
    return None


def collect_guarded_lines(tokens: list[Tok]) -> dict[str, set[int]]:
    """Map selector -> set of lines guarded by `respondsToSelector:@selector(sel)`."""
    guarded: dict[str, set[int]] = {}
    n = len(tokens)
    i = 0
    while i < n:
        if (
            tokens[i].text == "respondsToSelector"
            and i + 3 < n
            and tokens[i + 1].text == ":"
            and tokens[i + 2].text == "@selector"
            and tokens[i + 3].text == "("
        ):
            end_p = skip_balanced(tokens, i + 3, "(", ")")
            sel = "".join(tok.text for tok in tokens[i + 4 : end_p - 1])
            line = tokens[i].line
            if sel:
                lines = guarded.setdefault(sel, set())
                # Guard covers the enclosing if-condition and nearby block (up to 16 lines).
                for ln in range(line, line + 17):
                    lines.add(ln)
            i = end_p
            continue
        i += 1
    return guarded


def extract_calls(tokens: list[Tok], path: str) -> list[SelectorRef]:
    """Extract all Garnet-internal selector calls and unguarded @selector() uses."""
    guarded_lines = collect_guarded_lines(tokens)
    refs: list[SelectorRef] = []
    n = len(tokens)

    # 1. ObjC message sends `[recv sel]`.
    for i, tok in enumerate(tokens):
        if tok.text == "[" and is_message_open(tokens, i):
            end_b = skip_balanced(tokens, i, "[", "]")
            if end_b <= n and end_b - 1 > i:
                sel = parse_message_selector(tokens, i, end_b - 1)
                if sel and INTERNAL_SEL_RE.match(sel):
                    is_guarded = tok.line in guarded_lines.get(sel, ())
                    refs.append(SelectorRef(sel, path, tok.line, is_guarded))

    # 2. Direct `@selector(sel)` outside `respondsToSelector:`.
    i = 0
    while i < n:
        if tokens[i].text == "@selector" and i + 1 < n and tokens[i + 1].text == "(":
            is_r2s = i >= 2 and tokens[i - 1].text == ":" and tokens[i - 2].text == "respondsToSelector"
            end_p = skip_balanced(tokens, i + 1, "(", ")")
            sel = "".join(tok.text for tok in tokens[i + 2 : end_p - 1])
            if not is_r2s and sel and INTERNAL_SEL_RE.match(sel):
                is_guarded = tokens[i].line in guarded_lines.get(sel, ())
                refs.append(SelectorRef(sel, path, tokens[i].line, is_guarded))
            i = end_p
            continue
        i += 1

    return refs


def scan_files(paths: Iterable[Path], include_guarded: bool = False) -> ScanResult:
    """Scan all given .h/.m files and compute selector completeness."""
    defined: dict[str, list[tuple[str, int]]] = {}
    declared: dict[str, list[tuple[str, int]]] = {}
    called: list[SelectorRef] = []

    for path in sorted(paths):
        src = path.read_text(encoding="utf-8", errors="replace")
        stripped = strip_comments_and_strings(src)
        tokens = tokenize(stripped)
        rel = str(path)
        extract_block_methods(tokens, rel, defined, declared)
        called.extend(extract_calls(tokens, rel))

    missing: list[SelectorRef] = []
    for ref in called:
        if ref.selector in defined:
            continue
        if ref.guarded and not include_guarded:
            continue
        missing.append(ref)

    return ScanResult(defined=defined, declared=declared, called=called, missing=missing)


def collect_target_files(roots: list[Path]) -> list[Path]:
    """Expand files/directories into non-test top-level .h/.m source files."""
    files: list[Path] = []
    for root in roots:
        if root.is_file():
            files.append(root)
        elif root.is_dir():
            for ext in ("*.h", "*.m"):
                files.extend(sorted(root.glob(ext)))
    return sorted(set(files))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Verify every called Garnet-internal ObjC selector has an @implementation."
    )
    parser.add_argument(
        "paths",
        nargs="*",
        default=["src/garnet-metal"],
        help="Files or directories to scan (default: src/garnet-metal).",
    )
    parser.add_argument(
        "--include-guarded",
        action="store_true",
        help="Also fail on missing selectors guarded by respondsToSelector:.",
    )
    parser.add_argument(
        "--allow",
        action="append",
        default=[],
        help="Selector name to allow even if not defined in the scanned files (repeatable).",
    )
    parser.add_argument(
        "--summary",
        action="store_true",
        help="Print counts even when all selectors resolve cleanly.",
    )
    args = parser.parse_args(argv)

    target_files = collect_target_files([Path(p) for p in args.paths])
    if not target_files:
        print("check-objc-selectors: no .h/.m files found", file=sys.stderr)
        return 2

    res = scan_files(target_files, include_guarded=args.include_guarded)
    allow = set(args.allow)
    missing = [m for m in res.missing if m.selector not in allow]

    if missing:
        by_sel: dict[str, list[SelectorRef]] = {}
        for ref in missing:
            by_sel.setdefault(ref.selector, []).append(ref)
        print(
            f"check-objc-selectors: FAIL - {len(by_sel)} undefined internal selector(s) "
            f"across {len(missing)} call site(s):",
            file=sys.stderr,
        )
        for sel in sorted(by_sel):
            locs = ", ".join(f"{r.path}:{r.line}" for r in by_sel[sel][:5])
            extra = f" (+{len(by_sel[sel]) - 5} more)" if len(by_sel[sel]) > 5 else ""
            print(f"  - {sel}: {locs}{extra}", file=sys.stderr)
        return 1

    if args.summary or True:
        unique_called = len({r.selector for r in res.called})
        print(
            f"check-objc-selectors: PASS ({len(target_files)} files, "
            f"{len(res.defined)} implemented, {len(res.declared)} declared, "
            f"{unique_called} unique internal selectors called)"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
