/*
 * modules_lazy.c - Clean-room module layout table for Lazy JIT builds (per game profile).
 * Loads the game's Win64 PE modules from the user's PC copy at runtime.
 */
#ifdef W64_LAZY_JIT
#include "w64_gen.h"

static const uint32_t k_zero_disp = 0;

#include "game_profile.h"

const w64_modspec_t w64_modspecs[] = {
#if defined(W64_GAME_E33)
    /* Expedition 33 (GOG 1.5.6, build 68322). The vendor libraries (DLSS, Streamline, XeSS, Aftermath, OpenImageDenoise)
     * are deliberately not mapped. Vorbis file reading is runtime/src/vorbis.c. Load addresses: docker/recompile/recompile.py */
    { "sandfallgog-win64-shipping", W64_GAME_EXE_REL,      0x140000000ull, NULL, &k_zero_disp, NULL, 0 },
    { "libogg_64",         "Engine/Binaries/ThirdParty/Ogg/Win64/VS2015/libogg_64.dll",       0x180000000ull, NULL, &k_zero_disp, NULL, 0 },
    { "libvorbis_64",      "Engine/Binaries/ThirdParty/Vorbis/Win64/VS2015/libvorbis_64.dll", 0x180100000ull, NULL, &k_zero_disp, NULL, 0 },
    { "OpenColorIO_2_3",   "Sandfall/Binaries/Win64/OpenColorIO_2_3.dll",                     0x181000000ull, NULL, &k_zero_disp, NULL, 0 },
    /* the game stops when these are missing */
    { "amd_fidelityfx_upscaler_dx12", "Sandfall/Binaries/Win64/amd_fidelityfx_upscaler_dx12.dll",               0x182000000ull, NULL, &k_zero_disp, NULL, 0 },
    { "amd_fidelityfx_framegeneration_dx12", "Sandfall/Binaries/Win64/amd_fidelityfx_framegeneration_dx12.dll", 0x183000000ull, NULL, &k_zero_disp, NULL, 0 },
#elif defined(W64_GAME_DS)
    /* Death Stranding Director's Cut (Steam build 13300582), from tools/pe_gap.py
     * (port/ds_import_gap.md). ds.exe imports bink2w64 / dxcompiler / steam_api64 via
     * delay-load; Oodle is LoadLibrary'd for archive decompression. Vendor upscalers
     * (libxess, igxess, XeFX, nvngx_dlss) are deliberately not mapped: no Android
     * backend, and their delay-load is expected to fail so the game disables them.
     * d3dcompiler_47.dll is NOT mapped: ds.exe only imports D3DReflect-family calls that the
     * clean-room runtime/src/d3d_reflect.c already provides.
     * Missing optional DLLs are skipped by w64_modules_init(); only ds.exe is required. */
    { "ds",                W64_GAME_EXE_REL,            0x140000000ull, NULL, &k_zero_disp, NULL, 0 },
    { "oo2core_7_win64",   "oo2core_7_win64.dll",       0x180000000ull, NULL, &k_zero_disp, NULL, 0 },
    { "bink2w64",          "bink2w64.dll",              0x181000000ull, NULL, &k_zero_disp, NULL, 0 },
    { "dxcompiler",        "dxcompiler.dll",            0x182000000ull, NULL, &k_zero_disp, NULL, 0 },
    { "dxil",              "dxil.dll",                  0x184000000ull, NULL, &k_zero_disp, NULL, 0 },
#endif
};

const int w64_nmodspecs = (int)(sizeof(w64_modspecs) / sizeof(w64_modspecs[0]));
#endif /* W64_LAZY_JIT */
