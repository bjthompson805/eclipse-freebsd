#!/usr/bin/env python3
# Strip ANSI sequences and U-Boot's "unrecognized escape sequence" complaints from a vUART log.
# Usage: clean_console.py <log> [start-marker]
import re
import sys
from pathlib import Path


def clean_console(data, start_marker=None):
    console = data.decode("latin-1")
    if start_marker and start_marker in console:
        console = console[console.index(start_marker):]
    console = re.sub(r"unrecognized escape sequence: [^\n]*\n", "", console)
    console = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", console)
    console = re.sub(r"\x1b[78()][A-Z0-9]?", "", console)
    return re.sub(r"\n{3,}", "\n\n", console.replace("\r", ""))


if __name__ == "__main__":
    marker = sys.argv[2] if len(sys.argv) > 2 else None
    sys.stdout.write(clean_console(Path(sys.argv[1]).read_bytes(), marker))
