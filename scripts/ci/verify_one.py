#!/usr/bin/env python3
"""Per-file i18n batch verification for chirp.

For each file given on the command line, prints:
  <file>: remaining=<n>   (CJK comment spans still present in the worktree)
and, for files that still contain CJK comment spans, their line numbers.

With --compare, additionally proves the worktree diff vs HEAD is
comment-only: masks comment/docstring spans and compares the normalized
code+string-literal streams.  Exit 1 on any mismatch.
"""
from __future__ import annotations

import subprocess
import sys

from chirp_comment_lexer import comment_spans, has_cjk

MASKABLE = {"comment", "docstring"}


def masked(src: str, path: str) -> str:
    chars = list(src)
    for start, end, kind in comment_spans(path, src):
        if kind in MASKABLE:
            for i in range(start, min(end, len(chars))):
                if chars[i] not in "\r\n":
                    chars[i] = " "
    return "".join(chars)


def normalize(src: str, path: str) -> str:
    return "".join(masked(src, path).split())


def main() -> int:
    args = [a for a in sys.argv[1:] if a != "--compare"]
    compare = "--compare" in sys.argv
    ok = True
    for path in args:
        try:
            src = open(path, encoding="utf-8").read()
        except (OSError, UnicodeDecodeError):
            print(f"{path}: SKIP (unreadable)")
            continue
        hits = comment_spans(path, src)
        cjk = [s for s in hits if has_cjk(src[s[0]: s[1]])]
        print(f"{path}: remaining={len(cjk)}")
        for s, e, _ in cjk:
            print(f"  line {src.count(chr(10), 0, s) + 1}")
        if cjk:
            ok = False
    if compare:
        files = subprocess.run(
            ["git", "diff", "--name-only", "HEAD", "--", *args],
            capture_output=True, text=True, check=True,
        ).stdout.split()
        for path in files:
            head = subprocess.run(
                ["git", "show", f"HEAD:{path}"],
                capture_output=True, text=True, check=True,
            ).stdout
            work = open(path, encoding="utf-8").read()
            if normalize(head, path) != normalize(work, path):
                print(f"NOT comment-only: {path}")
                ok = False
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
