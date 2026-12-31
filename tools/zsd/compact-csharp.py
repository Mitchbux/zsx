#!/usr/bin/env python3
"""Remove comments and source mapping, then compact generated C# safely."""

from __future__ import annotations

import re
import sys
from pathlib import Path


IDENTIFIER = re.compile(r"@?[A-Za-z_][A-Za-z0-9_]*")
NUMBER = re.compile(
    r"(?:0[xX][0-9A-Fa-f]+|(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)"
    r"(?:[eE][+-]?[0-9]+)?)[uUlLfFdDmM]*"
)
OPERATORS = (
    ">>=", "<<=", "??=", "->", "++", "--", "&&", "||", "??", "?.",
    "==", "!=", "<=", ">=", "+=", "-=", "*=", "/=", "%=", "&=", "|=",
    "^=", "<<", ">>", "::", "=>",
)
OPERATOR_STARTS = {op[0] for op in OPERATORS}
OPERATOR_CHARS = set("+-*/%&|^!~=<>?:")


def strip_line_directives(source: str) -> str:
    kept = []
    for line in source.splitlines():
        if line.lstrip().startswith("#line "):
            continue
        kept.append(line)
    return "\n".join(kept)


def tokenize(source: str) -> list[tuple[str, str]]:
    tokens: list[tuple[str, str]] = []
    i = 0
    while i < len(source):
        c = source[i]
        if c.isspace():
            i += 1
            continue

        if source.startswith("//", i):
            newline = source.find("\n", i + 2)
            i = len(source) if newline < 0 else newline + 1
            continue
        if source.startswith("/*", i):
            end = source.find("*/", i + 2)
            if end < 0:
                raise ValueError("unterminated C# block comment")
            i = end + 2
            continue

        # Keep compiler directives on their own lines. #line directives were
        # removed above; pragma directives still suppress generated warnings.
        line_start = source.rfind("\n", 0, i) + 1
        if c == "#" and not source[line_start:i].strip():
            end = source.find("\n", i)
            end = len(source) if end < 0 else end
            tokens.append((source[i:end].strip(), "directive"))
            i = end
            continue

        # Ordinary and verbatim string literals.
        if c == '"' or (c == "@" and i + 1 < len(source) and source[i + 1] == '"'):
            start = i
            verbatim = c == "@"
            i += 2 if verbatim else 1
            while i < len(source):
                if verbatim and source.startswith('""', i):
                    i += 2
                elif source[i] == '"':
                    i += 1
                    break
                elif not verbatim and source[i] == "\\":
                    i += 2
                else:
                    i += 1
            else:
                raise ValueError("unterminated C# string literal")
            tokens.append((source[start:i], "literal"))
            continue

        if c == "'":
            start = i
            i += 1
            while i < len(source):
                if source[i] == "\\":
                    i += 2
                elif source[i] == "'":
                    i += 1
                    break
                else:
                    i += 1
            else:
                raise ValueError("unterminated C# character literal")
            tokens.append((source[start:i], "literal"))
            continue

        match = IDENTIFIER.match(source, i)
        if match:
            token = match.group()
            tokens.append((token, "word"))
            i = match.end()
            continue

        match = NUMBER.match(source, i)
        if match:
            token = match.group()
            tokens.append((token, "word"))
            i = match.end()
            continue

        operator = next((op for op in OPERATORS if source.startswith(op, i)), None)
        if operator is not None:
            tokens.append((operator, "operator"))
            i += len(operator)
            continue

        tokens.append((c, "punctuation"))
        i += 1
    return tokens


def compact(source: str) -> str:
    result: list[str] = []
    previous = ""
    previous_kind = ""
    for token, kind in tokenize(strip_line_directives(source)):
        if kind == "directive":
            if result:
                result.append("\n")
            result.append(token)
            result.append("\n")
            previous = ""
            previous_kind = ""
            continue

        if previous:
            needs_space = (
                previous_kind == "word" and kind == "word"
            ) or (
                previous[-1] in OPERATOR_CHARS
                and token[0] in OPERATOR_STARTS
                and any(
                    previous.endswith(op[: len(previous[-2:])])
                    and op.startswith(previous[-2:] + token[:1])
                    for op in OPERATORS
                )
            ) or (
                previous.endswith("/") and token.startswith(("/", "*"))
            )
            if needs_space:
                result.append(" ")
        result.append(token)
        previous = token
        previous_kind = kind
    return "".join(result) + "\n"


def main() -> int:
    if len(sys.argv) != 3:
        print("Usage: compact-csharp.py INPUT.cs OUTPUT.cs", file=sys.stderr)
        return 64
    source_path, output_path = map(Path, sys.argv[1:])
    output_path.write_text(compact(source_path.read_text(encoding="utf-8")), encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
