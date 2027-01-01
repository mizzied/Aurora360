# Aurora360: build Aurora360.exe (QEMU's qemu-system-ppc64 with the xbox360
# machine) on Windows with the MSYS2 UCRT64 toolchain.  Run
# windows\setup-msys2.ps1 once first.
#
# Usage:  powershell -ExecutionPolicy Bypass -File windows\build.ps1 [-Msys2 C:\msys64] [-BuildDir build-win] [-Reconfigure] [-Debug]

param(
    [string]$Msys2 = "C:\msys64",
    [string]$BuildDir = "build-win",
    [switch]$Reconfigure,
    [switch]$Debug
)

$ErrorActionPreference = "Stop"
$bash = Join-Path $Msys2 "usr\bin\bash.exe"
if (-not (Test-Path $bash)) { throw "MSYS2 not found at $Msys2" }

$src = Split-Path -Parent $PSScriptRoot
$build = Join-Path $src $BuildDir
New-Item -ItemType Directory -Force $build | Out-Null

$env:MSYSTEM = "UCRT64"
$env:CHERE_INVOKING = "yes"          # keep the working directory
# No winsymlinks:native: without Developer Mode, configure's directory links
# (scripts/, python/) come out as file symlinks that Windows Python can't
# traverse.  MSYS2's default copies them instead.
$env:MSYS = ""

$cfg = @(
    "--target-list=ppc64-softmmu",
    "--enable-sdl",
    "--enable-slirp",
    "--disable-docs",
    "--disable-rust"
)
if ($Debug) { $cfg += "--enable-debug" }

Push-Location $build
try {
    if ($Reconfigure -or -not (Test-Path "build.ninja")) {
        & $bash -lc "../configure $($cfg -join ' ')"
        if ($LASTEXITCODE -ne 0) { throw "configure failed ($LASTEXITCODE)" }
    }
    & $bash -lc 'make -j$(nproc) qemu-system-ppc64.exe'
    if ($LASTEXITCODE -ne 0) { throw "build failed ($LASTEXITCODE)" }
} finally {
    Pop-Location
}

# QEMU's build target keeps its name; Aurora360.exe is a copy of it.
Copy-Item -Force "$build\qemu-system-ppc64.exe" "$build\Aurora360.exe"
Write-Host "Built $build\Aurora360.exe (a copy of qemu-system-ppc64.exe)"
