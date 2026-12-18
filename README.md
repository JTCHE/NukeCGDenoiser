# Nuke Denoiser

![Noisy CG render next to the same render after the Denoiser node](denoiser_comparison.png)

**<p align="center">Denoise CG renders in Nuke with Intel Open Image Denoise.</p>**

## Requirements

- **Windows 10/11 x64** or **macOS** (Apple Silicon or Intel)
- **Nuke 16+** (tested on 16.0v8 on Windows, 17.1v2 on macOS arm64)
- **NVIDIA driver** on Windows (**Optional**, defaults to CPU denoising): OIDN on the GPU uses CUDA,
  the OptiX denoiser ships in the driver itself
- macOS: **Xcode Command Line Tools** and **CMake** (`brew install cmake`)

---

## Install

Close Nuke first. The installer installs the plugin for your Nuke, copies it to
`~/.nuke/nuke-denoiser/`, adds a `pluginAddPath` entry to `~/.nuke/init.py` and removes
entries from older installs. It is safe to run again. Restart Nuke when it is done.
If Nuke is still open, the files it holds are renamed aside (`*.in-use-<time>`) and the
new ones load at the next start; delete the renamed copies after that.

### Windows

In PowerShell (Windows PowerShell 5.1 or PowerShell 7):

```powershell
irm https://raw.githubusercontent.com/JTCHE/NukeCGDenoiser/main/install.ps1 | iex
```

Pick a Nuke from the menu. When the [latest release](https://github.com/JTCHE/NukeCGDenoiser/releases/latest)
has a prebuilt plugin for that Nuke version (Nuke 17.0, with OIDN and OptiX), the installer
downloads it: no compiler needed, under a minute. For any other Nuke it builds from source:
the first run fetches CMake, the VS Build Tools, OIDN 2.5.1 and the OptiX and CUDA headers if
missing (10-20 min). Without the headers (offline) the plugin builds without OptiX.

No menu, with options (same flags as below):

```powershell
& ([scriptblock]::Create((irm https://raw.githubusercontent.com/JTCHE/NukeCGDenoiser/main/install.ps1))) -NukePath "C:\Program Files\Nuke16.0v8" -Unattended
```

<details>
<summary>Manual</summary>

Clone and run the installer, with optional flags:

```bat
git clone https://github.com/JTCHE/NukeCGDenoiser
cd NukeCGDenoiser
install.bat -NukePath "C:\Program Files\Nuke16.0v8" -Unattended
```

`-NukePath` skips the Nuke picker. `-Unattended` installs the Build Tools without a prompt.
`-NukeUserDir` installs into another Nuke user folder. `-FromSource` builds even when a
prebuilt plugin exists. `-Branch` (web install) uses another branch. `-DependenciesOnly`
fetches the dependencies and stops.

Or build by hand with [Visual Studio 2022 or newer](https://visualstudio.microsoft.com/) and
[CMake 3.10+](https://cmake.org/). **MinGW/GCC does not work**: Nuke ships MSVC import
libraries that GCC cannot link.

```bat
cmake -B build -G "Visual Studio 17 2022" -DOIDN_ROOT="c:/bin/oidn-2.1.0" -DCMAKE_PREFIX_PATH="C:/Program Files/Nuke16.0v8" -DOPTIX_ROOT="c:/bin/optix-dev" -DCUDA_HEADERS_ROOT="c:/bin/cuda-headers"
cmake --build build --config Release
copy build\lib\Release\Denoiser.dll %USERPROFILE%\.nuke\nuke-denoiser\denoiser.dll
```

Set `OIDN_ROOT` to the extracted [OIDN 2.1.0 release](https://github.com/RenderKit/oidn/releases/tag/v2.1.0)
and copy its `bin` DLLs to `nuke-denoiser\oidn\bin`. Newer OIDN needs the renamed runtime that
`install.ps1` makes (see [Why the OIDN DLLs import renamed modules](#why-the-oidn-dlls-import-renamed-modules)).
`OPTIX_ROOT` is a checkout of [NVIDIA/optix-dev](https://github.com/NVIDIA/optix-dev) (v9.1.0) and
`CUDA_HEADERS_ROOT` any folder with `include/cuda.h` (a CUDA toolkit, or the
`nvidia-cuda-runtime-cu12` wheel). Leave both out to build without OptiX.

</details>

### macOS

Needs the Xcode Command Line Tools and CMake (`brew install cmake`). In Terminal:

```bash
bash -c "$(curl -fsSL https://raw.githubusercontent.com/JTCHE/NukeCGDenoiser/main/install.sh)"
```

Uses OIDN 2.5.1 (with its own TBB, next to Nuke's) and adds a **Metal** device for Apple GPUs.

<details>
<summary>Manual</summary>

```bash
git clone https://github.com/JTCHE/NukeCGDenoiser
cd NukeCGDenoiser
./install.sh --nuke-path /Applications/Nuke17.1v2/Nuke17.1v2.app
```

`--nuke-path` skips the Nuke picker.

</details>

### Uninstall

From a clone:

```
python uninstall.py
```

Removes the `init.py` entry and optionally deletes the plugin folder.

---

## Usage

1. In Nuke, Tab-search **`Denoiser`** _(or go to Nodes > MW > Denoiser)_
2. Connect your render and choose a workflow:

### Workflow A — Multi-layer EXR (recommended)

Place the Denoiser directly on a multi-layer EXR Read node. Use the **layer picker knobs** to select which passes to use:

- **Beauty layer** — the layer to denoise (default: `rgb`). The denoised result is written to the `rgb` channels; the original layer is left untouched.
- **Albedo layer** — albedo or diffuse pass for auxiliary-guided denoising. Set to `none` to skip.
- **Normal layer** — world-space normals for auxiliary-guided denoising. Set to `none` to skip. Must be accompanied by Albedo layer.

All other layers pass through unchanged, so the node works like a Shuffle + Denoise in one step.

### Workflow B — Separate inputs

![Denoiser Usage - Workflow B](denoiser_node_usage.png)

Connect separate images to each input:

| Input      | Content           | Required |
| ---------- | ----------------- | -------- |
| 0 - Beauty | Beauty pass (RGB) | ✅       |
| 1 - Albedo | Albedo AOV (RGB)  | ❌       |
| 2 - Normal | Normal AOV (RGB)  | ❌       |

When albedo or normal inputs are connected, the corresponding layer picker knobs are disabled — the node reads `RGB` directly from the connected input. This is useful for split EXRs, PNGs, or renders that output each AOV as a separate file.

### Alpha denoising

Enable the alpha checkbox (A) in the **Beauty layer** knob to also denoise the alpha channel. OIDN denoises alpha in a separate pass since it processes 3 channels at a time; OptiX denoises it with the colour.

### Properties

| Knob                           | Description                                                                                                                            |
| ------------------------------ | -------------------------------------------------------------------------------------------------------------------------------------- |
| Denoiser                       | **OIDN** (default) or **OptiX** (NVIDIA GPUs, Windows). OptiX always runs on the GPU; where it cannot start, OIDN on the GPU is used  |
| Device                         | Where OIDN runs: **CPU** (default) or **GPU** (CUDA; Metal on macOS). If the GPU is not available: Metal → CUDA → CPU                   |
| Quality                        | **Balanced** (default) or **High**                                                                                                     |
| HDR                            | Enable for high-dynamic-range input (recommended)                                                                                      |
| Enable thread affinity         | Pins OIDN threads to hardware threads for performance                                                                                  |
| Memory limit (MB)              | Cap OIDN memory usage; 0 = no limit                                                                                                    |
| Number of runs                 | Feed the image through the filter N times                                                                                              |
| Beauty / Albedo / Normal layer | Select which layer from the input EXR to use for each role. Albedo and Normal are disabled when their inputs are connected             |
| Prefilter Auxiliary Passes     | Tells OIDN to prefilter noisy albedo/normal before using them for guidance. Leave unchecked if your auxiliary passes are already clean |

Scripts saved with the older single **Device Type** knob (CPU, CUDA, Metal, OptiX) load with the
same settings. In Python, set `denoiser` and `compute_device`; `node.knob("device").fromScript("CUDA")`
still maps an old value.

---

## What's different from the original

The original plugin could freeze or crash the host machine when used with animation sequences or multiple concurrent frames. This fork fixes that and adds a proper Windows distribution.

**Stability fixes (C++):**

- Global OIDN device shared across all node instances — eliminates per-instance construction/destruction races during multi-threaded Nuke renders
- `CRITICAL_SECTION` instead of `std::mutex` for thread synchronization — `std::mutex` global constructors don't reliably run when a DLL is loaded via `LoadLibrary` inside Nuke, causing segfaults on lock
- `DllMain` initializes the critical section on `DLL_PROCESS_ATTACH`, guaranteed to run before any plugin callbacks
- OIDN DLL search path resolved relative to the plugin DLL at load time (`GetModuleFileNameW`) — no hardcoded install paths

**Distribution:**

- OIDN 2.5.1 runtime DLLs (CPU and CUDA) bundled in `oidn/bin/` — no separate OIDN installation needed
- CUDA device DLL (`OpenImageDenoise_device_cuda.dll`) not bundled due to size; drop it in `oidn/bin/` to enable GPU denoising
- `install.py` / `install.bat` — one-click installer that copies the plugin and patches `~/.nuke/init.py`
- `uninstall.py` — clean removal

#### Why the OIDN DLLs import renamed modules

Windows binds a DLL import to a module already loaded under the same name. Nuke 17.0 loads its
own `msvcp140.dll` (14.36) and `tbb12.dll` (2021.13) at start, so OIDN would run on those.
OIDN 2.2 and newer is built with Visual Studio 17.10+, whose `std::mutex` crashes inside an
older `msvcp140.dll` (null read in `oidnNewDevice`): that, not TBB, is what crashed newer OIDN
in Nuke. The installer copies the OIDN DLLs, rewrites their imports to `oidn_cpp.dll`,
`oidn_vcrt140.dll`, `oidn_vcrt140_1.dll` and `oitbb.dll`, and ships the matching VC++ runtime
and OIDN's own TBB under those names. OIDN then runs on its own runtime, next to Nuke's.
`install.ps1 -OidnVersion 2.1.0` still builds the previous version.

---

## Known limitations

- **CUDA denoising is experimental.** Requires an NVIDIA GPU and driver 522.06+. The installer bundles `OpenImageDenoise_device_cuda.dll`. HIP and SYCL are not supported.
- **No Linux installer.** Windows (`install.bat`) and macOS (`install.sh`) only. The C++ source itself is cross-platform.
- **Inputs must match resolution.** If beauty, albedo, and normal are different sizes, reformat them to match before connecting.

---

## Acknowledgements

Forked from [NukeCGDenoiser](https://github.com/mateuszwojt/NukeCGDenoiser) by [Mateusz Wojt](https://github.com/mateuszwojt), licensed under the original project's license (see `LICENSE`).

Uses [Intel Open Image Denoise](https://github.com/RenderKit/oidn), © Intel Corporation.
