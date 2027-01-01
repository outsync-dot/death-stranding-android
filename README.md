# Death Stranding for Android (ARM64)

Personal build that runs your own PC copy of *Death Stranding Director's Cut* (Win64, Decima, DirectX 12)
on Android. The game's code is recompiled to ARM64 from your own files; there is no Wine and no emulator.

You need your own PC copy (the folder with `ds.exe`, about 75 GB). No game files are in this project.
Code recompiled from your copy, the app icon (taken from `ds.exe`) and APKs containing them stay on your own devices.

## Download
An early test version is under [Releases](https://github.com/outsync-dot/death-stranding-android/releases) (`DeathStranding-Android-Public-<version>.apk`).
Tested on a Retroid Pocket 6 (Snapdragon 8 Gen 2, 8 GB RAM, Android 13). On a Galaxy Z Fold8 (Adreno 840, Android 17) it has only
been tried briefly, with our own driver. Other devices are untested. You need your own Steam copy, and about
80 GB of free space for it. The app contains no game files. For non-commercial use only, because of MAKO FG's licence.

**Optional driver:** `DS-Turnip-26.3.3-1.zip` in the same release is our own build of Mesa's Turnip for Adreno 740 and 840 (Android 13 or newer).
In the app, open **Settings > Vulkan driver** and import the file. What it changes: [gfx/turnip](gfx/turnip/README.md).

## Discord
Questions, setup help and results from other devices: [join the Discord](https://discord.gg/4D2CTU5RT3).
Please do not post game files or recompiled code there.

## Report a problem
Both are under **Settings > Advanced**:
1. **Check graphics driver** shows whether the game can start on your driver. It needs no game files.
2. **Export log** writes one text file with the driver report, the logs of the last two runs and how the app last ended.

Attach that file to an [issue](https://github.com/outsync-dot/death-stranding-android/issues) and name your device and driver. The app
takes Steam IDs out of the file, but read through it before you post it.

## Steam sign-in
The game only starts for people who own it on Steam. On the first start the app shows a QR code; approve it in the Steam app
on your phone. The app asks Steam once whether the account owns Death Stranding Director's Cut (app 1850570), then ends that
sign-in. It never sees your password and keeps only the account number, on the device. After that it works offline.
See `SteamLogin.java`. Please do not remove this check. The project is not affiliated with Valve.

## Recompile the game (faster than FEX)
On a Windows PC with the Steam game and [Docker Desktop](https://www.docker.com/products/docker-desktop):
1. Double-click `Recompile.bat`. It finds the Steam copy, only reads it, and needs about 15 GB of disk.
2. After 10 to 60 minutes, copy `out/recompiled/ds-recompiled.zip` to the device.
3. In the app, open **Settings > Advanced > Import recompiled code** and choose the file.

Without a PC: tap the big **Recompile** button in the app (or **Settings > Advanced > Recompile on this device**) (`RecompileService.java`; the compiler is `jit/dsllc`, built with
`tools/build_dsllc.sh` from LLVM 18.1.8 into `third_party/dsllc`).

Recompiling works with Steam build 13300582 only (the public one since January 2024). Any other `ds.exe` is refused; the app may
still run it through FEX, more slowly, but nobody has tested that. The file contains the game's code: never share it, and never import one from
someone else. On Linux: build `docker/recompile/Dockerfile` and run it with the game folder on `/game` (read-only) and an
output folder on `/out`.

## Build
```sh
python3 tools/make_icon.py "/path/to/ds.exe"   # optional: the game's own icon, for your own devices only
./build.sh --lazy
./build.sh --public   # an APK that may be shared: no FSR 4, our own icon
```
Not in this repo, and needed for a full build: `third_party/fsr4lite` (FSR 4 Lite, see THIRD_PARTY_NOTICES.md for its
unresolved AMD licence), `third_party/bloodframe` (MAKO-FG library) and the FEX libraries, built from FEX at
`third_party/fex-ds/BASE_COMMIT` with `fex.patch` applied. `tools/fetch_deps.sh` fetches the rest.

The APK lands in `out/DeathStranding-Android-<version>.apk`.

How it works and what is still open: `port/DEATH_STRANDING.md`.

Run `python3 tools/audit_clean_tree.py` before committing.

## License
[MIT](LICENSE) for the runtime, launcher and tools; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for the rest.
