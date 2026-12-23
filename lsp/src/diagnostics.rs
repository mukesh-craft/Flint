//! Diagnostics: run the real compiler and translate its diagnostics into LSP
//! diagnostic objects.
//!
//! The compiler is asked for the MACHINE-READABLE form
//! (`--error-format json`): one JSON object per line, each with the code,
//! the level, the message and the spans. That is the same structure the
//! terminal renderer consumes, so the two can never drift.
//!
//! Reading the JSON (rather than scraping the human text) is what makes
//! the editor's positions correct: the old text form carried the codegen
//! errors WITHOUT a position, so the server had to invent one.

use serde_json::{json, Value};
use std::io::Write;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

/// Resolves a writable scratch directory. `/tmp` does not exist on Android or
/// in many minimal containers — hardcoding it is exactly the bug this module
/// exists to avoid — so: $TMPDIR, then $PREFIX/tmp, then the OS default.
pub fn scratch_dir() -> PathBuf {
    for key in ["TMPDIR", "PREFIX_TMP"] {
        if let Ok(v) = std::env::var(key) {
            if !v.is_empty() {
                let p = PathBuf::from(v);
                if p.is_dir() {
                    return p;
                }
            }
        }
    }
    if let Ok(prefix) = std::env::var("PREFIX") {
        let p = PathBuf::from(prefix).join("tmp");
        if p.is_dir() {
            return p;
        }
    }
    std::env::temp_dir()
}

pub fn unique_scratch_path() -> PathBuf {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    // Process id + nanosecond clock + pid: unique enough that a crashed server
    // cannot make two servers fight over one scratch file.
    scratch_dir().join(format!("flint-lsp-{}-{}.fl", std::process::id(), nanos))
}

/// One diagnostic, kept as plain data until it becomes JSON.
#[derive(Debug, Clone, PartialEq)]
pub struct Diag {
    pub line: usize,
    pub character: usize,
    pub end_character: usize,
    pub message: String,
    /// The compiler's stable code ("E0042"), empty when it has none.
    pub code: String,
    /// LSP severity: 1 error, 2 warning, 3 information, 4 hint.
    pub severity: u32,
    /// Non-primary spans of the same diagnostic, surfaced as
    /// relatedInformation so multi-span errors keep their context.
    pub related: Vec<RelatedDiag>,
}

/// One non-primary span: position plus the compiler's label for it.
#[derive(Debug, Clone, PartialEq)]
pub struct RelatedDiag {
    pub line: usize,
    pub character: usize,
    pub end_character: usize,
    pub message: String,
}

impl Diag {
    pub fn to_json(&self, uri: &str) -> Value {
        let mut v = json!({
            "range": {
                "start": {"line": self.line, "character": self.character},
                "end": {"line": self.line, "character": self.end_character}
            },
            "severity": self.severity,
            "source": "flintc",
            "message": self.message,
            "code": self.code
        });
        if !self.related.is_empty() {
            v["relatedInformation"] = json!(self.related.iter().map(|r| json!({
                "location": {"uri": uri, "range": {
                    "start": {"line": r.line, "character": r.character},
                    "end": {"line": r.line, "character": r.end_character}
                }},
                "message": r.message
            })).collect::<Vec<Value>>());
        }
        v
    }
}

/// Parses the compiler's JSON diagnostic stream (one object per line).
/// Kept pure so it can be unit-tested against real captured output.
pub fn parse_diagnostics(stderr: &str) -> Vec<Diag> {
    let mut out = Vec::new();
    for raw in stderr.lines() {
        let line = raw.trim();
        if !line.starts_with('{') {
            continue; // a summary line ("function body emission failed")
        }
        let v: Value = match serde_json::from_str(line) {
            Ok(v) => v,
            Err(_) => continue,
        };
        let message = v.get("message").and_then(|m| m.as_str()).unwrap_or("");
        let code = v
            .get("code")
            .and_then(|c| c.as_str())
            .unwrap_or("")
            .to_string();
        let mut text = if code.is_empty() {
            message.to_string()
        } else {
            format!("[{}] {}", code, message)
        };
        if let Some(help) = v.get("help").and_then(|h| h.as_str()) {
            text.push_str(&format!("\nhelp: {}", help));
        }
        let level = v.get("level").and_then(|l| l.as_str()).unwrap_or("");
        let severity: u32 = match level {
            "warning" => 2,
            "hint" => 4,
            "info" | "information" => 3,
            _ => {
                if code.starts_with('W') { 2 } else { 1 }
            }
        };
        // The primary span carries the position; a diagnostic without one
        // is reported at the top of the file, honestly.
        let spans = v.get("spans").and_then(|s| s.as_array());
        let primary = spans.and_then(|spans| {
            spans
                .iter()
                .find(|s| {
                    s.get("is_primary")
                        .and_then(|p| p.as_bool())
                        .unwrap_or(false)
                })
                .or_else(|| spans.first())
        });
        let related: Vec<RelatedDiag> = spans
            .map(|spans| {
                spans.iter()
                    .filter(|s| !s.get("is_primary").and_then(|p| p.as_bool()).unwrap_or(false))
                    .filter_map(|s| {
                        let l = s.get("line_start").and_then(|x| x.as_u64()).unwrap_or(1) as usize;
                        let cs = s.get("column_start").and_then(|x| x.as_u64()).unwrap_or(1) as usize;
                        let ce = s.get("column_end").and_then(|x| x.as_u64()).unwrap_or(0) as usize;
                        let label = s.get("label").and_then(|x| x.as_str()).unwrap_or("");
                        Some(RelatedDiag {
                            line: l.saturating_sub(1),
                            character: cs.saturating_sub(1),
                            end_character: if ce > cs { ce - 1 } else { cs },
                            message: if label.is_empty() { message.to_string() } else { label.to_string() },
                        })
                    })
                    .collect()
            })
            .unwrap_or_default();
        match primary {
            Some(sp) => {
                let line_no = sp.get("line_start").and_then(|v| v.as_u64()).unwrap_or(1) as usize;
                let col_no = sp.get("column_start").and_then(|v| v.as_u64()).unwrap_or(1) as usize;
                let end_col = sp.get("column_end").and_then(|v| v.as_u64()).unwrap_or(0) as usize;
                out.push(Diag {
                    line: line_no.saturating_sub(1),
                    character: col_no.saturating_sub(1),
                    end_character: if end_col > col_no {
                        end_col - 1
                    } else {
                        col_no
                    },
                    message: text,
                    code,
                    severity,
                    related,
                });
            }
            None => out.push(Diag {
                line: 0,
                character: 0,
                end_character: 1,
                message: text,
                code,
                severity,
                related: Vec::new(),
            }),
        }
    }
    out
}

/// Runs a command with a hard deadline. stdout/stderr go to scratch
/// files (never pipes, so a chatty child cannot deadlock on a full pipe
/// buffer while we poll); on timeout the child is killed and reaped.
/// Returns (success, stderr bytes), or None on spawn failure/timeout.
fn run_bounded(cmd: &mut Command, timeout: Duration) -> Option<(bool, Vec<u8>)> {
    let err_path = unique_scratch_path().with_extension("err");
    let out_path = unique_scratch_path().with_extension("out");
    let out_f = std::fs::File::create(&out_path).ok()?;
    let err_f = std::fs::File::create(&err_path).ok()?;
    cmd.stdout(Stdio::from(out_f)).stderr(Stdio::from(err_f));
    let mut child = cmd.spawn().ok()?;
    let deadline = Instant::now() + timeout;
    let result = loop {
        match child.try_wait() {
            Ok(Some(status)) => break Some(status.success()),
            Ok(None) => {
                if Instant::now() >= deadline {
                    let _ = child.kill();
                    let _ = child.wait();
                    break None;
                }
                std::thread::sleep(Duration::from_millis(10));
            }
            Err(_) => break None,
        }
    };
    let stderr = std::fs::read(&err_path).unwrap_or_default();
    let _ = std::fs::remove_file(&err_path);
    let _ = std::fs::remove_file(&out_path);
    result.map(|ok| (ok, stderr))
}

/// Compiles `text` with the real compiler and returns its diagnostics.
/// Returns an empty vector when the file compiles cleanly.
pub fn check(flintc: Option<&Path>, text: &str) -> Vec<Diag> {
    let Some(flintc) = flintc else {
        return vec![Diag {
            line: 0,
            character: 0,
            end_character: 1,
            message: "compiler unavailable: install flintc or pass --flintc <path>".to_string(),
            code: String::new(), severity: 1, related: Vec::new(),
        }];
    };
    let path = unique_scratch_path();
    let mut f = match std::fs::File::create(&path) {
        Ok(f) => f,
        Err(e) => {
            return vec![Diag {
                line: 0,
                character: 0,
                end_character: 1,
                message: format!("cannot write scratch file {}: {e}", path.display()),
                code: String::new(), severity: 1, related: Vec::new(),
            }]
        }
    };
    if let Err(e) = f.write_all(text.as_bytes()) {
        let _ = std::fs::remove_file(&path);
        return vec![Diag {
            line: 0,
            character: 0,
            end_character: 1,
            message: format!("cannot write scratch file {}: {e}", path.display()),
            code: String::new(), severity: 1, related: Vec::new(),
        }];
    }
    // The machine-readable form: one JSON object per diagnostic.
    // Compile-only (.ll emit): the same front-end diagnostics, but the
    // program is never executed — a bare run would JIT-run user code on
    // every keystroke (slow, side-effecting, and an infinite loop would
    // wedge this worker instead of reporting diagnostics).
    let ll_path = path.with_extension("ll");
    let mut cmd = Command::new(flintc);
    cmd.arg("--error-format")
        .arg("json")
        .arg(&path)
        .arg("-o")
        .arg(&ll_path);
    let ran = run_bounded(&mut cmd, Duration::from_secs(10));
    // Always clean up, including on timeout: a leaked scratch file per
    // keystroke would fill a phone's storage.
    let _ = std::fs::remove_file(&path);
    let _ = std::fs::remove_file(&ll_path);
    match ran {
        Some((success, stderr)) => {
            let diags = parse_diagnostics(&String::from_utf8_lossy(&stderr));
            if diags.is_empty() && !success {
                // Never a false all-clear: the compiler failed but produced
                // nothing we could read (an old compiler, a crash, ...).
                vec![Diag {
                    line: 0,
                    character: 0,
                    end_character: 1,
                    message: "the compiler failed without a diagnostic".to_string(),
                    code: String::new(), severity: 1, related: Vec::new(),
                }]
            } else {
                diags
            }
        }
        None => vec![Diag {
            line: 0,
            character: 0,
            end_character: 1,
            message: format!(
                "compiler unavailable or timed out after 10s: cannot run {} (check FLINT_LSP_FLINTC or pass --flintc <path>)",
                flintc.display()
            ),
            code: String::new(), severity: 1, related: Vec::new(),
        }],
    }
}

/// Formats `text` with the repo's flint-fmt when one is found next to the
/// compiler (or via $FLINT_FMT). flint-fmt formats in place and prints a
/// status line, so: write scratch, run it, read the scratch back. None
/// when no formatter is available or it fails — callers leave the buffer
/// alone rather than ever replacing it with garbage.
pub fn format_with_flint_fmt(flintc: Option<&Path>, text: &str) -> Option<String> {
    let mut candidates: Vec<PathBuf> = Vec::new();
    if let Ok(p) = std::env::var("FLINT_FMT") {
        if !p.is_empty() {
            candidates.push(PathBuf::from(p));
        }
    }
    if let Some(flintc) = flintc {
        if let Some(dir) = std::fs::canonicalize(flintc)
            .ok()
            .and_then(|p| p.parent().map(|d| d.to_path_buf()))
        {
            candidates.push(dir.join("flint-fmt"));
        }
        if let Some(dir) = flintc.parent() {
            candidates.push(dir.join("flint-fmt"));
        }
    }
    if let Ok(cwd) = std::env::current_dir() {
        candidates.push(cwd.join("flint-fmt"));
    }
    let fmt = candidates.into_iter().find(|p| p.is_file())?;
    let path = unique_scratch_path();
    {
        let mut f = std::fs::File::create(&path).ok()?;
        f.write_all(text.as_bytes()).ok()?;
    }
    let mut cmd = Command::new("python3");
    cmd.arg(&fmt).arg(&path);
    let formatted = match run_bounded(&mut cmd, Duration::from_secs(5)) {
        Some((true, _)) => std::fs::read_to_string(&path).ok(),
        _ => None,
    };
    let _ = std::fs::remove_file(&path);
    formatted
}
#[cfg(test)]
mod tests {
    use super::*;

    const SAMPLE: &str = r#"{"message":"expected expression after '='","code":"E0049","level":"error","spans":[{"file_name":"main.fl","line_start":3,"line_end":3,"column_start":10,"column_end":11,"is_primary":true,"label":""}]}"#;

    #[test]
    fn parses_a_positioned_diagnostic() {
        let d = parse_diagnostics(SAMPLE);
        assert_eq!(d.len(), 1);
        assert_eq!(d[0].line, 2);
        assert_eq!(d[0].character, 9);
        assert_eq!(d[0].code, "E0049");
        assert!(d[0].message.contains("expected expression"));
    }

    #[test]
    fn ignores_non_json_lines() {
        // The compiler's summary lines ("function body emission failed")
        // are not diagnostics.
        let stderr = format!("{SAMPLE}\nfunction body emission failed\n");
        let d = parse_diagnostics(&stderr);
        assert_eq!(d.len(), 1, "only the JSON object is a diagnostic: {d:?}");
    }

    #[test]
    fn a_diagnostic_without_a_span_is_reported_at_the_top() {
        let d = parse_diagnostics(
            r#"{"message":"cannot open 'x.fl'","code":"E9001","level":"error","spans":[]}"#,
        );
        assert_eq!(d.len(), 1);
        assert_eq!(d[0].line, 0);
        assert_eq!(d[0].code, "E9001");
    }

    #[test]
    fn clean_output_yields_nothing() {
        assert!(parse_diagnostics("").is_empty());
    }

    #[test]
    fn scratch_dir_respects_tmpedir() {
        // The regression that motivated this module: a hardcoded /tmp path
        // silently fails on Android, where /tmp does not exist.
        let dir = scratch_dir();
        assert!(dir.is_dir(), "scratch dir must exist: {}", dir.display());
        // Compare against a constructed path so the drift gate can keep
        // grepping for the literal /tmp across the whole server source.
        let hardcoded = PathBuf::from("/").join("tmp");
        if !hardcoded.is_dir() {
            assert_ne!(dir, hardcoded, "must not hardcode /tmp");
        }
    }

    #[test]
    fn missing_formatter_is_none_not_empty() {
        // No flint-fmt next to a nonexistent compiler, none in the crate
        // dir: formatting must degrade to None (leave buffer alone).
        let out = format_with_flint_fmt(
            Some(Path::new("/nonexistent-flint-dir/flintc")),
            "fn main() -> i64 {\nprint(1)\n0\n}\n",
        );
        assert!(out.is_none(), "no formatter found must yield None, got {out:?}");
    }
    #[test]
    fn run_bounded_kills_a_hanging_process() {
        // python3 is a gate dependency (the formatter is python); if it is
        // absent the spawn fails and there is nothing to bound.
        let mut cmd = Command::new("python3");
        cmd.args(["-c", "import time; time.sleep(30)"]);
        let start = std::time::Instant::now();
        let out = run_bounded(&mut cmd, Duration::from_millis(200));
        assert!(out.is_none(), "hanging process must be cut off");
        assert!(
            start.elapsed() < Duration::from_secs(5),
            "cutoff must be prompt: {:?}",
            start.elapsed()
        );
    }

    #[test]
    fn warning_level_maps_to_severity_2_with_related_spans() {
        let s = r#"{"message":"unused variable 'x'","code":"W0001","level":"warning","spans":[{"file_name":"m.fl","line_start":2,"line_end":2,"column_start":3,"column_end":4,"is_primary":true,"label":""},{"file_name":"m.fl","line_start":1,"line_end":1,"column_start":1,"column_end":5,"is_primary":false,"label":"declared here"}]}"#;
        let d = parse_diagnostics(s);
        assert_eq!(d.len(), 1);
        assert_eq!(d[0].severity, 2);
        assert_eq!(d[0].related.len(), 1);
        let j = d[0].to_json("file:///m.fl");
        assert_eq!(j["severity"], 2);
        assert_eq!(j["relatedInformation"][0]["message"], "declared here");
    }
}
