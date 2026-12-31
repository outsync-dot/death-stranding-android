//! Clean-room `libre2jit.a` entrypoint: on-device x86-64 -> ARM64/x86-64 Cranelift JIT
//! for multi-module Win64 PE images (zero copyrighted game bytes).

pub mod arena;
pub mod cache;
pub mod cpu;
pub mod decoder;
pub mod abi;
pub mod llvm;
pub mod lower;
pub mod lower_ext;
pub mod lower_vex;
pub mod memory;
pub mod sha256;

use crate::arena::{CodeTable, WxArena};
use crate::cache::{DiskCache, FLAG_EH};
use crate::cpu::*;
use crate::decoder::MappedPe;
use core::ffi::{c_char, c_void, CStr};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Mutex, OnceLock, RwLock};

struct JitEngine {
    images: RwLock<Vec<MappedPe>>,
    nt_table: CodeTable,
    arena: WxArena,
    compile_lock: Mutex<()>,
    cache: RwLock<Option<DiskCache>>,
    compiled_count: AtomicU64,
    cache_loaded_count: AtomicU64,
}

impl JitEngine {
    fn new() -> Self {
        Self {
            images: RwLock::new(Vec::new()),
            nt_table: CodeTable::new(),
            arena: WxArena::new(),
            compile_lock: Mutex::new(()),
            cache: RwLock::new(None),
            compiled_count: AtomicU64::new(0),
            cache_loaded_count: AtomicU64::new(0),
        }
    }

    #[inline(always)]
    pub(crate) fn nt_fast_lookup(&self, target: u64) -> Option<(SeNtFn64, bool)> {
        if let Some(hit) = self.nt_table.get_tagged(target) {
            return Some(hit);
        }
        self.find_or_compile(target)
    }

    fn find_or_compile(&self, target: u64) -> Option<(SeNtFn64, bool)> {
        if let Some(hit) = self.nt_table.get_tagged(target) {
            return Some(hit);
        }

        let _guard = self.compile_lock.lock().unwrap();
        if let Some(hit) = self.nt_table.get_tagged(target) {
            return Some(hit);
        }

        // Translated ahead of time: read it from the bundle on first use.
        if let Ok(cache_guard) = self.cache.read() {
            if let Some(lz) = cache_guard.as_ref().and_then(|dc| dc.aot.as_ref()) {
                if let Some((code, has_eh)) = lz.load(target) {
                    if let Ok(ptr) = self.arena.emit_live(&code) {
                        let func: SeNtFn64 = unsafe { core::mem::transmute(ptr) };
                        self.nt_table.insert_tagged(target, func, has_eh);
                        let n = lz.lazy_loads.load(Ordering::Relaxed);
                        if (n & (n - 1)) == 0 && n >= 256 {
                            eprintln!("[jit] aot on-demand loads={n}");
                        }
                        return Some((func, has_eh));
                    }
                }
            }
        }

        let imgs = self.images.read().unwrap();
        let pe = imgs.iter().find(|p| p.contains_code(target))?;
        if NATIVE_ONLY.load(Ordering::Relaxed) {
            eprintln!("[aot] stop: 0x{target:x} was not recompiled, and translating while the game runs is turned off");
            unsafe { libc::abort() };
        }
        let has_eh = pe.is_eh_entry(target);

        let decoded = match decoder::decode_function(pe, target, 0) {
            Ok(d) => d,
            Err(e) => {
                eprintln!("[jit] decode_err target=0x{target:x} err={e}");
                return None;
            }
        };

        let compiled = match lower::compile_function(&decoded, 0, true) {
            Ok(c) => c,
            Err(e) => {
                eprintln!("[jit] compile_err target=0x{target:x} err={e}");
                return None;
            }
        };

        // Persist unpatched template bytes + relocs to on-device cache before patching.
        if let Ok(cache_guard) = self.cache.read() {
            if let Some(ref dc) = *cache_guard {
                let flags = if has_eh { FLAG_EH } else { 0 };
                dc.append(target, flags, &compiled);
            }
        }

        let mut patched = compiled.bytes;
        if let Err(e) = lower::patch_relocs(&mut patched, &compiled.relocs) {
            eprintln!("[jit] reloc_err target=0x{target:x} err={e}");
            return None;
        }

        // Concurrent-safe W^X emit: never toggles PROT_EXEC off any page with live code.
        let ptr = match self.arena.emit_live(&patched) {
            Ok(p) => p,
            Err(e) => {
                eprintln!("[jit] arena_err target=0x{target:x} err={e}");
                return None;
            }
        };

        let func: SeNtFn64 = unsafe { core::mem::transmute(ptr) };
        self.nt_table.insert_tagged(target, func, has_eh);
        let n = self.compiled_count.fetch_add(1, Ordering::Relaxed) + 1;
        if n <= 8 || (n & (n - 1)) == 0 {
            eprintln!(
                "[jit] compiled count={n} target=0x{target:x} insns={} bytes={} eh={}",
                decoded.instructions.len(),
                patched.len(),
                has_eh as u8
            );
        }
        Some((func, has_eh))
    }
}

static ENGINE: OnceLock<JitEngine> = OnceLock::new();

fn engine() -> &'static JitEngine {
    ENGINE.get_or_init(JitEngine::new)
}

#[inline(always)]
pub(crate) fn nt_fast_lookup_global(entry: u64) -> Option<(SeNtFn64, bool)> {
    engine().nt_fast_lookup(entry)
}

// ============================================================================
// Clean-room C ABI (`runtime/src/w64_jit.h`)
// ============================================================================

#[no_mangle]
pub unsafe extern "C" fn w64_jit_lookup_host_pc(host_pc: usize, off_out: *mut usize) -> u64 {
    if let Some(eng) = ENGINE.get() {
        let (va, off) = eng.nt_table.lookup_host_pc(host_pc);
        if !off_out.is_null() {
            *off_out = off;
        }
        return va;
    }
    0
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_set_eh_hook(eh_call_fn: *mut c_void) {
    memory::EH_CALL_HOOK.store(eh_call_fn, Ordering::Release);
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_set_trap_hook(trap_fn: *mut c_void) {
    memory::TRAP_HOOK.store(trap_fn, Ordering::Release);
}

fn code_id(pe_slice: &[u8]) -> String {
    /* Hash the first executable (.text) section only so runtime IAT patching with
     * host ASLR data-import addresses never invalidates the persistent disk cache. */
    let mut hash_slice = pe_slice;
    if pe_slice.len() >= 0x40 {
        let pe_off = u32::from_le_bytes([pe_slice[0x3c], pe_slice[0x3d], pe_slice[0x3e], pe_slice[0x3f]]) as usize;
        if pe_off + 24 <= pe_slice.len() {
            let nsecs = u16::from_le_bytes([pe_slice[pe_off + 6], pe_slice[pe_off + 7]]) as usize;
            let opt_sz = u16::from_le_bytes([pe_slice[pe_off + 20], pe_slice[pe_off + 21]]) as usize;
            let sec_base = pe_off + 24 + opt_sz;
            for i in 0..nsecs {
                let so = sec_base + i * 40;
                if so + 40 > pe_slice.len() { break; }
                let ch = u32::from_le_bytes([pe_slice[so + 36], pe_slice[so + 37], pe_slice[so + 38], pe_slice[so + 39]]);
                if (ch & 0x2000_0000) != 0 {
                    let vs = u32::from_le_bytes([pe_slice[so + 8], pe_slice[so + 9], pe_slice[so + 10], pe_slice[so + 11]]) as usize;
                    let va = u32::from_le_bytes([pe_slice[so + 12], pe_slice[so + 13], pe_slice[so + 14], pe_slice[so + 15]]) as usize;
                    let end = va.saturating_add(vs).min(pe_slice.len());
                    if end > va {
                        hash_slice = &pe_slice[va..end];
                        break;
                    }
                }
            }
        }
    }
    sha256::sha256_hex_prefix(hash_slice, 8)
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_init(
    image_base: u64,
    image_bytes: *const u8,
    image_size: usize,
    cache_dir: *const c_char,
) -> i32 {
    if image_bytes.is_null() || image_size == 0 {
        return -1;
    }
    let eng = engine();
    let pe = MappedPe::from_memory(image_base, image_bytes, image_size);
    let pe_slice = core::slice::from_raw_parts(image_bytes, image_size);
    let pe_sha16 = code_id(pe_slice);
    let _ = MAIN_SHA.set(pe_sha16.clone());

    eng.nt_table.clear();
    memory::direct_cache_clear();
    let cache_dir_str = if !cache_dir.is_null() {
        CStr::from_ptr(cache_dir).to_str().unwrap_or("")
    } else {
        ""
    };
    let (dc, loaded) = DiskCache::open_and_load(
        cache_dir_str,
        &pe_sha16,
        image_size as u64,
        &eng.arena,
        &eng.nt_table,
    );
    eng.cache_loaded_count.store(loaded as u64, Ordering::Relaxed);
    *eng.cache.write().unwrap() = dc;

    eprintln!(
        "[jit] init base=0x{:x} size=0x{:x} code=0x{:x}..0x{:x} pdata={} eh={} cached={} sha16={}",
        pe.base,
        pe.size,
        pe.code_lo,
        pe.code_hi,
        pe.pdata.len(),
        pe.eh_funcs.len(),
        loaded,
        pe_sha16
    );
    let mut imgs = eng.images.write().unwrap();
    imgs.clear();
    imgs.push(pe);
    0
}

/// Recompiled code hit something it cannot return from (trap, unsupported instruction, runtime error).
unsafe extern "C" fn native_stop(c: *mut SeCpu, rc: i32) {
    eprintln!("[aot] stop rc={rc} rip=0x{:x} error={}", (*c).rip, (*c).error);
    libc::abort();
}

static NATIVE_ONLY: core::sync::atomic::AtomicBool = core::sync::atomic::AtomicBool::new(false);

/// Only recompiled code from now on: anything it does not hold stops the game with a message.
#[no_mangle]
pub extern "C" fn w64_jit_native_only() {
    NATIVE_ONLY.store(true, Ordering::Relaxed);
}

static MAIN_SHA: std::sync::OnceLock<String> = std::sync::OnceLock::new();

/// Load a library of ahead-of-time recompiled functions (bin/llvm_aot.rs + clang). Returns how many it registered,
/// or a negative number. Call after w64_jit_init.
#[no_mangle]
pub unsafe extern "C" fn w64_jit_load_aot(path: *const c_char) -> i32 {
    let h = libc::dlopen(path, libc::RTLD_NOW | libc::RTLD_LOCAL);
    if h.is_null() {
        return -1;
    }
    let sym = |n: &CStr| libc::dlsym(h, n.as_ptr());
    let (tab, cnt, helpers) = (sym(c"re2_aot_table") as *const (u64, usize), sym(c"re2_aot_count") as *const u64, sym(c"re2_helpers") as *mut u64);
    if tab.is_null() || cnt.is_null() || helpers.is_null() {
        return -2;
    }
    // built from this very executable?
    let id = sym(c"re2_aot_id") as *const c_char;
    // (libraries for the game's DLLs say where the DLL was loaded)
    let at = sym(c"re2_aot_base") as *const u64;
    let want = {
        let imgs = engine().images.read().unwrap();
        match imgs.iter().position(|p| !at.is_null() && p.base == *at) {
            Some(0) => MAIN_SHA.get().cloned().unwrap_or_default(),
            Some(i) => code_id(core::slice::from_raw_parts(imgs[i].bytes, imgs[i].size)),
            None if at.is_null() => MAIN_SHA.get().cloned().unwrap_or_default(),
            None => return -4,
        }
    };
    if id.is_null() || want.is_empty() || CStr::from_ptr(id).to_bytes() != want.as_bytes() {
        return -3;
    }
    for i in 0..memory::HELPER_COUNT {
        *helpers.add(i) = memory::helper_address(i as u16).unwrap_or(0);
    }
    // functions with real ARM calls: error stop, and the table for calls through pointers
    *helpers.add(31) = native_stop as *const () as u64;
    let (anchor, pc, pt) = (sym(c"re2_ptr_anchor") as *const [usize; 2], sym(c"re2_ptr_count") as *const u64, sym(c"re2_ptr_table") as *const (u64, usize));
    if !anchor.is_null() && !pc.is_null() && !pt.is_null() {
        let [slow, code] = *anchor;
        for i in 0..*pc as usize {
            let (slot, f) = *pt.add(i);
            *(code as *mut i32).add(slot as usize) = (f as i64 - slow as i64) as i32;
        }
    }
    let eng = engine();
    for i in 0..*cnt as usize {
        let (va, f) = *tab.add(i);
        let func: SeNtFn64 = core::mem::transmute(f);
        // never "has_eh": a landing pad cannot resume in the middle of a recompiled function
        eng.nt_table.insert_tagged(va, func, false);
    }
    *cnt as i32
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_add_image(
    image_base: u64,
    image_bytes: *const u8,
    image_size: usize,
) -> i32 {
    if image_bytes.is_null() || image_size == 0 {
        return -1;
    }
    let eng = engine();
    let pe = MappedPe::from_memory(image_base, image_bytes, image_size);
    eprintln!(
        "[jit] add_image base=0x{:x} size=0x{:x} code=0x{:x}..0x{:x} pdata={} eh={}",
        pe.base,
        pe.size,
        pe.code_lo,
        pe.code_hi,
        pe.pdata.len(),
        pe.eh_funcs.len()
    );
    eng.images.write().unwrap().push(pe);
    0
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_refresh_image(
    image_base: u64,
    image_bytes: *const u8,
    image_size: usize,
) -> i32 {
    if image_bytes.is_null() || image_size == 0 {
        return -1;
    }
    let eng = engine();
    let pe = MappedPe::from_memory(image_base, image_bytes, image_size);
    eprintln!(
        "[jit] refresh_image base=0x{:x} size=0x{:x} code=0x{:x}..0x{:x} pdata={} eh={}",
        pe.base, pe.size, pe.code_lo, pe.code_hi, pe.pdata.len(), pe.eh_funcs.len()
    );
    let mut imgs = eng.images.write().unwrap();
    if let Some(slot) = imgs.iter_mut().find(|m| m.base == image_base) {
        *slot = pe;
    } else {
        imgs.push(pe);
    }
    0
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_call(c: *mut SeCpu, mut target: u64) -> i32 {
    if c.is_null() {
        return SE_TARGET;
    }
    let entry_ret = if (*c).r[4] != 0 {
        core::ptr::read_unaligned((*c).r[4] as *const u64)
    } else {
        0
    };
    let eng = engine();
    loop {
        let Some((func, has_eh)) = eng.nt_fast_lookup(target) else {
            if let Some(disp) = (*c).dispatch {
                let drc = disp(c, target);
                if drc == SE_OK && (*c).error == SE_OK && (*c).rip != entry_ret && (*c).rip != 0 && (*c).rip != target {
                    target = (*c).rip;
                    continue;
                }
                return drc;
            }
            (*c).rip = target;
            (*c).error = SE_TARGET;
            return SE_TARGET;
        };
        let rc = memory::invoke_jit(c, target, func, has_eh);
        if (*c).error == SE_OK
            && (rc == SE_TAIL_PENDING || (rc == SE_OK && (*c).rip != entry_ret && (*c).rip != 0))
        {
            target = (*c).rip;
            continue;
        }
        return rc;
    }
}

/// Direct continuation entry (skips EH push since caller's landing pad is already active).
#[no_mangle]
pub unsafe extern "C" fn w64_jit_call_raw(c: *mut SeCpu, mut target: u64) -> i32 {
    if c.is_null() {
        return SE_TARGET;
    }
    let eng = engine();
    let Some((func, _)) = eng.nt_fast_lookup(target) else {
        (*c).rip = target;
        (*c).error = SE_TARGET;
        return SE_TARGET;
    };
    let mut rc = func(c);
    while rc == SE_TAIL_PENDING && (*c).error == SE_OK {
        target = (*c).rip;
        let Some((f2, eh2)) = eng.nt_fast_lookup(target) else {
            if let Some(disp) = (*c).dispatch {
                return disp(c, target);
            }
            (*c).rip = target;
            (*c).error = SE_TARGET;
            return SE_TARGET;
        };
        rc = memory::invoke_jit(c, target, f2, eh2);
    }
    rc
}

#[no_mangle]
pub extern "C" fn w64_jit_stats(compiled_out: *mut u64, cached_out: *mut u64) {
    let eng = engine();
    if !compiled_out.is_null() {
        unsafe { *compiled_out = eng.compiled_count.load(Ordering::Relaxed); }
    }
    if !cached_out.is_null() {
        unsafe { *cached_out = eng.cache_loaded_count.load(Ordering::Relaxed); }
    }
}
