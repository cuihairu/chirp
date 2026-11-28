#!/usr/bin/env python3
"""Lexical comment/docstring span extraction for chirp (multi-language).

One API for the i18n campaign tooling:

    spans = comment_spans(path, src)   # [(start, end, kind), ...]
    has_cjk(text)                      # True when text contains CJK ideographs

kinds: "comment" (// /* */ -- #[[ ]]) or "docstring" (Python docstrings only).

Languages:
  C++ family (.cpp .cc .cxx .h .hh .hpp .hxx .inl .ipp .hpp):
    line/block comments, string/char literals with escapes, raw strings.
  Lua (.lua): -- line, --[[...]] blocks, short and long strings.
  Python (.py): tokenize-based; COMMENT tokens plus docstrings.
  Swift (.swift): // and NESTED /* */; plain strings, multi-line \"\"\"...\"\"\",
    raw strings #\"...\"# / ##\"...\"## (escapes are backslash + # run).
  Kotlin (.kt .kts): // and NESTED /* */; plain strings with escapes,
    raw strings \"\"\"...\"\"\" (no escape processing).
  C# (.cs): // and /* */ (not nested); plain strings, verbatim @\"...\"
    (\"\" escape), raw strings \"\"\"...\"\"\".
  TypeScript (.ts .tsx .js .jsx .mts .cts): // and /* */ (not nested);
    '...' / \"...\" with escapes, template literals with ${expr} nesting.

Strings are NOT spans: Chinese string literals (log / UI / error copy) must
stay byte-identical by campaign rule.
"""
from __future__ import annotations

import io
import re
import sys
import tokenize

# CJK unified ideographs + ext A + compat ideographs
_CJK_RE = re.compile("[㐀-䶿一-鿿豈-﫿]")
ALLOW_MARK = "i18n-allow"


def has_cjk(text: str) -> bool:
    return bool(_CJK_RE.search(text))


def line_of_offset(src: str, off: int) -> int:
    return src.count("\n", 0, off) + 1


# ---------------------------------------------------------------------------
# brace-style languages: C++, Swift, Kotlin, C#, TypeScript share a generic
# stack scanner parameterized by per-language literal rules.
# ---------------------------------------------------------------------------

def _generic_spans(
    src: str,
    *,
    nested_blocks: bool,
    raw_quote: str | None,     # char introducing raw strings (" in swift) or None
    triple_quote: str | None,  # char with """ raw/multiline strings, or None
    verbatim: bool,            # C# @"..." with "" escape
    template: bool,            # backtick template literals with ${expr}
    raw_backtick: bool = False,  # go raw strings `...` (no escapes, no exprs)
) -> list[tuple[int, int, str]]:
    spans: list[tuple[int, int, str]] = []
    i, n = 0, len(src)
    block_depth = 0  # nested block comment depth
    block_start = 0
    # template literal stack: entries are template state; expr stack nests code
    # template_states[k] = True while inside `...`, False while inside ${...}
    template_states: list[bool] = []

    def skip_escaped_raw_hash(j: int, hashes: int) -> int:
        # inside a swift raw string, escapes are backslash followed by the
        # same number of #
        if src[j] == "\\" and src[j + 1 : j + 1 + hashes] == "#" * hashes:
            return j + 1 + hashes
        return j + 1

    while i < n:
        c = src[i]

        # comments
        if c == "/" and src[i + 1 : i + 2] == "/" and block_depth == 0 and not (
            template_states and template_states[-1]
        ):
            j = src.find("\n", i)
            j = n if j < 0 else j
            spans.append((i, j, "comment"))
            i = j
            continue
        if c == "/" and src[i + 1 : i + 2] == "*" and block_depth == 0 and not (
            template_states and template_states[-1]
        ):
            block_depth = 1
            block_start = i
            i += 2
            continue
        if block_depth > 0:
            if c == "/" and src[i + 1 : i + 2] == "*":
                if nested_blocks:
                    block_depth += 1
                    i += 2
                    continue
                i += 2  # do not nest; the inner "/*" is just text
                continue
            if c == "*" and src[i + 1 : i + 2] == "/":
                block_depth -= 1
                i += 2
                if block_depth == 0:
                    spans.append((block_start, i, "comment"))
                continue
            i += 1
            continue

        # template literal machinery (TypeScript)
        if raw_backtick and c == "`":
            j = src.find("`", i + 1)
            j = n if j < 0 else j + 1
            i = j
            continue
        if template:
            if c == "`":
                if template_states and template_states[-1] is True:
                    template_states.pop()  # close `...`
                else:
                    template_states.append(True)  # open `...`
                i += 1
                continue
            if template_states:
                top = template_states[-1]
                if top is False:  # inside ${expr}: keep scanning code
                    if c == "}":
                        template_states.pop()
                    i += 1
                    continue
                # inside `...` text
                if c == "$" and src[i + 1 : i + 2] == "{":
                    template_states.append(False)
                    i += 2
                    continue
                if c == "\\":
                    i += 2
                    continue
                i += 1
                continue

        # swift raw strings:  #"..."#  ##"..."##  (optionally multi-line """ )
        if raw_quote and c == raw_quote:
            hashes = 0
            k = i - 1
            while k >= 0 and src[k] == "#":
                hashes += 1
                k -= 1
            if hashes == 0:
                pass  # fall through to plain string handling below
            else:
                closer = raw_quote + "#" * hashes
                j = src.find(closer, i + 1)
                j = n if j < 0 else j + len(closer)
                i = j
                continue
        # swift/kotlin/c# triple-quoted strings
        if triple_quote and src[i : i + 3] == triple_quote * 3 and not (
            verbatim and False
        ):
            if raw_quote and src[i - 1 : i] == "#":
                pass  # handled by raw-string branch above (closer search)
            else:
                closer = triple_quote * 3
                j = src.find(closer, i + 3)
                j = n if j < 0 else j + 3
                i = j
                continue
        # c# verbatim @"..."
        if verbatim and c == '"' and i > 0 and src[i - 1] == "@":
            j = i + 1
            while j < n:
                if src[j] == '"':
                    if src[j + 1 : j + 2] == '"':
                        j += 2  # "" escaped quote
                        continue
                    j += 1
                    break
                j += 1
            i = j
            continue
        if c == '"':
            j = i + 1
            while j < n:
                if src[j] == "\\":
                    j += 2
                    continue
                if src[j] == '"':
                    j += 1
                    break
                if src[j] == "\n" and triple_quote != '"':
                    break  # unterminated plain string ends at line end
                j += 1
            i = j
            continue
        if c == "'":
            # C++14 digit separator (60'000): the quote between alnum chars is
            # not a char-literal opener; skip one char and keep scanning.
            if i > 0 and i + 1 < n and src[i - 1] in "0123456789ABCDEFabcdef_" and (src[i + 1].isalnum() or src[i + 1] == "_"):
                i += 1
                continue
            j = i + 1
            while j < n:
                if src[j] == "\\":
                    j += 2
                    continue
                if src[j] == "'" or src[j] == "\n":
                    j += 1
                    break
                j += 1
            i = j
            continue
        i += 1
    if block_depth > 0:
        spans.append((block_start, n, "comment"))
    return spans


def _cpp_spans(src: str) -> list[tuple[int, int, str]]:
    spans: list[tuple[int, int, str]] = []
    i, n = 0, len(src)
    while i < n:
        c = src[i]
        if c == "/" and i + 1 < n:
            if src[i + 1] == "/":
                j = i + 2
                while j < n and src[j] != "\n":
                    if src[j] == "\\" and j + 1 < n and src[j + 1] == "\n":
                        j += 2  # line continuation: // comment spills to next line
                        continue
                    j += 1
                spans.append((i, j, "comment"))
                i = j
                continue
            if src[i + 1] == "*":
                j = src.find("*/", i + 2)
                j = n if j < 0 else j + 2
                spans.append((i, j, "comment"))
                i = j
                continue
        if c == '"':
            # C++11 raw string R"delim( ... )delim": the scanner sits on the
            # opening quote, so look back for the R of the prefix (R"/uR"/
            # UR"/u8R"/LR") that is not itself part of a longer identifier.
            p = i - 1
            if p >= 0 and src[p] == "R":
                q = p - 1
                while q >= 0 and src[q] in "uU8L":
                    q -= 1
                if q < 0 or not (src[q].isalnum() or src[q] == "_"):
                    m = re.match(r'"([^()\\ \t\n]*)\(', src[i:])
                    if m:  # raw string R"delim( ... )delim"
                        closer = ")" + m.group(1) + '"'
                        j = src.find(closer, i + m.end())
                        j = n if j < 0 else j + len(closer)
                        i = j
                        continue
            j = i + 1
            while j < n:
                if src[j] == "\\":
                    j += 2
                    continue
                if src[j] == '"' or src[j] == "\n":
                    break
                j += 1
            i = j + 1
            continue
        if c == "'":
            # C++14 digit separator (60'000): the quote between alnum chars is
            # not a char-literal opener; skip one char and keep scanning.
            if i > 0 and i + 1 < n and src[i - 1] in "0123456789ABCDEFabcdef_" and (src[i + 1].isalnum() or src[i + 1] == "_"):
                i += 1
                continue
            j = i + 1
            while j < n:
                if src[j] == "\\":
                    j += 2
                    continue
                if src[j] == "'" or src[j] == "\n":
                    break
                j += 1
            i = j + 1
            continue
        i += 1
    return spans


def _lua_long_level(src: str, i: int) -> int | None:
    """If src[i:] starts a long-bracket open [[ or [=[, return its level."""
    m = re.match(r"\[(=*)\[", src[i:])
    return len(m.group(1)) if m else None


def _lua_spans(src: str) -> list[tuple[int, int, str]]:
    spans: list[tuple[int, int, str]] = []
    i, n = 0, len(src)
    while i < n:
        c = src[i]
        if c == "-" and src[i + 1 : i + 2] == "-":
            lvl = _lua_long_level(src, i + 2)
            if lvl is not None:  # block comment --[[ ... ]] / --[=[ ... ]=]
                closer = "]" + "=" * lvl + "]"
                j = src.find(closer, i + 2)
                j = n if j < 0 else j + len(closer)
                spans.append((i, j, "comment"))
                i = j
                continue
            j = i + 2
            while j < n and src[j] != "\n":
                j += 1
            spans.append((i, j, "comment"))
            i = j
            continue
        if c == '"' or c == "'":
            j = i + 1
            while j < n:
                if src[j] == "\\":
                    j += 2
                    continue
                if src[j] == c or src[j] == "\n":
                    break
                j += 1
            i = j + 1
            continue
        lvl = _lua_long_level(src, i)
        if lvl is not None:  # long string [[ ... ]] (no preceding --)
            closer = "]" + "=" * lvl + "]"
            j = src.find(closer, i + 1)
            j = n if j < 0 else j + len(closer)
            i = j
            continue
        i += 1
    return spans


def _py_spans(src: str) -> list[tuple[int, int, str]]:
    spans: list[tuple[int, int, str]] = []
    lines = src.splitlines(keepends=True)
    line_starts = [0]
    for line in lines:
        line_starts.append(line_starts[-1] + len(line))

    # Python 3.14 AST col_offset / end_col_offset are UTF-8 BYTE offsets
    # within the line; older versions use character offsets.  tokenize's
    # positions are always character offsets.  Convert both to absolute
    # character offsets so comment/docstring spans are exact on any version.
    def off(pos: tuple[int, int], *, byte_col: bool = False) -> int:
        line, col = pos
        start = line_starts[line - 1]
        if not byte_col:
            return start + col
        raw = lines[line - 1].encode("utf-8")
        return start + len(raw[:col].decode("utf-8", errors="ignore"))

    try:
        for tok in tokenize.generate_tokens(io.StringIO(src).readline):
            if tok.type == tokenize.COMMENT:
                spans.append((off(tok.start), off(tok.end), "comment"))
    except (tokenize.TokenError, IndentationError, TabError, SyntaxError):
        pass
    # Docstrings: authoritative via AST (first string statement of module /
    # class / function). Treated as translatable documentation, not strings.
    try:
        import ast

        tree = ast.parse(src)
        byte_cols = sys.version_info >= (3, 14)
        for node in ast.walk(tree):
            if isinstance(node, (ast.Module, ast.ClassDef, ast.FunctionDef, ast.AsyncFunctionDef)):
                body = node.body
                if (
                    body
                    and isinstance(body[0], ast.Expr)
                    and isinstance(body[0].value, ast.Constant)
                    and isinstance(body[0].value.value, str)
                ):
                    a = body[0]
                    spans.append(
                        (
                            off((a.lineno, a.col_offset), byte_col=byte_cols),
                            off((a.end_lineno, a.end_col_offset), byte_col=byte_cols),
                            "docstring",
                        )
                    )
    except SyntaxError:
        pass
    spans.sort()
    return spans


_CPP = dict(raw_quote=None, triple_quote=None, verbatim=False, template=False, nested_blocks=False)
_SWIFT = dict(raw_quote='"', triple_quote='"', verbatim=False, template=False, nested_blocks=True)
_KOTLIN = dict(raw_quote=None, triple_quote='"', verbatim=False, template=False, nested_blocks=True)
_CSHARP = dict(raw_quote=None, triple_quote='"', verbatim=True, template=False, nested_blocks=False)
_TS = dict(raw_quote=None, triple_quote=None, verbatim=False, template=True, nested_blocks=False)
_GO = dict(raw_quote=None, triple_quote=None, verbatim=False, template=False, nested_blocks=False, raw_backtick=True)

_LEXERS: dict[str, object] = {
    ".cpp": lambda s: _generic_spans(s, **_CPP),
    ".cc": lambda s: _generic_spans(s, **_CPP),
    ".cxx": lambda s: _generic_spans(s, **_CPP),
    ".h": lambda s: _generic_spans(s, **_CPP),
    ".hh": lambda s: _generic_spans(s, **_CPP),
    ".hpp": lambda s: _generic_spans(s, **_CPP),
    ".hxx": lambda s: _generic_spans(s, **_CPP),
    ".inl": lambda s: _generic_spans(s, **_CPP),
    ".ipp": lambda s: _generic_spans(s, **_CPP),
    ".m": lambda s: _generic_spans(s, **_CPP),
    ".mm": lambda s: _generic_spans(s, **_CPP),
    ".lua": _lua_spans,
    ".py": _py_spans,
    ".swift": lambda s: _generic_spans(s, **_SWIFT),
    ".kt": lambda s: _generic_spans(s, **_KOTLIN),
    ".kts": lambda s: _generic_spans(s, **_KOTLIN),
    ".cs": lambda s: _generic_spans(s, **_CSHARP),
    ".ts": lambda s: _generic_spans(s, **_TS),
    ".tsx": lambda s: _generic_spans(s, **_TS),
    ".js": lambda s: _generic_spans(s, **_TS),
    ".jsx": lambda s: _generic_spans(s, **_TS),
    ".mts": lambda s: _generic_spans(s, **_TS),
    ".cts": lambda s: _generic_spans(s, **_TS),
    ".go": lambda s: _generic_spans(s, **_GO),
    ".proto": _cpp_spans,  # protobuf files use // and /* */ comments
    ".java": lambda s: _generic_spans(s, **_CPP),  # generated protobuf Java
}


def comment_spans(path: str, src: str) -> list[tuple[int, int, str]]:
    """[(start, end, kind)] for the given path's language, sorted by start."""
    dot = path.rsplit(".", 1)[-1].lower()
    lexer = _LEXERS.get("." + dot)
    if lexer is None:
        return []
    return lexer(src)  # type: ignore[operator]


def cjk_comment_spans(path: str, src: str) -> list[tuple[int, int, str]]:
    return [s for s in comment_spans(path, src) if has_cjk(src[s[0] : s[1]])]
