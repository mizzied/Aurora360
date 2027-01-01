<h1 align="center">Aurora360</h1>

<p align="center">
  <b>The Xbox 360 emulator that boots your own console.</b><br>
   By Mizzied.
</p>

<p align="center">
  <img src="https://img.shields.io/badge/Windows-10%20%7C%2011-0078D6?style=for-the-badge&logo=windows&logoColor=white" alt="Windows 10 and 11">
  <img src="https://img.shields.io/badge/GPU-Direct3D%2012-76B900?style=for-the-badge" alt="Direct3D 12">
  <img src="https://img.shields.io/badge/Status-early%20development-orange?style=for-the-badge" alt="Early development">
  <img src="https://img.shields.io/badge/License-GPL--2.0-111111?style=for-the-badge" alt="GPL-2.0">
</p>

Aurora360 runs an Xbox 360 the way the console runs itself. Give it a dump of your own console's NAND flash and its keys, and it starts the console's real boot chain: the bootloaders, the hypervisor, the kernel and the dashboard, all from your dump. Nothing is reimplemented on top: the emulated machine is the console's hardware, so your console's own system software, settings and profiles run as they do on the box.

That is the difference from [Xenia](https://github.com/xenia-project/xenia), which skips the console's system software and runs games on its own reimplementation of the kernel. Xenia runs games without a console; Aurora360 runs the console.

Aurora360 is built on [QEMU-360](https://github.com/Lunarixus/QEMU-360) by Lunarixus, which emulates the Xbox 360 in QEMU on macOS with a Metal GPU. Aurora360 brings it to Windows: a native Windows build, a Direct3D 12 GPU backend and the Corona board, with ideas taken from Xenia where they fit.

Aurora360 does not include any Microsoft code, keys or system software. You need a NAND dump and keys from your own console.

## Status

Aurora360 is early. This is what has been run on Windows so far, as of 1 January 2027:

| | |
|---|---|
| Windows build | Builds cleanly with MSYS2 UCRT64 (GCC) |
| Your console's boot chain | A Corona RGH2 NAND (dashboard 17559, CB 13121) boots through its own bootloaders, hypervisor and kernel, starts DashLaunch 3.21 and reaches the Xbox 360 dashboard |
| Speed | With Direct3D 12 on an RTX 5070 and a Ryzen 7 9800X3D: the dashboard at its full 60 fps, also at 2x and 3x internal resolution, and every frame reaches the window; the boot animation mostly at 50 to 60. The dashboard is up after about 28 seconds, or 16 without the boot animation. About 2 fps with the software renderer when last measured |
| XeLL Reloaded (homebrew) | Boots on the Corona board and reaches its menu: video, network, USB, the controller, and the key vault read from the NAND |
| GPU on Direct3D 12 | Resolves, clears and draws, including 2x and 4x MSAA, run on the GPU and are checked at every start. Memory-export draws still run in software |
| Homebrew on the hard disk | From a hard disk image made by the launcher: XeXMenu 1.2 is listed with the games in the dashboard, starts, and its menu works with the controller. Without a profile on the console, a sign-in box over a black screen comes first: press B. Simple 360 NAND Flasher also runs, started by DashLaunch's `launch.ini` |
| Picture | The console sees a 1080p TV. The dashboard itself draws at 1280x720, as on a real console, and is scaled smoothly to the window or the full screen |
| Boot animation | Runs. The first time, it pauses for several seconds while its shaders compile; they are kept for later starts. `skip-bootanim=on` skips the animation |
| Controls | An Xbox controller (XInput, with Guide button and rumble) or the keyboard. Key presses reach the dashboard; the controller code has only been tested with a simulated controller so far |
| Falcon and Jasper boards | Their boot chain has not been tested on Windows |
| Games | Not tested yet |

## Features

**The console**

- Three-core, six-thread Xenon CPU with the hypervisor mode, the software TLB and VMX128 vectors; 512 MiB of RAM.
- Falcon, Jasper and Corona boards, picked from your NAND dump (`board=auto`): CPU revision, PCI IDs, GPU ID, SMC version and the NAND controller all match the board.
- Southbridge: SMC (power, clock, tray, AV pack, video scaler), NAND controller, SATA hard disk and DVD drive, Ethernet, USB with a wired Xbox 360 controller, and audio with XMA decoding (with FFmpeg).
- Flash writes go back to your NAND image like on a console (settings, profiles, updates). The first save keeps the original as `<nand>.orig`.

**Booting**

- **Your NAND:** the console's own boot chain from your dump, with your 1BL key and CPU key.
- **RGH consoles:** `glitch=on` lets CB_A accept a modified CB_B, as the glitch does on hardware. `rgh-patches=` applies the xeBuild patch file for your board (for example `patches_g2corona.bin`).
- **Signature checks:** `rsa-bypass=on` makes the bootloader's RSA signature checks pass. Aurora360 does not include the public key they need, so a Corona RGH image needs this option to boot.
- **Homebrew:** `-kernel` starts XeLL or another homebrew image the way a glitched console hands over to it. No 1BL key needed.

**Launcher** (`Aurora360 Launcher.exe`)

- One program of about half a megabyte, written in Rust, under a moving aurora. The sky is drawn by the processor and stands still while the console runs or another window is in front, so the graphics card stays free.
- Pick your NAND dump, type your keys and press Play. It names the console and dashboard, and finds J-Runner's `cpukey.txt` and the xeBuild patch file when they are where J-Runner puts them.
- Checks that both keys belong to the dump before it starts.
- Runs the console on its own copy of the NAND, so your dump is never changed. What the console saves can be undone.
- Keys are remembered only if you want, encrypted for your Windows account.
- Creates a hard disk image, already formatted, and puts your homebrew on it: packages such as XeXMenu go with the games, programs (`.xex`) go to `Hdd:\Apps`. No homebrew is included.
- "Resolution" draws the picture at two or three times the console's size on a Direct3D 12 card.
- The console is offline unless you tick "Connect to the internet": online, it would use your real console's identity.

**Direct3D 12 GPU** (`X360_GPU=d3d12`)

- Guest memory is shared with the graphics card with no copies. What the graphics card uses most lives in video memory: the Xenos GPU's EDRAM, and a copy of the textures in use, renewed when the console changes them.
- Compiled shaders and pipelines are kept in `%LOCALAPPDATA%\Aurora360\shaders`, so they compile once.
- Guest shaders are translated to HLSL and compiled with DXC the first time they are used. The pixel shader does the render backend's work on the EDRAM through rasterizer ordered views, so blending, depth, stencil and MSAA behave like the Xbox 360's.
- At every start, test draws and resolves run on the GPU and on the software renderer, and the results are compared (MSAA, which the software renderer does not have, is compared with computed coverage). Anything that does not match stays in software.
- **Internal resolution** (`X360_D3D12_SCALE=2` or `3`, or "Resolution" in the launcher): draws 2x2 or 3x3 pixels for each of the console's, so the dashboard's 1280x720 picture becomes 2560x1440 or 3840x2160. Shapes and edges get sharper. Text does not: the console draws its letters into small textures first, and those keep their size. The console itself still gets its own resolution in memory. Off by default.
- Without `X360_GPU=d3d12`, or on a card without ROV support, the software renderer draws everything.

**Tools**

- `contrib/xbox360/x360hdd.py`: list and copy files on a hard disk image, and copy a disc image you own onto it.
- `contrib/xbox360/x360usb.py`: create and fill USB flash drive images.
- `contrib/xenos-replay`: replay a GPU capture outside the emulator.

## Requirements

- Windows 10 or 11, 64-bit
- A Direct3D 12 graphics card with a recent driver. GPU draws need rasterizer ordered views (ROV), which current NVIDIA, AMD and Intel cards have. Tested on an RTX 5070
- The DirectX shader compiler (DXC): the Windows SDK has it, or put `dxcompiler.dll` and `dxil.dll` next to the exe
- [MSYS2](https://www.msys2.org) to build it, and [Rust](https://rustup.rs) (with the Visual Studio C++ build tools) for the launcher
- From your own console: a NAND dump, the CPU key, and for the full boot chain the 1BL key

## Keys

| Key | What it is | Where it comes from |
|---|---|---|
| CPU key | Unique to your console, burned into its CPU | Your console: XeLL shows it, and J-Runner saves it as `cpukey.txt` |
| 1BL key | One key in the boot ROM of every Xbox 360 CPU | Not included, and Aurora360 does not supply it. Without it, only homebrew runs |
| DVD key | In your console's key vault | Your console; only needed for the DVD drive |

Never share your CPU key or your NAND dump: they identify your console.

## Building

```powershell
git clone https://github.com/mizzied/Aurora360
cd Aurora360
powershell -ExecutionPolicy Bypass -File .\windows\setup-msys2.ps1
powershell -ExecutionPolicy Bypass -File .\windows\build.ps1
```

`setup-msys2.ps1` installs the compiler and libraries into MSYS2 (once; add `-WithXma` for FFmpeg and XMA audio). `build.ps1` builds `build-win\Aurora360.exe` and `build-win\Aurora360 Launcher.exe`, and copies the DLLs they need next to them; add `-Reconfigure` after changing options. It is a copy of `qemu-system-ppc64.exe`, the name QEMU gives the program, and both work the same.

## Running

**The easy way:** double-click `build-win\Aurora360 Launcher.exe`, choose your NAND dump, enter your keys and press Play. Close the console's window to switch it off.

Controls: an Xbox controller, or the keyboard: arrows, Enter or A = A, Esc or B = B, X, Y, Space = Start, Tab = Back, G = Guide, Q and E = LB and RB, 1 and 3 = LT and RT. Ctrl+Alt+F switches to full screen and back. If the window holds your mouse, Ctrl+Alt+G frees it.

**From the command line**, in a PowerShell window in the repository:

```powershell
$env:X360_GPU = "d3d12"
```

Always give Aurora360 a **copy** of your NAND dump: it writes flash changes back to the file.

**XeLL** (homebrew, no 1BL key):

```powershell
.\build-win\Aurora360.exe -M "xbox360,nand=nand-copy.bin,cpu-key=<CPU key>" -kernel xell-gggggg.bin -display sdl -serial stdio
```

J-Runner ships XeLL Reloaded as `xeBuild\data\xell-gggggg.bin`.

**Your console's boot chain** (RGH console):

```powershell
.\build-win\Aurora360.exe -M "xbox360,nand=nand-copy.bin,onebl-key=<1BL key>,cpu-key=<CPU key>,glitch=on,rsa-bypass=on,rgh-patches=patches_g2corona.bin" -display sdl -serial stdio
```

The first time, the picture stops for several seconds when the boot animation starts, while its shaders compile. Add `,skip-bootanim=on` after the patch file to skip the animation. In tests, about one start in twelve stayed on a black screen without the animation (3 of 37): close the window and start again. An app that DashLaunch starts by itself (`Default` in `launch.ini`) did not start without it either.

Add a hard disk with `-drive if=none,id=x360hdd,file=hdd.img,format=raw` (create one with `qemu-img create -f raw hdd.img 20G` and format it from the dashboard) and the network with `-netdev user,id=n0 -net nic,netdev=n0,model=xbox360-enet`.

Every machine option, device and environment variable is in [`docs/system/ppc/xbox360.rst`](docs/system/ppc/xbox360.rst). The Windows build and the Direct3D 12 switches are in [`windows/README.md`](windows/README.md).

## How it works

1. **1BL.** The console's boot ROM is not included. A small built-in stand-in does its job: it decrypts the first bootloader (CB_A) from your NAND with the 1BL key and starts it.
2. **Bootloaders.** CB_A, CB_B and CD run as they do on the console, check the hardware and decrypt the next stage with keys derived from your CPU key. On an RGH image, the glitch and the xeBuild patches are emulated at the points where the console's hardware hack acts.
3. **Hypervisor and kernel.** The console's own hypervisor and kernel start from your NAND, find the emulated devices and start the dashboard.
4. **Graphics.** The kernel and games drive the emulated Xenos GPU through its command processor. Aurora360 runs those commands on your graphics card through Direct3D 12, or in software.

## Performance

With Direct3D 12 on an RTX 5070 and a Ryzen 7 9800X3D, the dashboard runs at its full 60 fps and most of the boot animation at 50 to 60, and the window shows each of those frames. The software renderer ran at about 2 fps when last measured. The CPU runs through QEMU's TCG translator: QEMU-360's fast recompiler (xrec) generates ARM64 code and is not available on x86-64 PCs. GPU shaders are compiled the first time they are ever seen, which shows as stutters, and as a pause of several seconds in the first boot animation.

An internal resolution of 2x or 3x costs the graphics card four or nine times the work. On the RTX 5070 the dashboard keeps its 60 fps at 3x, in a window and full screen, with the card a little under half busy. The last seconds of the boot animation are full-screen effects and do not: they drop to about 25 fps at 2x and about 12 at 3x. The graphics card scales the picture to the window's size, so nothing larger than that is copied.

## Roadmap

- Asynchronous shader compilation on Direct3D 12, to remove the pauses the first time, and a cache of decoded textures
- Try games
- An x86-64 recompiler for the CPU
- Memory-export draws on the GPU (in software for now)

## What Aurora360 adds to QEMU-360

- **Windows:** a native build with MSYS2 UCRT64, and Windows versions of the platform code QEMU-360 added for macOS (for example how idle vCPUs wait).
- **Direct3D 12 GPU:** a new backend (`hw/ppc/xenos_d3d12.c`), the shader library ported from Metal to HLSL (`hw/ppc/xenos_common.hlsl`), and an HLSL output for the shader translator.
- **Launcher and controls:** a Windows launcher (`windows/launcher`) and Xbox controller input through XInput.
- **Corona board:** board detection from the NAND, a Vejle CPU model, Corona PCI and GPU IDs, the Corona NAND layout and its SMC version.

Every change is a commit on the `windows-port` branch on top of QEMU-360, and each commit message says what it does and why.

## Credits

Aurora360 is made by Mizzied, on top of these projects:

- [QEMU-360](https://github.com/Lunarixus/QEMU-360) by Lunarixus: the Xbox 360 machine, the CPU, the devices, the shader translator and the Metal renderer this port builds on.
- [QEMU](https://www.qemu.org): the emulator underneath.
- [Xenia](https://github.com/xenia-project/xenia): VMX128, the Xenos shaders, render backend, texture formats, PM4 packets and XMA, and the model for the Direct3D 12 approach.
- [xenon-emu](https://github.com/xenon-emu/xenon): register layouts and behaviour of many devices.
- [libxenon](https://github.com/Free60Project/libxenon) and [XeLL Reloaded](https://github.com/Free60Project/xell-reloaded) (Free60): driver behaviour and board detection; XeLL is the test homebrew.
- [Free60](https://free60.org): documentation of the hardware and the boot chain.
- [freedreno](https://gitlab.freedesktop.org/mesa/mesa) (Mesa): shader instruction layouts.
- [FFmpeg](https://ffmpeg.org): XMA audio decoding.
- Used at run time, not part of this repository: Microsoft's DirectX shader compiler (DXC).

## Bugs

Open an issue on this repository's [Issues](https://github.com/mizzied/Aurora360/issues) page with what happened, your PC (CPU, GPU, Windows version), the command line you used (without your keys) and the output. Never post your CPU key, 1BL key or NAND dump.

## License

GNU General Public License v2.0, the same as QEMU and QEMU-360. See [`LICENSE`](LICENSE) and [`COPYING`](COPYING).

## Disclaimer

Aurora360 does not provide any Microsoft code, keys, system software or games. Use dumps from a console you own and games you own. Microsoft owns Xbox, Xbox 360 and all related marks. Aurora360 is not affiliated with, endorsed by or connected to Microsoft.
