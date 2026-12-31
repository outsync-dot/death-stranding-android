//! Whole-program recompiler: every function of a Win64 PE -> LLVM IR shards for clang (see llvm.rs).
//! Usage: llvm_aot <exe or dll> <out_dir> [--base 0xLOAD_ADDRESS] [--redo-va 0xVA,...] [--shards N] [--jobs N] [--tso 0..3] [--every N] [--only 0xVA,0xVA...] [--dry]
//! Writes shard_NNN.ll plus a table object source; the output is made from the user's own copy of the game and is
//! only for that user's device: never commit or share it.

use re2jit::abi::{analyse, summarize, SigMap, Summary};
use re2jit::decoder::{data_refs, decode_function, decode_function_as, MappedPe, Whole};
use re2jit::llvm::{Module, Target};
use re2jit::lower::{aarch64_android_isa_with_caps, build_clif_as, NativeAbi};
use re2jit::sha256::sha256_hex_prefix;
use std::collections::{BTreeMap, BTreeSet};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Mutex;

const MAIN_BASE: u64 = 0x14000_0000;

fn rd16(b: &[u8], off: usize) -> u16 {
    u16::from_le_bytes(b[off..off + 2].try_into().unwrap())
}
fn rd32(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes(b[off..off + 4].try_into().unwrap())
}
fn rd64(b: &[u8], off: usize) -> u64 {
    u64::from_le_bytes(b[off..off + 8].try_into().unwrap())
}
fn wr32(b: &mut [u8], off: usize, v: u32) {
    b[off..off + 4].copy_from_slice(&v.to_le_bytes());
}
fn wr64(b: &mut [u8], off: usize, v: u64) {
    b[off..off + 8].copy_from_slice(&v.to_le_bytes());
}

/// Expedition 33 (Unreal Engine 5.4, FD3D12FastAllocator::Destroy at the end of a frame): a 4 MB upload page that the GPU is done
/// with was kept for 10 more frames, and only one page was freed per frame, so ~500 MB piled up while a level loads.
/// Now every finished page beyond d3d12.FastAllocator.MinPagesToRetain is freed (the engine reuses pages by the same fence check).
/// Only where all the old bytes are found; the hash of the image is taken before.
fn patch_image(img: &mut [u8]) {
    const P: [(usize, &[u8], &[u8]); 2] = [
        (0x299_afe8, b"\x48\x8b\x43\x20\x48\x83\xc0\x0a\x49\x3b\xc1\x76\x10", b"\x48\x8b\x43\x20\x48\x83\xc0\x00\x49\x3b\xc1\x76\x10"),
        (0x299_b038, b"\x48\x85\xc9\x74\x19\xb8\xff\xff\xff\xff\xf0\x0f\xc1\x41\x08\x83\xf8\x01\x75\x0a\x48\x8b\x01\xba\x01\x00\x00\x00\xff\x10\xba\x28\x00\x00\x00\x48\x8b\xcb\xe8\xcd\x60\x69\xfe",
            b"\x48\x85\xc9\x74\x14\x83\xc8\xff\xf0\x0f\xc1\x41\x08\xff\xc8\x75\x08\x48\x8b\x01\x6a\x01\x5a\xff\x10\x6a\x28\x5a\x48\x8b\xcb\xe8\xd4\x60\x69\xfe\xe9\x27\xff\xff\xff\x90\x90"),
    ];
    if P.iter().all(|(at, old, _)| img.get(*at..*at + old.len()) == Some(*old)) {
        for (at, _, new) in P { img[at..at + new.len()].copy_from_slice(new); }
        eprintln!("[llvm-aot] upload pages are freed as soon as the GPU is done with them");
    }
}

/// Map a Win64 PE32+ image identically to `runtime/src/modules.c::map_module()` and compute
/// the exact `.text` SHA-256 prefix matching `w64_jit_init()`.
fn map_pe64(path: &Path, target_base: u64) -> Result<(Vec<u8>, String, u64), String> {
    let raw = std::fs::read(path)
        .map_err(|e| format!("failed to read {}: {e}", path.display()))?;
    if raw.len() < 0x100 || &raw[0..2] != b"MZ" {
        return Err(format!("{} is not a PE image", path.display()));
    }
    let pe_off = rd32(&raw, 0x3C) as usize;
    if pe_off + 24 > raw.len() || &raw[pe_off..pe_off + 4] != b"PE\0\0" {
        return Err(format!("{} has invalid PE header", path.display()));
    }
    let nsec = rd16(&raw, pe_off + 6) as usize;
    let opt_sz = rd16(&raw, pe_off + 20) as usize;
    let opt = pe_off + 24;
    if opt + opt_sz > raw.len() || rd16(&raw, opt) != 0x020B {
        return Err(format!("{} is not a PE32+ (x86-64) image", path.display()));
    }
    let entry_rva = rd32(&raw, opt + 16) as u64;
    let linked_base = rd64(&raw, opt + 24);
    let img_sz = rd32(&raw, opt + 56) as usize;
    let hdr_sz = rd32(&raw, opt + 60) as usize;

    let mut img = vec![0u8; img_sz];
    let hc = hdr_sz.min(raw.len()).min(img_sz);
    img[..hc].copy_from_slice(&raw[..hc]);

    let sec_off = opt + opt_sz;
    let mut hash_slice_range: Option<(usize, usize)> = None;
    for i in 0..nsec {
        let s = sec_off + i * 40;
        if s + 40 > raw.len() {
            break;
        }
        let vsz = rd32(&raw, s + 8) as usize;
        let va = rd32(&raw, s + 12) as usize;
        let rsz = rd32(&raw, s + 16) as usize;
        let roff = rd32(&raw, s + 20) as usize;
        let ch = rd32(&raw, s + 36);
        let n = if vsz == 0 || rsz < vsz { rsz } else { vsz }
            .min(raw.len().saturating_sub(roff))
            .min(img_sz.saturating_sub(va));
        if roff != 0 && n > 0 {
            img[va..va + n].copy_from_slice(&raw[roff..roff + n]);
        }
        if hash_slice_range.is_none() && (ch & 0x2000_0000) != 0 {
            let end = va.saturating_add(vsz).min(img_sz);
            if end > va {
                hash_slice_range = Some((va, end));
            }
        }
    }

    // Apply base relocations if target_base != linked_base.
    let delta = target_base.wrapping_sub(linked_base);
    if delta != 0 && opt + 112 + 5 * 8 + 8 <= opt + opt_sz {
        let rrva = rd32(&img, opt + 112 + 5 * 8) as usize;
        let rsz = rd32(&img, opt + 112 + 5 * 8 + 4) as usize;
        if rrva != 0 && rrva + rsz <= img.len() {
            let mut p = rrva;
            let end = rrva + rsz;
            while p + 8 <= end {
                let page = rd32(&img, p) as usize;
                let bsz = rd32(&img, p + 4) as usize;
                if bsz < 8 || p + bsz > end {
                    break;
                }
                let mut k = 8;
                while k + 2 <= bsz {
                    let e = rd16(&img, p + k);
                    let typ = e >> 12;
                    let a = page + (e & 0xFFF) as usize;
                    if typ == 10 && a + 8 <= img.len() {
                        let v = rd64(&img, a).wrapping_add(delta);
                        wr64(&mut img, a, v);
                    } else if typ == 3 && a + 4 <= img.len() {
                        let v = rd32(&img, a).wrapping_add(delta as u32);
                        wr32(&mut img, a, v);
                    }
                    k += 2;
                }
                p += bsz;
            }
            wr64(&mut img, opt + 24, target_base);
        }
    }

    let entry_va = if entry_rva != 0 { target_base + entry_rva } else { 0 };

    let hash_slice = match hash_slice_range {
        Some((s, e)) => &img[s..e],
        None => &img[..],
    };
    let pe_sha16 = sha256_hex_prefix(hash_slice, 8);
    Ok((img, pe_sha16, entry_va))
}

/// Is va inside (or the start of) a .pdata function?
fn set_covers(pe: &MappedPe, va: u64) -> bool {
    let i = pe.pdata.partition_point(|p| p.0 <= va);
    i > 0 && va < pe.pdata[i - 1].1
}

/// Every 64-bit address the relocation table says the image holds.
fn reloc_targets(img: &[u8]) -> Vec<u64> {
    let u = |o: usize| u32::from_le_bytes(img[o..o + 4].try_into().unwrap()) as usize;
    let dir = u(0x3c) + 24 + 112 + 5 * 8;
    let (mut p, end) = (u(dir), u(dir) + u(dir + 4));
    let mut v = Vec::new();
    while p + 8 <= end && p + 8 <= img.len() {
        let (page, n) = (u(p), u(p + 4));
        if n < 8 || p + n > img.len() { break; }
        for o in (p + 8..p + n).step_by(2) {
            let e = u16::from_le_bytes([img[o], img[o + 1]]) as usize;
            let a = page + (e & 0xfff);
            if e >> 12 == 10 && a + 8 <= img.len() { v.push(u64::from_le_bytes(img[a..a + 8].try_into().unwrap())); }
        }
        p += n;
    }
    v
}

/// Addresses in the export table (GetProcAddress hands them out; no code in the image need mention them).
fn exports(img: &[u8], base: u64) -> Vec<u64> {
    let u = |o: usize| u32::from_le_bytes(img[o..o + 4].try_into().unwrap()) as usize;
    let dir = u(0x3c) + 24 + 112;
    let (d, len) = (u(dir), u(dir + 4));
    if d == 0 || d + 40 > img.len() { return Vec::new(); }
    let (n, t) = (u(d + 20), u(d + 28));
    // an address inside the export directory is the name of a function in another DLL
    (0..n).map(|i| u(t + i * 4)).filter(|&r| r != 0 && !(d..d + len).contains(&r)).map(|r| base + r as u64).collect()
}

/// Write `name`.ll; with a compiler command, compile it to `name`.o at once and drop the text (the whole game is ~10 GB of it).
/// `own_timer`: the compiler is dsllc on the device, which stops itself (--limit) and ends when this program ends.
/// `giant`: from this many bytes of text on go straight to less optimisation (0 = always try the full one first).
fn write_ll(out: &Path, name: &str, text: &str, cc: &str, own_timer: bool, giant: usize) {
    let ll = out.join(format!("{name}.ll"));
    std::fs::write(&ll, text).unwrap();
    if cc.is_empty() { return; }
    // a few giant functions make -O2 crawl: give up after a while and take less optimisation for that file
    let tries: &[(&str, Option<&str>)] = if name.starts_with("big_") { &[("1500", Some("-O1"))] } else { &[("300", None), ("1200", Some("-O1"))] };
    for &(limit, extra) in tries {
        if giant > 0 && text.len() > giant && extra.is_none() { continue; }
        let t = std::time::Instant::now();
        let mut cmd = if own_timer {
            let mut c = std::process::Command::new(cc.split_whitespace().next().unwrap());
            c.args(cc.split_whitespace().skip(1)).arg(format!("--limit={limit}"));
            c
        } else {
            let mut c = std::process::Command::new("timeout");
            c.arg(limit).args(cc.split_whitespace());
            c
        };
        let r = cmd.args(extra).arg("-c").arg(&ll).arg("-o").arg(out.join(format!("{name}.o"))).output().unwrap();
        if r.status.success() {
            if t.elapsed().as_secs() > 60 { eprintln!("[llvm-aot] {name}: {} s {}", t.elapsed().as_secs(), extra.unwrap_or("")); }
            std::fs::remove_file(&ll).unwrap();
            return;
        }
        eprintln!("[llvm-aot] compiler failed on {name} ({}, {} s): {}", r.status, t.elapsed().as_secs(), String::from_utf8_lossy(&r.stderr).chars().take(600).collect::<String>());
    }
}

/// Reached by pointer and returning so many registers that LLVM returns them through memory.
fn by_adapter(s: &re2jit::abi::Sig) -> bool {
    s.taken && s.extra_out().count_ones() > 6
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 3 {
        eprintln!("usage: llvm_aot <exe> <out_dir> [--shards N] [--jobs N] [--tso N] [--every N] [--only VAs] [--dry]");
        std::process::exit(2);
    }
    let out = PathBuf::from(&args[2]);
    let (mut shards, mut jobs, mut tso, mut every, mut only, mut dry, mut native, mut pick) = (256usize, 8usize, 3u32, 1usize, Vec::new(), false, false, 1usize);
    let mut cc = String::new();
    let mut dump: Vec<u64> = Vec::new();
    let mut redo: Vec<usize> = Vec::new();
    let mut redo_va: Vec<u64> = Vec::new();
    let (mut resume, mut giant) = (false, 0usize);
    let mut base = MAIN_BASE;
    let mut i = 3;
    while i < args.len() {
        let val = args.get(i + 1).cloned().unwrap_or_default();
        match args[i].as_str() {
            "--shards" => shards = val.parse().unwrap(),
            "--jobs" => jobs = val.parse().unwrap(),
            "--tso" => tso = val.parse().unwrap(),
            "--pick" => pick = val.parse().unwrap(),
            "--every" => every = val.parse().unwrap(),
            "--only" => only = val.split(',').map(|x| u64::from_str_radix(x.trim_start_matches("0x"), 16).unwrap()).collect::<Vec<u64>>(),
            "--native" => { native = true; i += 1; continue; }
            "--cc" => cc = val,
            // print the signature and the LLVM text of single functions, and stop
            "--dump" => dump = val.split(',').map(|x| u64::from_str_radix(x.trim_start_matches("0x"), 16).unwrap()).collect(),
            // files to make again; everything else is taken as already built the same way
            "--redo" => redo = val.split(',').map(|x| x.parse().unwrap()).collect(),
            "--redo-va" => redo_va = val.split(',').map(|x| u64::from_str_radix(x.trim_start_matches("0x"), 16).unwrap()).collect(),
            // where the runtime loads the image (modules.c)
            "--base" => base = u64::from_str_radix(val.trim_start_matches("0x"), 16).unwrap(),
            // on the device: dsllc as the compiler, and pieces a stopped run finished are kept
            "--resume" => { resume = true; i += 1; continue; }
            "--giant" => giant = val.parse::<usize>().unwrap() << 20,
            "--dry" => { dry = true; i += 1; continue; }
            o => { eprintln!("unknown argument {o}"); std::process::exit(2); }
        }
        i += 2;
    }
    #[cfg(target_os = "android")]
    if resume { unsafe { libc::prctl(libc::PR_SET_PDEATHSIG, libc::SIGKILL); } }
    let (mut img, sha, entry) = map_pe64(Path::new(&args[1]), base).unwrap_or_else(|e| { eprintln!("{e}"); std::process::exit(1) });
    patch_image(&mut img);
    let pe = unsafe { MappedPe::from_memory(base, img.as_ptr(), img.len()) };
    let mut set: BTreeSet<u64> = pe.pdata.iter().map(|p| p.0).filter(|&lo| pe.contains_code(lo) && !pe.chain_root.contains_key(&lo)).collect();
    if entry != 0 && pe.contains_code(entry) { set.insert(entry); }
    let exported: Vec<u64> = exports(&img, base).into_iter().filter(|&v| pe.contains_code(v)).collect();
    set.extend(exported.iter().filter(|v| !pe.chain_root.contains_key(v)));
    let refs = data_refs(&pe);
    // Functions without .pdata (leaves, and here a third of the game): call targets, and addresses taken by `lea` or
    // held in the relocation table when the code before them ends (padding).
    let begins = |va: u64| va == pe.code_lo || pe.contains_code(va - 1) && !set_covers(&pe, va) && pe.slice_from(va - 1, 1).is_some_and(|b| b[0] == 0xcc || pe.pdata.len() < 100);
    // the same for `lea`, which may also name a table in the code: only right behind a `ret` or a tail jump
    // or where a .pdata function ends (its switch tables are part of it).
    let ends: std::collections::HashSet<u64> = pe.pdata.iter().map(|p| p.1).collect();
    let packed = |va: u64| pe.contains_code(va) && !set_covers(&pe, va) && va >= pe.code_lo + 6 && pe.slice_from(va - 6, 6)
        .is_some_and(|b| ends.contains(&va) || b[5] == 0xc3 || b[1] == 0xe9 && { let t = va.wrapping_add_signed(i32::from_le_bytes([b[2], b[3], b[4], b[5]]) as i64); pe.contains_code(t) } || b[0] == 0xff && b[1] == 0x25);
    // Hand-written code (video, audio and crypto libraries) has other padding or none. What `lea` names there is code unless
    // it starts like a switch table (two short distances) or does not decode. A constant taken for code is only never called.
    let loose = |va: u64| pe.contains_code(va) && !set_covers(&pe, va) && pe.slice_from(va, 8).is_some_and(|b| {
        let near = |k: usize| i32::from_le_bytes(b[k..k + 4].try_into().unwrap()).unsigned_abs() < 0x40000;
        !(near(0) && near(4))
    }) && decode_function_as(&pe, va, 0, Some(Whole { starts: &BTreeSet::new(), refs: &refs })).is_ok_and(|d| {
        use iced_x86::{FlowControl as F, Mnemonic as M};
        // every path comes to an end inside the code, and nothing on it is an instruction programs do not use
        d.instructions.values().all(|i| {
            let odd = matches!(i.mnemonic(), M::In | M::Out | M::Insb | M::Insd | M::Outsb | M::Outsd | M::Hlt | M::Cli | M::Sti | M::Iretd | M::Iretq | M::Retf | M::Int1 | M::Into | M::Fcom);
            !odd && (matches!(i.flow_control(), F::Return | F::UnconditionalBranch | F::IndirectBranch | F::Exception | F::Interrupt)
                || d.instructions.contains_key(&i.next_ip()))
        })
    });
    if only.is_empty() {
        let n0 = set.len();
        let mut todo: Vec<u64> = set.iter().copied().collect();
        // The relocation table holds whole addresses, so code it names that belongs to no .pdata function is one of its own,
        // also with no padding before it: adjustor thunks and initializers sit back to back (2530 in Expedition 33).
        let first: Vec<u64> = reloc_targets(&img).into_iter().filter(|&v| begins(v) || pe.contains_code(v) && !set_covers(&pe, v)).collect();
        for v in first { if set.insert(v) { todo.push(v); } }
        while !todo.is_empty() {
            let chunk = todo.len().div_ceil(jobs);
            let found: Vec<BTreeSet<u64>> = std::thread::scope(|s| {
                let hs: Vec<_> = todo.chunks(chunk).map(|c| { let (pe, set, begins, packed, loose, refs) = (&pe, &set, &begins, &packed, &loose, &refs); s.spawn(move || {
                    use iced_x86::{FlowControl, Mnemonic, OpKind};
                    let mut o = BTreeSet::new();
                    for &va in c {
                        let Ok(d) = decode_function_as(pe, va, 0, Some(Whole { starts: set, refs })) else { continue };
                        for ins in d.instructions.values() {
                            if ins.op0_kind() == OpKind::NearBranch64 {
                                let t = ins.near_branch_target();
                                if d.instructions.contains_key(&t) { continue; }
                                if ins.flow_control() == FlowControl::Call && pe.contains_code(t) && !set_covers(pe, t) || begins(t) { o.insert(t); }
                            } else if ins.mnemonic() == Mnemonic::Lea && ins.is_ip_rel_memory_operand() && (begins(ins.ip_rel_memory_address()) || packed(ins.ip_rel_memory_address()) || !d.instructions.contains_key(&ins.ip_rel_memory_address()) && !set.contains(&ins.ip_rel_memory_address()) && loose(ins.ip_rel_memory_address())) {
                                o.insert(ins.ip_rel_memory_address());
                            }
                        }
                    }
                    o
                }) }).collect();
                hs.into_iter().map(|h| h.join().unwrap()).collect()
            });
            todo = found.into_iter().flatten().filter(|&v| set.insert(v)).collect();
        }
        eprintln!("[llvm-aot] functions with .pdata {n0}, without {}", set.len() - n0);
    }
    if std::env::var("LEAS").is_ok() {
        // addresses in the code that some `lea` names and that nobody took for a function: they should all be tables
        let mut odd: BTreeMap<u64, u64> = BTreeMap::new();
        let mut inside: std::collections::HashSet<u64> = Default::default();
        for &va in &set {
            let Ok(d) = decode_function_as(&pe, va, 0, Some(Whole { starts: &set, refs: &refs })) else { continue };
            inside.extend(d.instructions.keys());
            for i in d.instructions.values() {
                if i.mnemonic() != iced_x86::Mnemonic::Lea || !i.is_ip_rel_memory_operand() { continue; }
                let t = i.ip_rel_memory_address();
                if pe.contains_code(t) && !set.contains(&t) { odd.entry(t).or_insert(i.ip()); }
            }
        }
        for (t, at) in &odd {
            let b: String = pe.slice_from(t - 6, 18).unwrap_or(&[]).iter().map(|x| format!("{x:02x}")).collect();
            eprintln!("LEA {t:x} from {at:x} pdata={} code={} {} {}", set_covers(&pe, *t), inside.contains(t), &b[..b.len().min(12)], &b[b.len().min(12)..]);
        }
        eprintln!("[llvm-aot] unexplained lea targets {}", odd.len());
        return;
    }
    let mut all: Vec<u64> = if only.is_empty() { set.into_iter().step_by(every).collect() } else { only };
    let starts: BTreeSet<u64> = all.iter().copied().collect();
    let decode = |va: u64| if native { decode_function_as(&pe, va, 0, Some(Whole { starts: &starts, refs: &refs })) } else { decode_function(&pe, va, 0) };
    let mut taken: std::collections::HashSet<u64> = Default::default();
    let mut sigs = SigMap::new();
    if native {
        let t0 = std::time::Instant::now();
        taken.extend(reloc_targets(&img).into_iter().filter(|v| starts.contains(v)));
        taken.insert(entry);
        taken.extend(exported.iter().filter(|v| starts.contains(v)));
        let mut sums: BTreeMap<u64, (Summary, usize)> = BTreeMap::new();
        let mut missing: BTreeSet<u64> = BTreeSet::new();
        let mut todo = all.clone();
        let mut bad: BTreeSet<u64> = BTreeSet::new();
        while !todo.is_empty() {
            std::thread::scope(|s| {
                let hs: Vec<_> = todo.chunks(todo.len().div_ceil(jobs)).map(|c| { let (starts, pe, refs) = (&starts, &pe, &refs); s.spawn(move || {
                    let (mut r, mut lea, mut bad) = (Vec::new(), Vec::new(), Vec::new());
                    for &va in c {
                        let Ok(d) = decode_function_as(pe, va, 0, Some(Whole { starts, refs })) else { bad.push(va); continue };
                        for i in d.instructions.values() {
                            if i.mnemonic() == iced_x86::Mnemonic::Lea && i.is_ip_rel_memory_operand() && starts.contains(&i.ip_rel_memory_address()) { lea.push(i.ip_rel_memory_address()); }
                        }
                        let e = d.block_starts.iter().filter(|s| d.instructions.contains_key(s)).position(|&s| s == va).unwrap();
                        r.push((va, (summarize(&d), e)));
                    }
                    (r, lea, bad)
                }) }).collect();
                for h in hs { let (r, l, b) = h.join().unwrap(); sums.extend(r); taken.extend(l); bad.extend(b); }
            });
            missing = sums.values().flat_map(|(s, _)| s.calls.iter().copied()).filter(|c| !sums.contains_key(c) && !bad.contains(c)).collect();
            todo = missing.iter().copied().collect();
        }
        let funcs: BTreeSet<u64> = starts.iter().copied().filter(|v| !pe.chain_root.contains_key(v)).collect();
        all = sums.keys().copied().collect();
        eprintln!("[llvm-aot] targets that are not code: {} (first {:x?})", bad.len(), bad.iter().take(6).collect::<Vec<_>>());
        let (sg, notes) = analyse(&sums, &taken, &funcs, jobs);
        sigs = sg;
        for n in notes { eprintln!("[llvm-aot] {n}"); }
        if std::env::var("AFTER").is_ok() {
            // functions that read one of these registers after a call through a pointer, with the code between
            use iced_x86::{FlowControl as F, OpAccess as A, Register as R};
            let (mut seen, mut f) = (0, iced_x86::InstructionInfoFactory::new());
            for &va in all.iter().step_by(37) {
                let Ok(d) = decode(va) else { continue };
                'c: for (pc, i) in &d.instructions {
                    if i.flow_control() != F::IndirectCall { continue; }
                    let mut dead = vec![R::RDX, R::R8, R::R9, R::RCX];
                    let mut p = i.next_ip();
                    let mut t = Vec::new();
                    for _ in 0..12 {
                        let Some(n) = d.instructions.get(&p) else { break };
                        t.push(n.to_string());
                        for u in f.info(n).used_registers() {
                            let r = u.register().full_register();
                            if !dead.contains(&r) { continue; }
                            if matches!(u.access(), A::Read | A::ReadWrite | A::CondRead | A::ReadCondWrite) {
                                seen += 1;
                                if seen <= 40 { eprintln!("AFTER {va:x} call {pc:x} {r:?}: {}", t.join(" ; ")); }
                                continue 'c;
                            }
                        }
                        for u in f.info(n).used_registers() { if u.access() == A::Write { let r = u.register().full_register(); dead.retain(|x| *x != r); } }
                        if n.flow_control() != F::Next { break; }
                        p = n.next_ip();
                    }
                }
            }
            eprintln!("AFTER total {seen}");
        }
        if std::env::var("JUMPS").is_ok() {
            let (mut n, mut none, mut loose) = (0, Vec::new(), Vec::new());
            let mut mem = Vec::new();
            for &va in &all {
                let Ok(d) = decode(va) else { continue };
                for (pc, i) in &d.instructions {
                    if i.flow_control() != iced_x86::FlowControl::IndirectBranch { continue; }
                    if i.op0_kind() != iced_x86::OpKind::Register {
                        // through memory: a real tail call has given its stack frame back just before
                        if i.is_ip_rel_memory_operand() { continue; }
                        mem.push((va, *pc, re2jit::decoder::spilled_jump(i), d.switches.get(pc).map_or(0, |x| x.1.len())));
                        continue;
                    }
                    n += 1;
                    match d.switches.get(pc) { None => none.push((va, *pc)), Some((false, _)) => loose.push((va, *pc)), _ => {} }
                }
            }
            eprintln!("[llvm-aot] register jumps {n}, without a table {}, loose {}", none.len(), loose.len());
            eprintln!("[llvm-aot] memory jumps {}, through the stack {}", mem.len(), mem.iter().filter(|m| m.2).count());
            for (a, b, st, t) in &mem {
                let d = decode(*a).unwrap();
                let p: Vec<String> = d.instructions.range(..=b).rev().take(7).map(|(_, i)| i.to_string()).collect();
                eprintln!("JMEM {a:x} {b:x} stack={st} targets={t} | {}", p.into_iter().rev().collect::<Vec<_>>().join(" ; "));
            }
            // A jump out of a function with stack still in use is a switch table nobody recognised, not a tail call:
            // follow the stack level through every function.
            let (mut open, mut unknown, mut seen) = (0, 0, 0);
            for &va in &all {
                use iced_x86::{FlowControl as F, Mnemonic as M, OpKind, Register as R};
                let Ok(d) = decode(va) else { continue };
                if !d.instructions.values().any(|i| i.flow_control() == F::IndirectBranch) { continue; }
                let mut at: BTreeMap<u64, Option<i64>> = BTreeMap::from([(va, Some(0))]);
                let mut todo = vec![va];
                while let Some(pc) = todo.pop() {
                    let Some(i) = d.instructions.get(&pc) else { continue };
                    let mut lvl = at[&pc];
                    let near = matches!(i.op0_kind(), OpKind::NearBranch64 | OpKind::NearBranch32 | OpKind::NearBranch16);
                    if i.is_stack_instruction() && !matches!(i.flow_control(), F::Call | F::IndirectCall) {
                        lvl = lvl.map(|l| l + i.stack_pointer_increment() as i64);
                    } else if i.op_count() > 0 && i.op0_kind() == OpKind::Register && i.op0_register() == R::RSP && !matches!(i.mnemonic(), M::Cmp | M::Test) {
                        let imm = i.op_count() == 2 && i.op1_kind() != OpKind::Register && i.op1_kind() != OpKind::Memory;
                        lvl = match i.mnemonic() {
                            M::Sub if imm => lvl.map(|l| l - i.immediate(1) as i64),
                            M::Add if imm => lvl.map(|l| l + i.immediate(1) as i64),
                            M::Lea if i.memory_base() == R::RSP && i.memory_index() == R::None => lvl.map(|l| l + i.memory_displacement64() as i64),
                            _ => None,
                        };
                    }
                    let mut next = Vec::new();
                    match i.flow_control() {
                        F::UnconditionalBranch if near => next.push(i.near_branch_target()),
                        F::ConditionalBranch => next.extend([i.near_branch_target(), i.next_ip()]),
                        F::IndirectBranch => {
                            seen += 1;
                            if let Some((_, ts)) = d.switches.get(&pc) { next.extend(ts.iter().copied()); }
                            else if lvl.is_none() { unknown += 1; eprintln!("JUNKNOWN {va:x} {pc:x} {i}"); }
                            else if lvl != Some(0) { open += 1; eprintln!("JOPEN {va:x} {pc:x} level {} {i}", lvl.unwrap()); }
                        }
                        F::Return | F::Exception | F::Interrupt => {}
                        _ => next.push(i.next_ip()),
                    }
                    for n in next { if !at.contains_key(&n) { at.insert(n, lvl); todo.push(n); } }
                }
            }
            eprintln!("[llvm-aot] indirect jumps followed {seen}: leaving with stack in use {open}, level unknown {unknown}");
            for (k, l) in [("JNONE", &none), ("JLOOSE", &loose)] {
                for (a, b) in l {
                    let d = decode(*a).unwrap();
                    let p: Vec<String> = d.instructions.range(..=b).rev().take(9).map(|(_, i)| i.to_string()).collect();
                    eprintln!("{k} {a:x} {b:x} | {}", p.into_iter().rev().collect::<Vec<_>>().join(" ; "));
                }
            }
        }
        if std::env::var("BIG").is_ok() {
            let mut b: Vec<(usize, u64, u64, u64)> = all.iter().filter_map(|&va| decode(va).ok().map(|d| (d.instructions.len(), va, *d.instructions.keys().min().unwrap(), *d.instructions.keys().max().unwrap()))).collect();
            b.sort_by(|a, b| b.cmp(a));
            let below: usize = b.iter().filter(|x| x.2 < x.1).map(|x| x.0).sum();
            eprintln!("[llvm-aot] instructions {} ; in functions reaching below their start {below} ({} of them)", b.iter().map(|x| x.0).sum::<usize>(), b.iter().filter(|x| x.2 < x.1).count());
            for x in b.iter().take(400) { eprintln!("BIG {} {:x} {:x}..{:x} pdata={} taken={}", x.0, x.1, x.2, x.3, set_covers(&pe, x.1), taken.contains(&x.1)); }
        }
        if std::env::var("STATS").is_ok_and(|v| !v.is_empty()) { return; }
        eprintln!("[llvm-aot] analysis took {:.1} s", t0.elapsed().as_secs_f32());
    }
    if !dump.is_empty() {
        let isa = aarch64_android_isa_with_caps(7);
        let mut m = Module::new(Target::Aarch64);
        m.code_lo = pe.code_lo & !15;
        m.code_slots = (pe.code_hi - m.code_lo).div_ceil(16);
        for va in dump {
            eprintln!("{va:x}: in {:x} out {:x} clob {:x} taken {} func {}", sigs[&va].inp, sigs[&va].out, sigs[&va].clob, sigs[&va].taken, sigs[&va].func);
            let ctx = build_clif_as(&decode(va).unwrap(), 0, true, isa.as_ref(), tso, Some(&NativeAbi { sigs: &sigs, sig: sigs[&va] })).unwrap();
            m.add(&ctx.func, &format!("f_{va:x}")).unwrap();
        }
        std::fs::write(out.join("dump.ll"), m.finish_shard(false)).unwrap();
        return;
    }
    let shards = shards.min(all.len()).max(1);
    let per = all.len().div_ceil(shards);
    redo.extend(redo_va.iter().filter_map(|v| all.iter().position(|x| x == v)).map(|i| i / per));
    let isa = aarch64_android_isa_with_caps(7);
    let (next, ok, insns, bytes) = (AtomicUsize::new(0), AtomicUsize::new(0), AtomicUsize::new(0), AtomicUsize::new(0));
    let finished = AtomicUsize::new(0);
    // biggest first: a few pieces take minutes, the others can go on beside them
    let size = |n: usize| (all.get((n + 1) * per).copied().unwrap_or(pe.code_hi) - all[n * per]) as usize;
    let mut order: Vec<usize> = (0..all.len().div_ceil(per)).filter(|n| n % pick == 0).collect();
    order.sort_by_key(|&n| std::cmp::Reverse(size(n)));
    let total: usize = order.iter().filter(|n| redo.is_empty() || redo.contains(n)).map(|&n| size(n)).sum();
    let step = |n: usize| eprintln!("[llvm-aot] progress {}/{total}", finished.fetch_add(size(n), Ordering::Relaxed) + size(n));
    let census: [AtomicUsize; 32] = std::array::from_fn(|_| AtomicUsize::new(0));
    let why: Mutex<BTreeMap<String, (usize, u64)>> = Mutex::new(BTreeMap::new());
    let done: Mutex<Vec<u64>> = Mutex::new(Vec::new());
    std::thread::scope(|s| {
        for _ in 0..jobs {
            s.spawn(|| loop {
                let Some(&n) = order.get(next.fetch_add(1, Ordering::Relaxed)) else { break };
                let chunk = &all[n * per..((n + 1) * per).min(all.len())];
                let mark = out.join(format!("shard_{n:04}.done"));
                if resume && out.join(format!("shard_{n:04}.o")).exists() {
                    if let Some(vas) = std::fs::read_to_string(&mark).ok().and_then(|t| t.strip_suffix("end\n").map(|t| t.lines().map(|x| u64::from_str_radix(x, 16).unwrap()).collect::<Vec<u64>>())) {
                        done.lock().unwrap().extend(vas);
                        step(n);
                        continue;
                    }
                }
                if !redo.is_empty() && !redo.contains(&n) { done.lock().unwrap().extend(chunk); continue; }
                let mut m = Module::new(Target::Aarch64);
                if native {
                    m.code_lo = pe.code_lo & !15;
                    m.code_slots = (pe.code_hi - m.code_lo).div_ceil(16);
                    if n == 0 { m.add_native_support(); }
                }
                let mut here = Vec::new();
                for &va in chunk {
                    let r = decode(va).map_err(|e| format!("decode {e:?}")).and_then(|d| {
                        insns.fetch_add(d.instructions.len(), Ordering::Relaxed);
                        let ctx = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| build_clif_as(&d, 0, true, isa.as_ref(), tso, native.then(|| NativeAbi { sigs: &sigs, sig: sigs[&va] }).as_ref())))
                            .map_err(|_| "lifter panic".to_string())??;
                        for g in ctx.func.global_values.values() {
                            if let cranelift_codegen::ir::GlobalValueData::Symbol { name: cranelift_codegen::ir::ExternalName::User(u), .. } = g {
                                census[ctx.func.params.user_named_funcs()[*u].index as usize].fetch_add(1, Ordering::Relaxed);
                            }
                        }
                        let name = format!("{}_{va:x}", if native { 'f' } else { 'g' });
                        if let Err(e) = m.add(&ctx.func, &name) {
                            if !native || !e.starts_with("too big") { return Err(e); }
                            // a file of its own, with less optimisation
                            let mut b = Module::new(Target::Aarch64);
                            (b.code_lo, b.code_slots, b.max_lines) = (m.code_lo, m.code_slots, usize::MAX);
                            b.add(&ctx.func, &name)?;
                            b.add_entry(va, &sigs[&va]);
                            if by_adapter(&sigs[&va]) { b.add_pointer_adapter(va, &sigs[&va]); }
                            let file = format!("big_{va:x}");
                            if !dry {
                                write_ll(&out, &file, &b.finish_shard(false), &cc, resume, giant);
                                if !cc.is_empty() && !out.join(format!("{file}.o")).exists() { return Err(e); }
                            }
                            return Ok(());
                        }
                        if native {
                            m.add_entry(va, &sigs[&va]);
                            if by_adapter(&sigs[&va]) { m.add_pointer_adapter(va, &sigs[&va]); }
                        }
                        Ok(())
                    });
                    match r {
                        Ok(()) => here.push(va),
                        Err(e) => {
                            let key: String = e.split(" [").next().unwrap().split(" 0x").next().unwrap().chars().filter(|c| !c.is_ascii_digit()).take(60).collect();
                            let mut w = why.lock().unwrap();
                            let x = w.entry(key).or_insert((0, va));
                            x.0 += 1;
                        }
                    }
                }
                ok.fetch_add(here.len(), Ordering::Relaxed);
                let list: String = here.iter().map(|va| format!("{va:x}\n")).collect();
                done.lock().unwrap().extend(here);
                let text = m.finish_shard(n == 0);
                bytes.fetch_add(text.len(), Ordering::Relaxed);
                if !dry { write_ll(&out, &format!("shard_{n:04}"), &text, &cc, resume, giant); }
                if resume && out.join(format!("shard_{n:04}.o")).exists() { std::fs::write(&mark, list + "end\n").unwrap(); }
                step(n);
            });
        }
    });
    let mut v = done.into_inner().unwrap();
    v.sort_unstable();
    if !dry {
        if native && pick == 1 {
            let mut m = Module::new(Target::Aarch64);
            m.code_lo = pe.code_lo & !15;
            m.code_slots = (pe.code_hi - m.code_lo).div_ceil(16);
            let mut n = 0;
            for (va, s) in sigs.iter().filter(|x| v.binary_search(x.0).is_err()) { m.add_fallback(*va, s); n += 1; }
            write_ll(&out, "fallback", &m.finish_shard(false), &cc, resume, giant);
            eprintln!("[llvm-aot] left to the runtime: {n}");
        }
        // sorted table the loader reads: count, then { guest address, function }
        let mut t = String::from("target triple = \"aarch64-linux-android29\"\n%e = type { i64, ptr }\n");
        for va in &v { t.push_str(&format!("declare hidden i32 @g_{va:x}(ptr)\n")); }
        t.push_str(&format!("@re2_aot_count = constant i64 {}, align 8\n@re2_aot_id = constant [17 x i8] c\"{sha}\\00\", align 1\n@re2_aot_base = constant i64 {base}, align 8\n@re2_aot_table = constant [{} x %e] [\n", v.len(), v.len()));
        for (k, va) in v.iter().enumerate() {
            t.push_str(&format!("  %e {{ i64 {va}, ptr @g_{va:x} }}{}\n", if k + 1 == v.len() { "" } else { "," }));
        }
        t.push_str("], align 8\n");
        if native {
            // Functions a pointer call may enter directly: { 16-byte slot, function }. The call passes the address it wants
            // last; where a slot holds the start of more than one function, a small check picks the right one.
            let lo = pe.code_lo & !15;
            let mut slots: BTreeMap<u64, (Vec<u64>, usize)> = BTreeMap::new();
            for &va in &all { slots.entry((va - lo) / 16).or_default().1 += 1; }
            for &va in v.iter().filter(|x| sigs[x].taken) { slots.get_mut(&((va - lo) / 16)).unwrap().0.push(va); }
            slots.retain(|_, x| !x.0.is_empty());
            let nm = |va: u64| format!("{}_{va:x}", if by_adapter(&sigs[&va]) { 'p' } else { 'f' });
            let ps = "ptr %c, i64 %a, i64 %b, i64 %d, i64 %e, i64 %f, <16 x i8> %w, <16 x i8> %x, <16 x i8> %y, <16 x i8> %z, i64 %t";
            let pt = "ptr, i64, i64, i64, i64, i64, <16 x i8>, <16 x i8>, <16 x i8>, <16 x i8>, i64";
            let rt = "{ i64, <16 x i8> }";
            t.push_str(&format!("declare hidden {rt} @re2_slow({pt})\n@re2_code = external hidden global i32\n@re2_ptr_anchor = constant [2 x ptr] [ptr @re2_slow, ptr @re2_code]\n@re2_ptr_count = constant i64 {}, align 8\n", slots.len()));
            let (mut rows, mut shared) = (Vec::new(), 0);
            for (k, (vas, n)) in &slots {
                for &va in vas { t.push_str(&format!("declare hidden {rt} @{}({pt})\n", nm(va))); }
                if *n == 1 { rows.push(format!("  %e {{ i64 {k}, ptr @{} }}", nm(vas[0]))); continue; }
                shared += 1;
                t.push_str(&format!("define hidden {rt} @x_{k:x}({ps}) {{\n  switch i64 %t, label %no [ {} ]\n", vas.iter().enumerate().map(|(i, va)| format!("i64 {va}, label %c{i}")).collect::<Vec<_>>().join(" ")));
                for (i, &va) in vas.iter().enumerate() { t.push_str(&format!("c{i}:\n  %r{i} = musttail call {rt} @{}({ps})\n  ret {rt} %r{i}\n", nm(va))); }
                t.push_str(&format!("no:\n  %rn = musttail call {rt} @re2_slow({ps})\n  ret {rt} %rn\n}}\n"));
                rows.push(format!("  %e {{ i64 {k}, ptr @x_{k:x} }}"));
            }
            t.push_str(&format!("@re2_ptr_table = constant [{} x %e] [\n{}\n], align 8\n", rows.len(), rows.join(",\n")));
            eprintln!("[llvm-aot] pointer table: {} slots, {shared} shared by several functions", rows.len());
        }
        write_ll(&out, "table", &t, &cc, resume, 0);
    }
    eprintln!("[llvm-aot] functions {} converted {} x86 instructions {} IR {} MB", all.len(), ok.into_inner(), insns.into_inner(), bytes.into_inner() >> 20);
    eprintln!("[llvm-aot] functions using each helper: {:?}", census.iter().enumerate().map(|(i, n)| (i, n.load(Ordering::Relaxed))).filter(|x| x.1 > 0).collect::<Vec<_>>());
    for (k, (n, va)) in why.into_inner().unwrap() { eprintln!("  {n:>7} {k} (first 0x{va:x})"); }
}
