# Project: death-stranding-android

Clean-room Android ARM64 port of **Death Stranding Director's Cut** (PC Win64, Decima, DirectX 12).

- **Architecture**: Win64 `ds.exe` + `oo2core_7_win64.dll`, `bink2w64.dll`, `dxcompiler.dll`, `dxil.dll` -> ARM64 code recompiled ahead of time (`jit/src/bin/llvm_aot.rs`, `librecomp.so`), with FEX or Cranelift as fallback -> own Win64/CRT/audio runtime (`runtime/`) -> vkd3d-proton (native ARM) -> Vulkan -> Android SDL3 (`ch.plum.dsrecomp`).
- **No Wine, Box64, or emulator.**

## Source & Legal Boundary
- Bring your own legally owned PC copy of Death Stranding (`ds.exe` and its data folder).
- Never commit game files, `.exe`, `.dll`, `.dat`, `.fat`, `.bik`, `.so`, `.a`, `.apk`, keystores, or private LAN IPs.
- Run `python3 tools/audit_clean_tree.py` before committing or releasing.

## Layout
- `jit/`: Clean-room Rust Cranelift x86-64 -> ARM64/x86-64 JIT (`wdjit-v1`), including architectural `POPFQ` Trap Flag single-step SEH support and dead-branch SIMD/MMX decode guards.
- `runtime/src/`: Portable Win64 runtime (`core.c`, `k32_*.c`, `user32.c`, `ucrt.c`, `ue5_compat.c`, `xaudio2.c`, `wasapi.c`, `uplay_r1.c`, `zz_wd_compat.c`, `w64_jit.c`, `native_call.c`), `runtime/include/eh64.{h,c}` (`__C_specific_handler` SEH scope-table dispatch).
- `gfx/`: DXVK Native 1.9.2b D3D11 + Android WSI (`gfx/dxvk/`) and guest COM bridge (`gfx/hp_d3d11.cpp`).
- `android/`: Android app (`ch.plum.dsrecomp`; Java package `ch.plum.wdrecomp`), EN+DE launcher (`Launcher.java`, `LandView.java` (its background), `GameImporter.java`, `RecompImporter.java`, `RecompileService.java`, `SteamLogin.java` (ownership check, sets `W64_STEAM_OWNED` for `runtime/src/steam.c`), `QrCode.java`, `VulkanDriverManager.java`, `PadView.java`, `WdActivity.java`), native entry (`android_main.c`, `vk_driver.cpp`, `CMakeLists.txt`).
- `host/`: Linux x86-64 debug host (`tools/build_host_lazy.sh` -> `build/host-lazy/wd-lazy`).
- `tools/`: `build.sh` (Dual-Mode `--lazy` / `--aot`), `build_android_so.sh`, `build_dxvk.sh`, `fetch_deps.sh`, `make_icon.py`, `audit_clean_tree.py`.

## Build
- APK (Docker): `./build.sh --lazy` -> `out/DeathStranding-Android-<ver>.apk`
- Self-Build ARM64 AOT APK (Docker): `./build.sh --aot "/path/to/Death Stranding"` -> `out/DeathStranding-Android-AOT-<ver>.apk`
- Linux x86-64 host: `sh tools/build_host_lazy.sh` -> `./build/host-lazy/wd-lazy /path/to/Death Stranding /path/to/userdir`
