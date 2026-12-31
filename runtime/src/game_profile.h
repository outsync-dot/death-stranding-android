/*
 * game_profile.h - per-game constants, chosen at build time (-DW64_GAME_E33=1, else Death Stranding). Only
 * game-identity strings and file layout live here; everything else in the runtime is game-agnostic.
 *
 * The user supplies their own legally owned, DRM-free PC copy. This project does
 * not and will not implement DRM circumvention (Denuvo, Steam CEG/DRM wrapper).
 */
#pragma once

#if defined(W64_GAME_E33)
/* Clair Obscur: Expedition 33 (PC Win64, Unreal Engine 5, DirectX 12) */
#define W64_GAME_ID        "e33"
#define W64_GAME_TITLE     "Expedition 33"
#define W64_GAME_EXE_REL   "Sandfall/Binaries/Win64/SandFallGOG-Win64-Shipping.exe"
#define W64_GAME_EXE_WIN   "C:\\Game\\Sandfall\\Binaries\\Win64\\SandFallGOG-Win64-Shipping.exe"
#define W64_GAME_IMG_W     u"C:\\Game\\Sandfall\\Binaries\\Win64\\SandFallGOG-Win64-Shipping.exe"
#define W64_GAME_CMD_W     u"\"C:\\Game\\Sandfall\\Binaries\\Win64\\SandFallGOG-Win64-Shipping.exe\" Sandfall"
#define W64_GAME_CWD_W     u"C:\\Game\\Sandfall\\Binaries\\Win64\\"
#define W64_GAME_DATA_DIR  "Sandfall"
#define W64_GAME_D3D       12
#define W64_STEAM_APPID    1903340
#else
/* Death Stranding (PC Win64, Decima, DirectX 12) */
#define W64_GAME_ID        "ds"
#define W64_GAME_TITLE     "Death Stranding"
#define W64_GAME_EXE_REL   "ds.exe"                 /* relative to the game dir */
#define W64_GAME_EXE_WIN   "C:\\Game\\ds.exe"
#define W64_GAME_IMG_W     u"C:\\Game\\ds.exe"
#define W64_GAME_CMD_W     u"\"C:\\Game\\ds.exe\""
#define W64_GAME_CWD_W     u"C:\\Game\\"
#define W64_GAME_DATA_DIR  "data"
#define W64_GAME_D3D       12
#define W64_STEAM_APPID    1850570
#endif
