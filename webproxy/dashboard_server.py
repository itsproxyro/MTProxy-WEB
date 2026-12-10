#!/usr/bin/env python3
"""Compatibility entry point for the C statistics server."""

import os
from pathlib import Path
import sys

if __name__ == "__main__":
    directory = Path(__file__).resolve().parent
    for binary in (directory / "build/mtproxy-stats", directory / "mtproxy-stats"):
        if binary.is_file():
            os.execv(binary, [str(binary), *sys.argv[1:]])
    raise SystemExit("Build the statistics server with: make -C webproxy/relay stats")
