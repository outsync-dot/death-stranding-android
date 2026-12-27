"""Recompile your own copy of Death Stranding Director's Cut to ARM64. Runs in the image from docker/recompile/Dockerfile;
/game is the game folder (read-only), /out receives ds-recompiled.zip for the app's "Import Recompiled Code" button.
The result is made from the game's code: it is for the owner's own devices, never to be shared."""
import argparse, glob, hashlib, json, os, re, shutil, subprocess, sys, time, zipfile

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
CLANG = "/clang/bin/clang --target=aarch64-linux-android29"

def die(msg):
    print("\nSTOPPED: " + msg); sys.exit(1)

def sha256(path):
    with open(path, "rb") as f: return hashlib.file_digest(f, "sha256").hexdigest()

def find(name):
    for f in os.listdir("/game"):
        if f.lower() == name: return "/game/" + f
    die(f"{name} is not in the game folder. Choose the folder that has ds.exe in it.")

def memory_gb():
    gb = int(re.search(r"MemAvailable:\s+(\d+)", open("/proc/meminfo").read())[1]) / 1048576
    try: gb = min(gb, int(open("/sys/fs/cgroup/memory.max").read()) / 2**30)
    except (OSError, ValueError): pass
    return gb

def convert(src, base, shards, out, jobs, cpu, redo, redo_va):
    cmd = ["llvm_aot", src, out, "--base", base, "--native", "--tso", "1", "--shards", str(shards), "--jobs", str(jobs),
           "--cc", f"{CLANG} {cpu} -O2 -fno-vectorize -fno-slp-vectorize -fPIC -Wno-override-module"]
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
                       "-o", f"/work/{lib}.so", f"@{out}/objects", "-lm", "-lc", "-ldl"], capture_output=True, text=True)
    if r.returncode: open("/out/recompile.log", "a").write(r.stderr); die(f"{name} could not be linked, see recompile.log.")
    shutil.rmtree(out)
    print(f"   done in {(time.time() - t) / 60:.1f} min, {os.path.getsize(f'/work/{lib}.so') >> 20} MB")

def main():
    a = argparse.ArgumentParser()
    a.add_argument("--device", choices=CPU, default="new"); a.add_argument("--jobs", type=int, default=0)
    a.add_argument("--only", default="", help="comma list of files, for testing"); a.add_argument("--any-version", action="store_true")
    a = a.parse_args()
    t = time.time(); open("/out/recompile.log", "w").close(); os.makedirs("/work", exist_ok=True)
    exe = sha256(find("ds.exe"))
    if exe != EXE_SHA256 and not a.any_version:
        die("this ds.exe is not Steam build 13300582, the only version this works with. Update the game in Steam, or verify its files there.")
    mem = memory_gb()
    jobs = a.jobs or max(1, min((os.cpu_count() or 2) - 2, int((mem - 1) * 0.95)))
    print(f"Memory for this: {mem:.0f} GB. Compiling {jobs} pieces at a time.")
    if mem < 5: print("That is little memory: this will be slow. Docker Desktop's settings can allow more.")
    parts = [p for p in PARTS if not a.only or p[0] in a.only.split(",")]
    for name, base, shards, lib in parts: build(name, base, shards, lib, jobs, CPU[a.device])
    files = {lib: {"size": os.path.getsize(f"/work/{lib}.so"), "sha256": sha256(f"/work/{lib}.so")} for *_, lib in parts}
    info = {"format": FORMAT, "game": "ds", "exe_sha256": exe, "device": a.device, "files": files}
    with zipfile.ZipFile("/out/ds-recompiled.zip.part", "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        z.writestr("recompiled.json", json.dumps(info, indent=1))
        for lib in files: z.write(f"/work/{lib}.so", lib)
    os.replace("/out/ds-recompiled.zip.part", "/out/ds-recompiled.zip")
    print(f"\nFinished in {(time.time() - t) / 60:.0f} min: ds-recompiled.zip ({os.path.getsize('/out/ds-recompiled.zip') >> 20} MB)")

main()
