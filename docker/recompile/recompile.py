"""Recompile your own copy of Death Stranding Director's Cut to ARM64. Runs in the image from docker/recompile/Dockerfile;
/game is the game folder (read-only), /out receives ds-recompiled.zip for the app's "Import Recompiled Code" button.
The result is made from the game's code: it is for the owner's own devices, never to be shared."""
import argparse, glob, hashlib, json, os, re, shutil, subprocess, sys, time, zipfile

GAME = "ds"
FORMAT = 2              # raise together with RecompImporter.FORMAT when the app and the libraries must change together
EXE_SHA256 = "9d5306d7eb2f5d3135c63accc3e74b8f9b029f9d76112a6aae4a38fdbb4edd2b"     # Steam build 13300582
CPU = {"new": "-mcpu=cortex-x3+nosve+nosve2",                       # Snapdragon 8 Gen 1 and later
       "older": "-march=armv8.2-a+rcpc+lse+fp16+dotprod"}           # Snapdragon 845 to 888
# name, load address (runtime/src/modules_lazy.c), files to split it into, library
PARTS = [("oo2core_7_win64.dll", "0x180000000", 40, "recomp_oo2core_7_win64.so"),
         ("bink2w64.dll", "0x181000000", 40, "recomp_bink2w64.so"),
         ("dxil.dll", "0x184000000", 60, "recomp_dxil.so"),
         ("dxcompiler.dll", "0x182000000", 400, "recomp_dxcompiler.so"),
         ("ds.exe", "0x140000000", 1500, "librecomp.so")]
# Clair Obscur: Expedition 33 (GOG build 59786474164607684, version 1.5.6): --game e33, with the GOG folder as /game
E33_SHA256 = "b9e2f1b10a94d806a187a51de89b5a4b9eccafd81feeaa8dcf86a51e2ac80c01"
E33 = [("libogg_64.dll", "0x180000000", 8, "recomp_libogg_64.so"),
       ("libvorbis_64.dll", "0x180100000", 20, "recomp_libvorbis_64.so"),
       ("opencolorio_2_3.dll", "0x181000000", 80, "recomp_OpenColorIO_2_3.so"),
       ("amd_fidelityfx_upscaler_dx12.dll", "0x182000000", 40, "recomp_amd_fidelityfx_upscaler_dx12.so"),
       ("amd_fidelityfx_framegeneration_dx12.dll", "0x183000000", 20, "recomp_amd_fidelityfx_framegeneration_dx12.so"),
       ("sandfallgog-win64-shipping.exe", "0x140000000", 3000, "librecomp.so")]
CLANG = os.environ.get("RECOMP_CLANG", "/clang/bin/clang") + " --target=aarch64-linux-android29"      # RECOMP_CLANG: another clang (NDK r29 is faster)

# Profile-guided optimization (needs the clang of NDK r29): RECOMP_PGO=gen builds libraries that count what runs (RECOMP_PROF=<file>
# on the device, see prof.c next to this file), RECOMP_PGO=<x.profdata> uses the counts. RECOMP_LINK: more linker options.
PGO = os.environ.get("RECOMP_PGO", "")
PGO_CC = "" if not PGO else " -mllvm -disable-vp=true " + ("-fprofile-generate" if PGO == "gen" else f"-ffunction-sections -fprofile-use={PGO} -mllvm -pgso=false -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date")
LINK = os.environ.get("RECOMP_LINK", "").split()

def pgo_objects():
    if PGO != "gen": return []
    lib = os.path.dirname(os.environ["RECOMP_CLANG"]) + "/../lib/clang/*/lib/linux/libclang_rt.%s-aarch64-android.a"
    subprocess.run(CLANG.split() + ["-O2", "-fPIC", "-c", "/prof.c", "-o", "/work/prof.o"], check=True)
    return ["/work/prof.o"] + glob.glob(lib % "profile") + glob.glob(lib % "builtins")

def die(msg):
    print("\nSTOPPED: " + msg); sys.exit(1)

def sha256(path):
    with open(path, "rb") as f: return hashlib.file_digest(f, "sha256").hexdigest()

def find(name):
    for d, _, fs in os.walk("/game"):
        for f in fs:
            if f.lower() == name: return os.path.join(d, f)
        if GAME == "ds": break         # ds.exe is at the top
    die(f"{name} is not in the game folder. Choose the folder that has ds.exe in it.")

def memory_gb():
    gb = int(re.search(r"MemAvailable:\s+(\d+)", open("/proc/meminfo").read())[1]) / 1048576
    try: gb = min(gb, int(open("/sys/fs/cgroup/memory.max").read()) / 2**30)
    except (OSError, ValueError): pass
    return gb

def convert(src, base, shards, out, jobs, cpu, redo, redo_va):
    cmd = ["llvm_aot", src, out, "--base", base, "--native", "--tso", "1", "--shards", str(shards), "--jobs", str(jobs),
           "--cc", f"{CLANG} {cpu} -O3 -fno-vectorize -fno-slp-vectorize -fPIC -Wno-override-module{PGO_CC}"]
    if redo: cmd += ["--redo", ",".join(redo)]
    if redo_va: cmd += ["--redo-va", ",".join(redo_va)]
    log = open("/out/recompile.log", "a"); shown = -1
    p = subprocess.Popen(cmd, stderr=subprocess.STDOUT, stdout=subprocess.PIPE, text=True, errors="replace")
    for line in p.stdout:
        m = re.match(r"\[llvm-aot\] progress (\d+)/(\d+)", line)
        if not m: log.write(line); continue
        pct = 100 * int(m[1]) // int(m[2])
        if pct // 5 > shown: shown = pct // 5; print(f"   {pct}%")
    log.close()
    return p.wait()

def build(name, base, shards, lib, jobs, cpu):
    t = time.time(); print(f"\n{name}"); src = find(name); out = "/work/" + lib
    shutil.rmtree(out, ignore_errors=True); os.makedirs(out)
    redo, redo_va = [], []
    for attempt in range(4):
        rc = convert(src, base, shards, out, jobs, cpu, redo, redo_va)
        left = [os.path.basename(f)[:-3] for f in glob.glob(out + "/*.ll")]
        big = [x for x in left if x.startswith("big_")]
        # a giant function that will not compile twice is left to the app's own translator
        if rc == 0 and len(left) == (len(big) if attempt else 0) and os.path.exists(out + "/table.o"): break
        # usually memory: make only the unfinished pieces again, fewer at a time
        jobs = max(1, jobs // 2)
        redo = [str(int(x[6:])) for x in left if x.startswith("shard_")] if rc == 0 else []
        redo_va = [x[4:] for x in big] if rc == 0 else []
        if rc == 0 and not redo and not redo_va: redo = ["0"]       # only the tables, which every pass writes
        for f in glob.glob(out + "/*.ll"): os.remove(f)
        print(f"   {len(left) or 'some'} pieces did not finish (usually too little memory); trying again, {jobs} at a time")
    else: die(f"{name} could not be compiled. Close other programs, give Docker more memory, and see recompile.log.")
    objs = [f"{out}/table.o", f"{out}/fallback.o"] + sorted(glob.glob(out + "/shard_*.o")) + sorted(glob.glob(out + "/big_*.o"))
    with open(out + "/objects", "w") as f: f.write("\n".join(objs))
    r = subprocess.run(CLANG.split() + ["-shared", "-nostdlib", "-fuse-ld=lld", "-Wl,-z,max-page-size=16384", "-Wl,-z,defs",
                       "-o", f"/work/{lib}.so", f"@{out}/objects"] + pgo_objects() + LINK + ["-lm", "-lc", "-ldl"], capture_output=True, text=True)
    if r.returncode: open("/out/recompile.log", "a").write(r.stderr); die(f"{name} could not be linked, see recompile.log.")
    if os.environ.get("RECOMP_KEEP"): shutil.copytree(out, f"/out/objects-{lib}", dirs_exist_ok=True)     # to link again with other options
    shutil.rmtree(out)
    print(f"   done in {(time.time() - t) / 60:.1f} min, {os.path.getsize(f'/work/{lib}.so') >> 20} MB")

def main():
    a = argparse.ArgumentParser()
    a.add_argument("--device", choices=CPU, default="new"); a.add_argument("--jobs", type=int, default=0)
    a.add_argument("--only", default="", help="comma list of files, for testing"); a.add_argument("--any-version", action="store_true")
    a.add_argument("--game", choices=("ds", "e33"), default="ds")
    a = a.parse_args()
    global GAME; GAME = a.game
    all_parts, main_exe, want = (PARTS, "ds.exe", EXE_SHA256) if GAME == "ds" else (E33, E33[-1][0], E33_SHA256)
    t = time.time(); open("/out/recompile.log", "w").close(); os.makedirs("/work", exist_ok=True)
    exe = sha256(find(main_exe))
    if exe != want and not a.any_version:
        die(f"this {main_exe} is not the supported Steam build, the only version this works with. Update the game in Steam, or verify its files there.")
    mem = memory_gb()
    jobs = a.jobs or max(1, min((os.cpu_count() or 2) - 2, int((mem - 1) * 0.95)))
    print(f"Memory for this: {mem:.0f} GB. Compiling {jobs} pieces at a time.")
    if mem < 5: print("That is little memory: this will be slow. Docker Desktop's settings can allow more.")
    parts = [p for p in all_parts if not a.only or p[0] in a.only.split(",")]
    for name, base, shards, lib in parts: build(name, base, shards, lib, jobs, CPU[a.device])
    files = {lib: {"size": os.path.getsize(f"/work/{lib}.so"), "sha256": sha256(f"/work/{lib}.so")} for *_, lib in parts}
    info = {"format": FORMAT, "game": GAME, "exe_sha256": exe, "device": a.device, "files": files}
    with zipfile.ZipFile(f"/out/{GAME}-recompiled.zip.part", "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        z.writestr("recompiled.json", json.dumps(info, indent=1))
        for lib in files: z.write(f"/work/{lib}.so", lib)
    os.replace(f"/out/{GAME}-recompiled.zip.part", f"/out/{GAME}-recompiled.zip")
    print(f"\nFinished in {(time.time() - t) / 60:.0f} min: {GAME}-recompiled.zip ({os.path.getsize(f'/out/{GAME}-recompiled.zip') >> 20} MB)")

main()
