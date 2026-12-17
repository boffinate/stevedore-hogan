#!/usr/bin/env python3
"""Container-side formatter; use docker-format.sh to select tracked files."""

import argparse
import difflib
import os
from pathlib import Path
import re
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_mutually_exclusive_group(required=True)
    for mode in ("--check", "--diff", "--fix", "--version"):
        modes.add_argument(mode, dest="mode", action="store_const", const=mode)
    args = parser.parse_args()
    version = subprocess.check_output(["clang-format-19", "--version"], text=True)
    match = re.search(r"\bversion ([0-9.]+)\b", version)
    if match is None or match[1] != os.environ["HOGAN_CLANG_FORMAT_VERSION"]:
        raise ValueError(f"unexpected formatter version: {version.strip()}")
    if args.mode == "--version":
        print(version.strip())
        return 0

    root = Path.cwd()
    config = root / ".clang-format"
    if not config.is_file():
        raise ValueError("missing .clang-format")
    files = [Path(os.fsdecode(name)) for name in sys.stdin.buffer.read().split(b"\0") if name]
    if not files:
        raise ValueError("no tracked C files selected")
    changes = []
    for path in files:
        if (path.is_absolute() or ".." in path.parts or path.is_symlink()
                or not path.resolve().is_relative_to(root)
                or path.suffix not in (".c", ".h", ".inc")):
            raise ValueError(f"unsupported source path: {path}")
        before = path.read_bytes()
        # Stdin gives .inc fragments the same language treatment as C files.
        result = subprocess.run(
            ["clang-format-19", f"--style=file:{config}",
             "--assume-filename=hogan.c", "--Werror", "--fail-on-incomplete-format"],
            input=before, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        if result.returncode:
            raise ValueError(f"{path}: {result.stderr.decode(errors='replace').strip()}")
        if before != result.stdout:
            changes.append((path, before, result.stdout))

    # Finish parsing every file before fix mode writes any changes.
    for path, before, after in changes:
        if args.mode == "--fix":
            path.write_bytes(after)
            print(f"Formatted: {path}")
        elif args.mode == "--diff":
            sys.stdout.buffer.write(b"".join(difflib.diff_bytes(
                difflib.unified_diff, before.splitlines(keepends=True),
                after.splitlines(keepends=True),
                fromfile=os.fsencode(f"a/{path}"), tofile=os.fsencode(f"b/{path}"),
            )))
        else:
            print(f"Needs formatting: {path}")
    print(f"{len(files)} files checked; {len(changes)} "
          f"{'formatted' if args.mode == '--fix' else 'need formatting'}.", file=sys.stderr)
    return int(bool(changes) and args.mode != "--fix")


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        print(f"format: {error}", file=sys.stderr)
        sys.exit(2)
