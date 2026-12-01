# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Build the Windows plugin and collect what the synth.is web app needs into one
# zip, to carry to another machine (e.g. the Mac where the download page is
# edited). Nothing here is committed: output goes to dist/, which is gitignored.
# The macOS counterpart is scripts/package.sh.
#
# Usage (Developer PowerShell for VS, from the repo root):
#   scripts\collect-windows.ps1            # rebuild VST3 + Standalone, then collect
#   scripts\collect-windows.ps1 -NoBuild   # collect what is already built
#
# Output: dist\Synth.is-windows-x64-<shortsha>.zip containing
#   Synth.is.vst3\            the VST3 bundle (copy to C:\Program Files\Common Files\VST3\)
#   Synth.is.exe              the standalone app (self-contained, no install)
#   MANIFEST.txt              commit, date, sizes, SHA-256 of every file
#
# Not signed: Windows SmartScreen will warn on first run until the binaries are
# code-signed.

param([switch]$NoBuild, [string]$Config = 'Release')

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
if (-not $cmake) {
    $cmake = 'C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
}

if (-not $NoBuild) {
    # The VST3 target's post-build step copies into Program Files and fails
    # without administrator rights. The bundle in build\ is complete by then, so
    # that failure is tolerated; the output is checked below.
    # Native-command output must not become a terminating error here.
    $ErrorActionPreference = 'Continue'
    & $cmake --build build/win --config $Config --target KromosynthPlugin_Standalone | Out-Host
    $standaloneExit = $LASTEXITCODE
    & $cmake --build build/win --config $Config --target KromosynthPlugin_VST3 | Out-Host
    $vst3Exit = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'
    if ($standaloneExit -ne 0) { throw "Standalone build failed (exit $standaloneExit)" }
    if ($vst3Exit -ne 0) { Write-Warning 'VST3 target returned non-zero (expected without admin or with REAPER holding the installed DLL: the copy to Program Files). Checking the bundle in build\ instead.' }
}

$art = Join-Path $root "build\win\src\KromosynthPlugin_artefacts\$Config"
$vst3 = Join-Path $art 'VST3\Synth.is.vst3'
$exe  = Join-Path $art 'Standalone\Synth.is.exe'
$dll  = Join-Path $vst3 'Contents\x86_64-win\Synth.is.vst3'
foreach ($p in $dll, $exe) { if (-not (Test-Path $p)) { throw "Missing build output: $p" } }

$sha = (git rev-parse --short HEAD).Trim()
$dirty = if (git status --porcelain) { '-dirty' } else { '' }
$stage = Join-Path $root "dist\stage"
$zip = Join-Path $root "dist\Synth.is-windows-x64-$sha$dirty.zip"

Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$stage\Synth.is.vst3" | Out-Null
Copy-Item $vst3\* "$stage\Synth.is.vst3" -Recurse -Force
Copy-Item $exe $stage

$manifest = @("Synth.is Windows build", "commit: $sha$dirty", "built:  $((Get-Item $dll).LastWriteTime.ToString('s'))", "config: $Config", "")
Get-ChildItem $stage -Recurse -File | ForEach-Object {
    $rel = $_.FullName.Substring($stage.Length + 1)
    $manifest += '{0}  {1,12:N0}  {2}' -f (Get-FileHash $_.FullName -Algorithm SHA256).Hash.Substring(0, 16), $_.Length, $rel
}
$manifest | Set-Content "$stage\MANIFEST.txt" -Encoding utf8

Remove-Item $zip -Force -ErrorAction SilentlyContinue
Compress-Archive -Path "$stage\*" -DestinationPath $zip
Remove-Item $stage -Recurse -Force

Write-Host "Collected: $zip ($([math]::Round((Get-Item $zip).Length / 1MB, 1)) MB)"
if ($dirty) { Write-Warning 'Working tree has uncommitted changes; the zip name is marked -dirty.' }
