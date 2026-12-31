//! PE64 `.pdata` unwind-range parser & `iced-x86` CFG function decoder.
//! Operates directly on the user's mapped PE image in RAM (zero game bytes in repo).

use iced_x86::{Decoder, DecoderOptions, FlowControl, Instruction, OpKind, Register};
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet, VecDeque};

#[derive(Clone, Debug)]
pub struct MappedPe {
    pub base: u64,
    pub bytes: *const u8,
    pub size: usize,
    /// Sorted non-overlapping `(lo, hi)` `.pdata` RUNTIME_FUNCTION ranges (absolute VAs).
    pub pdata: Vec<(u64, u64)>,
    /// Function start VAs whose `.pdata` unwind info carries UNW_FLAG_EHANDLER or UNW_FLAG_UHANDLER.
    pub eh_funcs: HashSet<u64>,
    /// Sorted non-writable PE section `[lo, hi)` ranges (`.text`, `.rdata`, `.pdata`) — immutable at runtime.
    pub ro_ranges: Vec<(u64, u64)>,
    /// Function start -> RVA of its unwind info.
    pub unwind: HashMap<u64, u32>,
    pub code_lo: u64,
    pub code_hi: u64,
    /// MSVC splits large / hot-cold-split functions into several `.pdata` entries whose unwind info
    /// is chained (UNW_FLAG_CHAININFO) to the primary entry: piece start -> root function start.
    pub chain_root: HashMap<u64, u64>,
    /// Root function start -> every `[lo, hi)` piece of that function (root first).
    pub chain_parts: HashMap<u64, Vec<(u64, u64)>>,
}
unsafe impl Send for MappedPe {}
unsafe impl Sync for MappedPe {}

impl MappedPe {
    /// Parse PE64 headers directly from the mapped image in memory.
    pub unsafe fn from_memory(base: u64, bytes: *const u8, size: usize) -> Self {
        let mut pdata = Vec::new();
        let mut eh_funcs = HashSet::new();
        let mut unwind = HashMap::new();
        let mut chain_parent: HashMap<u64, u64> = HashMap::new();
        let mut ro_ranges = Vec::new();
        let mut code_lo = base.saturating_add(0x1000);
        let mut code_hi = base.saturating_add(size as u64);

        let slice = core::slice::from_raw_parts(bytes, size);
        if size >= 0x40 && &slice[0..2] == b"MZ" {
            let e_lfanew = u32::from_le_bytes(slice[0x3c..0x40].try_into().unwrap()) as usize;
            if e_lfanew + 24 + 240 <= size && &slice[e_lfanew..e_lfanew + 4] == b"PE\0\0" {
                let num_sec = u16::from_le_bytes(slice[e_lfanew + 6..e_lfanew + 8].try_into().unwrap()) as usize;
                let opt_size = u16::from_le_bytes(slice[e_lfanew + 20..e_lfanew + 22].try_into().unwrap()) as usize;
                let opt = e_lfanew + 24;
                let magic = u16::from_le_bytes(slice[opt..opt + 2].try_into().unwrap());
                if magic == 0x20b && opt + 112 + 32 <= size {
                    // DataDirectory[3] = Exception Directory (.pdata)
                    let dd_off = opt + 112 + 3 * 8;
                    let exc_rva = u32::from_le_bytes(slice[dd_off..dd_off + 4].try_into().unwrap()) as usize;
                    let exc_sz = u32::from_le_bytes(slice[dd_off + 4..dd_off + 8].try_into().unwrap()) as usize;
                    if exc_rva > 0 && exc_rva + exc_sz <= size {
                        let count = exc_sz / 12;
                        pdata.reserve(count);
                        for i in 0..count {
                            let off = exc_rva + i * 12;
                            let beg = u32::from_le_bytes(slice[off..off + 4].try_into().unwrap()) as u64;
                            let end = u32::from_le_bytes(slice[off + 4..off + 8].try_into().unwrap()) as u64;
                            let unw = u32::from_le_bytes(slice[off + 8..off + 12].try_into().unwrap()) as usize;
                            if beg < end && (end as usize) <= size {
                                pdata.push((base + beg, base + end));
                                unwind.insert(base + beg, unw as u32);
                                if unw > 0 && unw < size {
                                    let flags = (slice[unw] >> 3) & 0x1f;
                                    if (flags & 0x03) != 0 {
                                        eh_funcs.insert(base + beg);
                                    }
                                    if (flags & 0x04) != 0 && unw + 4 <= size {
                                        let cnt = slice[unw + 2] as usize;
                                        let po = unw + 4 + ((cnt + 1) & !1) * 2;
                                        if po + 4 <= size {
                                            let pb = u32::from_le_bytes(slice[po..po + 4].try_into().unwrap()) as u64;
                                            if pb != beg && pb != 0 { chain_parent.insert(base + beg, base + pb); }
                                        }
                                    }
                                }
                            }
                        }
                        pdata.sort_unstable_by_key(|&(lo, _)| lo);
                    }
                    // Find executable section bounds
                    let sec_off = opt + opt_size;
                    let mut min_x = u64::MAX;
                    let mut max_x = 0u64;
                    for s in 0..num_sec {
                        let o = sec_off + s * 40;
                        if o + 40 > size {
                            break;
                        }
                        let vsize = u32::from_le_bytes(slice[o + 8..o + 12].try_into().unwrap()) as u64;
                        let rva = u32::from_le_bytes(slice[o + 12..o + 16].try_into().unwrap()) as u64;
                        let raw_sz = u32::from_le_bytes(slice[o + 16..o + 20].try_into().unwrap()) as u64;
                        let chars = u32::from_le_bytes(slice[o + 36..o + 40].try_into().unwrap());
                        let span = if vsize > 0 { vsize } else { raw_sz };
                        if (chars & 0x2000_0000) != 0 {
                            min_x = min_x.min(base + rva);
                            max_x = max_x.max(base + rva + span);
                        }
                        // IMAGE_SCN_MEM_WRITE = 0x8000_0000: non-writable sections (.text/.rdata/.pdata)
                        // never change concurrently during execution and need no ARM64 TSO barriers.
                        // Skip zero-raw-size sections (e.g. packed PEs unpacked in RAM by DllMain).
                        if (chars & 0x8000_0000) == 0 && span > 0 && raw_sz > 0 {
                            let lo = base + rva;
                            let hi = (base + rva + span).min(base + size as u64);
                            if lo < hi {
                                ro_ranges.push((lo, hi));
                            }
                        }
                    }
                    ro_ranges.sort_unstable_by_key(|&(lo, _)| lo);
                    if min_x < max_x {
                        code_lo = min_x;
                        code_hi = max_x;
                    }
                }
            }
        }

        let mut chain_root: HashMap<u64, u64> = HashMap::new();
        let mut chain_parts: HashMap<u64, Vec<(u64, u64)>> = HashMap::new();
        {
            let range_of = |va: u64| -> Option<(u64, u64)> {
                let i = pdata.partition_point(|&(lo, _)| lo <= va);
                if i == 0 { return None; }
                let (lo, hi) = pdata[i - 1];
                if va >= lo && va < hi { Some((lo, hi)) } else { None }
            };
            for (&piece, _) in &chain_parent {
                let mut r = piece;
                let mut guard = 0;
                while let Some(&p) = chain_parent.get(&r) { r = p; guard += 1; if guard > 16 { break; } }
                if guard > 16 || r == piece { continue; }
                let (Some(rr), Some(pr)) = (range_of(r), range_of(piece)) else { continue };
                if rr.0 != r || pr.0 != piece { continue; }
                chain_root.insert(piece, r);
                chain_parts.entry(r).or_insert_with(|| vec![rr]).push(pr);
            }
            for v in chain_parts.values_mut() { v[1..].sort_unstable(); }
        }

        Self {
            base,
            bytes,
            size,
            chain_root,
            chain_parts,
            pdata,
            eh_funcs,
            ro_ranges,
            unwind,
            code_lo,
            code_hi,
        }
    }

    #[inline]
    pub fn contains_code(&self, va: u64) -> bool {
        va >= self.code_lo && va < self.code_hi
    }

    #[inline]
    pub fn is_eh_entry(&self, va: u64) -> bool {
        self.eh_funcs.contains(&va)
    }

    /// Return the `.pdata` `[lo, hi)` span containing `va`, if any.
    pub fn pdata_range_for(&self, va: u64) -> Option<(u64, u64)> {
        let idx = self.pdata.partition_point(|&(lo, _)| lo <= va);
        if idx == 0 {
            return None;
        }
        let (lo, hi) = self.pdata[idx - 1];
        if va >= lo && va < hi {
            Some((lo, hi))
        } else {
            None
        }
    }

    #[inline]
    pub fn slice_from(&self, va: u64, max_len: usize) -> Option<&[u8]> {
        if va < self.base {
            return None;
        }
        let off = (va - self.base) as usize;
        if off >= self.size {
            return None;
        }
        let avail = (self.size - off).min(max_len);
        Some(unsafe { core::slice::from_raw_parts(self.bytes.add(off), avail) })
    }
}

#[derive(Debug)]
pub struct DecodedFunction {
    pub entry: u64,
    pub bound_lo: u64,
    pub bound_hi: u64,
    pub instructions: BTreeMap<u64, Instruction>,
    /// Basic-block entry PCs (entry + all internal branch targets + post-branch fallthroughs).
    pub block_starts: BTreeSet<u64>,
    /// Non-writable PE section `[lo, hi)` ranges from the owning image.
    pub ro_ranges: Vec<(u64, u64)>,
    /// Direct-call targets that are short straight-line leaf functions (see `inline_leaf`): the
    /// lowerer emits their instructions at the call site instead of calling.
    pub inline_calls: BTreeMap<u64, Vec<Instruction>>,
    /// Direct-call targets with a known shape the lowerer handles specially: `(kind, va)`.
    /// kind 1 = MSVC `__security_check_cookie` (va = cookie global), kind 2 = import thunk
    /// `jmp [rip+X]` (va = IAT slot X).
    pub special_calls: BTreeMap<u64, (u8, u64)>,
    /// Whole-function decoding only (`Whole`): indirect jump pc -> (surely a switch, its targets).
    pub switches: BTreeMap<u64, (bool, Vec<u64>)>,
    /// Whole-function decoding only: prologue instructions that only save a callee-saved register.
    pub saves: BTreeMap<u64, u8>,
}

/// Decode for the ahead-of-time recompiler: no size limit, switch tables followed, prologue saves marked,
/// and a function without .pdata ends where the next known function starts.
pub struct Whole<'a> {
    pub starts: &'a BTreeSet<u64>,
    /// Read-only data the code refers to: a switch table ends where the next referenced thing begins.
    pub refs: &'a BTreeSet<u64>,
}

/// Every read-only address some `lea r64, [rip+x]` in the code names (found in the raw bytes, so no function has to be
/// decoded first; a stray match cannot hurt unless it points into the middle of a switch table).
pub fn data_refs(pe: &MappedPe) -> BTreeSet<u64> {
    let mut o = BTreeSet::new();
    let Some(b) = pe.slice_from(pe.code_lo, (pe.code_hi - pe.code_lo) as usize) else { return o };
    for i in 0..b.len().saturating_sub(7) {
        if (b[i] == 0x48 || b[i] == 0x4c) && b[i + 1] == 0x8d && b[i + 2] & 0xc7 == 5 {
            let t = (pe.code_lo + i as u64 + 7).wrapping_add(i32::from_le_bytes(b[i + 3..i + 7].try_into().unwrap()) as i64 as u64);
            if pe.ro_ranges.iter().any(|&(lo, hi)| t >= lo && t < hi) { o.insert(t); }
        }
    }
    o
}

/// Targets of the switch table at `t` (32-bit offsets from `rel`), as long as they stay inside the function.
fn table_targets(pe: &MappedPe, t: u64, rel: u64, end: u64, in_bounds: &dyn Fn(u64) -> bool) -> Vec<u64> {
    let mut v = Vec::new();
    for i in 0..4096u64 {
        if t + i * 4 >= end { break; }
        let Some(b) = pe.slice_from(t + i * 4, 4) else { break };
        if b.len() < 4 { break; }
        let d = i32::from_le_bytes(b.try_into().unwrap());
        // cases the compiler knows cannot happen (MSVC leaves their entries empty)
        if d == 0 && rel == pe.base { continue; }
        let to = (rel as i64 + d as i64) as u64;
        if !in_bounds(to) { break; }
        v.push(to);
    }
    v
}

/// Game-specific instruction rewrites applied while decoding, each only when the original bytes
/// match exactly: `(va, original, replacement)`.
const DECODE_PATCHES: &[(u64, &[u8], &[u8])] = &[
    // Death Stranding DC job worker idle spin: `vmulss xmm1, xmm0, [rip -> 100.0f]` (spin length =
    // 100 us * ticks-per-us). Point it at a spare float at the end of .data (0x147e9dff0) that the
    // runtime fills with the wanted spin length in microseconds (W64_DS_SPIN_US).
    (0x141a08f9c, &[0xc5, 0xfa, 0x59, 0x0d, 0xd0, 0xa0, 0x18, 0x02], &[0xc5, 0xfa, 0x59, 0x0d, 0x4c, 0x50, 0x49, 0x06]),
    // Death Stranding DC GPU upload ring: `mov qword [rsp+0x308], 0x20000000` sets the size of the
    // D3D12 upload-heap buffer the renderer creates at startup. On an 8 GB unified-memory phone that
    // is RAM taken from everything else: 384 MB instead of 512 (256 made character textures bad).
    (0x1419a54a6, &[0x48, 0xc7, 0x84, 0x24, 0x08, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20],
                  &[0x48, 0xc7, 0x84, 0x24, 0x08, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18]),
];

/// Decode one instruction at `pc`, applying any matching `DECODE_PATCHES` entry.
fn decode_at(bytes: &[u8], pc: u64) -> Instruction {
    for &(va, orig, new) in DECODE_PATCHES {
        if va == pc && bytes.len() >= orig.len() && &bytes[..orig.len()] == orig {
            let mut buf = [0u8; 15];
            buf[..new.len()].copy_from_slice(new);
            return Decoder::with_ip(64, &buf[..new.len()], pc, DecoderOptions::NONE).decode();
        }
    }
    Decoder::with_ip(64, bytes, pc, DecoderOptions::NONE).decode()
}

/// Direct calls the runtime may take over in recompiled code: `(site, original target, pointer slot)`. They are compiled as
/// `call [slot]`; the runtime stores the original target or its own function there (runtime/src/zzz_ds_compat.c).
const SLOT_CALLS: &[(u64, u64, u64)] = &[
    // Death Stranding DC: the one call of the game's built-in ffxFsr2ContextDispatch (FSR 4). Spare bytes at the end of .data.
    (0x141d3c76d, 0x1438eec00, 0x147e9dff8),
];

fn slot_call(ins: &Instruction) -> Option<Instruction> {
    let &(pc, _, slot) = SLOT_CALLS.iter().find(|s| s.0 == ins.ip() && ins.code() == iced_x86::Code::Call_rel32_64 && ins.near_branch64() == s.1)?;
    let mut b = [0xff, 0x15, 0, 0, 0, 0];
    b[2..].copy_from_slice(&((slot as i64 - (pc as i64 + 6)) as i32).to_le_bytes());
    let mut n = Decoder::with_ip(64, &b, pc, DecoderOptions::NONE).decode();
    n.set_len(ins.len());
    n.set_next_ip(ins.next_ip());
    Some(n)
}

/// `call/jmp [__guard_dispatch_icall_fptr]` (Control Flow Guard): the target is in rax and the stub behind the pointer is
/// just `jmp rax`. Take it as the `call rax` / `jmp rax` the programmer wrote.
fn guarded_call(pe: &MappedPe, ins: &Instruction) -> Option<Instruction> {
    use iced_x86::Code;
    let code: &[u8] = match ins.code() { Code::Call_rm64 => &[0xff, 0xd0], Code::Jmp_rm64 => &[0xff, 0xe0], _ => return None };
    // The C++ runtime's array helpers load the pointer first: `mov rdx, [__guard_dispatch_icall_fptr]; call rdx`.
    let load = if ins.op0_kind() == OpKind::Register && ins.op0_register() != Register::RAX {
        let at = ins.ip().checked_sub(7)?;
        let m = Decoder::with_ip(64, pe.slice_from(at, 7)?, at, DecoderOptions::NONE).decode();
        if m.code() != Code::Mov_r64_rm64 || m.len() != 7 || m.op0_register() != ins.op0_register() { return None; }
        m
    } else { *ins };
    if !(0..load.op_count()).any(|k| load.op_kind(k) == OpKind::Memory) || !load.is_ip_rel_memory_operand() { return None; }
    // (the XFG variant's stub is `jmp [__guard_dispatch_icall_fptr]`)
    let mut slot = load.ip_rel_memory_address();
    for hop in 0.. {
        if hop == 3 || !pe.ro_ranges.iter().any(|&(lo, hi)| slot >= lo && slot + 8 <= hi) { return None; }
        let stub = u64::from_le_bytes(pe.slice_from(slot, 8)?.try_into().ok()?);
        if !pe.contains_code(stub) { return None; }
        match *pe.slice_from(stub, 6)? {
            [0xff, 0xe0, ..] => break,
            [0xff, 0x25, a, b, c, d] => slot = (stub as i64 + 6 + i32::from_le_bytes([a, b, c, d]) as i64) as u64,
            _ => return None,
        }
    }
    let mut n = Decoder::with_ip(64, code, ins.ip(), DecoderOptions::NONE).decode();
    n.set_len(ins.len());
    n.set_next_ip(ins.next_ip());
    Some(n)
}

/// Recognise `__security_check_cookie` and `jmp [rip+X]` import thunks at `target`.
pub fn special_call(pe: &MappedPe, target: u64) -> Option<(u8, u64)> {
    let b = pe.slice_from(target, 24)?;
    // 48 3B 0D d32 | F2 75 xx | 48 C1 C1 10 | 66 F7 C1 FF FF | F2 75 xx | F2 C3
    if b[0..3] == [0x48, 0x3b, 0x0d] && b[7..9] == [0xf2, 0x75] && b[10..14] == [0x48, 0xc1, 0xc1, 0x10]
        && b[14..19] == [0x66, 0xf7, 0xc1, 0xff, 0xff] && b[19..21] == [0xf2, 0x75] && b[22..24] == [0xf2, 0xc3]
    {
        let d = i32::from_le_bytes(b[3..7].try_into().unwrap()) as i64;
        return Some((1, (target as i64 + 7 + d) as u64));
    }
    // __chkstk: sub rsp,16; mov [rsp],r10; mov [rsp+8],r11; xor r11,r11
    if b[0..16] == [0x48, 0x83, 0xec, 0x10, 0x4c, 0x89, 0x14, 0x24, 0x4c, 0x89, 0x5c, 0x24, 0x08, 0x4d, 0x33, 0xdb] {
        return Some((3, target));
    }
    if b[0..2] == [0xff, 0x25] {
        let d = i32::from_le_bytes(b[2..6].try_into().unwrap()) as i64;
        let slot = (target as i64 + 6 + d) as u64;
        if slot >= pe.base && slot < pe.base + pe.size as u64 { return Some((2, slot)); }
    }
    None
}

/// A call target worth inlining: at most 6 whitelisted, non-branching instructions that never touch
/// the stack pointer (so the missing return-address push is invisible), ending in a plain `ret`.
pub fn inline_leaf(pe: &MappedPe, target: u64) -> Option<Vec<Instruction>> {
    use iced_x86::{InstructionInfoFactory, Mnemonic as M, Register};
    let mut out = Vec::new();
    let mut pc = target;
    let mut info = InstructionInfoFactory::new();
    for _ in 0..7 {
        let bytes = pe.slice_from(pc, 15)?;
        let mut dec = Decoder::with_ip(64, bytes, pc, DecoderOptions::NONE);
        let ins = dec.decode();
        if ins.is_invalid() || ins.len() == 0 { return None; }
        if ins.mnemonic() == M::Ret {
            // `ret 0` pops nothing extra: same as `ret`
            return if ins.op_count() == 0 || ins.immediate16() == 0 { Some(out) } else { None };
        }
        if ins.flow_control() != FlowControl::Next { return None; }
        if ins.segment_prefix() != Register::None { return None; }
        let m = ins.mnemonic();
        let name = format!("{m:?}");
        let ok = matches!(m, M::Mov | M::Movzx | M::Movsx | M::Movsxd | M::Lea | M::Add | M::Sub | M::And | M::Or
                | M::Xor | M::Inc | M::Dec | M::Cmp | M::Test | M::Neg | M::Not | M::Shl | M::Shr | M::Sar
                | M::Imul | M::Xadd | M::Movss | M::Movsd | M::Movups | M::Movaps | M::Xorps
                | M::Vmovss | M::Vmovsd | M::Vmovups | M::Vmovaps | M::Vmovdqu | M::Vmovdqa | M::Vxorps
                | M::Vcvtss2sd | M::Vcvtsd2ss | M::Vcvtpd2ps | M::Vandpd | M::Vandps | M::Cvtss2sd | M::Cvtsd2ss)
            || name.starts_with("Set") || name.starts_with("Cmov");
        if !ok { return None; }
        if ins.has_rep_prefix() || ins.has_repne_prefix() { return None; }
        let ii = info.info(&ins);
        if ii.used_registers().iter().any(|u| matches!(u.register().full_register(), Register::RSP)) { return None; }
        if ins.is_ip_rel_memory_operand() == false && (ins.memory_base() == Register::RSP || ins.memory_index() == Register::RSP) { return None; }
        out.push(ins);
        pc = ins.next_ip();
        if out.len() > 6 { return None; }
    }
    None
}

/// `jmp [rsp+x]`: the target was put on the stack earlier in the same function.
pub fn spilled_jump(ins: &Instruction) -> bool {
    ins.flow_control() == FlowControl::IndirectBranch && ins.op0_kind() == OpKind::Memory && ins.memory_base() == iced_x86::Register::RSP
}

/// Decode a bounded CFG starting at `entry` using `iced-x86`.
pub fn decode_function(pe: &MappedPe, entry: u64, stop_pc: u64) -> Result<DecodedFunction, String> {
    decode_function_as(pe, entry, stop_pc, None)
}

pub fn decode_function_as(pe: &MappedPe, entry: u64, stop_pc: u64, whole: Option<Whole>) -> Result<DecodedFunction, String> {
    if !pe.contains_code(entry) {
        return Err(format!("entry 0x{entry:x} outside code range 0x{:x}..0x{:x}", pe.code_lo, pe.code_hi));
    }

    // Use `.pdata` range if available; otherwise a bounded 64 KiB leaf window.
    let (bound_lo, bound_hi) = if let Some((lo, hi)) = pe.pdata_range_for(entry) {
        (lo, hi.min(pe.code_hi))
    } else {
        (entry, entry.saturating_add(if whole.is_some() { 8 << 20 } else { 65536 }).min(pe.code_hi))
    };

    let bound_hi = match &whole {
        Some(w) if pe.pdata_range_for(entry).is_none() => w.starts.range(entry + 1..).next().map_or(bound_hi, |&n| bound_hi.min(n)),
        _ => bound_hi,
    };

    // A function split into chained `.pdata` pieces is decoded as one unit, so jumps between its
    // pieces stay inside compiled code instead of exiting to the dispatcher.
    let ranges: Vec<(u64, u64)> = {
        // (a piece entered on its own - rare once its function is merged - keeps just its own range,
        // so each function's merged code exists once)
        match if pe.chain_root.contains_key(&bound_lo) { None } else { pe.chain_parts.get(&bound_lo) } {
            Some(v) => v.iter().map(|&(lo, hi)| (lo, hi.min(pe.code_hi))).collect(),
            None => vec![(bound_lo, bound_hi)],
        }
    };
    let in_bounds = |pc: u64| ranges.iter().any(|&(lo, hi)| pc >= lo && pc < hi);

    let max_insns: usize = if whole.is_some() { 400_000 } else { 4096 };
    let mut instructions: BTreeMap<u64, Instruction> = BTreeMap::new();
    let mut block_starts: BTreeSet<u64> = BTreeSet::new();
    let mut inline_calls: BTreeMap<u64, Vec<Instruction>> = BTreeMap::new();
    let mut not_inline: BTreeSet<u64> = BTreeSet::new();
    let mut special_calls: BTreeMap<u64, (u8, u64)> = BTreeMap::new();
    let mut queue: VecDeque<u64> = VecDeque::new();

    block_starts.insert(entry);
    queue.push_back(entry);

    let mut jumps: BTreeSet<u64> = BTreeSet::new();
    let mut tables: BTreeMap<(u64, u64), Vec<u64>> = BTreeMap::new();
    'outer: loop {
    let Some(mut pc) = queue.pop_front() else {
        // everything reachable so far is decoded: follow the switch tables it mentions, if it jumps through any
        if whole.is_none() || jumps.is_empty() { break; }
        let mut found = Vec::new();
        for ins in instructions.values() {
            use iced_x86::Mnemonic as M;
            if ins.mnemonic() == M::Lea && ins.is_ip_rel_memory_operand() {
                found.push((ins.ip_rel_memory_address(), ins.ip_rel_memory_address()));
            } else if matches!(ins.mnemonic(), M::Mov | M::Movsxd) && ins.memory_index_scale() == 4 && ins.memory_displacement64() >= 0x1000
                && ins.op1_kind() == OpKind::Memory && ins.memory_displacement64() < pe.size as u64 {
                found.push((pe.base + ins.memory_displacement64(), pe.base));
            }
        }
        for k in found {
            if tables.contains_key(&k) || !pe.ro_ranges.iter().any(|&(lo, hi)| k.0 >= lo && k.0 < hi) { continue; }
            let v = table_targets(pe, k.0, k.1, whole.as_ref().and_then(|w| w.refs.range(k.0 + 1..).next().copied()).unwrap_or(u64::MAX), &in_bounds);
            for &t in &v {
                block_starts.insert(t);
                if !instructions.contains_key(&t) { queue.push_back(t); }
            }
            tables.insert(k, v);
        }
        if queue.is_empty() { break; }
        continue;
    };
        while !instructions.contains_key(&pc) {
            if !in_bounds(pc) {
                break;
            }
            if instructions.len() >= max_insns {
                // Split mega-functions (e.g. RE Engine 450-580 KB reflection/init functions) into
                // fast bounded chunks; any undecoded successor becomes a conservative tail-exit.
                break 'outer;
            }
            let Some(bytes) = pe.slice_from(pc, 15) else {
                break;
            };
            let ins = { let raw = decode_at(bytes, pc); if whole.is_some() { guarded_call(pe, &raw).or_else(|| slot_call(&raw)).unwrap_or(raw) } else { raw } };
            if ins.is_invalid() || ins.len() == 0 {
                break;
            }
            let next_pc = ins.next_ip();
            instructions.insert(pc, ins);

            // Cold-prefix checkpoint terminates this block explicitly.
            if stop_pc != 0 && pc == stop_pc {
                break;
            }

            match ins.flow_control() {
                FlowControl::Next => {
                    pc = next_pc;
                }
                FlowControl::UnconditionalBranch => {
                    if ins.op_count() == 1
                        && matches!(ins.op0_kind(), OpKind::NearBranch64 | OpKind::NearBranch32 | OpKind::NearBranch16)
                    {
                        let target = ins.near_branch_target();
                        if in_bounds(target) {
                            block_starts.insert(target);
                            if !instructions.contains_key(&target) {
                                queue.push_back(target);
                            }
                        }
                    }
                    break;
                }
                FlowControl::ConditionalBranch => {
                    let target = ins.near_branch_target();
                    if in_bounds(target) {
                        block_starts.insert(target);
                        if !instructions.contains_key(&target) {
                            queue.push_back(target);
                        }
                    }
                    if in_bounds(next_pc) {
                        block_starts.insert(next_pc);
                        if !instructions.contains_key(&next_pc) {
                            queue.push_back(next_pc);
                        }
                    }
                    break;
                }
                FlowControl::Call | FlowControl::IndirectCall => {
                    if ins.mnemonic() == iced_x86::Mnemonic::Call
                        && matches!(ins.op0_kind(), OpKind::NearBranch64 | OpKind::NearBranch32)
                        && pe.contains_code(ins.near_branch_target())
                    {
                        let t = ins.near_branch_target();
                        if !inline_calls.contains_key(&t) && !not_inline.contains(&t) {
                            match inline_leaf(pe, t) {
                                Some(body) => { inline_calls.insert(t, body); }
                                None => {
                                    not_inline.insert(t);
                                    if let Some(sc) = special_call(pe, t) { special_calls.insert(t, sc); }
                                }
                            }
                        }
                    }
                    // Calls return to next_pc (unless the callee doesn't return; safe to decode fallthrough).
                    if in_bounds(next_pc) {
                        block_starts.insert(next_pc);
                        pc = next_pc;
                    } else {
                        break;
                    }
                }
                FlowControl::Interrupt => {
                    // Treat single mid-function `int3` (e.g. Unity DebugBreak) as fallthrough,
                    // while stopping at multi-byte `0xCC` inter-function padding.
                    if ins.mnemonic() == iced_x86::Mnemonic::Int3
                        && in_bounds(next_pc)
                        && pe.slice_from(next_pc, 1).map(|b| b[0] != 0xCC).unwrap_or(false)
                    {
                        pc = next_pc;
                    } else {
                        break;
                    }
                }
                FlowControl::IndirectBranch => {
                    // (a table's target may also wait in a stack slot: `mov [rsp+58h], rax; ...; jmp [rsp+58h]`)
                    if ins.op0_kind() == OpKind::Register || spilled_jump(&ins) { jumps.insert(pc); }
                    break;
                }
                FlowControl::Return | FlowControl::Exception => {
                    break;
                }
                FlowControl::XbeginXabortXend => {
                    pc = next_pc;
                }
            }
        }
    }

    if !instructions.contains_key(&entry) {
        return Err(format!("failed to decode entry instruction at 0x{entry:x}"));
    }

    let mut switches = BTreeMap::new();
    let mut saves = BTreeMap::new();
    if whole.is_some() {
        let all: BTreeSet<u64> = tables.values().flatten().copied().collect();
        if !all.is_empty() {
            for &j in &jumps {
                // `movsxd r, [table + i*4]; add r, base; jmp r` right before the jump: nothing else it can be
                let r = instructions[&j].op0_register();
                let mut it = instructions.range(..j).rev().map(|(_, i)| i);
                // (a few other instructions may stand between them)
                let exact = instructions[&j].op0_kind() == OpKind::Register && it.by_ref().take(6).any(|a| a.mnemonic() == iced_x86::Mnemonic::Add && a.op0_register() == r)
                    && it.take(4).any(|l| matches!(l.mnemonic(), iced_x86::Mnemonic::Movsxd | iced_x86::Mnemonic::Mov) && l.memory_index_scale() == 4);
                switches.insert(j, (exact, all.iter().copied().collect()));
            }
        }
        for &(lo, _) in &ranges {
            if lo != bound_lo || lo == entry { crate::abi::prologue_saves(pe, lo, &instructions, &mut saves); }
        }
    }

    Ok(DecodedFunction {
        switches,
        saves,
        entry,
        bound_lo,
        bound_hi,
        instructions,
        block_starts,
        ro_ranges: pe.ro_ranges.clone(),
        inline_calls,
        special_calls,
    })
}
