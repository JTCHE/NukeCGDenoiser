# NukeCGDenoiser

Nuke plugin for Windows and macOS. Spatial + temporal CG denoising via Intel Open Image
Denoise (OIDN 2.5.1), built from source against whatever Nuke SDK
is installed.

## Build and install

```bash
install.bat
```

Then restart Nuke. That is the whole loop — the script detects a Nuke SDK, downloads and
caches CMake / VS2022 Build Tools / OIDN if missing, builds, and stages into
`~/.nuke/nuke-denoiser/`. Idempotent, safe to re-run. First run takes 10-20 min if it has
to fetch Build Tools; ~1 min after that.

Pass `-NukePath "C:\Program Files\NukeX.Yvz"` to skip the SDK picker, `-Unattended` to
install Build Tools without prompting. `-NukeUserDir` installs elsewhere (tests),
`-DependenciesOnly` fetches CMake, OIDN and the OptiX/CUDA headers and stops (CI),
`-Branch` picks the branch a web install downloads. The installer also fetches the OptiX
headers (NVIDIA/optix-dev tag) and `cuda.h` (CUDA runtime wheel, SHA-256 pinned); never
commit them (NVIDIA SDK licence). Zips unpack with `tar.exe`, never `Expand-Archive`:
Windows PowerShell 5.1 started from PowerShell 7 loads 7's Archive module and fails.
The script also drops PowerShell 7 module folders from `PSModulePath` in 5.1: 5.1 started from
git bash inherits them and then Get-FileHash is not recognized.

Install checks: `.github/workflows/install-check.yml` (no Nuke: parse + dependency fetch in
both PowerShells and the web bootstrap) and `src/test/install_check.ps1` (local, needs
Nuke: fresh clone, install into a throwaway user folder, headless denoise per denoiser).
Run it four ways before a release: clone and `-Web`, each with and without `-FromSource`.

Prebuilt: install.ps1 first downloads `nuke-denoiser-nuke<major.minor>-windows.zip` from the
latest GitHub release (the staged plugin folder, OIDN DLLs bundled, OptiX on) and builds
only when there is none or with `-FromSource`. A release: merge to main, then in a fresh clone
of main `src/release/package_windows.ps1 -NukeRoot <Nuke>`, then
`gh release create v<x.y.z> -R JTCHE/NukeCGDenoiser <zip>`. One zip per Nuke major.minor.

On macOS: `./install.sh [--nuke-path /Applications/Nuke17.1v2/Nuke17.1v2.app]`. It needs the
Xcode Command Line Tools and CMake, fetches OIDN 2.5.1 (`OIDN_VERSION=2.3.3` for the previous)
and stages `denoiser.dylib` plus `oidn/lib/`. OIDN's own libtbb is staged as
`libtbb_oidn.12.dylib` (install_name_tool -id/-change, ad-hoc re-signed): Nuke loads its
older `libtbb.12.dylib` first (12.13 vs OIDN 2.5.1's 12.19); oidnBenchmark's CPU device failed
to load on Nuke's copy in one test, so the two stay apart. Headless Nuke on the
Mac has no licence over SSH; `mac_oidn_harness`-style checks (load Nuke's libtbb, then OIDN
through the C API) are the remote proof.

Both installers also run from the web (`irm ... | iex`, `bash -c "$(curl ...)"`): with no repo
next to the script, they download `main` into the temp folder and run that copy.

### Iterating on C++ (the fast loop, ~30 s)

1. Edit `src/`
2. `cmake --build build --config Release`
3. `cp build/lib/Release/Denoiser.dll ~/.nuke/nuke-denoiser/denoiser.dll`
4. Restart Nuke

### Manual first-time configure

```bash
cmake -B build -G "Visual Studio 17 2022" -DOIDN_ROOT="c:/bin/oidn-2.1.0" -DCMAKE_PREFIX_PATH="C:/Program Files/NukeX.Yvz"
```

Two hard constraints, both non-obvious:

- **Visual Studio 2022 generator only.** MinGW/GCC cannot link the MSVC `.lib` import
  libraries Nuke ships.
- **OIDN DLLs on a private runtime.** Nuke loads msvcp140 14.36 and tbb12 2021.13 first, and
  Windows binds imports by module name. OIDN 2.2+ (VS 17.10+) crashes in an old msvcp140's
  `mtx_do_lock` (constexpr std::mutex), from `oidnNewDevice`. TBB was never the cause: Nuke
  17's tbb12 exports everything OIDN 2.5.1 imports. `src/install/private_runtime.ps1` rewrites
  the OIDN imports to `oidn_cpp.dll`, `oidn_vcrt140*.dll`, `oitbb.dll` and ships those files
  (VS CRT redist 14.40+, OIDN's own tbb12). New names must not be longer than the old ones.
  `-OidnVersion 2.1.0` is the fallback.

OptiX device (Windows, optional): add `-DOPTIX_ROOT=<OptiX SDK or a clone of
github.com/NVIDIA/optix-dev> -DCUDA_HEADERS_ROOT=<folder with include/cuda.h>`. Headers
only, no CUDA toolkit: `cuda.h` comes from the `nvidia-cuda-runtime-cu12` pip wheel, the
denoiser itself ships in the NVIDIA driver (`nvoptix.dll`), and `nvcuda.dll` is loaded at
run time. Without both paths CMake prints "OptiX device: off" and builds the rest.
Never use `std::mutex` in code Nuke loads: built with VS 17.10+ it crashes against the
older `msvcp140.dll` Nuke has already loaded (the OptiX code uses SRWLOCK for this reason).

### Uninstall

```bash
python uninstall.py
```

## Where code goes

`src/denoiser.cpp` holds **only** the DDImage glue: knobs, validation, requests, and
orchestration of `renderStripe`. Everything else has exactly one owner:

| File | Owns |
|---|---|
| `src/core/limits.h` | Every bound the plugin enforces (radius, runs, channel counts) |
| `src/core/aov_patterns.*` | Renderer AOV name heuristics |
| `src/core/channel_io.*` | Channel ↔ buffer transfer, and the channel-ordering rule |
| `src/core/temporal.*` | Temporal accumulation. Pure — no DDImage, OIDN or Win32 |
| `src/core/oidn_device.*` | The shared OIDN device, its lock, and the device fallback order |
| `src/core/oidn_session.*` | OIDN buffers and filters kept between frames, rebuilt on a key change |
| `src/core/idle_timer.*` | Frees a session's GPU memory after 30 s idle (Windows threadpool timer) |
| `src/core/stage_timer.*` | `DENOISER_PROFILE=1` per-stage timing lines on stderr |
| `src/core/cuda_driver.*` | `nvcuda.dll` loaded at run time (OptiX only) |
| `src/core/optix_context.*` | The shared OptiX context and its lock |
| `src/core/optix_denoiser.*` | OptiX denoise over plain buffers: AOV / temporal AOV model, tiling. No DDImage |
| `src/core/optix_session.*` | OptiX denoiser, state, scratch and device buffers kept between frames |
| `src/core/optix_resources.h` | OptiX/CUDA error checks and the device buffer |
| `src/core/pinned_memory.*` | Pooled pinned host buffers for the OptiX copies |
| `src/denoiser_oidn.cpp` | Nuke glue of the OIDN devices |
| `src/denoiser_optix.cpp` | Nuke glue of the OptiX device |
| `src/test/test_temporal.cpp` | Standalone assertions over `core/temporal` |
| `src/test/test_optix.cpp` | Standalone OptiX check (`--target optix_test`, needs an NVIDIA GPU) |
| `src/test/profile_frames.py` | Per-frame and per-stage timing of a Read → Denoiser → Write render |
| `src/test/install_check.ps1` | Fresh-clone install + headless denoise, see Build and install |
| `src/release/package_windows.ps1` | Builds the Windows release zip for one Nuke version |

Rules when adding code:

1. A limit or constant goes in `limits.h`, never inline at a use site.
2. Anything that can avoid a Nuke dependency should — that is what makes it testable.
3. An inactive or blocked path returns its input unchanged, never an error or zeros.

## Testing

### Fast: the pure core, no Nuke, ~1 s

```bash
cmake --build build --config Release --target temporal_test
```

Runs 12 assertions over sequence boundaries, degenerate motion vectors, and the
safe-default contract. Run this first — it caught a segfault that looked like a threading
bug and was neither.

### Full: headless Nuke edge cases, ~2 min

`src/test/temporal_suite.py` generates a noisy multi-layer EXR sequence with known motion,
then checks RMSE against the clean reference: spatial beats noisy, temporal beats spatial on
every frame (sequence ends included), render order does not change pixels, inactive paths
equal spatial-only, wild vectors stay finite, an expanded bbox and three concurrent
Denoisers render a full range. Current state: 25/25 on Windows (CPU, CUDA) and macOS
(CPU, Metal; run it with `-t -i` there).

```bash
SUITE_DIR=<empty folder> SUITE_DEVICES=CPU,CUDA "C:/Program Files/Nuke16.0v8/Nuke16.0.exe" -ti src/test/temporal_suite.py
```

Install into a scratch `NUKE_PATH` first, so the run does not touch your own `~/.nuke`.

Three things will waste an hour if you do not know them:

1. **`-ti`, not `-t`.** Terminal mode needs a render licence; `-i` borrows the interactive
   one. Plain `-t` fails with `ENT_STATUS_RLM_LICENSE_NOPRODUCT`.
2. **Do not pass bare numeric args after the script** — Nuke eats them as a frame range.
   Use environment variables, and not `TEMP`, which Windows already defines.
3. **Call `forceValidate()` on a Read before setting layer knobs.** Until it evaluates,
   its channels do not exist and `setValue("mylayer")` silently does nothing.

### Manual, in the GUI

- Multi-layer EXR into a Denoiser, check albedo/normal auto-detected
- Frame range render for device state leaks
- CUDA path (needs driver 522.06+)

## Temporal denoising

**The one design decision everything follows from: the temporal stage is stateless per
frame.** Frames t±N are pulled on demand; nothing is carried between `renderStripe` calls.

This rules out OIDN 3's and OptiX's native temporal modes as the default: they need the
previous *denoised* frame and so require strict ascending frame order. Nuke does not promise that —
it scrubs backwards, renders out of order, and re-evaluates on knob changes. A node
carrying that state gives different pixels depending on how you reached the frame. Being
stateless also lets us use *future* frames, which the real-time models cannot.

The OptiX device runs this same stage, then OptiX spatially. Its knob "OptiX temporal
model" switches to OptiX's own temporal model instead, kept stateless by re-denoising the
chain t-N..t every frame (past frames only). Suite radius 3: accumulation + OptiX 0.0203,
native chain 0.0320, OIDN 0.0259.

Pipeline: warp t±N onto t using t's motion vectors → clamp each warped sample into the
local 3×3 colour range of t → average → hand to the spatial denoiser.

The clamp is the load-bearing part. A plain average ghosts on disocclusion; the clamp
pulls bad warps back to something plausible. Standard TAA neighbourhood clamping, and it
generalises past 3 frames where a median does not. Running temporal *before* the spatial
denoiser lowers input variance, so OIDN blurs less — that is where detail retention comes
from.

Frames arrive via `split_input()` / `inputContext()` over input 0 (the NDK's
`TemporalMedian.cpp` pattern). Split offset 0 is the current frame, so plain `input(0)`
call sites are unaffected.

Three traps, all of which have already bitten:

1. **Knobs read by `split_input()` need `Knob::EARLY_STORE`.** Without it `split_input()`
   sees the constructor default and never allocates the extra inputs.
2. **`Op::input(n, offset)` is unchecked.** Reading past the split array segfaults. Go
   through `neighbourInput()`, which bounds against `inputs()` — the knobs can ask for
   more splits than Nuke has actually allocated.
3. **Never call `request()` or `tryValidate()` from `renderStripe`.** Both mutate the
   graph, and doing it to split inputs from a render thread races. `getRequests()` is the
   only place allowed to ask for pixels.

`mv_scale` and `mv_flip_v` are calibration, not configuration: renderers disagree about
motion vector units and Y direction, and it cannot be detected from the data. Do not
remove them in the name of simplicity.

## Coordinate spaces (read before touching write-out)

`plane.bounds()` is **not** clamped to `info().format()`. Nuke hands over a plane larger
than the format whenever an upstream node expands the bounding box.

The OIDN buffers are sized by the format. Indexing them with plane coordinates therefore
reads off the end — a heap out-of-bounds that corrupts allocator state rather than
faulting, so Nuke dies later somewhere unrelated. This shipped for a long time and made
batch rendering crash roughly 60% of the time.

`writeChannelFromBuffer()` in `core/channel_io` is the only sanctioned way to move pixels
from a format-sized buffer into a plane. Use it.

## Channel ordering

A `ChannelSet` iterates in channel-number order, which is red/green/blue **only by luck**.
For a layer whose channels Nuke registered alphabetically it comes out blue/green/red.

`fetchInterleaved()` places each channel at its `colourIndex()` within its own layer, so
RGB stays RGB whatever the EXR did. `Packing::Sequential` exists for the one case that
wants iteration order — pulling a single arbitrary channel, where alpha's colour index of
3 would send it off the end of a one-channel buffer.

Before this was fixed, albedo and normal reached OIDN with R and B swapped. Silently.

## Node behaviour

**Inputs:** 0 beauty (required), 1 albedo (optional), 2 normal (optional). Connecting 1 or
2 disables the matching layer picker and reads `RGB` directly.

**Output:** beauty denoised into RGB, original layer preserved; alpha denoised in its own
pass (OIDN works 3 channels at a time; OptiX denoises it in the same pass); all other
layers pass through untouched.

**OptiX rows run top-down.** Nuke buffers are bottom-up; the OptiX network is not
flip-invariant, so `renderOptix()` packs every buffer top-down straight from Nuke
(`RowOrder::TopDown`, flow y negated) and unpacks the same way. With that the output is
identical to Houdini's `idenoise -d optix`; bottom-up rows are RMS 2e-4 off.

**Sessions.** Denoiser setup (OptiX create + setup, OIDN buffers + filter commit) costs more
than the denoise, so `optix_session` and `oidn_session` keep it between frames and rebuild
only when the key (size, guides, model, quality, memory limit, device) changes. One
session per library, serialised by its lock; a chained upstream Denoiser never deadlocks
because pixels are fetched before the lock is taken. After 30 s idle both free their GPU
memory (UHD: about 1.6 GB OptiX, 1.2 GB OIDN), so a renderer sharing the GPU gets it back.
Warm 1920x804 RGBA + guides on an RTX 3080: OptiX upload + invoke + download 23 ms;
profile with `DENOISER_PROFILE=1` and `src/test/profile_frames.py`.

**Auto-detect:** `autoDetectAOVs()` fills the albedo/normal/motion pickers from renderer
AOV names, only while a knob is still untouched. Dispatched from `knob_changed()` on
`Knob::inputChange` / `Knob::showPanel` — GUI only, does not fire headless. Setting knob
values from `_validate()` was tried and rejected; Nuke logs "Setting knob values from
validate is not supported".

**Knobs: Denoiser (OIDN | OptiX) and Device (CPU | GPU).** Script names `denoiser` and
`compute_device`; Device is greyed out for OptiX. Scripts saved with the old single
`device` knob (CPU, CUDA, Metal, OptiX) load through `Obsolete_knob("device", Tcl)`, which
sets the two knobs; old and new builds give bit-identical output for each value. Python
`node["device"].setValue()` does nothing now; `node.knob("device").fromScript()` maps.
OptiX stays in the list on builds without it and falls back to OIDN on the GPU.

**Device fallback:** if the requested device fails, `device::ensure()` tries the other GPUs
(macOS: Metal, then CUDA), then CPU, with a warning on the node. The knob is left as set.

## Known limitations

- **CUDA needs driver 522.06+.** No HIP or SYCL. OptiX 9.1 headers (ABI 118) need a driver that supports that ABI; 621.24 does.
- **OIDN buffers are device-only; never call `getData()` on them.** Default
  `newBuffer()` storage on CUDA is managed memory, and on Windows the CPU may not touch
  managed memory while any kernel runs on the GPU. With several Denoisers rendering at
  once that crashed with 0xC0000006 (it was the "CUDA is unstable" reputation), and it
  ran 6-7x slower. Stage pixels in host vectors and move them with `write()`/`read()`.
- **No Linux installer.** The lock has a pthread path (recursive mutex, static
  initializer) used on macOS; Linux builds are untested.
- **Inputs must match resolution.** Reformat beauty/albedo/normal to match first.
- **Temporal costs 2N+1 full-res fetches per frame.** Radius 3 is 7×. Compounds with the
  lack of tiling — peak memory scales with the window.
- **OIDN runtime.** See the private runtime note above.

## Debugging

**Plugin will not load:** check `oidn/bin/` has every runtime DLL, confirm `init.py` runs
(it must call `nuke.load('denoiser')`, not `menu.py`, or terminal mode breaks), read the
script editor console.

**CUDA will not initialise:** `nvidia-smi` for the driver version, confirm
`OpenImageDenoise_device_cuda.dll` is staged. The plugin falls back to CPU and says so.

**Random crashes at unrelated points:** that signature is memory corruption, not logic —
if the failure point moves between runs while assertions keep passing, stop reading the
logic and go looking for an out-of-bounds write. Check the coordinate-space section above
first. `/fsanitize=address` on the plugin names the line immediately; guessing does not.

**Thread safety:** all access to the shared device goes through `core/oidn_device.h` and
requires holding a `device::Lock`. The OIDN session lock is taken first, the device lock
inside it, never the other way round.
