# Third-Party Notices

This repository contains clean-room runtime, launcher, build tooling, and JIT glue code licensed under the MIT License (see `LICENSE`). It contains **no** copyrighted game binaries or game assets from *Death Stranding* (© Sony Interactive Entertainment / Kojima Productions).

Building the Android APK fetches and links the following open-source third-party projects:

## Cranelift (`cranelift-codegen`, `cranelift-frontend`)
- **Project**: Bytecode Alliance / Wasmtime — <https://github.com/bytecodealliance/wasmtime>
- **License**: Apache License 2.0 with LLVM Exception
- **Usage**: On-device x86-64 → ARM64 / x86-64 code generation in the clean-room Lazy JIT (`jit/`).

## `iced-x86`
- **Project**: <https://github.com/icedland/iced>
- **License**: MIT License
- **Usage**: x86-64 instruction decoding in `jit/`.

## DXVK Native 1.9.2b
- **Project**: <https://github.com/Joshua-Ashton/dxvk-native> (upstream <https://github.com/doitsujin/dxvk>)
- **License**: zlib/libpng License
- **Usage**: Direct3D 11 & DXGI translation layer over Vulkan (with Android WSI in `gfx/dxvk/`).

## vkd3d-proton
- **Project**: <https://github.com/HansKristian-Work/vkd3d-proton>
- **License**: GNU LGPL 2.1 or later (<https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html>)
- **Usage**: Direct3D 12 on Vulkan. `gfx/vkd3d/swapchain.*.c` are changed copies of its `libs/vkd3d/swapchain.c` and stay under the LGPL; `gfx/vkd3d/prepare.py` changes other files of it. It is linked into `libmain.so`; with this repository you can build the app with your own version of it.

## SDL3 (3.2.12)
- **Project**: <https://github.com/libsdl-org/SDL>
- **License**: zlib License
- **Usage**: Android Activity/window lifecycle, touch/mouse/gamepad input, and audio playback (`android/`).

## `libadrenotools`
- **Project**: <https://github.com/bylaws/libadrenotools>
- **License**: BSD-2-Clause License
- **Usage**: Custom Vulkan driver loading on Android (Auto-Turnip on Adreno 6xx / legacy Adreno 7xx <Vk1.3 and user-imported `.zip`/`.so` drivers).

## Mesa Turnip (Freedreno Vulkan Driver)
- **Project**: Mesa 3D (<https://gitlab.freedesktop.org/mesa/mesa>) / AdrenoToolsDrivers packaging
- **License**: MIT License
- **Usage**: Optional bundled open-source Vulkan driver for Qualcomm Adreno 6xx/7xx GPUs (`libvulkan_turnip.so`), and our own patched build of
  Mesa 26.3.3 as a separate download (`gfx/turnip/`, patch under the same licence).

## `stb_vorbis` / `stb`
- **Project**: <https://github.com/nothings/stb>
- **License**: MIT / Public Domain (Unlicense)
- **Usage**: Runtime utility headers.

## Game Trademarks & Copyright
*Death Stranding* and related names are trademarks of their owners (Sony Interactive Entertainment, Kojima Productions, 505 Games). This is an independent, unofficial project, not affiliated with or endorsed by them. You must own a legal PC copy to supply the game files.

## FSR 4 Lite engine (Death Stranding build)
- **Project**: Winlator-NeuralScale <https://github.com/michaelisomer-cyber/Winlator-NeuralScale>, as changed by Machlator <https://github.com/K1rAQu/Machlator> (`runtime/third_party/fsr4lite`)
- **License**: GPL-3.0 (`third_party/fsr4lite/LICENSE`); AMD's compiled FSR 4.1.2 shaders and weights in `data/` are marked MIT by those projects (`AMD-FidelityFX-SDK-MIT.txt`), not confirmed against AMD's SDK 2.4.0 licence. Do not redistribute an APK with this library before checking that; `./build.sh --public` leaves it out.
- **Usage**: optional upscaler in its own library, `libmlr_fsr4lite.so`, opened by `gfx/hp_fsr4.c`.

## FEX-Emu
- **Project**: <https://github.com/FEX-Emu/FEX>
- **License**: MIT
- **Usage**: optional x86-64 translator. Our changes are in `third_party/fex-ds`.

## Bloodframe
- **Project**: <https://github.com/ducvd89/bloodframe>, based on lsfg-vk
- **License**: MIT
- **Usage**: runs frame generation (`libbloodframe.so`): MAKO-FG, or the shaders in the player's own `Lossless.dll`, which is never included.

## MAKO-FG
- **Credit**: MAKO FG by Eugenio Segala, unchanged. Licence text: <https://creativecommons.org/licenses/by-nc/4.0/>
- **License**: CC BY-NC (`android/app/src/main/assets/mako-fg/LICENSE-MAKO-FG.txt`): non-commercial use only.
- **Usage**: optional frame generation; its network files are in `android/app/src/main/assets/mako-fg`.

## LLVM and lld
- **License**: Apache 2.0 with LLVM exceptions
- **Usage**: `jit/dsllc`, the compiler for recompiling on the device.
