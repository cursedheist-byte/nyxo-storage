# Create (or refresh) the NYXO STORAGE desktop shortcut.
#
# This is a separate file rather than a one-liner inside install.bat because
# that one-liner had to survive three layers of quoting -- cmd, a caret line
# continuation, and PowerShell -- and it silently did nothing. Here the same
# logic is legible and can be run by hand to debug.
#
# The Desktop location is asked for through .NET so a redirected or
# OneDrive-synced desktop (very common) is handled: the shortcut lands where
# the user actually looks.

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$TargetDir,
    [Parameter(Mandatory = $true)][string]$ExeName
)

$ErrorActionPreference = 'Stop'

$exe = Join-Path $TargetDir $ExeName
if (-not (Test-Path -LiteralPath $exe)) {
    Write-Error "shortcut target does not exist: $exe"
    exit 1
}

$desktop = [Environment]::GetFolderPath('Desktop')
if ([string]::IsNullOrWhiteSpace($desktop)) {
    Write-Error 'could not resolve the Desktop folder'
    exit 1
}

$linkPath = Join-Path $desktop 'NYXO STORAGE.lnk'
$shell = New-Object -ComObject WScript.Shell
$link = $shell.CreateShortcut($linkPath)
$link.TargetPath = $exe
$link.WorkingDirectory = $TargetDir
$link.IconLocation = "$exe,0"
$link.Description = 'NYXO STORAGE'
$link.Save()

if (-not (Test-Path -LiteralPath $linkPath)) {
    Write-Error "shortcut was not created at $linkPath"
    exit 1
}

Write-Output "shortcut: $linkPath"
exit 0
