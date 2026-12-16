#!/usr/bin/env python3
"""Pad Markdown tables so their columns line up when read as plain text.

Usage:
    scripts/helpers/align_md_tables.py FILE.md [FILE.md ...]
    scripts/helpers/align_md_tables.py --check FILE.md [...]

Every table is rewritten with each column padded to its widest cell and
the separator row sized to match (alignment colons are kept). Tables
inside ``` code blocks are left alone. A table nested in a list keeps its
indentation. Only table rows change; the rendered output is the same.

--check changes nothing: it lists the files that would change and exits
with status 1 if there are any.

Padding cannot make a table with sentence-long cells readable: keep cells
short, or use a list instead.
"""
import argparse
import re
import sys
import unicodedata


def width(s: str) -> int:
    """Display width: East Asian wide characters take two columns."""
    return sum(2 if unicodedata.east_asian_width(c) in "WF" else 1 for c in s)


def split_row(line: str) -> list[str]:
    inner = line.strip()[1:-1]
    return [c.strip() for c in re.split(r"(?<!\\)\|", inner)]


def is_sep(cells: list[str]) -> bool:
    return all(re.fullmatch(r":?-+:?", c) for c in cells)


def format_table(rows: list[list[str]]) -> list[str]:
    ncol = max(len(r) for r in rows)
    rows = [r + [""] * (ncol - len(r)) for r in rows]
    widths = [max(3, *(width(r[i]) for r in rows if not is_sep(r))) for i in range(ncol)]
    out = []
    for r in rows:
        if is_sep(r):
            cells = []
            for c, w in zip(r, widths):
                left, right = c.startswith(":"), c.endswith(":")
                cells.append((":" if left else "-") + "-" * (w - 2) + (":" if right else "-"))
        else:
            cells = [c + " " * (w - width(c)) for c, w in zip(r, widths)]
        out.append("| " + " | ".join(cells) + " |")
    return out


def align(text: str) -> str:
    lines = text.split("\n")
    out, i, in_code = [], 0, False
    while i < len(lines):
        line = lines[i]
        if line.lstrip().startswith("```"):
            in_code = not in_code
        if not in_code and line.lstrip().startswith("|"):
            indent = line[: len(line) - len(line.lstrip())]
            block = []
            while i < len(lines) and lines[i].lstrip().startswith("|"):
                block.append(split_row(lines[i]))
                i += 1
            out.extend(indent + r for r in format_table(block))
            continue
        out.append(line)
        i += 1
    return "\n".join(out)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Pad Markdown tables so their columns line up in plain text.")
    parser.add_argument("files", nargs="+", metavar="FILE.md")
    parser.add_argument("--check", action="store_true",
                        help="change nothing; exit 1 if any file would change")
    args = parser.parse_args()

    changed = []
    for path in args.files:
        with open(path, encoding="utf-8") as f:
            text = f.read()
        new = align(text)
        if new == text:
            continue
        changed.append(path)
        if not args.check:
            with open(path, "w", encoding="utf-8") as f:
                f.write(new)

    for path in changed:
        print(f"{'would align' if args.check else 'aligned'}: {path}")
    return 1 if args.check and changed else 0


if __name__ == "__main__":
    sys.exit(main())
