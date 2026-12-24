//! Whole-program register analysis for the ahead-of-time recompiler.
//!
//! For every guest function: which registers it needs from its caller (`inp`), which it hands back with a new value
//! that some caller still reads (`out`), and which it leaves changed (`clob`). With that each function becomes a real
//! ARM function whose guest registers are arguments, return values and locals instead of a trip through SeCpu.
//! Direct calls use exactly what the callee does, whatever convention the compiler picked; only calls through
//! pointers rely on the Win64 convention. A register the unwind info says the prologue saved is preserved.

use crate::decoder::{DecodedFunction, MappedPe};
use iced_x86::{FlowControl, Instruction, InstructionInfoFactory, Mnemonic, OpAccess, OpKind, Register};
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};

/// Register set: bits 0..16 GPR, 16..32 XMM (low 128 bits), 32..48 upper halves of YMM.
pub type Regs = u64;
pub const RSP: Regs = 1 << 4;
/// Registers with fixed places in every signature: rcx rdx r8 r9, xmm0-3; rax and xmm0 come back.
pub const STD_IN: Regs = (1 << 1) | (1 << 2) | (1 << 8) | (1 << 9) | (0xf << 16);
pub const STD_OUT: Regs = 1 | (1 << 16);
/// What a call through a pointer may change: rax rcx rdx r8-r11, xmm0-5, all upper halves.
pub const VOLATILE: Regs = 0x0f07 | (0x3f << 16) | (0xffff << 32);
/// Callee-saved: rbx rbp rsi rdi r12-r15, xmm6-15.
pub const NONVOL: Regs = 0xf0e8 | (0xffc0 << 16);
pub const ALL: Regs = 0xffff_ffff_ffff;

#[derive(Clone, Copy, Default, Debug)]
pub struct Sig {
    pub inp: Regs,
    pub out: Regs,
    pub clob: Regs,
    /// Reached through pointers (so it must fit the standard shape).
    pub taken: bool,
    /// The part of `inp` that only a call through a pointer might want (it is assumed to take every argument register).
    pub weak: Regs,
    /// A real function (called, or its address stored somewhere), not a piece of one that is only jumped to: it keeps
    /// the callee-saved registers and never looks at the caller's values in them, except to save them.
    pub func: bool,
}
pub type SigMap = HashMap<u64, Sig>;

impl Sig {
    pub fn extra_in(&self) -> Regs {
        self.inp & !(STD_IN | RSP)
    }
    pub fn extra_out(&self) -> Regs {
        self.out & !(STD_OUT | RSP)
    }
}

enum Ev {
    /// a run of plain instructions: read before written, surely written
    /// (`soft`: only stored or pushed, as a prologue does with the caller's registers)
    /// (`part`, `part_defs`: only an 8/16-bit part read / written)
    Run { uses: Regs, soft: Regs, part: Regs, defs: Regs, part_defs: Regs, mods: Regs },
    Call(Option<u64>),
}
enum End {
    Next,
    Ret,
    Tail(Option<u64>),
    /// indirect jump with recovered targets, plus "maybe a tail call"
    Stop,
}
struct Blk {
    ev: Vec<Ev>,
    end: End,
    succ: Vec<usize>,
}
pub struct Summary {
    blks: Vec<Blk>,
    pub saved: Regs,
    pub calls: Vec<u64>,
    /// `__security_check_cookie`: called between setting the result and `ret`, it changes nothing but rcx unless it
    /// ends the program.
    pub guard: bool,
}

fn reg_bits(r: Register) -> Option<(usize, Regs, bool)> {
    if let Some((i, w, _)) = crate::lower::gpr_info(r) {
        return Some((i, 1 << i, w >= 4));
    }
    if r.is_xmm() && r.number() < 16 {
        return Some((r.number(), 1 << (16 + r.number()), true));
    }
    if (r.is_ymm() || r.is_zmm()) && r.number() < 16 {
        return Some((r.number(), (1 << (16 + r.number())) | (1 << (32 + r.number())), true));
    }
    None
}

/// (read, surely overwritten, possibly written) registers of one instruction.
pub fn effects(f: &mut InstructionInfoFactory, ins: &Instruction) -> (Regs, Regs, Regs) {
    let m = ins.mnemonic();
    match m {
        Mnemonic::Vzeroupper => return (0, 0xffff << 32, 0xffff << 32),
        Mnemonic::Vzeroall => return (0, 0xffff_ffff << 16, 0xffff_ffff << 16),
        Mnemonic::Fxsave | Mnemonic::Xsave | Mnemonic::Fxrstor | Mnemonic::Xrstor => {
            let (mut u, d, w) = plain(f, ins);
            u |= 0xffff << 16;
            return (u, d, w | if matches!(m, Mnemonic::Fxrstor | Mnemonic::Xrstor) { 0xffff << 16 } else { 0 });
        }
        _ => {}
    }
    plain(f, ins)
}

fn plain(f: &mut InstructionInfoFactory, ins: &Instruction) -> (Regs, Regs, Regs) {
    let (mut u, mut d, mut w, mut merged, mut pu, mut pd) = (0, 0, 0, 0, 0, 0);
    let m = ins.mnemonic();
    // scalar conversions keep the untouched part of a register nobody cares about
    let keeps = match m {
        Mnemonic::Vcvtsi2ss | Mnemonic::Vcvtsi2sd | Mnemonic::Vcvtss2sd | Mnemonic::Vcvtsd2ss | Mnemonic::Vsqrtss | Mnemonic::Vsqrtsd
        | Mnemonic::Vrcpss | Mnemonic::Vrsqrtss | Mnemonic::Vroundss | Mnemonic::Vroundsd if ins.op2_register() != ins.op1_register() => ins.op1_register(),
        Mnemonic::Cvtsi2ss | Mnemonic::Cvtsi2sd | Mnemonic::Cvtss2sd | Mnemonic::Cvtsd2ss | Mnemonic::Sqrtss | Mnemonic::Sqrtsd
        | Mnemonic::Rcpss | Mnemonic::Rsqrtss | Mnemonic::Roundss | Mnemonic::Roundsd if ins.op1_register() != ins.op0_register() => ins.op0_register(),
        _ => Register::None,
    };
    let vex = ins.encoding() == iced_x86::EncodingKind::VEX;
    for ur in f.info(ins).used_registers() {
        let Some((_, mut bits, full)) = reg_bits(ur.register()) else { continue };
        let acc = ur.access();
        let writes = matches!(acc, OpAccess::Write | OpAccess::CondWrite | OpAccess::ReadWrite | OpAccess::ReadCondWrite);
        let reads = matches!(acc, OpAccess::Read | OpAccess::CondRead | OpAccess::ReadWrite | OpAccess::ReadCondWrite);
        if reads && ur.register() == keeps {
            merged |= bits;
        } else if reads && !full {
            pu |= bits;
        } else if reads {
            u |= bits;
        }
        if writes {
            if vex && bits >> 16 != 0 {
                // a VEX write defines the whole register (128-bit forms clear the upper half)
                bits |= (bits & (0xffff << 16)) << 16;
            }
            w |= bits;
            if acc == OpAccess::Write && full {
                d |= bits;
            } else if acc == OpAccess::Write {
                pd |= bits;
            }
        }
    }
    // values only carried along: a real read for argument registers, otherwise as good as nothing at function entry
    u |= merged & STD_IN;
    merged &= !u & !STD_IN;
    pd &= !(d | pu | u);
    SIDE.with(|x| x.set((merged, pu, pd)));
    // a plain store or push of a register other instructions do not need: remembered separately
    let stored = match ins.mnemonic() {
        Mnemonic::Push if ins.op0_kind() == OpKind::Register => ins.op0_register(),
        Mnemonic::Mov | Mnemonic::Movaps | Mnemonic::Movups | Mnemonic::Movdqa | Mnemonic::Movdqu | Mnemonic::Vmovaps | Mnemonic::Vmovups
        | Mnemonic::Vmovdqa | Mnemonic::Vmovdqu | Mnemonic::Movapd | Mnemonic::Movupd | Mnemonic::Vmovapd | Mnemonic::Vmovupd if ins.op0_kind() == OpKind::Memory && ins.op1_kind() == OpKind::Register => ins.op1_register(),
        _ => Register::None,
    };
    if stored.is_gpr64() || stored.is_xmm() {
        let (_, bits, _) = reg_bits(stored).unwrap_or((0, 0, true));
        let addr = [ins.memory_base(), ins.memory_index()].iter().filter_map(|&r| reg_bits(r)).fold(0, |a, x| a | x.1);
        let ok = NONVOL | if ins.mnemonic() == Mnemonic::Push { 1 } else { 0 };
        let soft = bits & ok & !addr;
        SIDE.with(|x| x.set((soft | merged, pu, pd)));
        u &= !soft;
    }
    (u, d & !u & !merged & !pu, w)
}
thread_local!(static SIDE: std::cell::Cell<(Regs, Regs, Regs)> = const { std::cell::Cell::new((0, 0, 0)) });

pub fn summarize(d: &DecodedFunction) -> Summary {
    let mut f = InstructionInfoFactory::new();
    let starts: Vec<u64> = d.block_starts.iter().copied().filter(|s| d.instructions.contains_key(s)).collect();
    let idx: HashMap<u64, usize> = starts.iter().enumerate().map(|(i, &s)| (s, i)).collect();
    let mut calls = BTreeSet::new();
    let mut saved = 0;
    for &r in d.saves.values() {
        saved |= 1 << r;
    }
    let mut blks = Vec::with_capacity(starts.len());
    for &s in &starts {
        let mut b = Blk { ev: Vec::new(), end: End::Next, succ: Vec::new() };
        let mut run = (0, 0, 0, 0, 0, 0);
        let mut pc = s;
        macro_rules! add {
            ($e:expr) => {{
                let (u, df, w) = $e;
                run.0 |= u & !run.1;
                let (sf, pu, pd) = SIDE.with(|x| x.replace((0, 0, 0)));
                run.3 |= sf & !run.1;
                run.4 |= pu & !run.1 & !run.5;
                run.5 |= pd | df;
                run.1 |= df;
                run.2 |= w;
            }};
        }
        macro_rules! flush {
            () => {
                if run != (0, 0, 0, 0, 0, 0) {
                    b.ev.push(Ev::Run { uses: run.0, soft: run.3, part: run.4, defs: run.1, part_defs: run.5, mods: run.2 });
                    #[allow(unused_assignments)]
                    { run = (0, 0, 0, 0, 0, 0); }
                }
            };
        }
        loop {
            let Some(ins) = d.instructions.get(&pc) else {
                flush!();
                b.end = End::Tail(Some(pc));
                calls.insert(pc);
                break;
            };
            if pc != s {
                if let Some(&n) = idx.get(&pc) {
                    flush!();
                    b.succ.push(n);
                    break;
                }
            }
            if d.saves.contains_key(&pc) {
                add!((RSP, 0, RSP));
                pc = ins.next_ip();
                continue;
            }
            let near = matches!(ins.op0_kind(), OpKind::NearBranch64 | OpKind::NearBranch32 | OpKind::NearBranch16);
            match ins.flow_control() {
                FlowControl::Call if ins.mnemonic() == Mnemonic::Call => {
                    let t = ins.near_branch_target();
                    if let Some(body) = d.inline_calls.get(&t) {
                        for i in body { add!(effects(&mut f, i)); }
                    } else if matches!(d.special_calls.get(&t), Some((1, _))) {
                        add!((1 << 1, 0, 0));
                    } else if matches!(d.special_calls.get(&t), Some((3, _))) {
                    } else {
                        flush!();
                        let known = !matches!(d.special_calls.get(&t), Some((2, _)));
                        b.ev.push(Ev::Call(known.then_some(t)));
                        if known { calls.insert(t); }
                    }
                }
                FlowControl::IndirectCall => {
                    add!(effects(&mut f, ins));
                    flush!();
                    b.ev.push(Ev::Call(None));
                }
                FlowControl::Return => {
                    flush!();
                    b.end = End::Ret;
                    break;
                }
                FlowControl::UnconditionalBranch if near => {
                    flush!();
                    let t = ins.near_branch_target();
                    match idx.get(&t) {
                        Some(&n) => b.succ.push(n),
                        None => { b.end = End::Tail(Some(t)); calls.insert(t); }
                    }
                    break;
                }
                FlowControl::ConditionalBranch => {
                    add!(effects(&mut f, ins));
                    flush!();
                    let mut far = None;
                    for t in [ins.near_branch_target(), ins.next_ip()] {
                        match idx.get(&t) { Some(&n) => b.succ.push(n), None => { far = Some(t); calls.insert(t); } }
                    }
                    if let Some(t) = far { b.end = End::Tail(Some(t)); }
                    break;
                }
                FlowControl::IndirectBranch => {
                    add!(effects(&mut f, ins));
                    flush!();
                    match d.switches.get(&pc) {
                        Some((exact, ts)) => {
                            for t in ts { if let Some(&n) = idx.get(t) { b.succ.push(n); } }
                            if !*exact { b.end = End::Tail(None); }
                        }
                        None => b.end = End::Tail(None),
                    }
                    break;
                }
                FlowControl::Exception => { add!(effects(&mut f, ins)); flush!(); b.end = End::Stop; break; }
                _ => add!(effects(&mut f, ins)),
            }
            pc = ins.next_ip();
        }
        blks.push(b);
    }
    let mut first = d.instructions.values().filter(|i| i.mnemonic() != Mnemonic::Nop);
    let guard = first.next().is_some_and(|i| i.mnemonic() == Mnemonic::Cmp && i.op0_register() == Register::RCX && i.is_ip_rel_memory_operand())
        && first.next().is_some_and(|i| i.mnemonic() == Mnemonic::Jne)
        && first.next().is_some_and(|i| i.mnemonic() == Mnemonic::Rol && i.op0_register() == Register::RCX && i.immediate8() == 16)
        && first.next().is_some_and(|i| i.mnemonic() == Mnemonic::Test && i.op0_register() == Register::CX);
    Summary { blks, saved, calls: calls.into_iter().collect(), guard }
}

impl Summary {
    fn callee(&self, t: Option<u64>, sigs: &SigMap) -> (Regs, Regs, Regs, Regs) {
        match t.and_then(|t| sigs.get(&t)) {
            Some(s) => (s.inp & !s.weak, s.out, s.clob, s.weak),
            None => (RSP, STD_OUT, VOLATILE, STD_IN),
        }
    }

    /// Recompute this function's signature from its callees'. `need(target, live)` reports what is read after a call.
    pub fn solve(&self, me: Sig, entry: usize, sigs: &SigMap, need: &mut dyn FnMut(Option<u64>, Regs)) -> Sig {
        if self.guard { return Sig { inp: 1 << 1 | RSP, weak: 0, out: 0, clob: 1 << 1, ..me }; }
        let mut clob = 0;
        for b in &self.blks {
            for e in &b.ev {
                clob |= match e { Ev::Run { mods, .. } => *mods, Ev::Call(t) => self.callee(*t, sigs).2 };
            }
            if let End::Tail(t) = b.end { clob |= self.callee(t, sigs).2; }
        }
        clob &= !(self.saved | RSP);
        if me.func { clob &= !NONVOL; }
        let hard = !me.func;
        let mut out = me.out;
        // the two result registers always come back, asked for or not
        out |= STD_OUT & clob;
        // What the function reads at entry; and, for the calls it makes, what is read after them. A real function passes
        // on at `ret` whatever its callers ask for, which counts for the second question but not for the first.
        let live = |through: Regs| {
            let mut live_in = vec![[0u64; 3]; self.blks.len()];
            loop {
                let mut change = false;
                for (i, b) in self.blks.iter().enumerate().rev() {
                    let l = self.at_end(b, through, out, &live_in, sigs, &mut |_, _| {});
                    let l = self.back(b, l, hard, sigs, &mut |_, _| {});
                    for k in 0..3 { if l[k] & !live_in[i][k] != 0 { live_in[i][k] |= l[k]; change = true; } }
                }
                if !change { break live_in; }
            }
        };
        let after = live(out);
        for b in &self.blks {
            let l = self.at_end(b, out, out, &after, sigs, need);
            self.back(b, l, hard, sigs, need);
        }
        let live_in = if hard { after } else { live(0) };
        let inp = me.inp & !me.weak | live_in[entry][0] | live_in[entry][1] | RSP;
        let weak = (me.weak | live_in[entry][2]) & !inp;
        Sig { inp: inp | weak, weak, out, clob, ..me }
    }

    /// `through`: results a mere piece of a function must pass along even where it did not set them itself.
    fn at_end(&self, b: &Blk, through: Regs, out: Regs, live_in: &[[Regs; 3]], sigs: &SigMap, need: &mut dyn FnMut(Option<u64>, Regs)) -> [Regs; 3] {
        let (mut l, mut low, mut weak) = (0, 0, 0);
        for &s in &b.succ { l |= live_in[s][0]; low |= live_in[s][1]; weak |= live_in[s][2]; }
        match b.end {
            End::Ret => l |= through,
            End::Tail(t) => {
                let (i, o, _, w) = self.callee(t, sigs);
                need(t, out);
                l |= i | (through & !o);
                weak |= w;
            }
            _ => {}
        }
        [l, low, weak]
    }

    fn back(&self, b: &Blk, [mut l, mut low, mut weak]: [Regs; 3], hard: bool, sigs: &SigMap, need: &mut dyn FnMut(Option<u64>, Regs)) -> [Regs; 3] {
        for e in b.ev.iter().rev() {
            match e {
                Ev::Run { uses, soft, part, defs, part_defs, .. } => {
                    l = (l & !defs) | uses | if hard { *soft } else { 0 };
                    low = (low & !part_defs) | part;
                    weak &= !defs;
                }
                Ev::Call(t) => {
                    need(*t, l | low);
                    let (i, o, c, w) = self.callee(*t, sigs);
                    l = (l & !(o | c)) | i | RSP;
                    low &= !(o | c);
                    weak = (weak & !(o | c)) | w;
                }
            }
        }
        [l, low, weak]
    }
}

/// Solve the whole program. `taken` = functions reached through pointers. Returns signatures and notes for the log.
pub fn analyse(sums: &BTreeMap<u64, (Summary, usize)>, taken: &HashSet<u64>, funcs: &BTreeSet<u64>, jobs: usize) -> (SigMap, Vec<String>) {
    let mut sigs: SigMap = sums.keys().map(|&k| (k, Sig { taken: taken.contains(&k), func: funcs.contains(&k), ..Default::default() })).collect();
    let mut callers: HashMap<u64, Vec<u64>> = HashMap::new();
    for (&k, (s, _)) in sums {
        for &c in &s.calls { callers.entry(c).or_default().push(k); }
    }
    let mut todo: Vec<u64> = sums.keys().copied().collect();
    let (mut rounds, mut odd) = (0, 0usize);
    while !todo.is_empty() {
        rounds += 1;
        let n = todo.len().div_ceil(jobs);
        let res: Vec<_> = std::thread::scope(|sc| {
            let hs: Vec<_> = todo.chunks(n).map(|c| { let sigs = &sigs; sc.spawn(move || {
                let mut r = Vec::new();
                let mut needs: HashMap<u64, Regs> = HashMap::new();
                let mut odd = 0;
                for &k in c {
                    let (s, e) = &sums[&k];
                    let new = s.solve(sigs[&k], *e, sigs, &mut |t, l| match t {
                        Some(t) if sums.contains_key(&t) => *needs.entry(t).or_default() |= l,
                        _ => if l & VOLATILE & !STD_OUT != 0 { odd += 1 },
                    });
                    r.push((k, new));
                }
                (r, needs, odd)
            }) }).collect();
            hs.into_iter().map(|h| h.join().unwrap()).collect()
        });
        let mut next = BTreeSet::new();
        odd = if rounds == 1 { 0 } else { odd };
        for (r, _, o) in &res {
            odd += o;
            for (k, new) in r {
                let old = sigs[k];
                if (old.inp, old.out, old.clob, old.weak) != (new.inp, new.out, new.clob, new.weak) {
                    sigs.insert(*k, Sig { out: if sums[k].0.guard { 0 } else { new.out | old.out }, ..*new });
                    if let Some(c) = callers.get(k) { next.extend(c.iter().copied()); }
                }
            }
        }
        for (_, needs, _) in res {
            for (t, l) in needs {
                if sums[&t].0.guard { continue; }
                let s = sigs.get_mut(&t).unwrap();
                let o = s.out | (l & s.clob);
                if o != s.out { s.out = o; next.insert(t); if let Some(c) = callers.get(&t) { next.extend(c.iter().copied()); } }
                // the callee's clobbers may grow later: look at its callers again when they do (callers list above)
            }
        }
        todo = next.into_iter().collect();
        if rounds > 5000 { break; }
    }
    let count = |f: &dyn Fn(&Sig) -> bool| sigs.values().filter(|s| f(s)).count();
    // once more over the final result: which odd registers, and where
    let bit = |b: usize| match b { 0..=15 => ["rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi","r8","r9","r10","r11","r12","r13","r14","r15"][b].to_string(), 16..=31 => format!("xmm{}", b - 16), _ => format!("yhi{}", b - 32) };
    let hist = |v: Vec<(Regs, u64)>| {
        let mut h: BTreeMap<usize, (usize, u64)> = BTreeMap::new();
        for (m, k) in v { for b in 0..48 { if m >> b & 1 != 0 { h.entry(b).or_insert((0, k)).0 += 1; } } }
        let mut h: Vec<_> = h.into_iter().collect();
        h.sort_by_key(|x| std::cmp::Reverse(x.1 .0));
        h.iter().take(14).map(|(b, (n, k))| format!("{}:{n}({k:x})", bit(*b))).collect::<Vec<_>>().join(" ")
    };
    let mut after = Vec::new();
    for (&k, (s, e)) in sums { s.solve(sigs[&k], *e, &sigs, &mut |t, l| if t.is_none() { after.push((l & VOLATILE & !STD_OUT, k)); }); }
    // functions whose own code reads an odd register (not only something they call)
    let own: SigMap = sigs.iter().map(|(&k, s)| (k, Sig { inp: s.inp & (STD_IN | RSP), out: s.out | s.clob, ..*s })).collect();
    let s_func = |k: u64| funcs.contains(&k);
    let mut roots: BTreeMap<usize, Vec<u64>> = BTreeMap::new();
    for (&k, (s, e)) in sums {
        let x = s.solve(Sig { inp: 0, out: 0, clob: 0, taken: true, func: s_func(k), weak: 0 }, *e, &own, &mut |_, _| {}).extra_in();
        for b in 0..48 { if x >> b & 1 != 0 { roots.entry(b).or_default().push(k); } }
    }
    let roots = roots.iter().map(|(b, v)| format!("{}:{}{:x?}", bit(*b), v.len(), v.iter().step_by(v.len().div_ceil(5)).collect::<Vec<_>>())).collect::<Vec<_>>().join(" ");
    let tk: Vec<_> = sigs.iter().filter(|(_, s)| s.taken).map(|(&k, s)| (s.extra_in(), k)).collect();
    let dr: Vec<_> = sigs.iter().filter(|(_, s)| !s.taken).map(|(&k, s)| (s.extra_in(), k)).collect();
    let notes = vec![
        format!("analysis rounds {rounds}{}", if todo.is_empty() { "" } else { " (NOT CONVERGED)" }),
        format!("stack check functions {:x?}", sums.iter().filter(|x| x.1 .0.guard).map(|x| x.0).collect::<Vec<_>>()),
        format!("functions {} (pieces {}) reached by pointer {}", sigs.len(), count(&|s| !s.func), count(&|s| s.taken)),
        format!("with registers beyond Win64 in {} out {}", count(&|s| s.extra_in() != 0), count(&|s| s.extra_out() != 0)),
        format!("  of those reached by pointer: in {} out {}", count(&|s| s.taken && s.extra_in() != 0), count(&|s| s.taken && s.extra_out() != 0)),
        format!("pointer-reached functions reading odd registers: {}", hist(tk)),
        format!("origins: {roots}"),
        format!("directly called ones: {}", hist(dr)),
        format!("read after a pointer call: {} of {}: {}", after.iter().filter(|x| x.0 != 0).count(), after.len(), hist(after)),
    ];
    (sigs, notes)
}

/// Prologue instructions that save a callee-saved register, from the unwind info: pc -> register bit number.
pub fn prologue_saves(pe: &MappedPe, lo: u64, ins: &BTreeMap<u64, Instruction>, out: &mut BTreeMap<u64, u8>) {
    let Some(info) = pe.unwind.get(&lo) else { return };
    let Some(h) = pe.slice_from(pe.base + *info as u64, 4) else { return };
    let (prolog, n) = (h[1] as u64, h[2] as usize);
    let Some(c) = pe.slice_from(pe.base + *info as u64 + 4, n * 2) else { return };
    let mut want: Vec<(u64, u8)> = Vec::new();
    let mut i = 0;
    while i < n && i * 2 + 1 < c.len() {
        let (at, op, reg) = (c[i * 2] as u64, c[i * 2 + 1] & 15, c[i * 2 + 1] >> 4);
        match op {
            0 => want.push((lo + at, reg)),
            4 | 5 => want.push((lo + at, reg)),
            8 | 9 => want.push((lo + at, reg + 16)),
            _ => {}
        }
        i += match op { 1 => if reg == 0 { 2 } else { 3 }, 4 | 8 => 2, 5 | 9 => 3, _ => 1 };
    }
    for (_, i) in ins.range(lo..lo + prolog) {
        let r = match i.mnemonic() {
            Mnemonic::Push => i.op0_register(),
            Mnemonic::Mov | Mnemonic::Movaps | Mnemonic::Movups | Mnemonic::Vmovaps | Mnemonic::Vmovups | Mnemonic::Movdqa | Mnemonic::Vmovdqa
                if i.op0_kind() == OpKind::Memory && i.op1_kind() == OpKind::Register => i.op1_register(),
            _ => continue,
        };
        let id = if r.is_gpr64() { r.number() as u8 } else if r.is_xmm() { r.number() as u8 + 16 } else { continue };
        // the code offset is the end of the instruction (or later, never earlier)
        if want.iter().any(|&(at, reg)| reg == id && at >= i.next_ip()) { out.insert(i.ip(), id); }
    }
}
