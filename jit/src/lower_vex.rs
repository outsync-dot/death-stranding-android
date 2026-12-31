#![allow(deprecated)]
//! VEX (AVX/AVX2) lowering by reuse of the legacy SSE lowering.
//!
//! State: XMM0..15 live in `Lowerer::xmms`, the upper 128 bits of YMM0..15 in `Lowerer::ymm_hi`
//! (persisted in `SeCpu::ymm_hi`).
//!
//! VEX-128: exactly its SSE twin with a non-destructive destination, then the destination's
//! upper half is zeroed (VEX rule):
//!
//!   vop  dst, src1, src2/mem[, imm]   ==   dst := src1 ;  op dst, src2/mem[, imm] ; dst.hi := 0
//!
//! When `src2` is a register equal to `dst` (and `dst != src1`) the copy would clobber it, so
//! src2's value is parked in a scratch SSA variable and read through a redirected register slot.
//!
//! VEX-256 lane-wise ops (moves, arithmetic, logic, in-lane shuffles): lowered as their 128-bit
//! twin twice: once on the low halves, once with `xmms`/`ymm_hi` swapped and memory operands
//! offset by 16. Cross-lane ops (`vextractf128`, `vinsertf128`, `vperm2f128`, broadcasts) are
//! lowered directly. Anything else fails closed in the caller.
//!
//! The VEX→SSE table is derived from iced-x86 `Code` names, e.g.
//!   `VEX_Vmovups_xmm_xmmm128` → `Movups_xmm_xmmm128`, `VEX_Vaddps_xmm_xmm_xmmm128` → `Addps_xmm_xmmm128`.
//! SSE memory operands are not alignment-checked in this JIT, so VEX's relaxed alignment is free.

use crate::lower::{xmm_index, ymm_index, Lowerer};
use cranelift_codegen::ir::condcodes::{FloatCC, IntCC};
use cranelift_codegen::ir::types;
use cranelift_codegen::ir::{InstBuilder, MachMemFlags, Value};
use iced_x86::{Code, EncodingKind, Instruction, Mnemonic, OpKind, Register, RflagsBits};
use std::collections::HashMap;
use std::sync::OnceLock;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum VexShape {
    /// Same operand list as the legacy form (moves, compares, 2-operand converts, ...).
    Same,
    /// `dst, src1, rest...` → legacy `dst, rest...` after `dst := src1`.
    ThreeOp,
}

fn capitalize(s: &str) -> String {
    let mut c = s.chars();
    match c.next() {
        Some(f) => f.to_ascii_uppercase().to_string() + c.as_str(),
        None => String::new(),
    }
}

fn code_names() -> &'static HashMap<String, Code> {
    static N: OnceLock<HashMap<String, Code>> = OnceLock::new();
    N.get_or_init(|| Code::values().map(|c| (format!("{c:?}"), c)).collect())
}

/// VEX-128 `Code` → (legacy SSE `Code`, shape).
pub(crate) fn vex_map() -> &'static HashMap<Code, (Code, VexShape)> {
    static MAP: OnceLock<HashMap<Code, (Code, VexShape)>> = OnceLock::new();
    MAP.get_or_init(|| {
        let by_name = code_names();
        let mut m = HashMap::new();
        for c in Code::values() {
            let name = format!("{c:?}");
            let Some(rest) = name.strip_prefix("VEX_V") else { continue };
            if rest.contains("ymm") {
                continue; // 256-bit forms go through vex256_twin()
            }
            let rest = capitalize(rest);
            if let Some(&l) = by_name.get(&rest) {
                m.insert(c, (l, VexShape::Same));
                continue;
            }
            if let Some(i) = rest.find("_xmm_xmm") {
                let tail = &rest[i + "_xmm_xmm".len()..];
                let cand = format!("{}_xmm{}", &rest[..i], tail);
                if let Some(&l) = by_name.get(&cand) {
                    m.insert(c, (l, VexShape::ThreeOp));
                }
            }
        }
        // Register-only 3-operand scalar moves have a differently named legacy twin.
        m.insert(Code::VEX_Vmovss_xmm_xmm_xmm, (Code::Movss_xmm_xmmm32, VexShape::ThreeOp));
        m.insert(Code::VEX_Vmovsd_xmm_xmm_xmm, (Code::Movsd_xmm_xmmm64, VexShape::ThreeOp));
        // VEX splits reg/mem forms that legacy SSE merges (`xmm_m32` vs `xmm_xmmm32`).
        m.insert(Code::VEX_Vmovss_xmm_m32, (Code::Movss_xmm_xmmm32, VexShape::Same));
        m.insert(Code::VEX_Vmovss_m32_xmm, (Code::Movss_xmmm32_xmm, VexShape::Same));
        m.insert(Code::VEX_Vmovsd_xmm_m64, (Code::Movsd_xmm_xmmm64, VexShape::Same));
        m.insert(Code::VEX_Vmovsd_m64_xmm, (Code::Movsd_xmmm64_xmm, VexShape::Same));
        // vpermilps xmm, xmm/m128, imm8 is bit-identical to pshufd.
        // (vpermilpd is NOT: it uses one selector bit per 64-bit lane.)
        m.insert(Code::VEX_Vpermilps_xmm_xmmm128_imm8, (Code::Pshufd_xmm_xmmm128_imm8, VexShape::Same));
        // vpblendd picks 32-bit elements exactly like blendps.
        m.insert(Code::VEX_Vpblendd_xmm_xmm_xmmm128_imm8, (Code::Blendps_xmm_xmmm128_imm8, VexShape::ThreeOp));
        m
    })
}

/// Immediate bits the low lane uses up, where the high lane has selector bits of its own (0 = same immediate for both).
fn lane_imm_shift(m: Mnemonic) -> u32 {
    use Mnemonic::*;
    match m {
        Vshufpd | Vblendpd => 2,
        Vblendps | Vpblendd => 4,
        _ => 0,
    }
}

/// Forms without an SSE twin that `lower_vex_direct` takes.
fn is_direct(ins: &Instruction) -> bool {
    use Mnemonic::*;
    let ymm = has_ymm_operand(ins);
    match ins.mnemonic() {
        Vmaskmovps | Vmaskmovpd | Vpmaskmovd | Vpmaskmovq | Vtestps | Vtestpd | Vpermilpd | Vbroadcastsd
            | Vpbroadcastq | Vpermpd | Vpermq | Vpermps | Vpermd => true,
        Vptest | Vmovmskps | Vmovmskpd | Vpmovmskb | Vcvtps2pd | Vcvtpd2ps | Vmovddup => ymm,
        _ => false,
    }
}

/// 256-bit ops whose result is two independent 128-bit lanes (immediate: see `lane_imm_shift`).
fn is_lanewise_256(m: Mnemonic) -> bool {
    use Mnemonic::*;
    matches!(
        m,
        Vmovups | Vmovaps | Vmovdqu | Vmovdqa | Vmovupd | Vmovapd
            | Vaddps | Vaddpd | Vsubps | Vsubpd | Vmulps | Vmulpd | Vdivps | Vdivpd
            | Vminps | Vmaxps | Vminpd | Vmaxpd | Vsqrtps | Vsqrtpd | Vrsqrtps | Vrcpps
            | Vandps | Vandpd | Vandnps | Vandnpd | Vorps | Vorpd | Vxorps | Vxorpd
            | Vcmpps | Vcmppd | Vshufps | Vshufpd | Vunpcklps | Vunpckhps | Vunpcklpd | Vunpckhpd
            | Vpermilps | Vmovshdup | Vmovsldup | Vmovddup
            | Vcvtdq2ps | Vcvttps2dq | Vcvtps2dq | Vroundps | Vroundpd
            | Vaddsubps | Vaddsubpd | Vhaddps | Vhaddpd | Vhsubps | Vhsubpd | Vdpps
            | Vpaddb | Vpaddw | Vpaddd | Vpaddq | Vpsubb | Vpsubw | Vpsubd | Vpsubq
            | Vpand | Vpandn | Vpor | Vpxor | Vpmulld | Vpmullw | Vpshufb | Vpshufd
            | Vpcmpeqb | Vpcmpeqw | Vpcmpeqd | Vpcmpeqq | Vpcmpgtb | Vpcmpgtw | Vpcmpgtd
            | Vpunpcklbw | Vpunpckhbw | Vpunpcklwd | Vpunpckhwd | Vpunpckldq | Vpunpckhdq
            | Vpunpcklqdq | Vpunpckhqdq | Vpblendw
            | Vpsrad | Vpsraw | Vpsrld | Vpsrlw | Vpsrlq | Vpslld | Vpsllw | Vpsllq
            | Vblendvps | Vblendvpd | Vpblendvb
            | Vmovntdq | Vmovntps | Vmovntpd | Vlddqu
            | Vblendps | Vblendpd | Vpblendd | Vpcmpgtq | Vpsadbw | Vphaddw | Vphaddd
            | Vpminub | Vpmaxub | Vpminsb | Vpmaxsb | Vpminuw | Vpmaxuw | Vpminsw | Vpmaxsw
            | Vpminud | Vpmaxud | Vpminsd | Vpmaxsd
    )
}

/// VEX-256 lane-wise `Code` → its VEX-128 twin (`ymm`→`xmm`, `m256`→`m128`).
pub(crate) fn vex256_twin(c: Code) -> Option<Code> {
    static MAP: OnceLock<HashMap<Code, Code>> = OnceLock::new();
    MAP.get_or_init(|| {
        let by_name = code_names();
        let mut m = HashMap::new();
        for c in Code::values() {
            let name = format!("{c:?}");
            if !name.starts_with("VEX_V") || !name.contains("ymm") {
                continue;
            }
            // Every vector operand must be 256-bit: no mixed xmm/ymm widening or narrowing forms,
            // and no shift-by-xmm-count forms (the count must not be lane-split).
            let ops: Vec<&str> = name.split('_').skip(2).collect();
            if ops.iter().any(|o| o.starts_with("xmm")) {
                continue;
            }
            let twin = name.replace("ymm", "xmm").replace("m256", "m128");
            if let Some(&t) = by_name.get(&twin) {
                m.insert(c, t);
            }
        }
        m
    })
    .get(&c)
    .copied()
}

const XMM_REGS: [Register; 16] = [
    Register::XMM0, Register::XMM1, Register::XMM2, Register::XMM3,
    Register::XMM4, Register::XMM5, Register::XMM6, Register::XMM7,
    Register::XMM8, Register::XMM9, Register::XMM10, Register::XMM11,
    Register::XMM12, Register::XMM13, Register::XMM14, Register::XMM15,
];

/// VEX instructions whose first operand is only read.
pub(crate) fn vex_dst_is_read_only(m: Mnemonic) -> bool {
    matches!(
        m,
        Mnemonic::Vcomiss | Mnemonic::Vucomiss | Mnemonic::Vcomisd | Mnemonic::Vucomisd
            | Mnemonic::Vptest | Mnemonic::Vtestps | Mnemonic::Vtestpd
    )
}

/// A VEX instruction that writes an XMM register destination (whose upper half it zeroes).
pub(crate) fn vex128_written_dst(ins: &Instruction) -> Option<usize> {
    if ins.encoding() != EncodingKind::VEX || ins.op_count() == 0 || ins.op0_kind() != OpKind::Register {
        return None;
    }
    if vex_dst_is_read_only(ins.mnemonic()) {
        return None;
    }
    xmm_index(ins.op0_register())
}

fn has_ymm_operand(ins: &Instruction) -> bool {
    (0..ins.op_count()).any(|i| ins.op_kind(i) == OpKind::Register && ins.op_register(i).is_ymm())
        || ((0..ins.op_count()).any(|i| ins.op_kind(i) == OpKind::Memory) && ins.memory_size().size() == 32)
}

/// Static coverage check for tooling (`isa_census --vex-gaps`): would `lower_vex` take this form?
/// (It cannot tell whether the legacy SSE twin itself is lowered; that is checked at run time.)
pub fn vex_form_covered(ins: &Instruction) -> bool {
    use Mnemonic::*;
    let m = ins.mnemonic();
    if matches!(m, Vzeroupper | Vzeroall | Shrx | Shlx | Sarx | Andn | Bzhi | Bextr)
        || ins.code() == Code::VEX_Vpermilps_xmm_xmm_xmmm128
        || is_direct(ins)
    {
        return true;
    }
    if has_ymm_operand(ins) {
        if matches!(m, Vcvtdq2pd | Vcvttpd2dq | Vcvtpd2dq) || (matches!(m, Vpmovsxwd | Vpmovzxwd) && ins.op0_register().is_ymm()) {
            return true;
        }
        if matches!(
            m,
            Vextractf128 | Vextracti128 | Vinsertf128 | Vinserti128 | Vperm2f128 | Vperm2i128
                | Vbroadcastss | Vpbroadcastd | Vbroadcastf128 | Vbroadcasti128
        ) {
            return true;
        }
        if is_lanewise_256(m) {
            if let Some(t) = vex256_twin(ins.code()) {
                return matches!(m, Vblendvps | Vblendvpd | Vpblendvb) || t == Code::VEX_Vpermilps_xmm_xmm_xmmm128 || vex_map().contains_key(&t);
            }
        }
        return false;
    }
    if matches!(m, Vblendvps | Vblendvpd | Vpblendvb) || (m == Vbroadcastss && ins.op1_kind() == OpKind::Memory) {
        return true;
    }
    vex_map().contains_key(&ins.code())
}

impl<'a, 'b> Lowerer<'a, 'b> {
    /// Lower a VEX instruction. `Ok(None)` = not handled here (caller fails closed).
    pub(crate) fn lower_vex(&mut self, ins: &Instruction, stop_pc: u64) -> Result<Option<bool>, String> {
        if ins.encoding() != EncodingKind::VEX {
            return Ok(None);
        }
        if matches!(ins.mnemonic(), Mnemonic::Vzeroupper | Mnemonic::Vzeroall) {
            let z = self.zero_v128();
            for i in 0..16 {
                self.write_yhi(i, z);
                if ins.mnemonic() == Mnemonic::Vzeroall {
                    self.write_xmm(i, z);
                }
            }
            return Ok(Some(false));
        }
        if let Some(r) = self.lower_bmi(ins)? {
            return Ok(Some(r));
        }
        let r = if is_direct(ins) {
            self.lower_vex_direct(ins)?;
            Some(false)
        } else if has_ymm_operand(ins) { self.lower_vex256(ins, stop_pc)? } else { self.lower_vex128(ins, stop_pc)? };
        // VEX writes to an XMM register zero bits 255:128. Skip if the block already ended
        // (an inner fail-closed stop): nothing may follow a terminator.
        if r == Some(false) {
            if let Some(d) = vex128_written_dst(ins) {
                let z = self.zero_v128();
                self.write_yhi(d, z);
            }
        }
        Ok(r)
    }

    /// 128-bit VEX lowering without touching upper halves (also used per lane by `lower_vex256`).
    fn lower_vex128(&mut self, ins: &Instruction, stop_pc: u64) -> Result<Option<bool>, String> {
        if ins.mnemonic() == Mnemonic::Vbroadcastss && ins.op1_kind() == OpKind::Memory {
            let d = xmm_index(ins.op0_register()).ok_or("vbroadcastss dst")?;
            let s = self.load_scalar_f32(ins, 1);
            let v = self.b.ins().splat(types::F32X4, s);
            self.write_xmm(d, v);
            return Ok(Some(false));
        }
        if matches!(ins.mnemonic(), Mnemonic::Vblendvps | Mnemonic::Vblendvpd | Mnemonic::Vpblendvb) {
            // dst := sign(mask) ? src2 : src1, per element; mask is the is4 register operand.
            let (vty, shift) = match ins.mnemonic() {
                Mnemonic::Vblendvps => (types::I32X4, 31i64),
                Mnemonic::Vblendvpd => (types::I64X2, 63),
                _ => (types::I8X16, 7),
            };
            let d = xmm_index(ins.op0_register()).ok_or("vblendv dst")?;
            let s1 = xmm_index(ins.op1_register()).ok_or("vblendv src1")?;
            let mi = xmm_index(ins.op3_register()).ok_or("vblendv mask")?;
            let av = self.read_xmm(s1, vty);
            let bv = self.load_xmm_v128(ins, 2, vty);
            let mv = self.read_xmm(mi, vty);
            let sh = self.b.ins().iconst(types::I32, shift);
            let mask = self.b.ins().sshr(mv, sh);
            let rv = self.b.ins().bitselect(mask, bv, av);
            self.write_xmm(d, rv);
            return Ok(Some(false));
        }
        if ins.code() == Code::VEX_Vpermilps_xmm_xmm_xmmm128 {
            // dst.f32[i] := src1.f32[ctl.u32[i] & 3]: byte index = (ctl & 3) * 4 + {0,1,2,3}
            let d = xmm_index(ins.op0_register()).ok_or("vpermilps dst")?;
            let s1 = xmm_index(ins.op1_register()).ok_or("vpermilps src1")?;
            let src = self.read_xmm(s1, types::I8X16);
            let ctl = self.load_xmm_v128(ins, 2, types::I32X4);
            let three = self.b.ins().iconst(types::I32, 3);
            let three = self.b.ins().splat(types::I32X4, three);
            let sel = self.b.ins().band(ctl, three);
            let mul = self.b.ins().iconst(types::I32, 0x0404_0404);
            let mul = self.b.ins().splat(types::I32X4, mul);
            let sel = self.b.ins().imul(sel, mul);
            let base = self.b.ins().iconst(types::I32, 0x0302_0100);
            let base = self.b.ins().splat(types::I32X4, base);
            let idx = self.b.ins().iadd(sel, base);
            let idx = self.bitcast_v128(idx, types::I8X16);
            let r = self.b.ins().swizzle(src, idx);
            self.write_xmm(d, r);
            return Ok(Some(false));
        }
        let Some(&(legacy, shape)) = vex_map().get(&ins.code()) else {
            return Ok(None);
        };

        let mut l = *ins;
        l.set_code(legacy);
        if shape == VexShape::Same {
            return self.lower_insn(&l, stop_pc).map(Some);
        }

        // ThreeOp: dst, src1, rest...
        let dst = xmm_index(ins.op0_register()).ok_or("vex dst not xmm")?;
        let src1 = xmm_index(ins.op1_register()).ok_or("vex src1 not xmm")?;
        let n = ins.op_count();
        for i in 2..n {
            let k = ins.op_kind(i);
            l.set_op_kind(i - 1, k);
            if k == OpKind::Register {
                l.set_op_register(i - 1, ins.op_register(i));
            }
        }

        let src2_reg = if n > 2 && ins.op2_kind() == OpKind::Register { xmm_index(ins.op2_register()) } else { None };
        if dst == src1 {
            return self.lower_insn(&l, stop_pc).map(Some);
        }
        if src2_reg == Some(dst) {
            // src2 aliases dst: park its value, then read it through src1's (redirected) slot.
            let v2 = self.b.use_var(self.xmms[dst]);
            let scratch = self.b.declare_var(types::I8X16);
            self.b.def_var(scratch, v2);
            let v1 = self.b.use_var(self.xmms[src1]);
            self.b.def_var(self.xmms[dst], v1);
            l.set_op1_register(ins.op1_register());
            let saved = self.xmms[src1];
            self.xmms[src1] = scratch;
            let r = self.lower_insn(&l, stop_pc);
            self.xmms[src1] = saved;
            return r.map(Some);
        }
        let v1 = self.b.use_var(self.xmms[src1]);
        self.b.def_var(self.xmms[dst], v1);
        self.lower_insn(&l, stop_pc).map(Some)
    }

    /// BMI1/BMI2 general-purpose VEX instructions. `Ok(None)` = not a BMI instruction.
    fn lower_bmi(&mut self, ins: &Instruction) -> Result<Option<bool>, String> {
        let m = ins.mnemonic();
        if !matches!(m, Mnemonic::Shrx | Mnemonic::Shlx | Mnemonic::Sarx | Mnemonic::Andn | Mnemonic::Bzhi | Mnemonic::Bextr) {
            return Ok(None);
        }
        let w = self.op_size(ins, 0);
        let bits = (w * 8) as i64;
        let a = self.read_op(ins, 1, w);
        let a = self.mask_width(a, w);
        let b = self.read_op(ins, 2, w);
        let b = self.mask_width(b, w);
        let r = match m {
            Mnemonic::Shrx | Mnemonic::Shlx | Mnemonic::Sarx => {
                let n = self.b.ins().band_imm(b, bits - 1);
                let r = match m {
                    Mnemonic::Shrx => self.b.ins().ushr(a, n),
                    Mnemonic::Shlx => self.b.ins().ishl(a, n),
                    _ if w == 4 => {
                        let a32 = self.b.ins().ireduce(types::I32, a);
                        let n32 = self.b.ins().ireduce(types::I32, n);
                        let r32 = self.b.ins().sshr(a32, n32);
                        self.b.ins().uextend(types::I64, r32)
                    }
                    _ => self.b.ins().sshr(a, n),
                };
                let r = self.mask_width(r, w);
                self.write_op(ins, 0, r, w);
                return Ok(Some(false)); // no flags
            }
            Mnemonic::Andn => {
                let na = self.b.ins().bnot(a);
                let r = self.b.ins().band(na, b);
                self.mask_width(r, w)
            }
            Mnemonic::Bzhi => {
                // keep the low n bits; CF = n > bits-1
                let n = self.b.ins().band_imm(b, 0xff);
                let one = self.b.ins().iconst(types::I64, 1);
                let sh = self.b.ins().ishl(one, n);
                let mask = self.b.ins().iadd_imm(sh, -1);
                let masked = self.b.ins().band(a, mask);
                let big = self.b.ins().icmp_imm(IntCC::UnsignedGreaterThanOrEqual, n, bits);
                let r = self.b.ins().select(big, a, masked);
                let r = self.mask_width(r, w);
                self.write_op(ins, 0, r, w);
                self.set_logic_flags(r, w);
                if (self.cur_live_flags & RflagsBits::CF) != 0 {
                    let cf = self.b.ins().icmp_imm(IntCC::UnsignedGreaterThan, n, bits - 1);
                    self.b.def_var(self.cf, cf);
                }
                return Ok(Some(false));
            }
            _ => {
                // Bextr: start = ctl[7:0], len = ctl[15:8]
                let start = self.b.ins().band_imm(b, 0xff);
                let len = self.b.ins().ushr_imm(b, 8);
                let len = self.b.ins().band_imm(len, 0xff);
                let shifted = self.b.ins().ushr(a, start);
                let zero = self.b.ins().iconst(types::I64, 0);
                let s_big = self.b.ins().icmp_imm(IntCC::UnsignedGreaterThanOrEqual, start, bits);
                let shifted = self.b.ins().select(s_big, zero, shifted);
                let one = self.b.ins().iconst(types::I64, 1);
                let sh = self.b.ins().ishl(one, len);
                let mask = self.b.ins().iadd_imm(sh, -1);
                let masked = self.b.ins().band(shifted, mask);
                let l_big = self.b.ins().icmp_imm(IntCC::UnsignedGreaterThanOrEqual, len, bits);
                let r = self.b.ins().select(l_big, shifted, masked);
                self.mask_width(r, w)
            }
        };
        self.write_op(ins, 0, r, w);
        self.set_logic_flags(r, w);
        Ok(Some(false))
    }

    /// Full 256-bit register value as (lo, hi) I8X16 vectors.
    fn read_ymm(&mut self, idx: usize) -> (Value, Value) {
        (self.read_xmm(idx, types::I8X16), self.read_yhi(idx, types::I8X16))
    }

    fn write_ymm(&mut self, idx: usize, lo: Value, hi: Value) {
        self.write_xmm(idx, lo);
        self.write_yhi(idx, hi);
    }

    /// 128-bit load from `addr + off` (identity or helper memory).
    fn load_v128_at(&mut self, addr: Value, off: i64) -> Value {
        let a = if off != 0 { self.b.ins().iadd_imm(addr, off) } else { addr };
        if self.identity_mem {
            self.b.ins().load(types::I8X16, MachMemFlags::new(), a, 0)
        } else {
            let a8 = self.b.ins().iadd_imm(a, 8);
            let lo = self.mem_load(a, 8);
            let hi = self.mem_load(a8, 8);
            let v0 = self.b.ins().scalar_to_vector(types::I64X2, lo);
            let v = self.b.ins().insertlane(v0, hi, 1);
            self.bitcast_v128(v, types::I8X16)
        }
    }

    /// Operand `op` as a full 256-bit value (ymm register or m256).
    fn load_ymm_operand(&mut self, ins: &Instruction, op: u32) -> Result<(Value, Value), String> {
        if ins.op_kind(op) == OpKind::Register {
            let i = ymm_index(ins.op_register(op)).ok_or("ymm operand")?;
            Ok(self.read_ymm(i))
        } else {
            let a = self.effective_addr(ins);
            let lo = self.load_v128_at(a, 0);
            let hi = self.load_v128_at(a, 16);
            Ok((lo, hi))
        }
    }

    /// Forms without an SSE twin (`is_direct`), 128 and 256 bits wide.
    fn lower_vex_direct(&mut self, ins: &Instruction) -> Result<(), String> {
        use Mnemonic::*;
        let m = ins.mnemonic();
        let vidx = |r: Register| ymm_index(r).or_else(|| xmm_index(r)).ok_or("vector operand");
        match m {
            Vmaskmovps | Vmaskmovpd | Vpmaskmovd | Vpmaskmovq => {
                // An element whose mask sign bit is clear is not touched in memory at all (it may not be mapped).
                let (n, ety, vty, bytes) = if matches!(m, Vmaskmovps | Vpmaskmovd) { (4u8, types::I32, types::I32X4, 4u32) } else { (2, types::I64, types::I64X2, 8) };
                let store = ins.op0_kind() == OpKind::Memory;
                let mi = vidx(ins.op1_register())?;
                let vr = if store { ins.op2_register() } else { ins.op0_register() };
                let v = vidx(vr)?;
                let lanes = if vr.is_ymm() { 2usize } else { 1 };
                let addr = self.effective_addr(ins);
                let mut out = [self.zero_v128(), self.zero_v128()];
                for h in 0..lanes {
                    let mask = if h == 0 { self.read_xmm(mi, vty) } else { self.read_yhi(mi, vty) };
                    let src = if h == 0 { self.read_xmm(v, vty) } else { self.read_yhi(v, vty) };
                    let z = self.zero_v128();
                    let mut acc = self.bitcast_v128(z, vty);
                    for k in 0..n {
                        let bit = self.b.ins().extractlane(mask, k);
                        let on = self.b.ins().icmp_imm(IntCC::SignedLessThan, bit, 0);
                        let a = self.b.ins().iadd_imm(addr, (h as i64) * 16 + (k as i64) * bytes as i64);
                        let (take, done) = (self.b.create_block(), self.b.create_block());
                        if store {
                            self.b.ins().brif(on, take, &[], done, &[]);
                            self.b.switch_to_block(take);
                            self.b.seal_block(take);
                            let e = self.b.ins().extractlane(src, k);
                            let e = if bytes == 4 { self.b.ins().uextend(types::I64, e) } else { e };
                            self.mem_store(a, e, bytes);
                            self.b.ins().jump(done, &[]);
                        } else {
                            self.b.append_block_param(done, types::I64);
                            let zero = self.b.ins().iconst(types::I64, 0);
                            self.b.ins().brif(on, take, &[], done, &[zero.into()]);
                            self.b.switch_to_block(take);
                            self.b.seal_block(take);
                            let e = self.mem_load(a, bytes);
                            self.b.ins().jump(done, &[e.into()]);
                        }
                        self.b.switch_to_block(done);
                        self.b.seal_block(done);
                        if !store {
                            let e = self.b.block_params(done)[0];
                            let e = if bytes == 4 { self.b.ins().ireduce(ety, e) } else { e };
                            acc = self.b.ins().insertlane(acc, e, k);
                        }
                    }
                    out[h] = self.bitcast_v128(acc, types::I8X16);
                }
                if !store {
                    self.write_xmm(v, out[0]);
                    if lanes == 2 { self.write_yhi(v, out[1]); }
                }
            }
            Vptest | Vtestps | Vtestpd => {
                // ZF = no common bit, CF = no bit of src2 outside src1; vtestps/pd look at the sign bits only.
                let a = vidx(ins.op0_register())?;
                let wide = ins.op0_register().is_ymm();
                let alo = self.read_xmm(a, types::I8X16);
                let ahi = if wide { self.read_yhi(a, types::I8X16) } else { alo };
                let (blo, bhi) = if wide { self.load_ymm_operand(ins, 1)? } else {
                    let v = self.load_xmm_v128(ins, 1, types::I8X16);
                    (v, v)
                };
                let (mut and, mut anc) = (self.zero_v128(), self.zero_v128());
                for (x, y) in [(alo, blo), (ahi, bhi)].into_iter().take(if wide { 2 } else { 1 }) {
                    let t = self.b.ins().band(x, y);
                    and = self.b.ins().bor(and, t);
                    let nx = self.b.ins().bnot(x);
                    let t = self.b.ins().band(nx, y);
                    anc = self.b.ins().bor(anc, t);
                }
                let sign: i64 = match m { Vtestps => 0x8000_0000_8000_0000u64 as i64, Vtestpd => i64::MIN, _ => -1 };
                let mut none = [None, None];
                for (i, v) in [and, anc].into_iter().enumerate() {
                    let q = self.bitcast_v128(v, types::I64X2);
                    let q0 = self.b.ins().extractlane(q, 0);
                    let q1 = self.b.ins().extractlane(q, 1);
                    let o = self.b.ins().bor(q0, q1);
                    let k = self.b.ins().iconst(types::I64, sign);
                    let o = self.b.ins().band(o, k);
                    none[i] = Some(self.b.ins().icmp_imm(IntCC::Equal, o, 0));
                }
                let z8 = self.b.ins().iconst(types::I8, 0);
                self.b.def_var(self.zf, none[0].unwrap());
                self.b.def_var(self.cf, none[1].unwrap());
                self.b.def_var(self.of, z8);
                self.b.def_var(self.sf, z8);
                self.b.def_var(self.pf, z8);
                self.b.def_var(self.af, z8);
            }
            Vmovmskps | Vmovmskpd | Vpmovmskb => {
                let s = vidx(ins.op1_register())?;
                let (vty, n) = match m { Vmovmskps => (types::I32X4, 4), Vmovmskpd => (types::I64X2, 2), _ => (types::I8X16, 16) };
                let lo = self.read_xmm(s, vty);
                let hi = self.read_yhi(s, vty);
                let lo = self.b.ins().vhigh_bits(types::I32, lo);
                let hi = self.b.ins().vhigh_bits(types::I32, hi);
                let hi = self.b.ins().ishl_imm(hi, n);
                let r = self.b.ins().bor(lo, hi);
                let r = self.b.ins().uextend(types::I64, r);
                let w = self.op_size(ins, 0);
                self.write_op(ins, 0, r, w);
            }
            Vpermilpd => {
                let d = vidx(ins.op0_register())?;
                let wide = ins.op0_register().is_ymm();
                if ins.op_count() == 3 && ins.op2_kind() == OpKind::Immediate8 {
                    let imm = ins.immediate8();
                    let (lo, hi) = if wide { self.load_ymm_operand(ins, 1)? } else {
                        let v = self.load_xmm_v128(ins, 1, types::I8X16);
                        (v, v)
                    };
                    let rl = self.shuffle_i64x2(lo, lo, [imm & 1, (imm >> 1) & 1]);
                    if wide {
                        let rh = self.shuffle_i64x2(hi, hi, [(imm >> 2) & 1, (imm >> 3) & 1]);
                        self.write_yhi(d, rh);
                    }
                    self.write_xmm(d, rl);
                } else {
                    // selector: bit 1 of each quadword
                    let s = vidx(ins.op1_register())?;
                    let slo = self.read_xmm(s, types::I8X16);
                    let shi = if wide { self.read_yhi(s, types::I8X16) } else { slo };
                    let (clo, chi) = if wide { self.load_ymm_operand(ins, 2)? } else {
                        let v = self.load_xmm_v128(ins, 2, types::I8X16);
                        (v, v)
                    };
                    let mut out = [slo, shi];
                    for (h, (v, c)) in [(slo, clo), (shi, chi)].into_iter().enumerate().take(if wide { 2 } else { 1 }) {
                        let l0 = self.shuffle_i64x2(v, v, [0, 0]);
                        let l1 = self.shuffle_i64x2(v, v, [1, 1]);
                        let c = self.bitcast_v128(c, types::I64X2);
                        let sh = self.b.ins().iconst(types::I32, 62);
                        let c = self.b.ins().ishl(c, sh);
                        let sh = self.b.ins().iconst(types::I32, 63);
                        let mask = self.b.ins().sshr(c, sh);
                        let mask = self.bitcast_v128(mask, types::I8X16);
                        out[h] = self.b.ins().bitselect(mask, l1, l0);
                    }
                    self.write_xmm(d, out[0]);
                    if wide { self.write_yhi(d, out[1]); }
                }
            }
            Vbroadcastsd | Vpbroadcastq => {
                let d = vidx(ins.op0_register())?;
                let s = self.load_scalar_f64(ins, 1);
                let v = self.b.ins().splat(types::F64X2, s);
                self.write_xmm(d, v);
                if ins.op0_register().is_ymm() { self.write_yhi(d, v); }
            }
            Vpermpd | Vpermq => {
                let d = vidx(ins.op0_register())?;
                let (lo, hi) = self.load_ymm_operand(ins, 1)?;
                let imm = ins.immediate8();
                let s = |k: u8| (imm >> (2 * k)) & 3;
                let rl = self.shuffle_i64x2(lo, hi, [s(0), s(1)]);
                let rh = self.shuffle_i64x2(lo, hi, [s(2), s(3)]);
                self.write_ymm(d, rl, rh);
            }
            Vpermps | Vpermd => {
                // dst.u32[i] := src.u32[idx.u32[i] & 7]; swizzle gives 0 for byte indices past 15.
                let d = vidx(ins.op0_register())?;
                let ci = vidx(ins.op1_register())?;
                let (clo, chi) = self.read_ymm(ci);
                let (lo, hi) = self.load_ymm_operand(ins, 2)?;
                let mut out = [lo, hi];
                for (h, c) in [clo, chi].into_iter().enumerate() {
                    let c = self.bitcast_v128(c, types::I32X4);
                    let k = |s: &mut Self, x: i64| { let v = s.b.ins().iconst(types::I32, x); s.b.ins().splat(types::I32X4, v) };
                    let (seven, mul, base) = (k(self, 7), k(self, 0x0404_0404), k(self, 0x0302_0100));
                    let sel = self.b.ins().band(c, seven);
                    let sel = self.b.ins().imul(sel, mul);
                    let idx = self.b.ins().iadd(sel, base);
                    let idx = self.bitcast_v128(idx, types::I8X16);
                    let sixteen = self.b.ins().iconst(types::I8, 16);
                    let sixteen = self.b.ins().splat(types::I8X16, sixteen);
                    let idx2 = self.b.ins().isub(idx, sixteen);
                    let a = self.b.ins().swizzle(lo, idx);
                    let b = self.b.ins().swizzle(hi, idx2);
                    out[h] = self.b.ins().bor(a, b);
                }
                self.write_ymm(d, out[0], out[1]);
            }
            Vmovddup => {
                let d = vidx(ins.op0_register())?;
                let (lo, hi) = self.load_ymm_operand(ins, 1)?;
                let rl = self.shuffle_i64x2(lo, lo, [0, 0]);
                let rh = self.shuffle_i64x2(hi, hi, [0, 0]);
                self.write_ymm(d, rl, rh);
            }
            Vcvtps2pd => {
                let d = vidx(ins.op0_register())?;
                let v = self.load_xmm_v128(ins, 1, types::F32X4);
                let f: [Value; 4] = core::array::from_fn(|k| {
                    let x = self.b.ins().extractlane(v, k as u8);
                    self.b.ins().fpromote(types::F64, x)
                });
                self.write_xmm_lanes(d, types::F64X2, &f[..2]);
                let h = self.b.ins().scalar_to_vector(types::F64X2, f[2]);
                let h = self.b.ins().insertlane(h, f[3], 1);
                self.write_yhi(d, h);
            }
            Vcvtpd2ps => {
                let d = vidx(ins.op0_register())?;
                let (lo, hi) = self.load_ymm_operand(ins, 1)?;
                let mut f = Vec::new();
                for v in [lo, hi] {
                    let v = self.bitcast_v128(v, types::F64X2);
                    for k in 0..2u8 {
                        let x = self.b.ins().extractlane(v, k);
                        f.push(self.b.ins().fdemote(types::F32, x));
                    }
                }
                self.write_xmm_lanes(d, types::F32X4, &f);
            }
            _ => return Err(format!("lower_vex_direct: {m:?}")),
        }
        Ok(())
    }

    fn lower_vex256(&mut self, ins: &Instruction, stop_pc: u64) -> Result<Option<bool>, String> {
        let m = ins.mnemonic();
        match m {
            Mnemonic::Vextractf128 | Mnemonic::Vextracti128 => {
                let s = ymm_index(ins.op1_register()).ok_or("vextract src")?;
                let v = if ins.immediate8() & 1 != 0 { self.read_yhi(s, types::I8X16) } else { self.read_xmm(s, types::I8X16) };
                if ins.op0_kind() == OpKind::Register {
                    let d = xmm_index(ins.op0_register()).ok_or("vextract dst")?;
                    self.write_xmm(d, v);
                } else {
                    let a = self.effective_addr(ins);
                    self.store_xmm_mem(a, v);
                }
                return Ok(Some(false));
            }
            Mnemonic::Vinsertf128 | Mnemonic::Vinserti128 => {
                let d = ymm_index(ins.op0_register()).ok_or("vinsert dst")?;
                let s1 = ymm_index(ins.op1_register()).ok_or("vinsert src1")?;
                let (lo1, hi1) = self.read_ymm(s1);
                let v = self.load_xmm_v128(ins, 2, types::I8X16);
                let (lo, hi) = if ins.immediate8() & 1 != 0 { (lo1, v) } else { (v, hi1) };
                self.write_ymm(d, lo, hi);
                return Ok(Some(false));
            }
            Mnemonic::Vperm2f128 | Mnemonic::Vperm2i128 => {
                let d = ymm_index(ins.op0_register()).ok_or("vperm2 dst")?;
                let s1 = ymm_index(ins.op1_register()).ok_or("vperm2 src1")?;
                let (a_lo, a_hi) = self.read_ymm(s1);
                let (b_lo, b_hi) = self.load_ymm_operand(ins, 2)?;
                let imm = ins.immediate8();
                let z = self.zero_v128();
                let pick = |sel: u8| -> Value {
                    if sel & 8 != 0 {
                        return z;
                    }
                    [a_lo, a_hi, b_lo, b_hi][(sel & 3) as usize]
                };
                let lo = pick(imm & 0x0F);
                let hi = pick(imm >> 4);
                self.write_ymm(d, lo, hi);
                return Ok(Some(false));
            }
            Mnemonic::Vbroadcastss | Mnemonic::Vpbroadcastd => {
                let d = ymm_index(ins.op0_register()).ok_or("vbroadcast dst")?;
                let s = if ins.op1_kind() == OpKind::Memory {
                    self.load_scalar_f32(ins, 1)
                } else {
                    let x = xmm_index(ins.op1_register()).ok_or("vbroadcast src")?;
                    self.read_xmm_lane(x, types::F32X4, 0)
                };
                let v = self.b.ins().splat(types::F32X4, s);
                self.write_ymm(d, v, v);
                return Ok(Some(false));
            }
            Mnemonic::Vcvtdq2pd => {
                // ymm := 4 x f64 from 4 x i32 (xmm/m128)
                let d = ymm_index(ins.op0_register()).ok_or("vcvtdq2pd dst")?;
                let v = self.load_xmm_v128(ins, 1, types::I32X4);
                let mut half = [self.zero_v128(), self.zero_v128()];
                for (h, out) in half.iter_mut().enumerate() {
                    let z = self.zero_v128();
                    let mut acc = self.bitcast_v128(z, types::F64X2);
                    for k in 0..2u8 {
                        let x = self.b.ins().extractlane(v, (h as u8) * 2 + k);
                        let f = self.b.ins().fcvt_from_sint(types::F64, x);
                        acc = self.b.ins().insertlane(acc, f, k);
                    }
                    *out = self.bitcast_v128(acc, types::I8X16);
                }
                self.write_ymm(d, half[0], half[1]);
                return Ok(Some(false));
            }
            Mnemonic::Vcvttpd2dq | Mnemonic::Vcvtpd2dq => {
                // xmm := 4 x i32 from 4 x f64 (ymm/m256); out of range or NaN → 0x80000000.
                let d = xmm_index(ins.op0_register()).ok_or("vcvtpd2dq dst")?;
                let (lo, hi) = self.load_ymm_operand(ins, 1)?;
                let z = self.zero_v128();
                let mut acc = self.bitcast_v128(z, types::I32X4);
                let lo_ok = self.b.ins().f64const(-2147483649.0);
                let hi_ok = self.b.ins().f64const(2147483648.0);
                let indef = self.b.ins().iconst(types::I32, 0x8000_0000u32 as i64);
                for (h, src) in [lo, hi].into_iter().enumerate() {
                    let fv = self.bitcast_v128(src, types::F64X2);
                    for k in 0..2u8 {
                        let mut x = self.b.ins().extractlane(fv, k);
                        if ins.mnemonic() == Mnemonic::Vcvtpd2dq {
                            x = self.b.ins().nearest(x); // MXCSR default: round to nearest even
                        }
                        let a = self.b.ins().fcmp(FloatCC::GreaterThan, x, lo_ok);
                        let b = self.b.ins().fcmp(FloatCC::LessThan, x, hi_ok);
                        let ok = self.b.ins().band(a, b);
                        let t = self.b.ins().fcvt_to_sint_sat(types::I32, x);
                        let r = self.b.ins().select(ok, t, indef);
                        acc = self.b.ins().insertlane(acc, r, (h as u8) * 2 + k);
                    }
                }
                let r = self.bitcast_v128(acc, types::I8X16);
                self.write_xmm(d, r);
                return Ok(Some(false));
            }
            Mnemonic::Vpmovsxwd | Mnemonic::Vpmovzxwd if ins.op0_register().is_ymm() => {
                let d = ymm_index(ins.op0_register()).ok_or("vpmovxwd dst")?;
                let v = self.load_xmm_v128(ins, 1, types::I16X8);
                let signed = ins.mnemonic() == Mnemonic::Vpmovsxwd;
                let (lo, hi) = if signed {
                    (self.b.ins().swiden_low(v), self.b.ins().swiden_high(v))
                } else {
                    (self.b.ins().uwiden_low(v), self.b.ins().uwiden_high(v))
                };
                let lo = self.bitcast_v128(lo, types::I8X16);
                let hi = self.bitcast_v128(hi, types::I8X16);
                self.write_ymm(d, lo, hi);
                return Ok(Some(false));
            }
            Mnemonic::Vbroadcastf128 | Mnemonic::Vbroadcasti128 => {
                let d = ymm_index(ins.op0_register()).ok_or("vbroadcastf128 dst")?;
                let v = self.load_xmm_v128(ins, 1, types::I8X16);
                self.write_ymm(d, v, v);
                return Ok(Some(false));
            }
            _ => {}
        }
        if !is_lanewise_256(m) {
            return Ok(None);
        }
        let Some(twin) = vex256_twin(ins.code()) else { return Ok(None) };

        let mut l = *ins;
        l.set_code(twin);
        for i in 0..ins.op_count() {
            if ins.op_kind(i) == OpKind::Register {
                if let Some(y) = ymm_index(ins.op_register(i)) {
                    l.set_op_register(i, XMM_REGS[y]);
                }
            }
        }
        // Low lane.
        let r = self.lower_vex128(&l, stop_pc)?;
        if r != Some(false) {
            return Ok(r);
        }
        // High lane: same op on the upper halves, memory operand 16 bytes further on.
        if (0..l.op_count()).any(|i| l.op_kind(i) == OpKind::Memory) {
            l.set_memory_displacement64(l.memory_displacement64().wrapping_add(16));
        }
        let sh = lane_imm_shift(m);
        if sh != 0 {
            l.set_immediate8(ins.immediate8() >> sh);
        }
        std::mem::swap(&mut self.xmms, &mut self.ymm_hi);
        let r = self.lower_vex128(&l, stop_pc);
        std::mem::swap(&mut self.xmms, &mut self.ymm_hi);
        r
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn map_covers_hot_ds_mnemonics() {
        let m = vex_map();
        for (vex, legacy, shape) in [
            (Code::VEX_Vmovups_xmm_xmmm128, Code::Movups_xmm_xmmm128, VexShape::Same),
            (Code::VEX_Vmovups_xmmm128_xmm, Code::Movups_xmmm128_xmm, VexShape::Same),
            (Code::VEX_Vmovss_xmm_m32, Code::Movss_xmm_xmmm32, VexShape::Same),
            (Code::VEX_Vmovsd_m64_xmm, Code::Movsd_xmmm64_xmm, VexShape::Same),
            (Code::VEX_Vmovss_xmm_xmm_xmm, Code::Movss_xmm_xmmm32, VexShape::ThreeOp),
            (Code::VEX_Vmulps_xmm_xmm_xmmm128, Code::Mulps_xmm_xmmm128, VexShape::ThreeOp),
            (Code::VEX_Vxorps_xmm_xmm_xmmm128, Code::Xorps_xmm_xmmm128, VexShape::ThreeOp),
            (Code::VEX_Vinsertps_xmm_xmm_xmmm32_imm8, Code::Insertps_xmm_xmmm32_imm8, VexShape::ThreeOp),
            (Code::VEX_Vshufps_xmm_xmm_xmmm128_imm8, Code::Shufps_xmm_xmmm128_imm8, VexShape::ThreeOp),
            (Code::VEX_Vcomiss_xmm_xmmm32, Code::Comiss_xmm_xmmm32, VexShape::Same),
            (Code::VEX_Vcvtsi2ss_xmm_xmm_rm32, Code::Cvtsi2ss_xmm_rm32, VexShape::ThreeOp),
            (Code::VEX_Vpsrlq_xmm_xmm_imm8, Code::Psrlq_xmm_imm8, VexShape::ThreeOp),
            (Code::VEX_Vpermilps_xmm_xmmm128_imm8, Code::Pshufd_xmm_xmmm128_imm8, VexShape::Same),
        ] {
            assert_eq!(m.get(&vex), Some(&(legacy, shape)), "{vex:?}");
        }
        assert!(m.get(&Code::VEX_Vmovups_ymm_ymmm256).is_none());
        assert!(m.get(&Code::VEX_Vpermilpd_xmm_xmmm128_imm8).is_none());
    }

    #[test]
    fn ymm_twins() {
        assert_eq!(vex256_twin(Code::VEX_Vmovups_ymm_ymmm256), Some(Code::VEX_Vmovups_xmm_xmmm128));
        assert_eq!(vex256_twin(Code::VEX_Vmovups_ymmm256_ymm), Some(Code::VEX_Vmovups_xmmm128_xmm));
        assert_eq!(vex256_twin(Code::VEX_Vaddps_ymm_ymm_ymmm256), Some(Code::VEX_Vaddps_xmm_xmm_xmmm128));
        assert_eq!(vex256_twin(Code::VEX_Vpsrad_ymm_ymm_imm8), Some(Code::VEX_Vpsrad_xmm_xmm_imm8));
        // Mixed-width and register-count shift forms must not be lane-split.
        assert_eq!(vex256_twin(Code::VEX_Vcvtps2pd_ymm_xmmm128), None);
        assert_eq!(vex256_twin(Code::VEX_Vpsrad_ymm_ymm_xmmm128), None);
    }

    #[test]
    fn legacy_operand_counts_match() {
        let ops = |c: Code| format!("{c:?}").trim_start_matches("VEX_").split('_').count() - 1;
        for (&vex, &(legacy, shape)) in vex_map() {
            let want = if shape == VexShape::Same { ops(vex) } else { ops(vex) - 1 };
            assert_eq!(ops(legacy), want, "{vex:?} -> {legacy:?}");
        }
    }
}
