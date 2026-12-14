# Aurora360 — QEMU-360 on Windows

Builds `qemu-system-ppc64.exe` with the `xbox360` machine natively on
Windows (x86-64) using the MSYS2 UCRT64 toolchain.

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

   The result is `build-win\qemu-system-ppc64.exe`.  Use `-Reconfigure`
   after changing options or installing FFmpeg.

Run it with `C:\msys64\ucrt64\bin` on `PATH` (for the DLLs).  Machine
options (NAND dump, keys, disks, network) are in
`docs/system/ppc/xbox360.rst`.

## State of the port

| Area | Windows status |
| --- | --- |
| Build | compiles and links cleanly with GCC (UCRT64) |
| CPU | TCG; xrec (the fast Xenon recompiler) is AArch64-only and is stubbed out |
| GPU | software renderer by default.  Direct3D 12 backend (`hw/ppc/xenos_d3d12.c`) in progress: `X360_GPU=d3d12` brings up the device, maps guest RAM zero-copy (self-tested at start) and builds the base compute pipelines (resolve, clear, memory writes) from the HLSL port of the shader library (`hw/ppc/xenos_common.hlsl`); draws are not ported yet, so it still renders in software. `X360_D3D12_ADAPTER=n` picks a GPU, `X360_D3D12_DEBUG=1` enables the debug layer |
| Shader compiler | DXC (`dxcompiler.dll` + `dxil.dll`), loaded at run time from `X360_DXC_DIR`, next to the executable, or the newest Windows SDK |
| vCPU idle wait | `WaitOnAddress` (ms timeouts) instead of `os_sync_wait_on_address` |
| Controller | `usb-x360pad` device present; host input is a stub (no XInput yet) |
| Network | standard QEMU netdevs (`-netdev user` via libslirp) |
| Audio (XMA) | only with `-WithXma` (FFmpeg) |

Windows Developer Mode is not required: without symlink privilege the
build copies data files into `qemu-bundle` instead of linking them.
