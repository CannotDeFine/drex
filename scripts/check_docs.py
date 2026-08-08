#!/usr/bin/env python3

from __future__ import annotations

import pathlib
import re
import subprocess
import sys
from urllib.parse import unquote


ROOT = pathlib.Path(__file__).resolve().parent.parent
LINK_PATTERN = re.compile(r"(?<!!)\[[^\]]+\]\(([^)]+)\)")
IGNORED_SCHEMES = ("http://", "https://", "mailto:", "app://")


def documentation_files() -> list[pathlib.Path]:
    command = [
        "git",
        "ls-files",
        "-co",
        "--exclude-standard",
        "--",
        "README",
        "AGENTS.md",
        "CONTRIBUTING.md",
        "SECURITY.md",
        ":(glob)docs/**/*.md",
        ":(glob).github/**/*.md",
    ]
    output = subprocess.check_output(command, cwd=ROOT, text=True)
    return [ROOT / line for line in output.splitlines() if line and (ROOT / line).is_file()]


def local_link_target(document: pathlib.Path, raw_target: str) -> pathlib.Path | None:
    target = raw_target.strip().strip("<>")
    if not target or target.startswith("#") or target.startswith(IGNORED_SCHEMES):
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

        for match in LINK_PATTERN.finditer(text):
            target = local_link_target(document, match.group(1))
            if target is not None and not target.exists():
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
