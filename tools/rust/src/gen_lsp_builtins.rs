//! Regenerate `lsp/src/builtins.rs` from the compiler's own builtin
//! registrations.
//!
//! The language server completes builtins from a table that must never drift
//! from what the compiler registers. A hand-maintained list is how a server
//! starts lying to users, so the table is generated from `src/main.cpp` and
//! `tests/test_lsp.sh` fails on drift.
//!
//! Ported from `tools/gen_lsp_builtins.py`; the output is byte-identical.

use std::collections::{BTreeMap, BTreeSet};
use std::process::ExitCode;

use crate::common::{read, repo_root};

const SRC: &str = "src/main.cpp";
const OUT: &str = "lsp/src/builtins.rs";

struct Reg {
    name: String,
    ret: String,
    args: Vec<String>,
}

fn valid_name(name: &str) -> bool {
    !name.is_empty()
        && name.starts_with(|c: char| c.is_ascii_alphabetic() || c == '_')
        && name.chars().all(|c| c.is_ascii_alphanumeric() || c == '_')
}

/// Split on top-level commas (mirrors the Python original exactly).
fn split_top(s: &str) -> Vec<String> {
    let mut parts: Vec<String> = Vec::new();
    let mut cur = String::new();
    let mut depth: i32 = 0;
    let mut in_str = false;
    let mut esc = false;
    for ch in s.chars() {
        if in_str {
            cur.push(ch);
            if esc {
                esc = false;
            } else if ch == '\\' {
                esc = true;
            } else if ch == '"' {
                in_str = false;
            }
            continue;
        }
        if ch == '"' {
            in_str = true;
            cur.push(ch);
            continue;
        }
        if ch == '(' || ch == '[' || ch == '{' {
            depth += 1;
        } else if ch == ')' || ch == ']' || ch == '}' {
            depth -= 1;
        }
        if ch == ',' && depth == 0 {
            parts.push(cur.trim().to_string());
            cur.clear();
        } else {
            cur.push(ch);
        }
    }
    if !cur.trim().is_empty() {
        parts.push(cur.trim().to_string());
    }
    parts
}

/// (name, ret_expr, [arg_exprs]) for every `add("name", ret, {args}, ...)`.
/// Deliberately a literal scan rather than a real C++ parse: the
/// registration syntax is uniform and the gate protects against drift.
fn scan_registrations(src: &str) -> Vec<Reg> {
    let mut out: Vec<Reg> = Vec::new();
    let bytes = src.as_bytes();
    let mut i = 0usize;
    loop {
        let rel = match src[i..].find("add(\"") {
            Some(r) => r,
            None => break,
        };
        let j = i + rel;
        let k = j + 5;
        let endq = match src[k..].find('"') {
            Some(r) => k + r,
            None => break,
        };
        let name = &src[k..endq];
        let p = match src[j..].find('(') {
            Some(r) => j + r,
            None => break,
        };
        let mut depth: i32 = 0;
        let mut q = p;
        let mut closed = false;
        while q < bytes.len() {
            let c = bytes[q] as char;
            if c == '(' {
                depth += 1;
            } else if c == ')' {
                depth -= 1;
                if depth == 0 {
                    closed = true;
                    break;
                }
            }
            q += 1;
        }
        if !closed {
            break;
        }
        let inner = &src[p + 1..q];
        let parts = split_top(inner);
        let ret = if parts.len() > 1 {
            parts[1].clone()
        } else {
            "voidTy".to_string()
        };
        let mut args: Vec<String> = Vec::new();
        if parts.len() > 2 && parts[2].trim().starts_with('{') {
            let t = parts[2].trim();
            if t.len() >= 2 {
                let body = t[1..t.len() - 1].trim();
                if !body.is_empty() {
                    args = split_top(body);
                }
            }
        }
        if valid_name(name) {
            out.push(Reg {
                name: name.to_string(),
                ret,
                args,
            });
        }
        i = q + 1;
    }
    out
}

fn llvm_type(expr: &str) -> &'static str {
    let e = expr.trim();
    if e.contains("DoubleTy") || e == "f64Ty" || e == "doubleTy" {
        "f64"
    } else if e.contains("FloatTy") || e == "f32Ty" {
        "f32"
    } else if e.contains("Int64Ty") || e == "i64Ty" {
        "i64"
    } else if e.contains("Int32Ty") || e == "i32Ty" {
        "i32"
    } else if e.contains("Int16Ty") || e == "i16Ty" {
        "i16"
    } else if e.contains("Int8Ty") || e == "i8Ty" {
        "i8"
    } else if e.contains("Int1Ty") || e == "i1Ty" {
        "bool"
    } else if e.contains("PointerTy") || e.contains("PtrTy") {
        "str"
    } else if e.contains("VoidTy") || e == "voidTy" || e == "void" {
        "void"
    } else {
        "ptr"
    }
}

fn render(names: &BTreeSet<String>, sigs: &BTreeMap<String, String>) -> String {
    let flint: Vec<String> = names
        .iter()
        .filter(|n| n.starts_with("flint_"))
        .map(|n| n["flint_".len()..].to_string())
        .collect();
    let raw: Vec<&String> = names
        .iter()
        .filter(|n| !n.starts_with("flint_"))
        .collect();

    let mut lines: Vec<String> = Vec::new();
    lines.push("//! The compiler-registered builtin table, GENERATED from src/main.cpp".into());
    lines.push("//! (`add(\"name\", ...)` registrations) by tools/gen_lsp_builtins.py.".into());
    lines.push("//!".into());
    lines.push("//! Generated rather than hand-written because a hand-written list is".into());
    lines.push("//! how a language server starts lying: a builtin that exists but is missing".into());
    lines.push("//! here is invisible to completion forever, and nobody notices until a user".into());
    lines.push("//! reports it. `tests/test_lsp.sh` regenerates this file and fails on drift.".into());
    lines.push("".into());
    lines.push("/// Flint runtime builtins callable from user code (short names;".into());
    lines.push("/// the `flint_` prefix is dropped, matching compiler aliases).".into());
    lines.push(format!(
        "pub const BUILTINS: &[&str] = &[ // {} names, generated",
        flint.len()
    ));
    for name in &flint {
        lines.push(format!("    \"{}\",", name));
    }
    lines.push("];".into());
    lines.push("".into());
    lines.push("/// Direct C-ABI entry points registered without the `flint_` prefix.".into());
    lines.push("/// Kept separate because completion should present them differently.".into());
    lines.push(format!(
        "pub const RAW_EXTERNALS: &[&str] = &[ // {} names, generated",
        raw.len()
    ));
    for name in &raw {
        lines.push(format!("    \"{}\",", name));
    }
    lines.push("];".into());
    lines.push("".into());
    lines.push("/// Signatures for BUILTINS, derived from the same registrations".into());
    lines.push("/// (parameter names are synthetic: registrations carry types only).".into());
    lines.push(format!(
        "pub const BUILTIN_SIGS: &[(&str, &str)] = &[ // {} signatures, generated",
        sigs.len()
    ));
    for short in &flint {
        if let Some(sig) = sigs.get(short) {
            lines.push(format!("    (\"{}\", \"{}\"),", short, sig.replace('"', "\\\"")));
        }
    }
    lines.push("];".into());
    lines.push("".into());
    lines.push("/// The generated signature for a builtin short name, if registered.".into());
    lines.push("pub fn builtin_signature(name: &str) -> Option<&'static str> {".into());
    lines.push("    BUILTIN_SIGS".into());
    lines.push("        .binary_search_by(|(n, _)| (*n).cmp(name))".into());
    lines.push("        .ok()".into());
    lines.push("        .map(|i| BUILTIN_SIGS[i].1)".into());
    lines.push("}".into());
    lines.push("".into());
    lines.join("\n")
}

pub fn run(args: &[String]) -> ExitCode {
    let root = repo_root();
    let src_path = root.join(SRC);
    let out_path = root.join(OUT);

    let src = match read(&src_path) {
        Some(s) => s,
        None => {
            eprintln!("error: cannot read {}", SRC);
            return ExitCode::from(1);
        }
    };
    let regs = scan_registrations(&src);
    let names: BTreeSet<String> = regs.iter().map(|r| r.name.clone()).collect();
    if names.is_empty() {
        eprintln!("error: no builtin registrations found in {}", SRC);
        return ExitCode::from(1);
    }
    let mut sigs: BTreeMap<String, String> = BTreeMap::new();
    for r in &regs {
        if !r.name.starts_with("flint_") {
            continue;
        }
        let short = &r.name["flint_".len()..];
        if sigs.contains_key(short) {
            continue;
        }
        let params: Vec<String> = r
            .args
            .iter()
            .enumerate()
            .map(|(idx, a)| format!("a{}: {}", idx, llvm_type(a)))
            .collect();
        sigs.insert(
            short.to_string(),
            format!("fn {}({}) -> {}", short, params.join(", "), llvm_type(&r.ret)),
        );
    }
    let body = render(&names, &sigs);

    let check = args.iter().any(|a| a == "--check");
    if check {
        let current = match read(&out_path) {
            Some(c) => c,
            None => {
                eprintln!("error: {} does not exist; run without --check", OUT);
                return ExitCode::from(1);
            }
        };
        if current != body {
            eprintln!(
                "error: {} is stale ({} registrations in {}); run cargo run --manifest-path tools/rust/Cargo.toml -- gen-lsp-builtins",
                OUT,
                names.len(),
                SRC
            );
            return ExitCode::from(1);
        }
        println!("builtins table in sync: {} names", names.len());
        return ExitCode::SUCCESS;
    }

    if let Err(e) = std::fs::write(&out_path, &body) {
        eprintln!("error: cannot write {}: {}", OUT, e);
        return ExitCode::from(1);
    }
    println!("wrote {}: {} builtins, {} signatures", OUT, names.len(), sigs.len());
    ExitCode::SUCCESS
}
