//! Cranelift IR -> LLVM IR text (ahead-of-time recompiler).
//!
//! lower*.rs turn guest x86-64 into Cranelift IR. This prints the same function as LLVM IR so that clang can
//! optimise it offline; the lifter and its tests stay shared by both back ends. Helper addresses come from the
//! table `re2_helpers` (i64 per HelperId), which the loader fills in after dlopen.

use cranelift_codegen::ir::condcodes::{FloatCC, IntCC};
use cranelift_codegen::ir::{
    types, AtomicRmwOp, Block, BlockArg, BlockCall, ExternalName, Function, GlobalValueData, Inst, InstructionData, Opcode,
    Type, Value,
};
use std::collections::BTreeSet;
use std::fmt::Write;

#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub enum Target {
    Aarch64,
    X86_64,
}

/// File-level text that must follow the functions: metadata and the declarations collected in `decls`.
pub struct Module {
    pub target: Target,
    pub body: String,
    decls: BTreeSet<String>,
    guest: std::collections::BTreeMap<String, String>,
    defined: std::collections::HashSet<String>,
    pointer_calls: bool,
    owns_stop: bool,
    /// Guest code range covered by the pointer-call table (16-byte slots).
    pub code_lo: u64,
    pub code_slots: u64,
    /// Lines of LLVM text a function may have; more is an error (clang time grows much faster than the size).
    pub max_lines: usize,
}

fn ty(t: Type) -> Result<&'static str, String> {
    Ok(match t {
        types::I8 => "i8",
        types::I16 => "i16",
        types::I32 => "i32",
        types::I64 => "i64",
        types::I128 => "i128",
        types::F32 => "float",
        types::F64 => "double",
        types::I8X16 => "<16 x i8>",
        types::I16X8 => "<8 x i16>",
        types::I32X4 => "<4 x i32>",
        types::I64X2 => "<2 x i64>",
        types::F32X4 => "<4 x float>",
        types::F64X2 => "<2 x double>",
        types::I8X8 => "<8 x i8>",
        types::I16X4 => "<4 x i16>",
        types::I32X2 => "<2 x i32>",
        types::F32X2 => "<2 x float>",
        _ => return Err(format!("type {t}")),
    })
}
/// The mangled suffix LLVM intrinsics use for a type.
fn suf(t: Type) -> String {
    let k = if t.lane_type().is_float() { "f" } else { "i" };
    let l = format!("{k}{}", t.lane_type().bits());
    if t.is_vector() { format!("v{}{l}", t.lane_count()) } else { l }
}
fn int_of(t: Type) -> Type {
    if t.lane_type().is_float() { t.as_truthy_pedantic() } else { t }
}
fn splat(t: Type, v: u64) -> String {
    if t.is_vector() {
        let l = ty(t.lane_type()).unwrap();
        let one = format!("{l} {v}");
        format!("<{}>", vec![one; t.lane_count() as usize].join(", "))
    } else {
        v.to_string()
    }
}

impl Module {
    pub fn new(target: Target) -> Self {
        Module { target, body: String::new(), decls: BTreeSet::new(), guest: Default::default(), defined: Default::default(), pointer_calls: false, owns_stop: false, code_lo: 0, code_slots: 0, max_lines: 600_000 }
    }

    /// Complete .ll file on its own.
    pub fn finish(self) -> String {
        self.finish_shard(true)
    }

    /// One of several files linked into the same library: only one of them owns the helper table.
    pub fn finish_shard(self, owns_helpers: bool) -> String {
        let triple = match self.target {
            Target::Aarch64 => "aarch64-linux-android29",
            Target::X86_64 => "x86_64-unknown-linux-gnu",
        };
        let tab = if owns_helpers { "@re2_helpers = global [32 x i64] zeroinitializer, align 8" } else { "@re2_helpers = external global [32 x i64], align 8" };
        let mut s = format!("target triple = \"{triple}\"\n\n{tab}\n\n{}", self.body);
        for (n, d) in &self.guest {
            if !self.defined.contains(n) { let _ = writeln!(s, "{d}"); }
        }
        if self.pointer_calls && !owns_helpers {
            let _ = writeln!(s, "declare hidden {{ i64, <16 x i8> }} @re2_slow(ptr, i64, i64, i64, i64, i64, <16 x i8>, <16 x i8>, <16 x i8>, <16 x i8>, i64) #0\n@re2_code = external hidden global [{} x i32], align 4", self.code_slots + 1);
        }
        for d in &self.decls {
            if self.owns_stop && d.contains("@re2_stop(") { continue; }
            let _ = writeln!(s, "{d}");
        }
        // Guest memory and the CPU state never overlap: two unrelated types for alias analysis.
        s.push_str("\nattributes #0 = { nounwind \"denormal-fp-math\"=\"dynamic,dynamic\" \"no-trapping-math\"=\"true\" }\n");
        s.push_str("!0 = !{!\"re2\"}\n!1 = !{!\"cpu\", !0, i64 0}\n!2 = !{!\"guest\", !0, i64 0}\n!3 = !{!1, !1, i64 0}\n!4 = !{!2, !2, i64 0}\n!5 = !{}\n");
        s
    }

    /// The pieces the native-ABI functions share: call through a pointer the table does not know, and the error stop.
    pub fn add_native_support(&mut self) {
        self.pointer_calls = true;
        let _ = write!(self.body, r#"@re2_code = hidden global [{n} x i32] zeroinitializer, align 4
define hidden {{ i64, <16 x i8> }} @re2_slow(ptr %cpu, i64 %rsp, i64 %rcx, i64 %rdx, i64 %r8, i64 %r9, <16 x i8> %x0, <16 x i8> %x1, <16 x i8> %x2, <16 x i8> %x3, i64 %target) #0 {{
"#, n = self.code_slots + 1);
        let mut o = String::new();
        let mut st = |name: &str, t: &str, off: i64| {
            let _ = writeln!(o, "  %p{off} = getelementptr inbounds i8, ptr %cpu, i64 {off}\n  store {t} {name}, ptr %p{off}, align 8");
        };
        for (n, off) in [("%rcx", 8), ("%rdx", 16), ("%r8", 64), ("%r9", 72)] { st(n, "i64", off); }
        for k in 0..4 { st(&format!("%x{k}"), "<16 x i8>", 152 + 16 * k); }
        self.body.push_str(&o);
        self.body.push_str(r#"  %ps = getelementptr inbounds i8, ptr %cpu, i64 32
  %up = add i64 %rsp, 8
  store i64 %up, ptr %ps, align 8
  %rp = inttoptr i64 %rsp to ptr
  %resume = load i64, ptr %rp, align 1
  %h = load i64, ptr getelementptr inbounds ([32 x i64], ptr @re2_helpers, i64 0, i64 6), align 8
  %hp = inttoptr i64 %h to ptr
  %rc = call i32 %hp(ptr %cpu, i64 %target, i64 %resume)
  %bad = icmp ne i32 %rc, 0
  br i1 %bad, label %stop, label %ok
stop:
  call void @re2_stop(ptr %cpu, i32 %rc)
  unreachable
ok:
  %a = load i64, ptr %cpu, align 8
  %xp = getelementptr inbounds i8, ptr %cpu, i64 152
  %x = load <16 x i8>, ptr %xp, align 8
  %r0 = insertvalue { i64, <16 x i8> } poison, i64 %a, 0
  %r1 = insertvalue { i64, <16 x i8> } %r0, <16 x i8> %x, 1
  ret { i64, <16 x i8> } %r1
}
define hidden void @re2_stop(ptr %cpu, i32 %rc) cold noreturn noinline {
  %h = load i64, ptr getelementptr inbounds ([32 x i64], ptr @re2_helpers, i64 0, i64 31), align 8
  %hp = inttoptr i64 %h to ptr
  call void %hp(ptr %cpu, i32 %rc)
  unreachable
}
"#);
        self.decls.remove("declare hidden void @re2_stop(ptr, i32) cold noreturn");
        self.owns_stop = true;
    }

    /// `f_<va>` for a function that was not converted: hand the state to the runtime, which compiles or finds it.
    pub fn add_fallback(&mut self, va: u64, sig: &crate::abi::Sig) {
        self.pointer_calls = true;
        self.decls.insert("declare hidden void @re2_stop(ptr, i32) cold noreturn".into());
        let (i, o) = crate::lower::native_layout(sig);
        let t = |v: bool| if v { "<16 x i8>" } else { "i64" };
        let rt = format!("{{ {} }}", o.iter().map(|&(_, v)| t(v)).collect::<Vec<_>>().join(", "));
        let params: Vec<String> = i.iter().map(|&(off, v)| format!("{} %a{off}", t(v))).collect();
        let mut s = format!("define hidden {rt} @f_{va:x}(ptr %cpu, {}) #0 {{\n  %rp = inttoptr i64 %a32 to ptr\n  %resume = load i64, ptr %rp, align 1\n  %up = add i64 %a32, 8\n", params.join(", "));
        for &(off, v) in &i {
            let x = if off == 32 { "%up".to_string() } else { format!("%a{off}") };
            let _ = writeln!(s, "  %p{off} = getelementptr inbounds i8, ptr %cpu, i64 {off}\n  store {} {x}, ptr %p{off}, align 8", t(v));
        }
        let _ = writeln!(s, "  %h = load i64, ptr getelementptr inbounds ([32 x i64], ptr @re2_helpers, i64 0, i64 6), align 8\n  %hp = inttoptr i64 %h to ptr\n  %rc = call i32 %hp(ptr %cpu, i64 {va}, i64 %resume)\n  %bad = icmp ne i32 %rc, 0\n  br i1 %bad, label %stop, label %ok\nstop:\n  call void @re2_stop(ptr %cpu, i32 %rc)\n  unreachable\nok:");
        let mut last = "poison".to_string();
        for (k, &(off, v)) in o.iter().enumerate() {
            let _ = writeln!(s, "  %q{k} = getelementptr inbounds i8, ptr %cpu, i64 {off}\n  %x{k} = load {0}, ptr %q{k}, align 8\n  %r{k} = insertvalue {rt} {last}, {0} %x{k}, {k}", t(v));
            last = format!("%r{k}");
        }
        let _ = writeln!(s, "  ret {rt} {last}\n}}\n");
        self.body.push_str(&s);
        self.defined.insert(format!("@f_{va:x}"));
    }

    /// `p_<va>`: what a call through a pointer enters when `f_<va>` takes or returns more than a Win64 function does.
    /// Such a caller knows nothing about the extra registers, so they are undefined.
    pub fn add_pointer_adapter(&mut self, va: u64, sig: &crate::abi::Sig) {
        let (i, o) = crate::lower::native_layout(sig);
        let t = |v: bool| if v { "<16 x i8>" } else { "i64" };
        let std_in = [32, 8, 16, 64, 72, 152, 168, 184, 200];
        let std_out = [0, 152];
        let mut params = vec!["ptr %cpu".to_string()];
        for off in std_in { params.push(format!("{} %a{off}", t(off >= 152))); }
        let mut args = vec!["ptr %cpu".to_string()];
        for &(off, v) in &i {
            args.push(if std_in.contains(&(off as i32)) { format!("{} %a{off}", t(v)) } else { format!("{} undef", t(v)) });
        }
        let rt = format!("{{ {} }}", o.iter().map(|&(_, v)| t(v)).collect::<Vec<_>>().join(", "));
        let base = "{ i64, <16 x i8> }";
        let mut s = format!("define hidden {base} @p_{va:x}({}) #0 {{\n  %r = tail call {rt} @f_{va:x}({}) #0\n", params.join(", "), args.join(", "));
        let mut last = "poison".to_string();
        for (k, want) in std_out.iter().enumerate() {
            let at = o.iter().position(|&(off, _)| off as i32 == *want).unwrap();
            let _ = writeln!(s, "  %e{k} = extractvalue {rt} %r, {at}\n  %b{k} = insertvalue {base} {last}, {} %e{k}, {k}", t(k == 1));
            last = format!("%b{k}");
        }
        let _ = writeln!(s, "  ret {base} {last}\n}}\n");
        self.body.push_str(&s);
    }

    /// `g_<va>`: entry from the runtime (state in SeCpu) to the native function `f_<va>`.
    pub fn add_entry(&mut self, va: u64, sig: &crate::abi::Sig) {
        let (i, o) = crate::lower::native_layout(sig);
        let t = |v: bool| if v { "<16 x i8>" } else { "i64" };
        let mut s = format!("define hidden i32 @g_{va:x}(ptr %cpu) #0 {{\n");
        let mut args = vec!["ptr %cpu".to_string()];
        for (k, &(off, v)) in i.iter().enumerate() {
            let _ = writeln!(s, "  %p{k} = getelementptr inbounds i8, ptr %cpu, i64 {off}\n  %a{k} = load {}, ptr %p{k}, align 8", t(v));
            args.push(format!("{} %a{k}", t(v)));
        }
        let rt: Vec<&str> = o.iter().map(|&(_, v)| t(v)).collect();
        let rt = format!("{{ {} }}", rt.join(", "));
        let _ = writeln!(s, "  %rp = inttoptr i64 %a0 to ptr\n  %ret = load i64, ptr %rp, align 1\n  %r = call {rt} @f_{va:x}({}) #0", args.join(", "));
        for (k, &(off, v)) in o.iter().enumerate() {
            let _ = writeln!(s, "  %o{k} = extractvalue {rt} %r, {k}\n  %q{k} = getelementptr inbounds i8, ptr %cpu, i64 {off}\n  store {} %o{k}, ptr %q{k}, align 8", t(v));
        }
        let _ = writeln!(s, "  %up = add i64 %a0, 8\n  store i64 %up, ptr %p0, align 8\n  %ip = getelementptr inbounds i8, ptr %cpu, i64 128\n  store i64 %ret, ptr %ip, align 8\n  ret i32 0\n}}\n");
        self.body.push_str(&s);
    }

    fn m_lines(&self) -> usize { self.max_lines }

    /// Append `func` as `@name`. The function must be the one built by lower.rs (first parameter = SeCpu *).
    pub fn add(&mut self, func: &Function, name: &str) -> Result<(), String> {
        let mut e = Emit { m: self, f: func, out: String::new(), tmp: 0, edges: String::new(), nedge: 0 };
        e.run(name)?;
        let out = std::mem::take(&mut e.out);
        if out.bytes().filter(|&c| c == b'\n').count() > self.m_lines() { return Err(format!("too big for clang: {name}")); }
        self.body.push_str(&out);
        self.defined.insert(format!("@{name}"));
        Ok(())
    }
}

struct Emit<'a> {
    m: &'a mut Module,
    f: &'a Function,
    out: String,
    edges: String,
    tmp: u32,
    nedge: u32,
}

impl Emit<'_> {
    fn v(&self, v: Value) -> String {
        format!("%{}", self.f.dfg.resolve_aliases(v))
    }
    fn vt(&self, v: Value) -> Type {
        self.f.dfg.value_type(v)
    }
    fn t(&mut self) -> String {
        self.tmp += 1;
        format!("%t{}", self.tmp)
    }
    fn l(&mut self, s: String) {
        self.out.push_str("  ");
        self.out.push_str(&s);
        self.out.push('\n');
    }
    fn intr(&mut self, name: &str, ret: Type, args: &[Type], extra: &str) -> Result<(), String> {
        let mut a = Vec::new();
        for &x in args {
            a.push(ty(x)?.to_string());
        }
        if !extra.is_empty() {
            a.push(extra.to_string());
        }
        self.m.decls.insert(format!("declare {} @{name}({})", ty(ret)?, a.join(", ")));
        Ok(())
    }
    /// Value `v` as an integer (vector) of the same shape.
    fn as_int(&mut self, v: Value) -> Result<(String, Type), String> {
        let t = self.vt(v);
        let i = int_of(t);
        if i == t {
            return Ok((self.v(v), t));
        }
        let x = self.t();
        let s = format!("{x} = bitcast {} {} to {}", ty(t)?, self.v(v), ty(i)?);
        self.l(s);
        Ok((x, i))
    }
    fn ptr(&mut self, base: Value, off: i64) -> String {
        let mut a = self.v(base);
        if off != 0 {
            let x = self.t();
            self.l(format!("{x} = add i64 {a}, {off}"));
            a = x;
        }
        let p = self.t();
        self.l(format!("{p} = inttoptr i64 {a} to ptr"));
        p
    }
    /// Address, alignment and alias tag of a plain access.
    fn mem(&mut self, base: Value, off: i64, size: u32) -> (String, u32, &'static str) {
        if self.is_cpu(base) {
            let p = self.t();
            self.l(format!("{p} = getelementptr inbounds i8, ptr %cpu, i64 {off}"));
            let al = [8u32, 4, 2, 1].into_iter().find(|&a| a <= size.max(1) && off % a as i64 == 0).unwrap();
            return (p, al, "!3");
        }
        (self.ptr(base, off), 1, "!4")
    }
    fn is_cpu(&self, v: Value) -> bool {
        let e = self.f.layout.entry_block().unwrap();
        self.f.dfg.resolve_aliases(v) == self.f.dfg.block_params(e)[0]
    }
    fn args(&self, c: &BlockCall) -> Result<Vec<Value>, String> {
        c.args(&self.f.dfg.value_lists)
            .map(|a| match a {
                BlockArg::Value(v) => Ok(v),
                _ => Err("exception block argument".to_string()),
            })
            .collect()
    }
    /// Label to branch to. An edge that passes arguments gets a small block of its own, which the phis name.
    fn edge(&mut self, c: &BlockCall) -> Result<String, String> {
        let b = c.block(&self.f.dfg.value_lists);
        if self.args(c)?.is_empty() {
            return Ok(format!("%{b}"));
        }
        let _ = writeln!(self.edges, "e{}:\n  br label %{b}", self.nedge);
        self.nedge += 1;
        Ok(format!("%e{}", self.nedge - 1))
    }

    fn run(&mut self, name: &str) -> Result<(), String> {
        let f = self.f;
        let entry = f.layout.entry_block().ok_or("no entry")?;
        // incoming edges of every block with parameters, numbered in the order edge() meets them
        let mut inc: std::collections::HashMap<Block, Vec<(u32, Vec<Value>)>> = Default::default();
        let mut n = 0;
        for b in f.layout.blocks() {
            let Some(last) = f.layout.last_inst(b) else { continue };
            for c in f.dfg.insts[last].branch_destination(&f.dfg.jump_tables, &f.dfg.exception_tables) {
                let a = self.args(c)?;
                if !a.is_empty() {
                    inc.entry(c.block(&f.dfg.value_lists)).or_default().push((n, a));
                    n += 1;
                }
            }
        }
        let mut ps0 = vec!["ptr %cpu".to_string()];
        for &p in &f.dfg.block_params(entry)[1..] {
            ps0.push(format!("{} {}", ty(self.vt(p))?, self.v(p)));
        }
        let ret = self.ret_type(&f.signature)?;
        let _ = writeln!(self.out, "define {}{ret} @{name}({}) #0 {{", if f.signature.returns.len() > 1 { "hidden " } else { "" }, ps0.join(", "));
        for b in f.layout.blocks() {
            let _ = writeln!(self.out, "{b}:");
            let ps = f.dfg.block_params(b).to_vec();
            if b == entry {
                self.l(format!("{} = ptrtoint ptr %cpu to i64", self.v(ps[0])));
            } else {
                for (i, &p) in ps.iter().enumerate() {
                    let Some(es) = inc.get(&b) else {
                        // unreachable block
                        self.l(format!("{} = freeze {} poison", self.v(p), ty(self.vt(p))?));
                        continue;
                    };
                    let from: Vec<String> = es.iter().map(|(k, a)| format!("[ {}, %e{k} ]", self.v(a[i]))).collect();
                    self.l(format!("{} = phi {} {}", self.v(p), ty(self.vt(p))?, from.join(", ")));
                }
            }
            for i in f.layout.block_insts(b) {
                self.inst(i).map_err(|e| format!("{e} [{}]", f.dfg.display_inst(i)))?;
            }
        }
        let e = std::mem::take(&mut self.edges);
        self.out.push_str(&e);
        self.out.push_str("}\n\n");
        Ok(())
    }

    fn ret_type(&self, s: &cranelift_codegen::ir::Signature) -> Result<String, String> {
        Ok(match s.returns.len() {
            0 => "void".to_string(),
            1 => ty(s.returns[0].value_type)?.to_string(),
            _ => {
                let v: Result<Vec<_>, _> = s.returns.iter().map(|p| ty(p.value_type)).collect();
                format!("{{ {} }}", v?.join(", "))
            }
        })
    }

    fn shift(&mut self, op: &str, r: &str, x: Value, y: Value) -> Result<(), String> {
        let t = self.vt(x);
        let bits = t.lane_type().bits() as u64;
        // the amount is a scalar of any integer type, taken modulo the lane width
        let yt = self.vt(y);
        let m = self.t();
        self.l(format!("{m} = and {} {}, {}", ty(yt)?, self.v(y), bits - 1));
        let lt = t.lane_type();
        let mut a = m.clone();
        if yt != lt {
            a = self.t();
            let how = if yt.bits() > lt.bits() { "trunc" } else { "zext" };
            self.l(format!("{a} = {how} {} {m} to {}", ty(yt)?, ty(lt)?));
        }
        if t.is_vector() {
            a = self.splat_val(t, &a)?;
        }
        self.l(format!("{r} = {op} {} {}, {a}", ty(t)?, self.v(x)));
        Ok(())
    }
    fn splat_val(&mut self, t: Type, a: &str) -> Result<String, String> {
        let (i, s) = (self.t(), self.t());
        self.l(format!("{i} = insertelement {} poison, {} {a}, i32 0", ty(t)?, ty(t.lane_type())?));
        self.l(format!("{s} = shufflevector {0} {i}, {0} poison, <{1} x i32> zeroinitializer", ty(t)?, t.lane_count()));
        Ok(s)
    }

    fn inst(&mut self, i: Inst) -> Result<(), String> {
        use Opcode::*;
        let f = self.f;
        let d = f.dfg.insts[i];
        let op = d.opcode();
        let res = f.dfg.inst_results(i);
        let r = res.first().map(|&v| self.v(v)).unwrap_or_default();
        let rt = res.first().map(|&v| self.vt(v)).unwrap_or(types::INVALID);
        let a: Vec<Value> = d.arguments(&f.dfg.value_lists).to_vec();
        match (op, d) {
            (Iconst, InstructionData::UnaryImm { imm, .. }) if imm.bits() == crate::lower::NO_VALUE => self.l(format!("{r} = add i64 undef, 0")),
            (Iconst, InstructionData::UnaryImm { imm, .. }) => {
                let bits = rt.bits();
                let v = imm.bits() as u64 & if bits >= 64 { u64::MAX } else { (1u64 << bits) - 1 };
                self.l(format!("{r} = add {} 0, {v}", ty(rt)?));
            }
            (F32const, InstructionData::UnaryIeee32 { imm, .. }) => self.l(format!("{r} = bitcast i32 {} to float", imm.bits())),
            (F64const, InstructionData::UnaryIeee64 { imm, .. }) => self.l(format!("{r} = bitcast i64 {} to double", imm.bits())),
            (Vconst, InstructionData::UnaryConst { constant_handle, .. }) => {
                let b: Vec<String> = f.dfg.constants.get(constant_handle).iter().map(|x| format!("i8 {x}")).collect();
                self.l(format!("{r} = bitcast <{} x i8> <{}> to {}", b.len(), b.join(", "), ty(rt)?));
            }
            (Iadd | Isub | Imul | Udiv | Sdiv | Urem | Srem, _) => {
                let o = match op { Iadd => "add", Isub => "sub", Imul => "mul", Udiv => "udiv", Sdiv => "sdiv", Urem => "urem", _ => "srem" };
                self.l(format!("{r} = {o} {} {}, {}", ty(rt)?, self.v(a[0]), self.v(a[1])));
            }
            (Band | Bor | Bxor, _) => {
                let o = match op { Band => "and", Bor => "or", _ => "xor" };
                let (x, it) = self.as_int(a[0])?;
                let (y, _) = self.as_int(a[1])?;
                if it == rt {
                    self.l(format!("{r} = {o} {} {x}, {y}", ty(it)?));
                } else {
                    let z = self.t();
                    self.l(format!("{z} = {o} {} {x}, {y}", ty(it)?));
                    self.l(format!("{r} = bitcast {} {z} to {}", ty(it)?, ty(rt)?));
                }
            }
            (Bnot, _) => {
                let (x, it) = self.as_int(a[0])?;
                let ones = splat(it, if it.lane_type().bits() == 64 { u64::MAX } else { (1u64 << it.lane_type().bits()) - 1 });
                if it == rt {
                    self.l(format!("{r} = xor {} {x}, {ones}", ty(it)?));
                } else {
                    let z = self.t();
                    self.l(format!("{z} = xor {} {x}, {ones}", ty(it)?));
                    self.l(format!("{r} = bitcast {} {z} to {}", ty(it)?, ty(rt)?));
                }
            }
            (Umulhi | Smulhi, _) => {
                let (n, t) = (rt.bits(), ty(rt)?);
                let k = if op == Umulhi { "zext" } else { "sext" };
                let (x, y, m, h) = (self.t(), self.t(), self.t(), self.t());
                self.l(format!("{x} = {k} {t} {} to i{}", self.v(a[0]), n * 2));
                self.l(format!("{y} = {k} {t} {} to i{}", self.v(a[1]), n * 2));
                self.l(format!("{m} = mul i{} {x}, {y}", n * 2));
                self.l(format!("{h} = lshr i{} {m}, {n}", n * 2));
                self.l(format!("{r} = trunc i{} {h} to {t}", n * 2));
            }
            (Ineg, _) => {
                let z = if rt.is_vector() { "zeroinitializer" } else { "0" };
                self.l(format!("{r} = sub {} {z}, {}", ty(rt)?, self.v(a[0])));
            }
            (Ishl, _) => self.shift("shl", &r, a[0], a[1])?,
            (Ushr, _) => self.shift("lshr", &r, a[0], a[1])?,
            (Sshr, _) => self.shift("ashr", &r, a[0], a[1])?,
            (Rotl | Rotr, _) => {
                if rt.is_vector() { return Err("vector rotate".into()); }
                let yt = self.vt(a[1]);
                let mut y = self.v(a[1]);
                if yt != rt {
                    let z = self.t();
                    let how = if yt.bits() > rt.bits() { "trunc" } else { "zext" };
                    self.l(format!("{z} = {how} {} {y} to {}", ty(yt)?, ty(rt)?));
                    y = z;
                }
                let n = format!("llvm.fsh{}.{}", if op == Rotl { "l" } else { "r" }, suf(rt));
                self.intr(&n, rt, &[rt, rt, rt], "")?;
                let (t, x) = (ty(rt)?, self.v(a[0]));
                self.l(format!("{r} = call {t} @{n}({t} {x}, {t} {x}, {t} {y})"));
            }
            (Clz | Ctz | Iabs, _) => {
                let n = format!("llvm.{}.{}", match op { Clz => "ctlz", Ctz => "cttz", _ => "abs" }, suf(rt));
                self.intr(&n, rt, &[rt], "i1")?;
                self.l(format!("{r} = call {0} @{n}({0} {1}, i1 false)", ty(rt)?, self.v(a[0])));
            }
            (Popcnt | Bswap | Sqrt | Nearest | Trunc | Floor | Ceil | Fabs, _) => {
                let n = match op {
                    Popcnt => "ctpop", Bswap => "bswap", Sqrt => "sqrt", Nearest => "roundeven",
                    Trunc => "trunc", Floor => "floor", Ceil => "ceil", _ => "fabs",
                };
                let n = format!("llvm.{n}.{}", suf(rt));
                self.intr(&n, rt, &[rt], "")?;
                self.l(format!("{r} = call {0} @{n}({0} {1})", ty(rt)?, self.v(a[0])));
            }
            (Umin | Umax | Smin | Smax | UaddSat | SaddSat | UsubSat | SsubSat | Fmin | Fmax, _) => {
                let n = match op {
                    Umin => "umin", Umax => "umax", Smin => "smin", Smax => "smax", UaddSat => "uadd.sat", SaddSat => "sadd.sat",
                    UsubSat => "usub.sat", SsubSat => "ssub.sat", Fmin => "minimum", _ => "maximum",
                };
                let n = format!("llvm.{n}.{}", suf(rt));
                self.intr(&n, rt, &[rt, rt], "")?;
                self.l(format!("{r} = call {0} @{n}({0} {1}, {0} {2})", ty(rt)?, self.v(a[0]), self.v(a[1])));
            }
            (Fadd | Fsub | Fmul | Fdiv, _) => {
                let o = match op { Fadd => "fadd", Fsub => "fsub", Fmul => "fmul", _ => "fdiv" };
                self.l(format!("{r} = {o} {} {}, {}", ty(rt)?, self.v(a[0]), self.v(a[1])));
            }
            (Fneg, _) => self.l(format!("{r} = fneg {} {}", ty(rt)?, self.v(a[0]))),
            (Uextend | Sextend | Ireduce | Fpromote | Fdemote | FcvtFromSint | FcvtFromUint, _) => {
                let o = match op {
                    Uextend => "zext", Sextend => "sext", Ireduce => "trunc", Fpromote => "fpext", Fdemote => "fptrunc",
                    FcvtFromSint => "sitofp", _ => "uitofp",
                };
                self.l(format!("{r} = {o} {} {} to {}", ty(self.vt(a[0]))?, self.v(a[0]), ty(rt)?));
            }
            (FcvtToSintSat, _) => {
                let at = self.vt(a[0]);
                let n = format!("llvm.fptosi.sat.{}.{}", suf(rt), suf(at));
                self.intr(&n, rt, &[at], "")?;
                self.l(format!("{r} = call {} @{n}({} {})", ty(rt)?, ty(at)?, self.v(a[0])));
            }
            (SwidenLow | SwidenHigh | UwidenLow | UwidenHigh, _) => {
                let at = self.vt(a[0]);
                let h = at.lane_count() / 2;
                let hi = matches!(op, SwidenHigh | UwidenHigh);
                let m: Vec<String> = (0..h).map(|k| format!("i32 {}", if hi { k + h } else { k })).collect();
                let z = self.t();
                self.l(format!("{z} = shufflevector {0} {1}, {0} poison, <{h} x i32> <{2}>", ty(at)?, self.v(a[0]), m.join(", ")));
                let o = if matches!(op, SwidenLow | SwidenHigh) { "sext" } else { "zext" };
                self.l(format!("{r} = {o} <{h} x {}> {z} to {}", ty(at.lane_type())?, ty(rt)?));
            }
            (Icmp, InstructionData::IntCompare { cond, .. }) => {
                let c = match cond {
                    IntCC::Equal => "eq", IntCC::NotEqual => "ne", IntCC::SignedLessThan => "slt", IntCC::SignedGreaterThanOrEqual => "sge",
                    IntCC::SignedGreaterThan => "sgt", IntCC::SignedLessThanOrEqual => "sle", IntCC::UnsignedLessThan => "ult",
                    IntCC::UnsignedGreaterThanOrEqual => "uge", IntCC::UnsignedGreaterThan => "ugt", IntCC::UnsignedLessThanOrEqual => "ule",
                };
                self.cmp(&r, rt, "icmp", c, a[0], a[1])?;
            }
            (Fcmp, InstructionData::FloatCompare { cond, .. }) => {
                let c = match cond {
                    FloatCC::Ordered => "ord", FloatCC::Unordered => "uno", FloatCC::Equal => "oeq", FloatCC::NotEqual => "une",
                    FloatCC::OrderedNotEqual => "one", FloatCC::UnorderedOrEqual => "ueq", FloatCC::LessThan => "olt",
                    FloatCC::LessThanOrEqual => "ole", FloatCC::GreaterThan => "ogt", FloatCC::GreaterThanOrEqual => "oge",
                    FloatCC::UnorderedOrLessThan => "ult", FloatCC::UnorderedOrLessThanOrEqual => "ule",
                    FloatCC::UnorderedOrGreaterThan => "ugt", FloatCC::UnorderedOrGreaterThanOrEqual => "uge",
                };
                self.cmp(&r, rt, "fcmp", c, a[0], a[1])?;
            }
            (Select, _) => {
                let c = self.t();
                self.l(format!("{c} = icmp ne {} {}, 0", ty(self.vt(a[0]))?, self.v(a[0])));
                self.l(format!("{r} = select i1 {c}, {0} {1}, {0} {2}", ty(rt)?, self.v(a[1]), self.v(a[2])));
            }
            (Bitselect, _) => {
                let (c, it) = self.as_int(a[0])?;
                let (x, _) = self.as_int(a[1])?;
                let (y, _) = self.as_int(a[2])?;
                let t = ty(it)?;
                let ones = splat(it, if it.lane_type().bits() == 64 { u64::MAX } else { (1u64 << it.lane_type().bits()) - 1 });
                let (n, p, q, z) = (self.t(), self.t(), self.t(), self.t());
                self.l(format!("{n} = xor {t} {c}, {ones}"));
                self.l(format!("{p} = and {t} {c}, {x}"));
                self.l(format!("{q} = and {t} {n}, {y}"));
                self.l(format!("{z} = or {t} {p}, {q}"));
                self.l(format!("{r} = bitcast {t} {z} to {}", ty(rt)?));
            }
            (Bitcast, _) => self.l(format!("{r} = bitcast {} {} to {}", ty(self.vt(a[0]))?, self.v(a[0]), ty(rt)?)),
            (Splat, _) => {
                let x = self.v(a[0]);
                let s = self.splat_val(rt, &x)?;
                self.l(format!("{r} = bitcast {0} {s} to {0}", ty(rt)?));
            }
            (ScalarToVector, _) => {
                self.l(format!("{r} = insertelement {} zeroinitializer, {} {}, i32 0", ty(rt)?, ty(rt.lane_type())?, self.v(a[0])))
            }
            (Extractlane, InstructionData::BinaryImm8 { imm, .. }) => {
                self.l(format!("{r} = extractelement {} {}, i32 {imm}", ty(self.vt(a[0]))?, self.v(a[0])))
            }
            (Insertlane, InstructionData::TernaryImm8 { imm, .. }) => {
                self.l(format!("{r} = insertelement {} {}, {} {}, i32 {imm}", ty(rt)?, self.v(a[0]), ty(rt.lane_type())?, self.v(a[1])))
            }
            (Shuffle, InstructionData::Shuffle { imm, .. }) => {
                let m = f.dfg.immediates.get(imm).ok_or("shuffle mask")?;
                if m.iter().any(|&b| b > 31) { return Err("shuffle index".into()); }
                let s: Vec<String> = m.iter().map(|b| format!("i32 {b}")).collect();
                self.l(format!("{r} = shufflevector <16 x i8> {}, <16 x i8> {}, <16 x i32> <{}>", self.v(a[0]), self.v(a[1]), s.join(", ")));
            }
            (Swizzle, _) => {
                let (x, y) = (self.v(a[0]), self.v(a[1]));
                match self.m.target {
                    Target::Aarch64 => {
                        self.intr("llvm.aarch64.neon.tbl1.v16i8", types::I8X16, &[types::I8X16, types::I8X16], "")?;
                        self.l(format!("{r} = call <16 x i8> @llvm.aarch64.neon.tbl1.v16i8(<16 x i8> {x}, <16 x i8> {y})"));
                    }
                    Target::X86_64 => {
                        // pshufb zeroes on bit 7 only: push indices 16..127 there first
                        self.intr("llvm.uadd.sat.v16i8", types::I8X16, &[types::I8X16, types::I8X16], "")?;
                        self.intr("llvm.x86.ssse3.pshuf.b.128", types::I8X16, &[types::I8X16, types::I8X16], "")?;
                        let z = self.t();
                        self.l(format!("{z} = call <16 x i8> @llvm.uadd.sat.v16i8(<16 x i8> {y}, <16 x i8> {})", splat(types::I8X16, 0x70)));
                        self.l(format!("{r} = call <16 x i8> @llvm.x86.ssse3.pshuf.b.128(<16 x i8> {x}, <16 x i8> {z})"));
                    }
                }
            }
            (VhighBits, _) => {
                let (x, it) = self.as_int(a[0])?;
                let n = it.lane_count();
                let (c, b) = (self.t(), self.t());
                self.l(format!("{c} = icmp slt {} {x}, zeroinitializer", ty(it)?));
                self.l(format!("{b} = bitcast <{n} x i1> {c} to i{n}"));
                let how = if rt.bits() == n { "bitcast" } else if rt.bits() > n { "zext" } else { "trunc" };
                self.l(format!("{r} = {how} i{n} {b} to {}", ty(rt)?));
            }
            (Load, InstructionData::Load { offset, .. }) => {
                let (p, al, tag) = self.mem(a[0], i32::from(offset) as i64, rt.bytes());
                self.l(format!("{r} = load {}, ptr {p}, align {al}, !tbaa {tag}", ty(rt)?));
            }
            (Store, InstructionData::Store { offset, .. }) => {
                let t = self.vt(a[0]);
                let (p, al, tag) = self.mem(a[1], i32::from(offset) as i64, t.bytes());
                self.l(format!("store {} {}, ptr {p}, align {al}, !tbaa {tag}", ty(t)?, self.v(a[0])));
            }
            // x86 ordering is acquire/release for plain accesses, which is what the lifter uses these for
            (AtomicLoad, _) => {
                let p = self.ptr(a[0], 0);
                self.l(format!("{r} = load atomic {}, ptr {p} acquire, align {}", ty(rt)?, rt.bytes()));
            }
            (AtomicStore, _) => {
                let t = self.vt(a[0]);
                let p = self.ptr(a[1], 0);
                self.l(format!("store atomic {} {}, ptr {p} release, align {}", ty(t)?, self.v(a[0]), t.bytes()));
            }
            (AtomicRmw, InstructionData::AtomicRmw { op: o, .. }) => {
                let o = match o {
                    AtomicRmwOp::Add => "add", AtomicRmwOp::Sub => "sub", AtomicRmwOp::And => "and", AtomicRmwOp::Nand => "nand",
                    AtomicRmwOp::Or => "or", AtomicRmwOp::Xor => "xor", AtomicRmwOp::Xchg => "xchg", AtomicRmwOp::Umin => "umin",
                    AtomicRmwOp::Umax => "umax", AtomicRmwOp::Smin => "min", AtomicRmwOp::Smax => "max",
                };
                let p = self.ptr(a[0], 0);
                self.l(format!("{r} = atomicrmw {o} ptr {p}, {} {} seq_cst", ty(rt)?, self.v(a[1])));
            }
            (AtomicCas, _) => {
                let p = self.ptr(a[0], 0);
                let z = self.t();
                let t = ty(rt)?;
                self.l(format!("{z} = cmpxchg ptr {p}, {t} {}, {t} {} seq_cst seq_cst", self.v(a[1]), self.v(a[2])));
                self.l(format!("{r} = extractvalue {{ {t}, i1 }} {z}, 0"));
            }
            (Fence, _) => self.l("fence seq_cst".into()),
            // Only PAUSE makes these. ISB is what rests an ARM core for a moment; YIELD does nothing on phones.
            (SequencePoint, _) => {
                let (d, c) = match self.m.target {
                    Target::Aarch64 => ("declare void @llvm.aarch64.isb(i32)", "call void @llvm.aarch64.isb(i32 15)"),
                    Target::X86_64 => ("declare void @llvm.x86.sse2.pause()", "call void @llvm.x86.sse2.pause()"),
                };
                self.m.decls.insert(d.into());
                self.l(c.into());
            }
            (SymbolValue, InstructionData::UnaryGlobalValue { global_value, .. }) => {
                let GlobalValueData::Symbol { name: ExternalName::User(u), .. } = &f.global_values[global_value] else {
                    return Err("symbol".into());
                };
                let id = f.params.user_named_funcs()[*u].index;
                if id >= 32 { return Err("helper id".into()); }
                self.l(format!("{r} = load i64, ptr getelementptr inbounds ([32 x i64], ptr @re2_helpers, i64 0, i64 {id}), align 8, !invariant.load !5"));
            }
            (CallIndirect, InstructionData::CallIndirect { sig_ref, .. }) => {
                let sig = &f.dfg.signatures[sig_ref];
                let p = self.ptr(a[0], 0);
                let mut s = Vec::new();
                for (k, prm) in sig.params.iter().enumerate() {
                    s.push(if self.is_cpu(a[k + 1]) { "ptr %cpu".to_string() } else { format!("{} {}", ty(prm.value_type)?, self.v(a[k + 1])) });
                }
                let ret = match sig.returns.first() { Some(x) => ty(x.value_type)?, None => "void" };
                let lhs = if r.is_empty() { String::new() } else { format!("{r} = ") };
                self.l(format!("{lhs}call {ret} {p}({}) #0", s.join(", ")));
            }
            (Call, InstructionData::Call { func_ref, .. }) => {
                let ext = &f.dfg.ext_funcs[func_ref];
                let ExternalName::User(u) = &ext.name else { return Err("callee".into()) };
                let n = &f.params.user_named_funcs()[*u];
                let sig = &f.dfg.signatures[ext.signature];
                let ret = self.ret_type(sig)?;
                let mut args = Vec::new();
                let mut kinds = Vec::new();
                for (k, prm) in sig.params.iter().enumerate() {
                    let t = if k == 0 { "ptr" } else { ty(prm.value_type)? };
                    kinds.push(t);
                    args.push(format!("{t} {}", if k == 0 { "%cpu".to_string() } else { self.v(a[k]) }));
                }
                let callee = match n.namespace {
                    crate::lower::NS_GUEST => {
                        let name = format!("@f_{:x}", 0x1_4000_0000u64 + n.index as u64);
                        self.m.guest.insert(name.clone(), format!("declare hidden {ret} {name}({}) #0", kinds.join(", ")));
                        name
                    }
                    crate::lower::NS_POINTER => {
                        // guest code address -> native function: one table slot per 16 bytes of code, 32-bit distance from
                        // re2_slow; slot 0-distance and everything outside land in re2_slow, which asks the runtime
                        let t = self.v(*a.last().unwrap());
                        let (o, r1, c, i, g, d, e, p) = (self.t(), self.t(), self.t(), self.t(), self.t(), self.t(), self.t(), self.t());
                        let hi = self.m.code_slots;
                        self.l(format!("{o} = sub i64 {t}, {}", self.m.code_lo));
                        self.l(format!("{r1} = lshr i64 {o}, 4"));
                        self.l(format!("{c} = icmp ult i64 {r1}, {hi}"));
                        self.l(format!("{i} = select i1 {c}, i64 {r1}, i64 {hi}"));
                        self.l(format!("{g} = getelementptr inbounds i32, ptr @re2_code, i64 {i}"));
                        self.l(format!("{d} = load i32, ptr {g}, align 4, !invariant.load !5"));
                        self.l(format!("{e} = sext i32 {d} to i64"));
                        self.l(format!("{p} = getelementptr i8, ptr @re2_slow, i64 {e}"));
                        self.m.pointer_calls = true;
                        p
                    }
                    _ => {
                        self.m.decls.insert("declare hidden void @re2_stop(ptr, i32) cold noreturn".into());
                        "@re2_stop".into()
                    }
                };
                let rs = f.dfg.inst_results(i).to_vec();
                // Results that do not fit x0-x7 and v0-v7 go through memory. LLVM (18 and 21) still turns a last call
                // whose own few results are in registers into a jump then, and nobody writes that memory.
                let vecs = f.signature.returns.iter().filter(|p| p.value_type.is_vector()).count();
                let call = if vecs > 8 || f.signature.returns.len() - vecs > 8 { "notail call" } else { "call" };
                if rs.is_empty() {
                    self.l(format!("{call} {ret} {callee}({}) #0", args.join(", ")));
                } else {
                    let z = self.t();
                    self.l(format!("{z} = {call} {ret} {callee}({}) #0", args.join(", ")));
                    for (k, &x) in rs.iter().enumerate() {
                        self.l(format!("{} = extractvalue {ret} {z}, {k}", self.v(x)));
                    }
                }
            }
            (Return, _) if a.len() > 1 => {
                let rt = self.ret_type(&f.signature)?;
                let mut cur = "poison".to_string();
                for (k, &x) in a.iter().enumerate() {
                    let z = self.t();
                    self.l(format!("{z} = insertvalue {rt} {cur}, {} {}, {k}", ty(self.vt(x))?, self.v(x)));
                    cur = z;
                }
                self.l(format!("ret {rt} {cur}"));
            }
            (Return, _) => match a.first() {
                Some(&v) => self.l(format!("ret {} {}", ty(self.vt(v))?, self.v(v))),
                None => self.l("ret void".into()),
            },
            (Jump, InstructionData::Jump { destination, .. }) => {
                let e = self.edge(&destination)?;
                self.l(format!("br label {e}"));
            }
            (Brif, InstructionData::Brif { blocks, .. }) => {
                let c = self.t();
                self.l(format!("{c} = icmp ne {} {}, 0", ty(self.vt(a[0]))?, self.v(a[0])));
                let (x, y) = (self.edge(&blocks[0])?, self.edge(&blocks[1])?);
                self.l(format!("br i1 {c}, label {x}, label {y}"));
            }
            _ => return Err(format!("opcode {op}")),
        }
        Ok(())
    }

    fn cmp(&mut self, r: &str, rt: Type, op: &str, c: &str, x: Value, y: Value) -> Result<(), String> {
        let t = self.vt(x);
        let z = self.t();
        self.l(format!("{z} = {op} {c} {} {}, {}", ty(t)?, self.v(x), self.v(y)));
        if t.is_vector() {
            // lanes are all ones or all zeros
            self.l(format!("{r} = sext <{} x i1> {z} to {}", t.lane_count(), ty(rt)?));
        } else {
            self.l(format!("{r} = zext i1 {z} to {}", ty(rt)?));
        }
        Ok(())
    }
}
