# Aurora360 on Windows

Builds `Aurora360.exe`, which is QEMU's `qemu-system-ppc64.exe` with the
`xbox360` machine, natively on Windows (x86-64) using the MSYS2 UCRT64
toolchain.

## Build

1. Install MSYS2 (https://www.msys2.org/) to `C:\msys64`.
2. Install the toolchain and libraries (once):

   ```powershell
   powershell -ExecutionPolicy Bypass -File windows\setup-msys2.ps1
   ```

   Add `-WithXma` to also install FFmpeg for XMA audio decoding.
3. Build:

   ```powershell
   powershell -ExecutionPolicy Bypass -File windows\build.ps1
   ```

   The result is `build-win\Aurora360.exe`.  It is a copy of
   `build-win\qemu-system-ppc64.exe`, the name of QEMU's build target;
   both work the same.  Use `-Reconfigure` after changing options or
   installing FFmpeg.

`build.ps1` also copies the MSYS2 DLLs it needs next to it, so it runs
without MSYS2 on `PATH`, and builds `build-win\Aurora360 Launcher.exe` from
`windows\launcher`, a small Rust program.  That needs Rust
(<https://rustup.rs>, with the Visual Studio C++ build tools); without it
the launcher is left out.  The first build downloads the `windows` crates.
The launcher keeps its settings, its copy of the NAND and its logs in
`%LOCALAPPDATA%\Aurora360` (or in `AURORA360_HOME`).  Machine options (NAND dump, keys, disks, network) are in
`docs/system/ppc/xbox360.rst`.

## State of the port

| Area | Windows status |
| --- | --- |
| Build | compiles and links cleanly with GCC (UCRT64) |
| Boot chain | a Corona RGH2 NAND (dashboard 17559) boots to the dashboard with `glitch=on,rsa-bypass=on` and `rgh-patches=`.  `skip-bootanim=on` skips the boot animation |
| CPU | TCG; xrec (the fast Xenon recompiler) is AArch64-only and is stubbed out |
| GPU | software renderer by default.  Direct3D 12 backend (`hw/ppc/xenos_d3d12.c`) in progress, `X360_GPU=d3d12`: guest RAM is shared with the GPU zero-copy, with a mirror in VRAM that pixel shaders fetch textures from; the EDRAM lives in VRAM and is copied back when the CPU needs it; fences and interrupts reach the guest when the GPU gets there, without stopping the command processor; **resolves, clears and draws, including 2x and 4x MSAA, run on the GPU** (HLSL port of the shader library, `hw/ppc/xenos_common.hlsl`, and an HLSL dialect of the shader translator; the pixel shader does the render backend's work on the EDRAM through a rasterizer ordered view, needs ROV support).  On an RTX 5070 the dashboard runs at 60 fps, also at 3x, and most of the boot animation at 50 to 60.  Self-tests at start compare GPU resolves and draws with the software renderer, and MSAA with computed coverage; whatever mismatches stays in software.  Still in software: memory-export draws; textures are decoded in the shader (no host textures yet); shaders compile synchronously the first time they are ever used and are then kept on disk, with the driver's pipelines (`X360_SHADER_CACHE=<dir>`, default `%LOCALAPPDATA%\Aurora360\shaders`, `0` turns it off).  `X360_D3D12_SCALE=2` or `3` draws that many pixels per guest pixel and axis (default 1): the EDRAM and what resolves write are kept as interleaved planes in VRAM, one per sub-pixel, pages that the guest changes fall back to its own resolution, and the self-tests compare every plane with the software renderer; if they fail, the scale is 1.  It takes about 1 GiB of video memory at 2x and 1.5 GiB at 3x.  Textures the guest made itself, its glyphs among them, keep their resolution, so text stays soft.  `X360_D3D12_DRAW=0` keeps draws in software, `X360_D3D12_RESOLVE=0` resolves too, `X360_D3D12_EDRAM=host` keeps the EDRAM in host memory, `X360_D3D12_MIRROR=0` reads textures from guest RAM, `X360_D3D12_ASYNC=0` makes the command processor wait for every fence, `X360_D3D12_ADAPTER=n` picks a GPU, `X360_D3D12_DEBUG=1` enables the debug layer, `X360_HLSLDUMP=<dir>` keeps translated shaders, `X360_D3D12_SHADER_FUZZ=n` compile-checks n random shaders at start |
| Shader compiler | DXC (`dxcompiler.dll` + `dxil.dll`), loaded at run time from `X360_DXC_DIR`, next to the executable, or the newest Windows SDK |
| vCPU idle wait | `WaitOnAddress` (ms timeouts) instead of `os_sync_wait_on_address` |
| Controller | `usb-x360pad` takes the first connected XInput controller (`hw/usb/x360pad-host-win.c`; Guide button and rumble included), merged with the keyboard.  Tested with a simulated XInput, not with a physical controller yet |
| Network | standard QEMU netdevs (`-netdev user` via libslirp) |
| Audio (XMA) | only with `-WithXma` (FFmpeg) |

Windows Developer Mode is not required: without symlink privilege the
build copies data files into `qemu-bundle` instead of linking them.
