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

Run it with `C:\msys64\ucrt64\bin` on `PATH` (for the DLLs).  Machine
options (NAND dump, keys, disks, network) are in
`docs/system/ppc/xbox360.rst`.

## State of the port

| Area | Windows status |
| --- | --- |
| Build | compiles and links cleanly with GCC (UCRT64) |
| Boot chain | a Corona RGH2 NAND (dashboard 17559) boots to the dashboard with `glitch=on,rsa-bypass=on` and `rgh-patches=`.  `skip-bootanim=on` skips the boot animation |
| CPU | TCG; xrec (the fast Xenon recompiler) is AArch64-only and is stubbed out |
| GPU | software renderer by default.  Direct3D 12 backend (`hw/ppc/xenos_d3d12.c`) in progress, `X360_GPU=d3d12`: guest RAM is shared with the GPU zero-copy; the EDRAM lives in VRAM and is copied back when the CPU needs it; **resolves, clears and draws, including 2x and 4x MSAA, run on the GPU** (HLSL port of the shader library, `hw/ppc/xenos_common.hlsl`, and an HLSL dialect of the shader translator; the pixel shader does the render backend's work on the EDRAM through a rasterizer ordered view, needs ROV support).  On an RTX 5070 the dashboard runs at about 35 fps and the boot animation at about 20.  Self-tests at start compare GPU resolves and draws with the software renderer, and MSAA with computed coverage; whatever mismatches stays in software.  Still in software: memory-export draws; textures are fetched from guest memory in the shader (no host texture cache yet); shaders compile synchronously on first use, a stutter each time and a pause of several seconds when the boot animation starts.  `X360_D3D12_DRAW=0` keeps draws in software, `X360_D3D12_RESOLVE=0` resolves too, `X360_D3D12_EDRAM=host` keeps the EDRAM in host memory, `X360_D3D12_ADAPTER=n` picks a GPU, `X360_D3D12_DEBUG=1` enables the debug layer, `X360_HLSLDUMP=<dir>` keeps translated shaders, `X360_D3D12_SHADER_FUZZ=n` compile-checks n random shaders at start |
| Shader compiler | DXC (`dxcompiler.dll` + `dxil.dll`), loaded at run time from `X360_DXC_DIR`, next to the executable, or the newest Windows SDK |
| vCPU idle wait | `WaitOnAddress` (ms timeouts) instead of `os_sync_wait_on_address` |
| Controller | `usb-x360pad` device present; host input is a stub (no XInput yet) |
| Network | standard QEMU netdevs (`-netdev user` via libslirp) |
| Audio (XMA) | only with `-WithXma` (FFmpeg) |

Windows Developer Mode is not required: without symlink privilege the
build copies data files into `qemu-bundle` instead of linking them.
