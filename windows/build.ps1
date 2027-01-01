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
    $make = 'make -j$(nproc) qemu-system-ppc64.exe 2>&1 | tee build.log; exit ${PIPESTATUS[0]}'
    & $bash -lc $make
    if ($LASTEXITCODE -ne 0 -and
        (Select-String -Quiet -Path build.log -Pattern '^ar: .*\.a: No such file')) {
        # ar cannot update an existing thin archive on Windows: remove the
        # generated archives and let the build make them again, once.
        Write-Host "Removing generated archives and retrying"
        Get-ChildItem -Recurse -File -Filter *.a | Remove-Item -Force
        & $bash -lc $make
    }
    if ($LASTEXITCODE -ne 0) { throw "build failed ($LASTEXITCODE)" }
} finally {
    Pop-Location
}

# QEMU's build target keeps its name; Aurora360.exe is a copy of it.
Copy-Item -Force "$build\qemu-system-ppc64.exe" "$build\Aurora360.exe"
Write-Host "Built $build\Aurora360.exe (a copy of qemu-system-ppc64.exe)"

# The MSYS2 DLLs it uses, next to it, so that it starts without MSYS2 on
# PATH (also by double-clicking the launcher).
Push-Location $build
try {
    # MSYS2's SDL2 is sdl2-compat, which loads SDL3.dll at run time, where
    # ldd does not see it.
    $sdl3 = Join-Path $Msys2 "ucrt64\bin\SDL3.dll"
    $dlls = @(& $bash -lc 'ldd Aurora360.exe /ucrt64/bin/SDL3.dll 2>/dev/null' |
        Where-Object { $_ -match '^\s*(\S+\.dll) =>' } |
        ForEach-Object { Join-Path $Msys2 "ucrt64\bin\$($Matches[1])" } |
        Where-Object { Test-Path $_ })   # the rest are Windows' own
    if (Test-Path $sdl3) { $dlls += $sdl3 }
    $dlls = @($dlls | Sort-Object -Unique)
    if (-not $dlls) { throw "could not list the DLLs Aurora360.exe needs" }
} finally {
    Pop-Location
}
foreach ($dll in $dlls) { Copy-Item -Force $dll $build }
Write-Host "Copied $(@($dlls).Count) DLLs from MSYS2"

# The launcher, a small Rust program (windows\launcher).
$launcher = Join-Path $build "Aurora360 Launcher.exe"
$cargo = (Get-Command cargo -ErrorAction SilentlyContinue).Source
if (-not $cargo) { $cargo = Join-Path $env:USERPROFILE ".cargo\bin\cargo.exe" }
if (Test-Path $cargo) {
    Push-Location (Join-Path $src "windows\launcher")
    # As in .cargo\config.toml, and without this PC's folder names in the
    # program's error messages.
    $env:CARGO_ENCODED_RUSTFLAGS = @("-C", "target-feature=+crt-static",
        "--remap-path-prefix=$env:USERPROFILE=~", "--remap-path-prefix=$src=.") -join [char]0x1f
    try {
        & $cargo build --release --locked --target-dir "$build\launcher"
        if ($LASTEXITCODE -ne 0) { throw "launcher build failed ($LASTEXITCODE)" }
    } finally {
        Remove-Item Env:CARGO_ENCODED_RUSTFLAGS
        Pop-Location
    }
    Copy-Item -Force "$build\launcher\release\aurora360-launcher.exe" $launcher
    Write-Host "Built $launcher"
} else {
    Write-Warning "Rust is not installed (https://rustup.rs): launcher not built"
}
