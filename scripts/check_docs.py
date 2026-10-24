#!/usr/bin/env python3

from __future__ import annotations

import os
import pathlib
import re
import subprocess
import sys
from urllib.parse import unquote


ROOT = pathlib.Path(__file__).resolve().parent.parent
LINK_PATTERN = re.compile(r"!?\[[^\]]*\]\(([^)]+)\)")
CJK_CHARACTER_PATTERN = re.compile(
    r"[\u3040-\u30ff\u31f0-\u31ff\u3400-\u4dbf"
    r"\u4e00-\u9fff\uac00-\ud7af\uf900-\ufaff]"
)
IGNORED_SCHEMES = ("http://", "https://", "mailto:", "app://")


def documentation_files() -> list[pathlib.Path]:
    command = [
        "git",
        "ls-files",
        "-co",
        "--exclude-standard",
        "-z",
        "--",
        "README.md",
        "AGENTS.md",
        "CONTRIBUTING.md",
        "SECURITY.md",
        ":(glob)docs/**/*.md",
        ":(glob)experiments/**/*.md",
        ":(glob).github/**/*.md",
    ]
    output = subprocess.check_output(command, cwd=ROOT)
    paths = [pathlib.Path(os.fsdecode(item)) for item in output.split(b"\0") if item]
    return [ROOT / path for path in paths if (ROOT / path).is_file()]


def local_link_target(document: pathlib.Path, raw_target: str) -> pathlib.Path | None:
    target = raw_target.strip().strip("<>")
    if (not target or target.startswith("#") or
            target.lower().startswith(IGNORED_SCHEMES)):
        return None
    target = unquote(target.split("#", 1)[0])
    if not target:
        return None
    return (document.parent / target).resolve()


def main() -> int:
    errors: list[str] = []
    files = documentation_files()
    for document in files:
        data = document.read_bytes()
        try:
            text = data.decode("utf-8")
        except UnicodeDecodeError as error:
            errors.append(f"{document.relative_to(ROOT)}: invalid UTF-8: {error}")
            continue

        if data and not data.endswith(b"\n"):
            errors.append(f"{document.relative_to(ROOT)}: missing final newline")

        for line_number, line in enumerate(text.splitlines(), start=1):
            if line.rstrip() != line:
                errors.append(f"{document.relative_to(ROOT)}:{line_number}: trailing whitespace")
            if CJK_CHARACTER_PATTERN.search(line):
                errors.append(
                    f"{document.relative_to(ROOT)}:{line_number}: "
                    "repository documentation must be written in English"
                )

        for match in LINK_PATTERN.finditer(text):
            target = local_link_target(document, match.group(1))
            if target is None:
                continue
            try:
                target.relative_to(ROOT)
            except ValueError:
                errors.append(
                    f"{document.relative_to(ROOT)}: local link escapes repository: "
                    f"{match.group(1)}"
                )
                continue
            if not target.exists():
                errors.append(
                    f"{document.relative_to(ROOT)}: broken local link: {match.group(1)}"
                )

    if errors:
        for error in errors:
            print(f"ERROR: {error}", file=sys.stderr)
        return 1

    print(f"documentation: {len(files)} file(s) passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
