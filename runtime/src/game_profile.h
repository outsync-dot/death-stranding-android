/*
 * game_profile.h - constants for Death Stranding (PC Win64, Decima, DirectX 12). Only game-identity strings and
 * file layout live here; everything else in the runtime is game-agnostic.
 *
 * The user supplies their own legally owned, DRM-free PC copy. This project does
 * not and will not implement DRM circumvention (Denuvo, Steam CEG/DRM wrapper).
 */
#pragma once

#define W64_GAME_ID        "ds"
#define W64_GAME_TITLE     "Death Stranding"
#define W64_GAME_EXE_REL   "ds.exe"                 /* relative to the game dir */
#define W64_GAME_IMG_W     u"C:\\Game\\ds.exe"
#define W64_GAME_CMD_W     u"\"C:\\Game\\ds.exe\""
#define W64_GAME_CWD_W     u"C:\\Game\\"
#define W64_GAME_DATA_DIR  "data"
#define W64_GAME_D3D       12
