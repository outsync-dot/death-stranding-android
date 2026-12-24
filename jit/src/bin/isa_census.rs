//! isa_census - count which x86 instruction-set extensions a Win64 PE actually uses.
//!
//!   cargo run --release --bin isa_census -- /path/to/game.exe [--top N]
//!
//! Linear-sweeps every executable section with iced-x86 and prints counts per encoding
//! (legacy / VEX / EVEX / XOP), VEX split by vector width (128 vs 256), and the most
//! frequent VEX mnemonics. Output is instruction names and counts only; no code bytes.
//! Linear sweep also decodes padding/jump tables, so treat small counts as noise.

use iced_x86::{Decoder, DecoderOptions, EncodingKind, Instruction, Mnemonic, OpKind};
use std::collections::HashMap;

fn rd16(b: &[u8], o: usize) -> u16 { u16::from_le_bytes([b[o], b[o + 1]]) }
fn rd32(b: &[u8], o: usize) -> u32 { u32::from_le_bytes(b[o..o + 4].try_into().unwrap()) }

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 2 {
        eprintln!("usage: isa_census <pe> [--top N]");
        std::process::exit(2);
    }
    let top = args.iter().position(|a| a == "--top").and_then(|i| args.get(i + 1)).and_then(|s| s.parse().ok()).unwrap_or(60usize);
    let b = std::fs::read(&args[1]).expect("read pe");
    let pe = rd32(&b, 0x3c) as usize;
    assert_eq!(&b[pe..pe + 4], b"PE\0\0", "not a PE");
    let nsec = rd16(&b, pe + 6) as usize;
    let opt = pe + 24;
    let image_base = u64::from_le_bytes(b[opt + 24..opt + 32].try_into().unwrap());
    let sec0 = opt + rd16(&b, pe + 20) as usize;

    let mut by_enc: HashMap<&'static str, u64> = HashMap::new();
    let mut vex: HashMap<(Mnemonic, bool), u64> = HashMap::new();
    let mut gaps: HashMap<iced_x86::Code, u64> = HashMap::new();
    let (mut vex128, mut vex256, mut total) = (0u64, 0u64, 0u64);

    for i in 0..nsec {
        let o = sec0 + 40 * i;
        let chars = rd32(&b, o + 36);
        if chars & 0x2000_0000 == 0 { continue; } // IMAGE_SCN_MEM_EXECUTE
        let va = rd32(&b, o + 12) as u64;
        let rsize = rd32(&b, o + 16) as usize;
        let raw = rd32(&b, o + 20) as usize;
        let code = &b[raw..(raw + rsize).min(b.len())];
        let mut dec = Decoder::with_ip(64, code, image_base + va, DecoderOptions::NONE);
        let mut ins = Instruction::default();
        while dec.can_decode() {
            dec.decode_out(&mut ins);
            if ins.is_invalid() { continue; }
            total += 1;
            let enc = match ins.encoding() {
                EncodingKind::Legacy => "legacy",
                EncodingKind::VEX => "VEX (AVX/AVX2/FMA/F16C/BMI)",
                EncodingKind::EVEX => "EVEX (AVX-512)",
                EncodingKind::XOP => "XOP",
                _ => "other",
            };
            *by_enc.entry(enc).or_default() += 1;
            if ins.encoding() == EncodingKind::VEX {
                let wide = (0..ins.op_count()).any(|k| ins.op_kind(k) == OpKind::Register && ins.op_register(k).is_ymm())
                    || ins.memory_size().size() == 32;
                if wide { vex256 += 1 } else { vex128 += 1 }
                *vex.entry((ins.mnemonic(), wide)).or_default() += 1;
                if !re2jit::lower_vex::vex_form_covered(&ins) {
                    *gaps.entry(ins.code()).or_default() += 1;
                }
            }
        }
    }

    println!("decoded instructions: {total}");
    let mut e: Vec<_> = by_enc.into_iter().collect();
    e.sort_by(|a, b| b.1.cmp(&a.1));
    for (k, v) in e { println!("  {k:32} {v:>10}  ({:.2}%)", 100.0 * v as f64 / total.max(1) as f64); }
    println!("VEX by width: 128-bit/scalar {vex128}, 256-bit {vex256}");
    println!("distinct VEX mnemonics: {}", vex.len());
    let mut v: Vec<_> = vex.into_iter().collect();
    v.sort_by(|a, b| b.1.cmp(&a.1));
    println!("top VEX mnemonics (count, width):");
    for ((m, wide), n) in v.into_iter().take(top) {
        println!("  {:<18} {:>3} {n:>9}", format!("{m:?}"), if wide { 256 } else { 128 });
    }

    let mut g: Vec<_> = gaps.into_iter().collect();
    g.sort_by(|a, b| b.1.cmp(&a.1));
    let gtotal: u64 = g.iter().map(|x| x.1).sum();
    println!("VEX forms not covered by lower_vex: {} forms, {gtotal} instructions", g.len());
    for (c, n) in g.iter().take(top) {
        println!("  {:<44} {n:>9}", format!("{c:?}"));
    }
}
