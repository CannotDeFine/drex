#!/usr/bin/env python3
"""Reject localized source text and literal emoji in first-party code."""

from __future__ import annotations

from pathlib import Path
import re
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
EXCLUDED_DIRECTORIES = frozenset((
    "3rdparty", "build", "xsched", "Heterogenous-ResourcePool",
    "results", "output", "__pycache__",
))
SOURCE_SUFFIXES = frozenset((
    ".c", ".cc", ".cpp", ".h", ".hpp", ".cu", ".cuh", ".proto",
    ".py", ".sh", ".cmake", ".json", ".yaml", ".yml",
))
FORBIDDEN_TEXT = (
    ("CJK", re.compile(
        r"[\u3000-\u30ff\u31f0-\u31ff\u3400-\u4dbf"
        r"\u4e00-\u9fff\uac00-\ud7af\uf900-\ufaff"
        r"\U00020000-\U000323af]")),
    ("emoji", re.compile(
        r"[\u231a-\u231b\u23e9-\u23f3\u23f8-\u23fa\u2600-\u27bf"
        r"\u2b05-\u2b07\u2b1b-\u2b1c\u2b50\u2b55\u3030\u303d"
        r"\u3297\u3299\ufe0f\u20e3\U0001f000-\U0001faff]")),
)


def source_files() -> list[Path]:
    """Include tracked and new sources, but never external or generated trees."""
    output = subprocess.check_output(
        ["git", "ls-files", "-co", "--exclude-standard", "-z"], cwd=ROOT)
    files = set()
    for encoded in output.split(b"\0"):
        if not encoded:
            continue
        relative = Path(encoded.decode("utf-8", errors="surrogateescape"))
        if any(part in EXCLUDED_DIRECTORIES for part in relative.parts):
            continue
        if (relative.suffix not in SOURCE_SUFFIXES and
                relative.name != "CMakeLists.txt" and relative.parts[0] != ".githooks"):
            continue
        path = ROOT / relative
        if path.is_file():
            files.add(path)
    return sorted(files)


def main() -> int:
    """Report policy violations without echoing the prohibited source text."""
    try:
        files = source_files()
    except (OSError, subprocess.CalledProcessError) as error:
        print(f"ERROR: source text scan could not enumerate files: {error}", file=sys.stderr)
        return 1
    errors = []
    for path in files:
        relative = path.relative_to(ROOT)
        try:
            text = path.read_text(encoding="utf-8")
        except (OSError, UnicodeError) as error:
            errors.append(f"{relative}: cannot read UTF-8 source: {error}")
            continue
        for number, line in enumerate(text.splitlines(), start=1):
            for label, pattern in FORBIDDEN_TEXT:
                match = pattern.search(line)
                if match:
                    errors.append(
                        f"{relative}:{number}:{match.start() + 1}: literal {label} "
                        f"character U+{ord(match.group()):04X}; use English text "
                        "or escaped Unicode test fixtures")
    if errors:
        for error in errors:
            print(f"ERROR: {error}", file=sys.stderr)
        return 1
    print(f"source text: {len(files)} file(s) passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
