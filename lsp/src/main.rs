//! flint-lsp: the Flint language server (LSP 3.17 over stdio).
//!
//! Design decisions worth stating once:
//!   * **Diagnostics come from the real compiler**, never from a re-implemented
//!     parser. A language server that guesses is a second source of truth, and
//!     two sources of truth drift.
//!   * **Debounce, don't throttle.** Every keystroke is saved immediately (so
//!     features feel instant) while compilation is coalesced on a worker
//!     thread, because `flintc` costs far more than the editor frame budget.
//!   * **stdout is the protocol channel and nothing else.** Logs go to a file.
//!     One stray `println!` corrupts the stream and the client hangs.

mod analyzer;
mod builtins;
mod diagnostics;
mod protocol;

use protocol::{codes, error_response, notification, read_message, response, write_message};
use serde_json::{json, Value};
use std::collections::HashMap;
use std::io::{self, BufReader, Write};
use std::path::PathBuf;
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;

/// Debounce window for compilation. 300 ms is under the threshold where a
/// typist perceives lag, and long enough to avoid recompiling per keystroke.
const DEBOUNCE: Duration = Duration::from_millis(300);

struct Doc {
    text: String,
    /// Monotonic per-document version; used to drop stale diagnostics.
    generation: u64,
}

#[derive(Clone)]
struct ServerState {
    docs: Arc<Mutex<HashMap<String, Doc>>>,
    flintc: Arc<Mutex<PathBuf>>,
    next_generation: Arc<Mutex<u64>>,
    root_path: Arc<Mutex<Option<PathBuf>>>,
    diag_tx: Sender<CompileJob>,
}

struct CompileJob {
    uri: String,
    text: String,
    generation: u64,
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    // A client may pass the compiler path so that the extension can point at a
    // sibling build; otherwise discover it next to the server or on PATH.
    let flintc = resolve_flintc(&args);

    let (diag_tx, diag_rx) = mpsc::channel::<CompileJob>();
    let state = ServerState {
        docs: Arc::new(Mutex::new(HashMap::new())),
        flintc: Arc::new(Mutex::new(flintc)),
        next_generation: Arc::new(Mutex::new(0)),
        root_path: Arc::new(Mutex::new(None)),
        diag_tx,
    };

    // Worker: coalesces bursts of edits, then publishes diagnostics.
    {
        let state = state.clone();
        thread::spawn(move || diagnostics_worker(state, diag_rx));
    }

    let stdin = io::stdin();
    let mut reader = BufReader::new(stdin.lock());
    let mut stdout = io::stdout();

    loop {
        match read_message(&mut reader) {
            Ok(None) => break, // client closed the pipe: shut down cleanly
            Ok(Some(msg)) => {
                if let Some(reply) = handle(&state, &msg) {
                    if write_message(&mut stdout, &reply).is_err() {
                        break;
                    }
                }
                // A reply that cannot be written means the client is gone.
                if let Some(method) = msg.get("method").and_then(|m| m.as_str()) {
                    if method == "exit" {
                        break;
                    }
                }
            }
            Err(e) => {
                // Framing/JSON error: report per spec and keep the session.
                // Silently ignoring a bad message strands the client waiting.
                log(&format!("protocol error: {e}"));
                let err = error_response(&Value::Null, codes::PARSE_ERROR, &e.to_string());
                if write_message(&mut stdout, &err).is_err() {
                    break;
                }
            }
        }
    }
}

fn resolve_flintc(args: &[String]) -> PathBuf {
    if let Some(i) = args.iter().position(|a| a == "--flintc") {
        if let Some(p) = args.get(i + 1) {
            return PathBuf::from(p);
        }
    }
    if let Ok(p) = std::env::var("FLINT_LSP_FLINTC") {
        if !p.is_empty() {
            return PathBuf::from(p);
        }
    }
    // Sibling layout: <prefix>/bin/flint-lsp next to <prefix>/bin/flintc.
    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            let candidate = dir.join("flintc");
            if candidate.exists() {
                return candidate;
            }
        }
    }
    // Ancestor walk: a server built inside a checkout (editors/vscode/bin/)
    // finds the checkout's ./flintc a few levels up.
    if let Ok(exe) = std::env::current_exe() {
        let mut dir = exe.parent().map(|p| p.to_path_buf());
        for _ in 0..4 {
            match dir {
                Some(d) => {
                    let cand = d.join("flintc");
                    if cand.exists() {
                        return cand;
                    }
                    dir = d.parent().map(|p| p.to_path_buf());
                }
                None => break,
            }
        }
    }
    PathBuf::from("flintc")
}

/// Routes one message. Returns a reply for requests, `None` for
/// notifications and for methods that reply some other way.
/// Locates a `flintc` binary without relying on the server process's PATH
/// (GUI-launched editors inherit a minimal PATH that rarely includes
/// ~/.local/bin or Homebrew). Order: <root>/flintc, then any immediate
/// subdirectory's flintc (workspace opened on a parent folder), then the
/// well-known install spots.
fn find_flintc_near(root: &std::path::Path) -> Option<PathBuf> {
    let direct = root.join("flintc");
    if direct.is_file() {
        return Some(direct);
    }
    if let Ok(entries) = std::fs::read_dir(root) {
        let mut subdirs: Vec<PathBuf> = entries
            .flatten()
            .map(|e| e.path())
            .filter(|p| p.is_dir())
            .collect();
        subdirs.sort();
        for dir in subdirs {
            let cand = dir.join("flintc");
            if cand.is_file() {
                return Some(cand);
            }
        }
    }
    if let Ok(home) = std::env::var("HOME") {
        let cand = PathBuf::from(home).join(".local/bin/flintc");
        if cand.is_file() {
            return Some(cand);
        }
    }
    for cand in ["/opt/homebrew/bin/flintc", "/usr/local/bin/flintc"] {
        let p = PathBuf::from(cand);
        if p.is_file() {
            return Some(p);
        }
    }
    None
}
fn handle(state: &ServerState, msg: &Value) -> Option<Value> {
    let method = msg.get("method").and_then(|m| m.as_str()).unwrap_or("");
    let id = msg.get("id").cloned();
    let params = msg.get("params").cloned().unwrap_or(Value::Null);

    // Notifications have no id and must never get a response.
    let is_request = id.is_some();
    let reply = match method {
        "initialize" => {
            if let Some(root) = root_from_params(&params) {
                *state.root_path.lock().unwrap() = Some(root);
            }
            {
                // Re-resolve a bare/unfound compiler against the workspace
                // root: GUI-launched servers rarely inherit a useful PATH.
                let mut cur = state.flintc.lock().unwrap();
                let bare = cur.parent().map(|p| p.as_os_str().is_empty()).unwrap_or(true);
                if bare || !cur.exists() {
                    let found = state
                        .root_path
                        .lock()
                        .unwrap()
                        .as_ref()
                        .and_then(|r| find_flintc_near(r));
                    if let Some(found) = found {
                        *cur = found;
                    }
                }
            }
            Some(response(
                id.as_ref().unwrap(),
                json!({
                    "capabilities": {
                        "textDocumentSync": {"openClose": true, "change": 1},
                        "completionProvider": {"triggerCharacters": [".", ":", ">", "|"]},
                        "hoverProvider": true,
                        "definitionProvider": true,
                        "referencesProvider": true,
                        "documentSymbolProvider": true,
                        "signatureHelpProvider": {"triggerCharacters": ["(", ","]},
                        "documentHighlightProvider": true,
                        "workspaceSymbolProvider": true,
                        "documentFormattingProvider": true,
                        "codeLensProvider": {"resolveProvider": false},
                        "codeActionProvider": true,
                        "foldingRangeProvider": true,
                        "renameProvider": true,
                        "inlayHintProvider": true
                    },
                    "serverInfo": {"name": "flint-lsp-rs", "version": env!("CARGO_PKG_VERSION")}
                }),
            ))
        },
        "shutdown" => Some(response(id.as_ref().unwrap(), Value::Null)),
        "initialized" => None,
        "exit" => None,
        "textDocument/didOpen" => {
            if let Some((uri, text)) = open_params(&params) {
                store(state, &uri, text);
                schedule(state, &uri);
            }
            None
        }
        "textDocument/didChange" => {
            if let Some((uri, text)) = change_params(&params) {
                store(state, &uri, text);
                schedule(state, &uri);
            }
            None
        }
        "textDocument/didClose" => {
            if let Some(uri) = document_uri(&params) {
                state.docs.lock().unwrap().remove(&uri);
            }
            None
        }
        "textDocument/completion" => {
            let (uri, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let mut items = analyzer::completion_items(&text, line, ch);
            if analyzer::completion_context(&text, line, ch) == analyzer::CompletionCtx::Import {
                items.extend(local_module_items(state, &uri));
            }
            Some(response(
                id.as_ref().unwrap(),
                json!({"isIncomplete": false, "items": items}),
            ))
        }
        "textDocument/hover" => {
            let (_, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let result = analyzer::hover_for(&text, line, ch).unwrap_or(Value::Null);
            Some(response(id.as_ref().unwrap(), result))
        }
        "textDocument/definition" => {
            let (uri, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let result = analyzer::definition_for(&text, &uri, line, ch).unwrap_or(Value::Null);
            Some(response(id.as_ref().unwrap(), result))
        }
        "textDocument/references" => {
            let (uri, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            Some(response(
                id.as_ref().unwrap(),
                json!(analyzer::references_for(&text, &uri, line, ch)),
            ))
        }
        "textDocument/signatureHelp" => {
            let (_, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let result = analyzer::signature_help(&text, line, ch).unwrap_or(Value::Null);
            Some(response(id.as_ref().unwrap(), result))
        }
        "textDocument/documentHighlight" => {
            let (_, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            Some(response(
                id.as_ref().unwrap(),
                json!(analyzer::document_highlight(&text, line, ch)),
            ))
        }
        "textDocument/foldingRange" => {
            let (_, text) = doc_of(state, &params);
            Some(response(
                id.as_ref().unwrap(),
                json!(analyzer::folding_ranges(&text)),
            ))
        }
        "workspace/symbol" => {
            let query = params.get("query").and_then(|q| q.as_str()).unwrap_or("");
            Some(response(
                id.as_ref().unwrap(),
                json!(workspace_symbols(state, query)),
            ))
        }
        "textDocument/codeLens" => {
            let (uri, text) = doc_of(state, &params);
            let lines: Vec<&str> = text.lines().collect();
            let lenses: Vec<Value> = analyzer::declarations(&text)
                .iter()
                .filter(|d| d.kind == analyzer::DeclKind::Function && d.name == "main")
                .map(|d| {
                    let lt = lines.get(d.line).copied().unwrap_or("");
                    json!({
                        "range": {
                            "start": {"line": d.line, "character": analyzer::utf16_col(lt, d.name_byte_col)},
                            "end": {"line": d.line, "character": analyzer::utf16_col(lt, d.name_byte_col + d.name.len())}
                        },
                        "command": {"title": "▶ Run", "command": "flint.runCurrentFile", "arguments": [uri]}
                    })
                })
                .collect();
            Some(response(id.as_ref().unwrap(), json!(lenses)))
        }
        "textDocument/formatting" => {
            let (_, text) = doc_of(state, &params);
            let flintc = state.flintc.lock().unwrap().clone();
            let result = match diagnostics::format_with_flint_fmt(&flintc, &text) {
                Some(out) if out != text => {
                    let (end_line, end_ch) = position_end_of_text(&text);
                    json!([{
                        "range": {
                            "start": {"line": 0, "character": 0},
                            "end": {"line": end_line, "character": end_ch}
                        },
                        "newText": out
                    }])
                }
                _ => json!([]),
            };
            Some(response(id.as_ref().unwrap(), result))
        }
        "textDocument/codeAction" => {
            let (uri, _) = doc_of(state, &params);
            let diags = params
                .get("context")
                .and_then(|c| c.get("diagnostics"))
                .and_then(|d| d.as_array())
                .cloned()
                .unwrap_or_default();
            Some(response(
                id.as_ref().unwrap(),
                json!(code_actions_for(&uri, &diags)),
            ))
        }        "textDocument/rename" => {
            let (uri, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let new_name = params.get("newName").and_then(|n| n.as_str()).unwrap_or("");
            let ident_ok = !new_name.is_empty()
                && new_name
                    .chars()
                    .next()
                    .map(|c| c.is_ascii_alphabetic() || c == '_')
                    .unwrap_or(false)
                && new_name
                    .chars()
                    .all(|c| c.is_ascii_alphanumeric() || c == '_');
            if !ident_ok {
                Some(error_response(
                    id.as_ref().unwrap(),
                    -32602,
                    &format!("invalid new name '{new_name}'"),
                ))
            } else {
                match analyzer::rename_target(&text, line, ch) {
                    Some(name) => {
                        let mut changes = serde_json::Map::new();
                        for (furi, ftext) in collect_workspace_files(state) {
                            let edits = analyzer::rename_edits(&ftext, &furi, &name, new_name);
                            if !edits.is_empty() {
                                changes.insert(furi, json!(edits));
                            }
                        }
                        // The current buffer may be unsaved/virtual and thus
                        // absent from the disk walk: always include it.
                        if !changes.contains_key(&uri) {
                            let edits = analyzer::rename_edits(&text, &uri, &name, new_name);
                            if !edits.is_empty() {
                                changes.insert(uri.clone(), json!(edits));
                            }
                        }
                        Some(response(id.as_ref().unwrap(), json!({"changes": changes})))
                    }
                    None => Some(error_response(
                        id.as_ref().unwrap(),
                        -32602,
                        "no renameable symbol at position (rename supports top-level fn/struct/enum)",
                    )),
                }
            }
        }
        "textDocument/inlayHint" => {
            let (_, text) = doc_of(state, &params);
            let mut hints = analyzer::inlay_hints(&text);
            if let Some(range) = params.get("range") {
                let lo = range
                    .get("start")
                    .and_then(|s| s.get("line"))
                    .and_then(|v| v.as_u64())
                    .unwrap_or(0);
                let hi = range
                    .get("end")
                    .and_then(|e| e.get("line"))
                    .and_then(|v| v.as_u64())
                    .unwrap_or(u64::MAX);
                hints.retain(|h| {
                    let l = h["position"]["line"].as_u64().unwrap_or(0);
                    l >= lo && l <= hi
                });
            }
            Some(response(id.as_ref().unwrap(), json!(hints)))
        }        "textDocument/documentSymbol" => {
            let (uri, text) = doc_of(state, &params);
            Some(response(
                id.as_ref().unwrap(),
                json!(analyzer::document_symbols(&text, &uri)),
            ))
        }
        // Unknown method: answer per spec so the client shows an error instead
        // of waiting forever. This is also what the gate asserts.
        _ => {
            if is_request {
                Some(error_response(
                    id.as_ref().unwrap(),
                    codes::METHOD_NOT_FOUND,
                    &format!("method not found: {method}"),
                ))
            } else {
                None
            }
        }
    };
    reply
}

fn position_end_of_text(text: &str) -> (usize, usize) {
    let mut line = 0usize;
    let mut col = 0usize;
    for ch in text.chars() {
        if ch == '\n' {
            line += 1;
            col = 0;
        } else {
            col += ch.len_utf16();
        }
    }
    (line, col)
}

fn percent_decode(s: &str) -> String {
    let bytes = s.as_bytes();
    let mut out: Vec<u8> = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == b'%' && i + 2 < bytes.len() {
            if let Ok(v) = u8::from_str_radix(&s[i + 1..i + 3], 16) {
                out.push(v);
                i += 3;
                continue;
            }
        }
        out.push(bytes[i]);
        i += 1;
    }
    String::from_utf8_lossy(&out).to_string()
}

fn uri_to_path(uri: &str) -> Option<PathBuf> {
    let rest = uri.strip_prefix("file://")?;
    Some(PathBuf::from(percent_decode(rest)))
}

fn path_to_uri(path: &PathBuf) -> String {
    let mut enc = String::from("file://");
    for b in path.to_string_lossy().bytes() {
        match b {
            b'A'..=b'Z' | b'a'..=b'z' | b'0'..=b'9' | b'/' | b'-' | b'.' | b'_' | b'~' => {
                enc.push(b as char)
            }
            _ => enc.push_str(&format!("%{:02X}", b)),
        }
    }
    enc
}

fn root_from_params(params: &Value) -> Option<PathBuf> {
    if let Some(uri) = params.get("rootUri").and_then(|v| v.as_str()) {
        if let Some(p) = uri_to_path(uri) {
            return Some(p);
        }
    }
    if let Some(folders) = params.get("workspaceFolders").and_then(|f| f.as_array()) {
        if let Some(first) = folders.first() {
            if let Some(uri) = first.get("uri").and_then(|v| v.as_str()) {
                if let Some(p) = uri_to_path(uri) {
                    return Some(p);
                }
            }
        }
    }
    params
        .get("rootPath")
        .and_then(|v| v.as_str())
        .map(PathBuf::from)
}

/// Quick fixes for the diagnostics we can safely fix: an unused-variable
/// warning (W0001/W0002) is silenced by the underscore prefix the compiler
/// itself documents. Everything else gets no action.
fn code_actions_for(uri: &str, diags: &[Value]) -> Vec<Value> {
    let mut actions = Vec::new();
    for diag in diags {
        let code = diag
            .get("code")
            .map(|c| match c.as_str() {
                Some(s) => s.to_string(),
                None => c.to_string(),
            })
            .unwrap_or_default();
        if code != "W0001" && code != "W0002" {
            continue;
        }
        let message = diag.get("message").and_then(|m| m.as_str()).unwrap_or("");
        let Some(q1) = message.find('\'') else { continue };
        let Some(q2) = message[q1 + 1..].find('\'') else { continue };
        let name = &message[q1 + 1..q1 + 1 + q2];
        if name.is_empty() || name.starts_with('_') {
            continue;
        }
        let Some(start) = diag.get("range").and_then(|r| r.get("start")) else {
            continue;
        };
        let line = start.get("line").and_then(|v| v.as_u64()).unwrap_or(0);
        let ch = start.get("character").and_then(|v| v.as_u64()).unwrap_or(0);
        actions.push(json!({
            "title": format!("Rename '{name}' to '_{name}' (silence unused-variable warning)"),
            "kind": "quickfix",
            "diagnostics": [diag],
            "edit": {"changes": {uri: [{
                "range": {
                    "start": {"line": line, "character": ch},
                    "end": {"line": line, "character": ch + name.len() as u64}
                },
                "newText": format!("_{name}")
            }]}}
        }));
    }
    actions
}

/// Workspace-wide symbol search over the workspace's `.fl` files (open
/// buffers win over disk text). Bounded: 500 files scanned, 200 results.
fn workspace_symbols(state: &ServerState, query: &str) -> Vec<Value> {
    let root = state.root_path.lock().unwrap().clone();
    let Some(root) = root else {
        return Vec::new();
    };
    let open_docs: std::collections::HashMap<String, String> = state
        .docs
        .lock()
        .unwrap()
        .iter()
        .map(|(u, d)| (u.clone(), d.text.clone()))
        .collect();
    let mut files: Vec<PathBuf> = Vec::new();
    let mut stack = vec![root];
    while let Some(dir) = stack.pop() {
        if files.len() >= 500 {
            break;
        }
        let entries = match std::fs::read_dir(&dir) {
            Ok(e) => e,
            Err(_) => continue,
        };
        for ent in entries.flatten() {
            let p = ent.path();
            if p.is_dir() {
                let name = ent.file_name().to_string_lossy().to_string();
                if !matches!(name.as_str(), ".git" | "target" | "node_modules" | ".flint" | ".cache") {
                    stack.push(p);
                }
            } else if p.extension().map(|e| e == "fl").unwrap_or(false) {
                files.push(p);
                if files.len() >= 500 {
                    break;
                }
            }
        }
    }
    files.sort();
    let q = query.to_lowercase();
    let mut out = Vec::new();
    for path in files {
        if out.len() >= 200 {
            break;
        }
        let uri = path_to_uri(&path);
        let text = match open_docs.get(&uri) {
            Some(t) => t.clone(),
            None => match std::fs::read_to_string(&path) {
                Ok(t) => t,
                Err(_) => continue,
            },
        };
        let lines: Vec<&str> = text.lines().collect();
        for decl in analyzer::declarations(&text) {
            if !q.is_empty() && !decl.name.to_lowercase().contains(&q) {
                continue;
            }
            let lt = lines.get(decl.line).copied().unwrap_or("");
            out.push(json!({
                "name": decl.name,
                "kind": decl.kind.symbol_kind(),
                "location": analyzer::location(&uri, decl.line, lt, decl.name_byte_col, decl.name_byte_col + decl.name.len())
            }));
            if out.len() >= 200 {
                break;
            }
        }
    }
    out
}
/// Every `.fl` file in the workspace as (uri, text), sorted by uri. Open
/// buffers win over disk text; open buffers not on disk are included too.
/// Bounded at 500 files. Mirrors the walk in `workspace_symbols`.
fn collect_workspace_files(state: &ServerState) -> Vec<(String, String)> {
    let root = state.root_path.lock().unwrap().clone();
    let open_docs: Vec<(String, String)> = state
        .docs
        .lock()
        .unwrap()
        .iter()
        .map(|(u, d)| (u.clone(), d.text.clone()))
        .collect();
    let mut by_uri: std::collections::HashMap<String, String> =
        open_docs.iter().cloned().collect();
    if let Some(root) = root {
        let mut files: Vec<PathBuf> = Vec::new();
        let mut stack = vec![root];
        while let Some(dir) = stack.pop() {
            if files.len() >= 500 {
                break;
            }
            let entries = match std::fs::read_dir(&dir) {
                Ok(e) => e,
                Err(_) => continue,
            };
            for ent in entries.flatten() {
                let p = ent.path();
                if p.is_dir() {
                    let name = ent.file_name().to_string_lossy().to_string();
                    if !matches!(name.as_str(), ".git" | "target" | "node_modules" | ".flint" | ".cache") {
                        stack.push(p);
                    }
                } else if p.extension().map(|e| e == "fl").unwrap_or(false) {
                    files.push(p);
                    if files.len() >= 500 {
                        break;
                    }
                }
            }
        }
        files.sort();
        for path in files {
            let uri = path_to_uri(&path);
            if by_uri.contains_key(&uri) {
                continue;
            }
            if let Ok(text) = std::fs::read_to_string(&path) {
                by_uri.insert(uri, text);
            }
        }
    }
    let mut out: Vec<(String, String)> = by_uri.into_iter().collect();
    out.sort_by(|a, b| a.0.cmp(&b.0));
    out
}
/// Local `.fl` modules next to the current document (and at the workspace
/// root) for import completion: `import "helper"` resolves source-relative
/// first, so same-directory modules are the useful suggestions.
fn local_module_items(state: &ServerState, uri: &str) -> Vec<Value> {
    let mut dirs: Vec<PathBuf> = Vec::new();
    if let Some(p) = uri_to_path(uri) {
        if let Some(parent) = p.parent() {
            dirs.push(parent.to_path_buf());
        }
    }
    if let Some(root) = state.root_path.lock().unwrap().clone() {
        if !dirs.contains(&root) {
            dirs.push(root);
        }
    }
    let mut seen_stems = std::collections::HashSet::new();
    let mut items = Vec::new();
    for dir in dirs {
        let Ok(entries) = std::fs::read_dir(&dir) else { continue };
        let mut names: Vec<String> = entries
            .flatten()
            .filter_map(|e| {
                let p = e.path();
                if p.extension().map(|x| x == "fl").unwrap_or(false) {
                    p.file_stem().map(|s| s.to_string_lossy().to_string())
                } else {
                    None
                }
            })
            .collect();
        names.sort();
        for stem in names {
            if seen_stems.insert(stem.clone()) {
                items.push(json!({"label": stem, "kind": protocol::completion_kind::MODULE, "detail": "local module"}));
            }
        }
    }
    items
}
fn store(state: &ServerState, uri: &str, text: String) {
    let mut gen = state.next_generation.lock().unwrap();
    *gen += 1;
    let generation = *gen;
    state
        .docs
        .lock()
        .unwrap()
        .insert(uri.to_string(), Doc { text, generation });
}

fn schedule(state: &ServerState, uri: &str) {
    if let Some(doc) = state.docs.lock().unwrap().get(uri) {
        let job = CompileJob {
            uri: uri.to_string(),
            text: doc.text.clone(),
            generation: doc.generation,
        };
        let _ = state.diag_tx.send(job);
    }
}

/// Coalescing compile worker. Sleeps out the debounce window, drops the job if
/// a newer one already arrived, then publishes.
fn diagnostics_worker(state: ServerState, rx: Receiver<CompileJob>) {
    let stdout = io::stdout();
    loop {
        let Ok(job) = rx.recv() else { break };
        thread::sleep(DEBOUNCE);
        // Drain: only the newest generation for a URI is worth compiling.
        let mut pending: Option<CompileJob> = Some(job);
        while let Ok(next) = rx.try_recv() {
            let keep_newest = match (&pending, &next) {
                (Some(cur), _) => next.generation >= cur.generation,
                (None, _) => true,
            };
            if keep_newest {
                pending = Some(next);
            }
        }
        let Some(job) = pending else { continue };

        // If a newer edit landed while we slept, this result is stale.
        let current = state
            .docs
            .lock()
            .unwrap()
            .get(&job.uri)
            .map(|d| d.generation);
        if current != Some(job.generation) {
            continue;
        }

        let flintc = state.flintc.lock().unwrap().clone();
        let diags = diagnostics::check(&flintc, &job.text);
        let payload: Vec<Value> = diags.iter().map(|d| d.to_json()).collect();
        let msg = notification(
            "textDocument/publishDiagnostics",
            json!({"uri": job.uri, "diagnostics": payload}),
        );
        let mut out = stdout.lock();
        if write_message(&mut out, &msg).is_err() {
            break;
        }
    }
}

fn document_uri(params: &Value) -> Option<String> {
    params
        .get("textDocument")?
        .get("uri")?
        .as_str()
        .map(|s| s.to_string())
}

fn open_params(params: &Value) -> Option<(String, String)> {
    let uri = document_uri(params)?;
    let text = params
        .get("textDocument")?
        .get("text")?
        .as_str()?
        .to_string();
    Some((uri, text))
}

fn change_params(params: &Value) -> Option<(String, String)> {
    let uri = document_uri(params)?;
    let changes = params.get("contentChanges")?.as_array()?;
    // Full sync (capability `change: 1`): the last change carries the whole
    // document. An empty array means the client sent nothing to apply.
    let last = changes.last()?;
    let text = last.get("text")?.as_str()?.to_string();
    Some((uri, text))
}

fn doc_of(state: &ServerState, params: &Value) -> (String, String) {
    let uri = document_uri(params).unwrap_or_default();
    let text = state
        .docs
        .lock()
        .unwrap()
        .get(&uri)
        .map(|d| d.text.clone())
        .unwrap_or_default();
    (uri, text)
}

fn position(params: &Value) -> (usize, usize) {
    let p = params.get("position");
    let line = p
        .and_then(|p| p.get("line"))
        .and_then(|l| l.as_u64())
        .unwrap_or(0) as usize;
    let ch = p
        .and_then(|p| p.get("character"))
        .and_then(|c| c.as_u64())
        .unwrap_or(0) as usize;
    (line, ch)
}

/// Logging goes to a file, never to stdout (stdout is the protocol channel).
fn log(msg: &str) {
    let path = diagnostics::scratch_dir().join("flint-lsp.log");
    if let Ok(mut f) = std::fs::OpenOptions::new()
        .create(true)
        .append(true)
        .open(path)
    {
        let _ = writeln!(f, "[{}] {msg}", chrono_now());
    }
}

fn chrono_now() -> u128 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis())
        .unwrap_or(0)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn test_state() -> ServerState {
        let (tx, rx) = mpsc::channel();
        // Keep the receiver alive for the lifetime of the state.
        std::mem::forget(rx);
        ServerState {
            docs: Arc::new(Mutex::new(HashMap::new())),
            flintc: Arc::new(Mutex::new(PathBuf::from("flintc"))),
            next_generation: Arc::new(Mutex::new(0)),
            root_path: Arc::new(Mutex::new(None)),
            diag_tx: tx,
        }
    }

    #[test]
    fn initialize_advertises_capabilities() {
        let state = test_state();
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}),
        )
        .unwrap();
        let caps = &reply["result"]["capabilities"];
        assert_eq!(caps["hoverProvider"], true);
        assert_eq!(caps["definitionProvider"], true);
        assert_eq!(caps["referencesProvider"], true);
        assert_eq!(caps["documentSymbolProvider"], true);
        assert_eq!(caps["signatureHelpProvider"]["triggerCharacters"][0], "(");
        assert_eq!(caps["documentHighlightProvider"], true);
        assert_eq!(caps["workspaceSymbolProvider"], true);
        assert_eq!(caps["documentFormattingProvider"], true);
        assert_eq!(caps["codeLensProvider"]["resolveProvider"], false);
        assert_eq!(caps["codeActionProvider"], true);
        assert_eq!(caps["foldingRangeProvider"], true);
        assert_eq!(caps["renameProvider"], true);
        assert_eq!(caps["inlayHintProvider"], true);
        assert_eq!(caps["textDocumentSync"]["change"], 1);
        assert_eq!(reply["result"]["serverInfo"]["name"], "flint-lsp-rs");
    }


    #[test]
    fn signature_help_shows_params_and_active_argument() {
        let state = test_state();
        let uri = "file:///sig.fl";
        let text = "fn add(a: i64, b: i64) -> i64 {\n    return a + b\n}\nfn main() {\n    print(add(1, ))\n}\n";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: text.into(),
                generation: 1,
            },
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":9,"method":"textDocument/signatureHelp","params":{
                "textDocument": {"uri": uri}, "position": {"line": 4, "character": 17}
            }}),
        )
        .unwrap();
        let result = &reply["result"];
        assert_eq!(result["signatures"][0]["label"], "fn add(a: i64, b: i64) -> i64");
        assert_eq!(
            result["signatures"][0]["parameters"].as_array().unwrap().len(),
            2
        );
        assert_eq!(result["activeParameter"], 1, "cursor is past the first comma");
    }

    #[test]
    fn document_highlight_marks_declaration_and_uses() {
        let state = test_state();
        let uri = "file:///hl.fl";
        let text =
            "fn twice(x: i64) -> i64 {\n  return x * 2\n}\nfn main() {\n  print(twice(21))\n}\n";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: text.into(),
                generation: 1,
            },
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":10,"method":"textDocument/documentHighlight","params":{
                "textDocument": {"uri": uri}, "position": {"line": 4, "character": 9}
            }}),
        )
        .unwrap();
        let highlights = reply["result"].as_array().unwrap();
        assert_eq!(highlights.len(), 2, "declaration + one use: {highlights:?}");
    }

    #[test]
    fn codelens_offers_run_on_main_only() {
        let state = test_state();
        let uri = "file:///lens.fl";
        let text = "fn helper() -> i64 {\n    1\n}\nfn main() -> i64 {\n    print(helper())\n    0\n}\n";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: text.into(),
                generation: 1,
            },
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":11,"method":"textDocument/codeLens","params":{
                "textDocument": {"uri": uri}
            }}),
        )
        .unwrap();
        let lenses = reply["result"].as_array().unwrap();
        assert_eq!(lenses.len(), 1, "only fn main gets a lens: {lenses:?}");
        assert_eq!(lenses[0]["command"]["command"], "flint.runCurrentFile");
        assert_eq!(lenses[0]["range"]["start"]["line"], 3);
        assert_eq!(lenses[0]["command"]["arguments"][0], uri);
    }

    #[test]
    fn codeaction_prefixes_unused_variable() {
        let state = test_state();
        let uri = "file:///act.fl";
        let diag = json!({
            "code": "W0001",
            "message": "[W0001] unused variable 'unused_x'",
            "range": {"start": {"line": 1, "character": 4}, "end": {"line": 1, "character": 12}},
            "severity": 2
        });
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":12,"method":"textDocument/codeAction","params":{
                "textDocument": {"uri": uri},
                "range": {"start": {"line": 1, "character": 4}, "end": {"line": 1, "character": 12}},
                "context": {"diagnostics": [diag]}
            }}),
        )
        .unwrap();
        let actions = reply["result"].as_array().unwrap();
        assert_eq!(actions.len(), 1, "one quick fix: {actions:?}");
        assert_eq!(actions[0]["kind"], "quickfix");
        let edits = &actions[0]["edit"]["changes"][uri];
        assert_eq!(edits[0]["newText"], "_unused_x");
    }

    #[test]
    fn formatting_without_a_formatter_returns_no_edits() {
        let (tx, rx) = mpsc::channel();
        std::mem::forget(rx);
        let state = ServerState {
            docs: Arc::new(Mutex::new(HashMap::new())),
            // No flint-fmt next to this compiler and none in the crate dir.
            flintc: Arc::new(Mutex::new(PathBuf::from("/nonexistent-flint-dir-xyz/flintc"))),
            next_generation: Arc::new(Mutex::new(0)),
            root_path: Arc::new(Mutex::new(None)),
            diag_tx: tx,
        };
        let uri = "file:///fmt.fl";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: "fn main() -> i64 {\nprint(1)\n0\n}\n".into(),
                generation: 1,
            },
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":13,"method":"textDocument/formatting","params":{
                "textDocument": {"uri": uri}, "options": {"tabSize": 4, "insertSpaces": true}
            }}),
        )
        .unwrap();
        assert_eq!(reply["result"], json!([]), "no formatter: leave the buffer alone");
    }

    #[test]
    fn workspace_symbols_search_the_tree() {
        let state = test_state();
        let dir = std::env::temp_dir().join(format!("flint-lsp-ws-test-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::write(dir.join("a.fl"), "fn helper() -> i64 {\n    1\n}\nfn main() -> i64 {\n    helper()\n}\n").unwrap();
        std::fs::write(dir.join("b.fl"), "struct Point { x: i64 }\n").unwrap();
        *state.root_path.lock().unwrap() = Some(dir.clone());
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":14,"method":"workspace/symbol","params":{"query": "help"}}),
        )
        .unwrap();
        let syms = reply["result"].as_array().unwrap();
        assert!(
            syms.iter().any(|s| s["name"] == "helper"),
            "workspace search must find fn helper: {syms:?}"
        );
        let reply2 = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":15,"method":"workspace/symbol","params":{"query": "Point"}}),
        )
        .unwrap();
        let syms2 = reply2["result"].as_array().unwrap();
        assert!(
            syms2.iter().any(|s| s["name"] == "Point"),
            "workspace search must find struct Point: {syms2:?}"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn rename_edits_every_occurrence_in_the_buffer() {
        let state = test_state();
        let uri = "file:///ren.fl";
        let text = "fn add(a: i64, b: i64) -> i64 {\n    return a + b\n}\nfn main() {\n    print(add(1, 2))\n    print(add(20, 22))\n}\n";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: text.into(),
                generation: 1,
            },
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":21,"method":"textDocument/rename","params":{
                "textDocument": {"uri": uri}, "position": {"line": 4, "character": 11}, "newName": "addTwo"
            }}),
        )
        .unwrap();
        let edits = &reply["result"]["changes"][uri];
        assert_eq!(edits.as_array().unwrap().len(), 3, "decl + 2 uses: {edits:?}");
        assert!(edits.as_array().unwrap().iter().all(|e| e["newText"] == "addTwo"));
    }

    #[test]
    fn inlay_hints_show_parameter_names_at_calls() {
        let state = test_state();
        let uri = "file:///inlay.fl";
        let text = "fn add(a: i64, b: i64) -> i64 {\n    return a + b\n}\nfn main() {\n    print(add(1, 2))\n}\n";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: text.into(),
                generation: 1,
            },
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":22,"method":"textDocument/inlayHint","params":{
                "textDocument": {"uri": uri},
                "range": {"start": {"line": 0, "character": 0}, "end": {"line": 99, "character": 0}}
            }}),
        )
        .unwrap();
        let hints = reply["result"].as_array().unwrap();
        let labels: Vec<&str> = hints.iter().filter_map(|h| h["label"].as_str()).collect();
        assert!(labels.contains(&"a: "), "first-arg hint: {labels:?}");
        assert!(labels.contains(&"b: "), "second-arg hint: {labels:?}");
    }

    #[test]
    fn find_flintc_near_checks_root_then_subdirs() {
        let base = std::env::temp_dir().join(format!("flint-lsp-find-test-{}", std::process::id()));
        let sub = base.join("Flint");
        std::fs::create_dir_all(&sub).unwrap();
        std::fs::write(sub.join("flintc"), "").unwrap();
        assert_eq!(find_flintc_near(&base), Some(sub.join("flintc")));
        std::fs::write(base.join("flintc"), "").unwrap();
        assert_eq!(find_flintc_near(&base), Some(base.join("flintc")));
        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn completion_in_type_position_offers_only_types() {
        let state = test_state();
        let uri = "file:///typepos.fl";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: "fn f() -> i\n".into(),
                generation: 1,
            },
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":31,"method":"textDocument/completion","params":{
                "textDocument": {"uri": uri}, "position": {"line": 0, "character": 11}
            }}),
        )
        .unwrap();
        let labels: Vec<&str> = reply["result"]["items"]
            .as_array()
            .unwrap()
            .iter()
            .filter_map(|i| i["label"].as_str())
            .collect();
        assert!(labels.contains(&"i64"), "type list must include i64: {labels:?}");
        assert!(labels.contains(&"bytes"), "type list must include bytes: {labels:?}");
        assert!(!labels.contains(&"abs_i64"), "no functions in type position: {labels:?}");
        assert!(!labels.contains(&"fn"), "no keywords in type position: {labels:?}");
    }

    #[test]
    fn completion_after_dot_offers_only_methods() {
        let state = test_state();
        let uri = "file:///member.fl";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: "fn main() {\n    s = \"x\"\n    s.up\n}\n".into(),
                generation: 1,
            },
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":32,"method":"textDocument/completion","params":{
                "textDocument": {"uri": uri}, "position": {"line": 2, "character": 8}
            }}),
        )
        .unwrap();
        let labels: Vec<&str> = reply["result"]["items"]
            .as_array()
            .unwrap()
            .iter()
            .filter_map(|i| i["label"].as_str())
            .collect();
        assert!(labels.contains(&"upper"), "methods must include upper: {labels:?}");
        assert!(!labels.contains(&"fn"), "no bare keywords after dot: {labels:?}");
        assert!(!labels.contains(&"print"), "no free functions after dot: {labels:?}");
    }

    #[test]
    fn completion_in_import_string_offers_std_modules() {
        let state = test_state();
        let uri = "file:///imp.fl";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: "import \"std.j\nfn main() {\n}\n".into(),
                generation: 1,
            },
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":33,"method":"textDocument/completion","params":{
                "textDocument": {"uri": uri}, "position": {"line": 0, "character": 13}
            }}),
        )
        .unwrap();
        let labels: Vec<&str> = reply["result"]["items"]
            .as_array()
            .unwrap()
            .iter()
            .filter_map(|i| i["label"].as_str())
            .collect();
        assert!(labels.contains(&"std.json"), "import context must offer std.json: {labels:?}");
    }

    #[test]
    fn completion_in_comment_offers_nothing() {
        let state = test_state();
        let uri = "file:///com.fl";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: "fn main() {\n    // pri\n}\n".into(),
                generation: 1,
            },
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":34,"method":"textDocument/completion","params":{
                "textDocument": {"uri": uri}, "position": {"line": 1, "character": 10}
            }}),
        )
        .unwrap();
        assert_eq!(reply["result"]["items"].as_array().unwrap().len(), 0);
    }
    #[test]
    fn unknown_method_returns_method_not_found() {
        let state = test_state();
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":7,"method":"textDocument/typeDefinition","params":{}}),
        )
        .unwrap();
        assert_eq!(reply["error"]["code"], codes::METHOD_NOT_FOUND);
        assert!(reply["error"]["message"]
            .as_str()
            .unwrap()
            .contains("typeDefinition"));
    }

    #[test]
    fn notifications_get_no_reply() {
        let state = test_state();
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","method":"initialized","params":{}}),
        );
        assert!(reply.is_none(), "notifications must not be answered");
    }

    #[test]
    fn did_open_stores_document_and_completion_sees_it() {
        let state = test_state();
        handle(
            &state,
            &json!({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{
                "textDocument": {"uri": "file:///t.fl", "text": "fn helper() -> i64 {\n  return 1\n}\nfn main() {\n  helper()\n}\n"}
            }}),
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":2,"method":"textDocument/completion","params":{
                "textDocument": {"uri": "file:///t.fl"}, "position": {"line": 4, "character": 2}
            }}),
        )
        .unwrap();
        let items = reply["result"]["items"].as_array().unwrap();
        assert!(
            items.iter().any(|i| i["label"] == "helper"),
            "user fn must be completed"
        );
        assert!(
            items.iter().any(|i| i["label"] == "continue"),
            "keyword table must be complete"
        );
        assert!(
            items.iter().any(|i| i["label"] == "vec_new"),
            "runtime builtins must be completed"
        );
    }

    #[test]
    fn definition_and_references_find_user_symbols() {
        let state = test_state();
        let uri = "file:///d.fl";
        let text =
            "fn twice(x: i64) -> i64 {\n  return x * 2\n}\nfn main() {\n  print(twice(21))\n}\n";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: text.into(),
                generation: 1,
            },
        );
        let def = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":3,"method":"textDocument/definition","params":{
                "textDocument": {"uri": uri}, "position": {"line": 4, "character": 9}
            }}),
        )
        .unwrap();
        assert_eq!(
            def["result"][0]["range"]["start"]["line"], 0,
            "definition points at `fn twice`"
        );

        let refs = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":4,"method":"textDocument/references","params":{
                "textDocument": {"uri": uri}, "position": {"line": 4, "character": 9}
            }}),
        )
        .unwrap();
        assert_eq!(
            refs["result"].as_array().unwrap().len(),
            2,
            "declaration + one use"
        );
    }

    #[test]
    fn hover_includes_doc_comment_and_signature() {
        let state = test_state();
        let uri = "file:///h.fl";
        let text = "# Adds two numbers.\nfn add(a: i64, b: i64) -> i64 {\n  return a + b\n}\nfn main() {\n  print(add(1, 2))\n}\n";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: text.into(),
                generation: 1,
            },
        );
        let hover = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":5,"method":"textDocument/hover","params":{
                "textDocument": {"uri": uri}, "position": {"line": 5, "character": 10}
            }}),
        )
        .unwrap();
        let value = hover["result"]["contents"]["value"].as_str().unwrap();
        assert!(
            value.contains("Adds two numbers."),
            "doc comment must be in hover: {value}"
        );
        assert!(
            value.contains("fn add(a: i64, b: i64)"),
            "signature must be in hover: {value}"
        );
    }

    #[test]
    fn document_symbols_are_in_document_order() {
        let state = test_state();
        let uri = "file:///s.fl";
        let text = "fn alpha() -> i64 {\n  return 1\n}\nstruct Pair {\n  a: i64,\n}\nenum Color {\n  Red,\n}\nfn main() {\n  let x: i64 = 1\n}\n";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: text.into(),
                generation: 1,
            },
        );
        let syms = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":6,"method":"textDocument/documentSymbol","params":{
                "textDocument": {"uri": uri}
            }}),
        )
        .unwrap();
        let arr = syms["result"].as_array().unwrap();
        let names: Vec<&str> = arr.iter().map(|s| s["name"].as_str().unwrap()).collect();
        assert_eq!(names, vec!["alpha", "Pair", "Color", "main", "x"]);
    }

    #[test]
    fn clean_and_broken_documents_diagnose_correctly() {
        let state = test_state();
        let uri = "file:///diag.fl";
        // The compiler lives one level up from the crate; a bare "flintc"
        // only resolves if the crate dir happens to be on PATH.
        let flintc = std::path::PathBuf::from("../flintc");
        assert!(flintc.exists(), "run this test from the lsp/ crate dir");

        let broken = "fn main() {\n  nope_undefined()\n}\n";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: broken.into(),
                generation: 1,
            },
        );
        let diags = diagnostics::check(&flintc, broken);
        assert!(
            !diags.is_empty(),
            "undefined function must produce a diagnostic"
        );

        let clean = "fn main() {\n  print(1)\n}\n";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: clean.into(),
                generation: 2,
            },
        );
        let none = diagnostics::check(&flintc, clean);
        assert!(
            none.is_empty(),
            "clean program must produce no diagnostics: {none:?}"
        );

        // A compiler that cannot be executed must be visible, not reported as
        // an all-clear: silently returning zero diagnostics is the worst
        // failure mode an editor can have.
        let missing =
            diagnostics::check(std::path::Path::new("./definitely-not-a-compiler"), clean);
        assert_eq!(missing.len(), 1);
        assert!(
            missing[0].message.contains("compiler unavailable"),
            "{}",
            missing[0].message
        );
    }
}
