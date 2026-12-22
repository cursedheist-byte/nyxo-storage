#!/usr/bin/env python3
"""Check that an explicit relative path reaches a payload .bat under cmd.

This host has NoDefaultCurrentDirectoryInExePath=1, so a bare 'install.bat'
is not found even though it is in the working directory. An explicit
'.\install.bat' is, and it stays correct on a normal machine as well, so the
generated setup uses that form.
"""
from __future__ import annotations

import os
import subprocess
import tempfile
from pathlib import Path


def main() -> int:
    tmp = Path(tempfile.mkdtemp(prefix="nyxo-relprobe-"))
    marker = tmp / "ran.txt"
    (tmp / "install.bat").write_bytes(
        f'@echo off\r\n> "{marker}" echo yes\r\n'.encode())

    forms = ["install.bat", ".\\install.bat", str(tmp / "install.bat")]
    for form in forms:
        marker.unlink(missing_ok=True)
        r = subprocess.run(["cmd", "/c", form], cwd=str(tmp),
                           capture_output=True, text=True)
        print(f"{form!r:45} rc={r.returncode} ran={marker.exists()} "
              f"{r.stdout.strip()[:60]}")
    return 0


if __name__ == "__main__":
    import sys
    sys.exit(main())
