#!/usr/bin/env python3
"""
pe_gap.py - list a Win64 PE's imports and report which ones this runtime does not implement yet.

Runs locally on YOUR OWN game install; prints only DLL/function names (no game bytes are copied).

  python3 tools/pe_gap.py "/path/to/Death Stranding/ds.exe"            # summary + missing list
  python3 tools/pe_gap.py ds.exe --all                                 # every import, marked
  python3 tools/pe_gap.py ds.exe --md docs/ds_import_gap.md            # write a Markdown report

Covers the normal import directory and the delay-load directory. Ordinal-only imports are
shown as "#<n>". Implemented names are scraped from the `{ "dll", "Name", fn }` export tables
in runtime/src/*.c (resolution mirrors w64_find() in runtime/src/core.c).
"""
import argparse, os, re, struct, sys
from collections import defaultdict

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


class PE:
    def __init__(self, path):
        with open(path, "rb") as f:
            self.b = f.read()
        b = self.b
        if b[:2] != b"MZ":
            raise ValueError("not a PE (no MZ)")
        pe = struct.unpack_from("<I", b, 0x3C)[0]
        if b[pe:pe + 4] != b"PE\0\0":
            raise ValueError("not a PE (no PE signature)")
        self.machine, nsec = struct.unpack_from("<HH", b, pe + 4)
        opt_size = struct.unpack_from("<H", b, pe + 20)[0]
        opt = pe + 24
        magic = struct.unpack_from("<H", b, opt)[0]
        if magic != 0x20B:
            raise ValueError("only PE32+ (Win64) images are supported")
        self.image_base = struct.unpack_from("<Q", b, opt + 24)[0]
        self.entry_rva = struct.unpack_from("<I", b, opt + 16)[0]
        nrva = struct.unpack_from("<I", b, opt + 108)[0]
        self.dirs = [struct.unpack_from("<II", b, opt + 112 + 8 * i) for i in range(min(nrva, 16))]
        sec = opt + opt_size
        self.sections = []
        for i in range(nsec):
            o = sec + 40 * i
            name = b[o:o + 8].rstrip(b"\0").decode("latin-1")
            vsize, va, rsize, raw = struct.unpack_from("<IIII", b, o + 8)
            self.sections.append((name, va, max(vsize, rsize), raw, rsize))

    def off(self, rva):
        for _, va, size, raw, rsize in self.sections:
            if va <= rva < va + size:
                d = rva - va
                return raw + d if d < rsize else None
        return None

    def cstr(self, rva):
        o = self.off(rva)
        if o is None:
            return "?"
        e = self.b.index(b"\0", o)
        return self.b[o:e].decode("latin-1")

    def _thunks(self, rva):
        out = []
        o = self.off(rva)
        while o is not None:
            v = struct.unpack_from("<Q", self.b, o)[0]
            if v == 0:
                break
            if v & (1 << 63):
                out.append("#%d" % (v & 0xFFFF))
            else:
                out.append(self.cstr((v & 0x7FFFFFFF) + 2))
            o += 8
        return out

    def imports(self):
        res = defaultdict(list)
        # normal imports: IMAGE_IMPORT_DESCRIPTOR (20 bytes)
        if len(self.dirs) > 1 and self.dirs[1][0]:
            o = self.off(self.dirs[1][0])
            while o is not None:
                oft, _, _, name, ft = struct.unpack_from("<IIIII", self.b, o)
                if not (oft or name or ft):
                    break
                res[self.cstr(name)] += self._thunks(oft or ft)
                o += 20
        # delay-load imports: IMAGE_DELAYLOAD_DESCRIPTOR (32 bytes, RVA-based)
        if len(self.dirs) > 13 and self.dirs[13][0]:
            o = self.off(self.dirs[13][0])
            while o is not None:
                attrs, name, _, _, int_rva = struct.unpack_from("<IIIII", self.b, o)
                if not name:
                    break
                res[self.cstr(name) + " (delay)"] += self._thunks(int_rva)
                o += 32
        return res


def _base(d):
    d = d.lower().replace(" (delay)", "")
    return d[:-4] if d.endswith(".dll") else d


def _is_crt(d):
    return d.startswith(("msvcr", "ucrtbase", "vcruntime", "msvcrt", "api-ms-win-crt-"))


def implemented():
    """{dll_base: set(names)} scraped from runtime/src export tables."""
    pat = re.compile(r'\{\s*"([A-Za-z0-9_.\-]+)"\s*,\s*"([^"]+)"\s*,')
    have = defaultdict(set)
    src = os.path.join(ROOT, "runtime", "src")
    for fn in os.listdir(src):
        if fn.endswith((".c", ".cpp")):
            with open(os.path.join(src, fn), encoding="utf-8", errors="replace") as f:
                for dll, name in pat.findall(f.read()):
                    have[_base(dll)].add(name)
    return have


class Resolver:
    """Mirrors the runtime exactly:
    - static imports are bound by w64_find() (runtime/src/core.c);
    - delay-loaded imports go LoadLibrary -> GetProcAddress (runtime/src/k32_misc.c), where
      api-ms-win-crt-* is aliased to ucrtbase and other API sets to kernel32."""
    def __init__(self, have):
        self.have = have
        pool = lambda pred: set().union(*([v for d, v in have.items() if pred(d)] or [set()]))
        # w64_find CRT alias pool (callers msvcr*/ucrtbase*/vcruntime*): note msvcr100 is NOT in it.
        self.crt = pool(lambda d: d.startswith(("api-ms-win-crt-", "ucrtbase", "vcruntime", "msvcrt")))
        self.cpp = pool(lambda d: d.startswith("msvcp"))
        self.k32 = have.get("kernel32", set())

    def find(self, d, name):
        """w64_find(dll, name)."""
        if name in self.have.get(d, ()):
            return True
        if d.startswith(("api-ms-win-", "ext-ms-win-")) and name in self.k32:
            return True
        if d.startswith(("msvcr", "ucrtbase", "vcruntime")) and name in self.crt:
            return True
        if d.startswith("msvcp") and name in self.cpp:
            return True
        return False

    def ok(self, dll, name):
        d = _base(dll)
        if "(delay)" not in dll:
            return self.find(d, name)
        # LoadLibrary name mapping, then GetProcAddress on the resulting host module.
        if d.startswith("api-ms-win-crt-"):
            d = "ucrtbase"
        elif d.startswith(("api-ms-win-", "ext-ms-win-")) and d not in self.have:
            d = "kernel32"
        if self.find(d, name):
            return True
        return d in ("kernelbase", "ntdll") and self.find("kernel32", name)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("pe", nargs="+", help="game .exe/.dll files from your own install")
    ap.add_argument("--all", action="store_true", help="list implemented imports too")
    ap.add_argument("--md", help="write a Markdown report to this path")
    a = ap.parse_args()

    res = Resolver(implemented())
    lines = []
    tot_all = tot_miss = 0
    for path in a.pe:
        pe = PE(path)
        imps = pe.imports()
        n_all = sum(len(v) for v in imps.values())
        missing = {d: [f for f in fs if not res.ok(d, f)] for d, fs in imps.items()}
        n_miss = sum(len(v) for v in missing.values())
        tot_all += n_all; tot_miss += n_miss
        lines.append("# %s" % os.path.basename(path))
        lines.append("")
        lines.append("image base %#x, entry rva %#x, %d DLLs, %d imports, **%d not implemented**"
                     % (pe.image_base, pe.entry_rva, len(imps), n_all, n_miss))
        lines.append("")
        lines.append("| DLL | imports | missing |")
        lines.append("|---|---:|---:|")
        for d in sorted(imps, key=lambda d: -len(missing[d])):
            lines.append("| %s | %d | %d |" % (d, len(imps[d]), len(missing[d])))
        lines.append("")
        for d in sorted(imps, key=str.lower):
            show = imps[d] if a.all else missing[d]
            if not show:
                continue
            lines.append("## %s" % d)
            for f in sorted(show, key=str.lower):
                box = "" if not a.all else ("[ ] " if f in missing[d] else "[x] ")
                lines.append("- %s%s" % (box, f))
            lines.append("")
    if len(a.pe) > 1:
        lines.append("**Total: %d imports, %d not implemented**" % (tot_all, tot_miss))
    out = "\n".join(lines) + "\n"
    if a.md:
        os.makedirs(os.path.dirname(os.path.abspath(a.md)), exist_ok=True)
        with open(a.md, "w", encoding="utf-8") as f:
            f.write(out)
        print("wrote %s (%d imports, %d missing)" % (a.md, tot_all, tot_miss))
    else:
        sys.stdout.write(out)


if __name__ == "__main__":
    main()
