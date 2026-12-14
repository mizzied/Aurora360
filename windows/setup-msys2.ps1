# Aurora360: install the MSYS2 UCRT64 toolchain and libraries needed to build
# qemu-system-ppc64 (with the xbox360 machine) on Windows.
#
# Usage:  powershell -ExecutionPolicy Bypass -File windows\setup-msys2.ps1 [-Msys2 C:\msys64] [-WithXma]
#
# -WithXma also installs FFmpeg, which enables XMA audio decoding
# (CONFIG_X360_XMA); it pulls in a large dependency tree.

param(
    [string]$Msys2 = "C:\msys64",
    [switch]$WithXma
)

$ErrorActionPreference = "Stop"
$bash = Join-Path $Msys2 "usr\bin\bash.exe"
if (-not (Test-Path $bash)) {
    throw "MSYS2 not found at $Msys2. Install it from https://www.msys2.org/ first."
}

$pkgs = @(
    "bison", "diffutils", "flex", "git", "grep", "make", "sed",
    "mingw-w64-ucrt-x86_64-binutils",
    "mingw-w64-ucrt-x86_64-ca-certificates",
    "mingw-w64-ucrt-x86_64-gcc",
    "mingw-w64-ucrt-x86_64-glib2",
    "mingw-w64-ucrt-x86_64-ninja",
    "mingw-w64-ucrt-x86_64-pixman",
    "mingw-w64-ucrt-x86_64-pkgconf",
    "mingw-w64-ucrt-x86_64-python",
    "mingw-w64-ucrt-x86_64-python-setuptools",
    "mingw-w64-ucrt-x86_64-python-wheel",
    "mingw-w64-ucrt-x86_64-SDL2",
    "mingw-w64-ucrt-x86_64-libslirp",
    "mingw-w64-ucrt-x86_64-zstd"
)
if ($WithXma) {
    $pkgs += "mingw-w64-ucrt-x86_64-ffmpeg"
}

$env:MSYSTEM = "UCRT64"
& $bash -lc "pacman -Sy --noconfirm --needed $($pkgs -join ' ')"
if ($LASTEXITCODE -ne 0) { throw "pacman failed ($LASTEXITCODE)" }
Write-Host "MSYS2 UCRT64 build dependencies installed."
