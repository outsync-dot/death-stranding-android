# Death Stranding on Android — porting plan (branch `death-stranding`)

Built on an MIT-licensed clean-room Win64 runtime, retargeted at **Death Stranding**
(PC Win64, Decima engine, Direct3D 12). Same rules as upstream: bring your own legally owned
PC copy; no game files in the repo or APK.

**DRM boundary:** this project targets a DRM-free copy (e.g. GOG). It will not implement
Denuvo or Steam DRM-wrapper circumvention. If `ds.exe` from your store is DRM-protected, the
runtime is expected to fail at startup, and that is not a bug we will work around.

## What changed vs. upstream so far

| Area | Change |
|---|---|
| `runtime/src/game_profile.h` | New. Per-game identity (exe path, PEB image/cmd/cwd strings, window title, data dir, D3D version). Death Stranding only. |
| `runtime/src/modules_lazy.c` | Module table is per profile. DS profile maps only `ds.exe` at `0x140000000` for now. |
| `runtime/src/core.c` | PEB `ImagePathName` / `CommandLine` / `CurrentDirectory` come from the profile. |
| `android/native/android_main.c` | Window title from the profile. |
| `android/native/CMakeLists.txt` | `-DW64_GAME_DS=ON` option. |
| `tools/build_host_lazy.sh` | `W64_GAME=ds sh tools/build_host_lazy.sh` builds the Linux debug host for DS. |
| `tools/pe_gap.py` | New. Lists every import (normal + delay-load) of a PE and marks which ones the runtime does not implement yet, using the same lookup rules as `w64_find()`. |

## Step 0 — measure (run this first, on your own install)

```sh
python3 tools/pe_gap.py "/path/to/Death Stranding/ds.exe" --md port/ds_import_gap.md
# also run it on every .dll next to ds.exe to see which companion DLLs are real dependencies
```

The report is just DLL/function names, safe to commit. It replaces guesswork about which
APIs Decima needs and drives every step below.

## Measured: Director's Cut, Steam build 13300582

`ds.exe` is 86 MB (59 MB `.text`), image base `0x140000000`, a normal compiler section layout
with no SteamStub `.bind` section. Full lists: [ds_import_gap.md](ds_import_gap.md),
[ds_companion_gap.md](ds_companion_gap.md).

| Module | Imports | Not implemented | Notes |
|---|---:|---:|---|
| `ds.exe` | 594 | 98 | 27 are Bink (satisfied by mapping the real `bink2w64.dll`), 6 XeSS (optional, left unmapped) |
| `oo2core_7_win64.dll` | 66 | 0 | Oodle, archive decompression; mapped |
| `bink2w64.dll` | 108 | 8 | video; mapped |
| `dxcompiler.dll` / `dxil.dll` | 311 / 89 | 22 / 0 | runtime shader compiler (DXC); mapped |
| `d3dcompiler_47.dll` | 211 | 99 | **not** mapped; ds.exe uses only 2 calls, both in `d3d_reflect.c` |

Read this carefully: "0 missing" for `d3d12.dll` / `dxgi.dll` is misleading. Those entries in
`win_more.c` are stubs returning `DXGI_ERROR_UNSUPPORTED`, inherited from earlier ports. The
real gap is M3 below, not the import count.

Real missing work in `ds.exe`, excluding Bink/XeSS: WinHTTP (13, can fail offline), HID (10,
can return "no device"), CRT odds and ends (`__stdio_common_vsscanf`, `_malloc_base`, `fmin`,
`exp2f`…), `timeBeginPeriod`/`timeGetTime`, WinRT string/error helpers, `MapViewOfFileEx`,
`GetComputerNameExA`, `GetCurrentProcessorNumberEx`, USP10 `ScriptItemize`/`ScriptShape`
(text shaping), VCRUNTIME140 EH helpers (`__AdjustPointer`, `__processing_throw`).

**Open blocker: DRM.** The headers rule out Steam's DRM wrapper, but not Denuvo, which can live
inside `.text`. If the Director's Cut binary is Denuvo-protected it will not run under this
runtime and we will not work around it. The first host run (M1) will show this.
`steam_api64.dll` is currently served by an offline shim written for another game
(`runtime/src/steam.c`); we are not extending it to skip ownership checks.

## First host run (Linux x86-64 test build, Lavapipe, Director's Cut Steam build 13300582)

| Run | Result |
|---|---|
| 1 | All 5 modules mapped and relocated; JIT compiled the CRT start-up. Spun 4,095× on `GetProcAddress(kernel32, __stdio_common_vsprintf_s)` → `SE_STEPS`. Cause: `api-ms-win-crt-*` was aliased to kernel32. **Fixed** in `k32_misc.c` (now aliased to ucrtbase). |
| 2 | Past CRT init. `VCRUNTIME140!__vcrt_InitializeCriticalSectionEx` missing (non-fatal). Stopped at `0x1417f31cd`: `c5 f8 10 08` = **`vmovups xmm1,[rax]` (VEX/AVX)** → `se64_jit_unsupported_stop`. |
| 3 | **VEX-128 support added** (`jit/src/lower_vex.rs`). Got past the first AVX code; `VirtualAlloc2*` / `NtAllocateVirtualMemoryEx` probed and absent (game falls back). Stopped at `vmovups ymm0,[rip+…]` (256-bit): needs YMM state. |
| 4 | **YMM state added** (upper halves in `SeCpu::ymm_hi`, VEX-128 zeroes them, `vzeroupper`/`vzeroall`, lane-split 256-bit ops, `vextractf128`/`vinsertf128`/`vperm2f128`/broadcasts). JIT cache bumped to `wdjit-v2`. Stopped: `ucrtbase!_create_locale` missing → "Failed to load api-ms-win-crt-locale". |
| 5 | UCRT "C" locale added (`ucrt.c`). Stopped at `vblendvps` (4-operand VEX). |
| 6 | `vblendv*`, variable `vpermilps`, BMI1/2 (`shrx/shlx/sarx/andn/bzhi/bextr`), `vcvtdq2pd`/`vcvt(t)pd2dq`/`vpmovsx/zxwd` ymm added; ~45 missing CRT/Win32 entry points added (`zzz_ds_compat.c`). **Steam init OK** (offline shim). Game reports "requires a CPU with SSE 4.1". |
| 7 | DS profile advertises SSE3/SSSE3/SSE4.1/SSE4.2 (CPUID + `IsProcessorFeaturePresent`). Game reports "requires a CPU with AVX". |
| 8 | DS profile advertises AVX + OSXSAVE, `XGETBV` XCR0 = 7. **Engine boots**: build banner, asset allocator, DXGI factory via DXVK, adapter queries; `dxcompiler` DllMain crashed on `CoGetMalloc` (returned E_FAIL). |
| 9 | Real `IMalloc` for `CoGetMalloc`. `dxcompiler` + `dxil` load and initialise. **Stops at M3, as expected:** "Your graphics card … does not support DirectX 12 features" (the runtime's `D3D12CreateDevice` is a stub). |

| 10 | **vkd3d-proton v3.2 linked into the runtime** (`gfx/hp_d3d12.c`, `gfx/vkd3d/prepare.py`, `tools/build_vkd3d.sh`). `D3D12CreateDevice` reaches vkd3d-proton; Lavapipe from Mesa 22.3 lacks `VK_KHR_maintenance5/6` (required by vkd3d-proton 3.x). |
| 11–12 | Docker image gets bookworm-backports Mesa 25.0 (Lavapipe, Vulkan 1.4). vkd3d-proton refuses feature level 12_0: no tiled-resources tier 2 (sparse) — Turnip on Adreno lacks it too. |
| 13 | Bridge defaults `VKD3D_FEATURE_LEVEL=12_0` (overridable). **D3D12 device created; the "does not support DirectX 12" error is gone.** Next: `CoCreateInstance(WbemAdministrativeLocator)` refused → null deref. |
| 14–15 | Minimal WMI (connect OK, queries logged, empty results). Shaders reflected, main window `PIGS_MainWnd` 1280×720 created, `CreateSwapChainForHwnd` on the D3D12 queue → DXVK 1.9 DXGI "Unsupported device type". |
| 16 | D3D12 swapchain: vkd3d-proton's `IDXGIVkSwapChainFactory` makes the presenter, an adapter (`HpVkd3dPresenter` in `gfx/hp_d3d11.cpp`) maps it onto DXVK 1.9's `IDXGIVkSwapChain`, DXVK's `DxgiSwapChain` wraps it. Frame-latency waitable is a guest semaphore. |
| 17–23 | Crash in the engine's descriptor-range lookup after root-signature creation: `D3DReflect` (runtime/src/d3d_reflect.c) read SM 5.1 binding entries with the SM 5.0 32-byte stride and wrote the D3D11 binding layout. Now: `ID3D12ShaderReflection` layouts (Space, uID, MinPrecision) and 40-byte SM 5.1 entries. |
| 24–27 | **Game presents frames** (1000+ presents). Then dxil-spirv "Failed to remap CBV 8:0" → game's fatal-error handler: SM 5.1 RDEF headers are tagged 0x25441313, not "RD11", so constant-buffer variables/types were parsed with SM 4 strides and a vertex shader's `b0, space8` buffer was missing from the root signature. |
| 28–29 | No crash; steady present loop (~140 presents/s on Lavapipe). Window content still black ("presenting user index 1, but it has never been rendered to" — still loading). RSS climbs to ~7 GB in 90 s and the 7 GB Docker VM kills it: Lavapipe's "VRAM" is host RAM. |

**D3D12 design** (same model as D3D11): no wrapper objects; the guest gets vkd3d-proton's own COM
pointers and `native_call.c` forwards vtable calls. This works because vkd3d-proton's headers use
explicit aggregate returns (MSVC `this, retptr` order), descriptor handles are 8-byte integers and
its WCHAR is 16-bit. Float-argument methods (`ClearDepthStencilView`, `OMSetDepthBounds`) are
classified and called explicitly. Game-supplied Win32 event handles (fence completion) are
signalled through the runtime, not treated as eventfds (`gfx/vkd3d/prepare.py`).

Translator checks: `cargo test --lib` 11/11 pass; `test_avx_differential_vs_native` runs ~60
snippets natively (AVX host) and through the JIT and compares all 16 full YMM registers + memory
bit-for-bit; `test_bmi_semantics` checks results and CF/ZF. `isa_census --top N` now also lists
VEX forms `lower_vex` does not cover: after run 9 only `vtestps` (1), F16C `vcvtph2ps`/`vcvtps2ph`
(12) and `vfmaddsub231ps` (4) remain in `ds.exe`.

`ds.exe` ISA census (`jit/src/bin/isa_census.rs`, linear sweep): 14.9 M instructions, 6.9 % VEX,
of which 97.4 % are 128-bit/scalar and 26 k are 256-bit. No EVEX (AVX-512).

**Status:** M1 and M2 reached on the host; M3 (D3D12 → Vulkan) in progress: device, WMI,
swapchain and pipelines work and the game presents frames; nothing visible yet (still black).
Memory is the next wall: ~7 GB RSS on Lavapipe, the Retroid Pocket has 8 GB. No DRM interference seen.

## Host runs 30–33

- 30: still black frames; RSS 10.7–11.5 GB, ended by the Docker OOM killer.
- 31–32: uncaught `winrt::hresult_error 0x80040154` (Windows.Gaming.Input.Gamepad factory missing,
  and the DS overrides at constructor priority 150 lost to win_more's 102). Fixed: minimal Gamepad
  statics in `zzz_ds_compat.c`, overrides at priority 101.
- 33: gets past the gamepad, ~37 FPS of real work, XAudio2 running (silent), frames still black,
  killed at ~11.5 GB RSS.

## First runs on the Retroid Pocket 6 (Snapdragon 8 Gen 2 / Adreno 740, Android 13, 8 GB)

Fixes needed, in order:

1. `GlobalMemoryStatusEx` reported MemFree (~226 MB), so Decima sized its pools tiny and hit
   "System Memory OverRun! / Need More Pool Memory!". DS now sees >= 16 GB total, 3/4 available
   (`W64_DS_RAM_GB`).
2. Bundled Turnip was never used: with `extractNativeLibs=false` the .so is not on disk, so
   `vk_driver.cpp` fell back to the stock driver. The DS APK extracts native libs.
3. Stock Adreno driver (Vulkan 1.3): vkd3d-proton device creation fails ("does not support DirectX 12
   features"). Auto now picks Turnip for DS on any Adreno.
4. mimalloc reserves at aligned "hint" addresses at 2–8 TB; Android arm64 has a 39-bit (512 GB)
   address space. `VirtualAlloc` now gives an equally aligned region elsewhere for an unmappable
   reserve, takes fixed-address requests that fall inside the memfd arena out of its free list,
   and returns `ERROR_INVALID_ADDRESS` for fixed addresses it cannot honour.
5. `CreateDescriptorHeap` (CBV/SRV/UAV, 1,000,000 descriptors, shader-visible) returned
   E_OUTOFMEMORY: vkd3d asks `aligned_alloc` for 32 MB alignment, which bionic refuses. Patched in
   `gfx/vkd3d/prepare.py` (over-allocate and align on Android).

Diagnostics added: failing native COM HRESULTs are logged with their library offset and first
argument words (`[ncall]`); console output is copied to runtime.log on Android (`[stdio]`); vkd3d
logs to `<user>/vkd3d.log`; `VirtualAlloc` failures log address, size and errno.

## Milestones

| # | Milestone | Main work | Exit criterion |
|---|---|---|---|
| M1 | **Loads on the Linux host** | Fill the `pe_gap` hit list for kernel32/ntdll/CRT (ucrtbase/vcruntime140/msvcp140 already partly exist from earlier ports); add companion DLLs to the DS module table; stub d3d12/dxgi creation to fail cleanly. | `wd-lazy` maps `ds.exe`, runs CRT init and TLS callbacks, reaches `WinMain`, logs a clean D3D12 device-creation failure. |
| M2 | **JIT ISA coverage** | Decima on PC requires AVX (and likely AVX2/FMA/F16C). Upstream JIT maps XMM0–15 to NEON for SSE; it needs VEX decoding, YMM state (2×NEON per YMM, or SVE where present), `vzeroupper`, FMA→`fmla`, F16C→`fcvt`. Report AVX/AVX2 via `cpuid` only once implemented. | Host run passes engine init with no `#UD`/unimplemented-opcode traps; add a JIT opcode coverage counter to the log. |
| M3 | **D3D12 → Vulkan** | Replace DXVK (D3D11) with **vkd3d-proton** for the DS profile: build it native (no Wine), bridge guest COM vtables the way `gfx/hp_d3d11.cpp` does for D3D11, add DXIL/DXBC shader handling (vkd3d-proton includes dxil-spirv). | Host (Lavapipe) shows the first presented frame / logo. |
| M4 | **Engine services** | Threading at scale (Decima's job system: many workers, fibers?, `WaitOnAddress`, SRW locks, IOCP / overlapped file I/O for streaming), audio (DS uses Wwise → WASAPI path in `wasapi.c`), XInput, save-game paths. | Main menu on host with audio and input. |
| M5 | **Android bring-up** | Rename package (`ch.plum.wdrecomp` → own id), launcher validation for DS layout (`ds.exe` + `data/`), driver requirements check (D3D12 via vkd3d-proton needs Vulkan 1.3 + descriptor indexing, `VK_EXT_mutable_descriptor_type`, timeline semaphores…). | Main menu on a Snapdragon 8 Gen 2+ device. |
| M6 | **Gameplay** | Perf (AOT build of hot paths, resolution scaling), memory (DS wants far more than WD's ~5 GB PSS), driver workarounds. | Walk around the first open area; save/load works. |

## Known risks (honest)

- **D3D12 on mobile Vulkan** is the biggest unknown. vkd3d-proton targets desktop GPUs; Adreno
  drivers (stock or Turnip) may lack required features or crash. M3/M5 may stall on driver work.
- **AVX translation** (M2) is a large JIT change; upstream's NEON path covers 128-bit SSE only.
- **Memory**: an 8 GB phone is likely insufficient; 12–16 GB devices are the realistic target.
- **Performance**: even if everything works, frame rate on current SoCs is uncertain.

## Still to do from the rename

- Android package id / Java package (`ch.plum.wdrecomp`), launcher strings, `GameImporter`
  validation (looks for `ds.exe`), APK names in `tools/build.sh`,
  JIT cache name `wdjit-v1`, Uplay-specific `GamerProfile.xml` seeding in `android_main.c`
  (should be skipped for DS).

## Black screen investigation (Retroid Pocket 6, 18 Dec)

What the screen shows is not a rendering bug. Proof:

- `HP_D3D12_CLEAR_MAGENTA=1` + `HP_D3D12_SKIP_DRAWS=1`: the screen turns magenta, so game ->
  vkd3d -> swap chain -> Android surface works.
- `HP_D3D12_FRAMELOG=1` logs one frame's commands every 900 presents; `HP_D3D12_SKIP_CYCLE=6`
  skips draw k for 5 s in turn. Per frame: 4 compute dispatches, then draw #0 (full-screen quad,
  sprite shader `texture * vertex colour`) = the game's own **fade-to-black curtain**, draw #1 =
  a 5-frame animated **loading icon** (invisible), draws #2-3 compose to the back buffer.
- `HP_D3D12_PSDUMP=1` saves every pixel shader as `<user>/ps/<hash>.dxil` and logs
  `[pso] <pso> ps <hash>`; disassemble with `work/dxil-spirv-cli/dxil-spirv x.dxil --glsl`.

So the game sits on its loading screen and never fades in. Ruled out so far: file I/O (reads stop
at a deterministic 1815 reads / 721 MB, none fail), GPU fences (all complete), window focus,
Present status, input, a stale profile, file mappings, APCs (never called).

Runtime bugs found and fixed on the way (all real Windows-behaviour gaps):

1. `rdtsc` returned the JIT's step counter instead of time (`jit/src/memory.rs` se_jit_rdtsc,
   1 GHz monotonic clock; JIT cache version 3). Warm-up went from ~5 to ~2 min.
2. `GetOverlappedResultEx` always failed (now reports the completed read).
3. Overlapped `ReadFile` now signals `OVERLAPPED.hEvent`.
4. Steam shim: `ISteamUserStats::RequestCurrentStats` returned false and no `UserStatsReceived`
   callback ever came; the game retried thousands of times. Now answered like offline Steam
   (stats only, nothing about ownership).
5. `__RTDynamicCast` / `__RTtypeid` (VCRUNTIME140) were stubs returning NULL: every
   `dynamic_cast` failed. Real MSVC RTTI walk now (`runtime/src/ue5_compat.c`).
6. WinHTTP: stubs failed without an error code; the game retried its client-config request
   (`clientconfig.api.wwsga.me`) ~20 times a second. Now behaves as a PC with no network: real
   handles, async requests fail through the status callback with NAME_NOT_RESOLVED.
7. `CreateFileMappingA` was a stub; pagefile sections now use a shared memfd so views alias;
   `MapViewOfFileEx` honours its base address.

Still black after all of these. Diagnostics added: `W64_FILES=1` (now also every read with file
and offset, `[io]` totals), `W64_WATCH` (now shows the handle each thread waits on),
`W64_IMPORT_LOG=1` (which host function each import is bound to), `W64_MODTRACE=<module>`
(imports called from that module's code), `[steam] RegisterCallback` and repeated-call counts.
Bink makes no API calls at all, and `movies.mpk` is read once (its table of contents).
