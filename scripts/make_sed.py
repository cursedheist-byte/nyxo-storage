#!/usr/bin/env python3
"""Generate the IExpress SED that builds the single-file NYXO STORAGE setup.

IExpress ships with Windows, so building the setup needs no third-party
tooling and the result is a genuine one-file installer: double-clicking it
unpacks the program to a stable per-user folder, puts a shortcut on the
desktop and starts the app, whose own first-run check offers to install any
missing system prerequisite.

The SED format has two easily-missed requirements, both handled here:

* A source file's name is declared as ``FILE<n>`` in ``[Strings]`` and then
  *used* as ``%FILE<n>%=`` inside a ``[SourceFiles<n>]`` section. Declaring the
  names without that second section makes ``iexpress /N`` exit 1 and write
  nothing at all, with no message on the console.
* ``AppLaunched`` cannot name a ``.bat`` directly (IExpress tries
  ``command.com``); a batch payload has to be started as
  ``cmd.exe /c install.bat``.

Usage: make_sed.py <staging-dir> <output-sed> <target-exe>
"""

from __future__ import annotations

import sys
from pathlib import Path

# The plugin folders Qt loads at runtime; they must ship beside the exe.
PLUGIN_DIRS = ("platforms", "styles", "imageformats", "tls", "generic",
               "networkinformation", "iconengines")

PAYLOAD = "install.bat"


def collect(staging: Path) -> list[Path]:
    """Every file the setup must carry, payload script first."""
    files = [staging / PAYLOAD]
    for item in sorted(staging.iterdir()):
        if item.is_file() and item.name not in (PAYLOAD, "config.txt"):
            files.append(item)
    for name in PLUGIN_DIRS:
        folder = staging / name
        if folder.is_dir():
            files.extend(sorted(p for p in folder.rglob("*") if p.is_file()))
    return files


def render(staging: Path, target: Path, files: list[Path]) -> str:
    options = [
        "[Version]",
        "Class=IEXPRESS",
        "SEDVersion=3",
        "[Options]",
        "PackagePurpose=InstallApp",
        # 3 = maximised: the user should see that something is happening.
        "ShowInstallProgramWindow=3",
        "HideExtractAnimation=0",
        "UseLongFileName=1",
        "InsideCompressed=0",
        "CAB_FixedSize=0",
        "CAB_ResvCodeSigning=0",
        "RebootMode=N",
        # CheckAdminRights=0 keeps the setup itself unelevated: the app asks
        # for UAC only if a system prerequisite really is missing.
        "CheckAdminRights=0",
        "InstallPrompt=%InstallPrompt%",
        "DisplayLicense=%DisplayLicense%",
        "FinishMessage=%FinishMessage%",
        "TargetName=%TargetName%",
        "FriendlyName=%FriendlyName%",
        "AppLaunched=%AppLaunched%",
        "PostInstallCmd=%PostInstallCmd%",
        "AdminQuietInstCmd=%AdminQuietInstCmd%",
        "UserQuietInstCmd=%UserQuietInstCmd%",
        "SourceFiles=SourceFiles",
        "[Strings]",
        'InstallPrompt="Install NYXO STORAGE for this user?"',
        "DisplayLicense=",
        'FinishMessage="NYXO STORAGE is installed. A shortcut named '
        'NYXO STORAGE is on your desktop."',
        f"TargetName={target}",
        'FriendlyName="NYXO STORAGE Setup"',
        # A batch payload must be run through cmd.exe; naming the .bat
        # directly makes IExpress look for command.com and fail.
        f"AppLaunched=cmd.exe /c {PAYLOAD}",
        "PostInstallCmd=<None>",
        "AdminQuietInstCmd=",
        "UserQuietInstCmd=",
    ]

    strings = [f'FILE{i}="{p.relative_to(staging).as_posix()}"'
               for i, p in enumerate(files)]

    sources = [
        "[SourceFiles]",
        f"SourceFiles0={staging}\\",
        "[SourceFiles0]",
    ]
    sources.extend(f"%FILE{i}%=" for i in range(len(files)))

    return "\r\n".join(options + strings + sources) + "\r\n"


def main() -> int:
    if len(sys.argv) != 4:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    staging = Path(sys.argv[1]).resolve()
    sed_path = Path(sys.argv[2]).resolve()
    target = Path(sys.argv[3]).resolve()

    if not (staging / PAYLOAD).is_file():
        print(f"error: {PAYLOAD} missing from {staging}", file=sys.stderr)
        return 1

    files = collect(staging)
    sed_path.write_bytes(render(staging, target, files).encode("mbcs", "replace"))
    print(f"SED: {sed_path} ({len(files)} files)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
