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
use std::path::{Path, PathBuf};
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

/// Cached workspace index: per-file text + declarations, plus a name ->
/// files map. Rebuilt per file on open/change; queried by navigation
/// features so they do not rescan the disk on every request.
#[derive(Default)]
struct WorkspaceIndex {
    files: std::collections::HashMap<String, (String, Vec<analyzer::Decl>)>,
    by_name: std::collections::HashMap<String, Vec<String>>,
    /// Bumped on every mutation; keys the snapshot cache in ServerState.
    version: u64,
}

impl WorkspaceIndex {
    fn upsert(&mut self, uri: &str, text: String) {
        self.remove(uri);
        let decls = analyzer::declarations(&text);
        for d in &decls {
            let entry = self.by_name.entry(d.name.clone()).or_default();
            if !entry.iter().any(|u| u == uri) {
                entry.push(uri.to_string());
            }
        }
        self.files.insert(uri.to_string(), (text, decls));
        self.version += 1;
    }

    fn remove(&mut self, uri: &str) {
        if let Some((_t, decls)) = self.files.remove(uri) {
            for d in &decls {
                if let Some(uris) = self.by_name.get_mut(&d.name) {
                    uris.retain(|u| u != uri);
                }
            }
            self.version += 1;
        }
    }

    /// (uri, text, decls) for every indexed file, sorted by uri.
    fn snapshot(&self) -> Vec<(String, String, Vec<analyzer::Decl>)> {
        let mut out: Vec<(String, String, Vec<analyzer::Decl>)> = self
            .files
            .iter()
            .map(|(u, (t, d))| (u.clone(), t.clone(), d.clone()))
            .collect();
        out.sort_by(|a, b| a.0.cmp(&b.0));
        out
    }

    fn all_decls(&self) -> Vec<analyzer::Decl> {
        self.files.values().flat_map(|(_, d)| d.clone()).collect()
    }
}
#[derive(Clone)]
struct ServerState {
    docs: Arc<Mutex<HashMap<String, Doc>>>,
    flintc: Arc<Mutex<Option<PathBuf>>>,
    next_generation: Arc<Mutex<u64>>,
    root_path: Arc<Mutex<Option<PathBuf>>>,
    index: Arc<Mutex<WorkspaceIndex>>,
    formatting_enabled: Arc<Mutex<bool>>,
    outbox: Arc<Mutex<Vec<Value>>>,
    cancelled: Arc<Mutex<std::collections::HashSet<String>>>,
    snapshot_cache: Arc<Mutex<(u64, Arc<Vec<(String, String, Vec<analyzer::Decl>)>>)>>,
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
        index: Arc::new(Mutex::new(WorkspaceIndex::default())),
        snapshot_cache: Arc::new(Mutex::new((0, Arc::new(Vec::new())))),
        formatting_enabled: Arc::new(Mutex::new(true)),
        outbox: Arc::new(Mutex::new(Vec::new())),
        cancelled: Arc::new(Mutex::new(std::collections::HashSet::new())),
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

    let mut got_shutdown = false;
    loop {
        match read_message(&mut reader) {
            Ok(None) => break, // client closed the pipe: shut down cleanly
            Ok(Some(msg)) => {
                let method_name = msg
                    .get("method")
                    .and_then(|m| m.as_str())
                    .unwrap_or("")
                    .to_string();
                // A response to a request we sent (none today, but stay
                // correct if that changes): never dispatch, never error.
                if msg.get("method").is_none() {
                    continue;
                }
                // After shutdown the only legal message is exit.
                if got_shutdown && method_name != "exit" {
                    if let Some(rid) = msg.get("id") {
                        let err = error_response(rid, -32600, "server shut down");
                        if write_message(&mut stdout, &err).is_err() {
                            break;
                        }
                    }
                    continue;
                }
                // A panicking handler degrades to one internal-error
                // response; it must never take the session down.
                let reply = match std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                    handle(&state, &msg)
                })) {
                    Ok(r) => r,
                    Err(_) => {
                        log(&format!("handler panicked on method {method_name}; recovered"));
                        msg.get("id")
                            .map(|rid| error_response(rid, -32603, "internal server error"))
                    }
                };
                // Notifications queued during handling (progress) go out
                // before the reply so clients see begin..end in order.
                let queued: Vec<Value> = state.outbox.lock().unwrap().drain(..).collect();
                let mut write_failed = false;
                for note in &queued {
                    if write_message(&mut stdout, note).is_err() {
                        write_failed = true;
                        break;
                    }
                }
                if write_failed {
                    break;
                }
                if let Some(reply) = reply {
                    if write_message(&mut stdout, &reply).is_err() {
                        break;
                    }
                }
                if method_name == "shutdown" {
                    got_shutdown = true;
                }
                if method_name == "exit" {
                    // Spec: exit code 0 only when shutdown was received.
                    std::process::exit(if got_shutdown { 0 } else { 1 });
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

fn resolve_flintc(args: &[String]) -> Option<PathBuf> {
    if let Some(p) = args
        .iter()
        .position(|a| a == "--flintc")
        .and_then(|i| args.get(i + 1))
    {
        return resolve_compiler(p);
    }
    if let Ok(p) = std::env::var("FLINT_LSP_FLINTC") {
        if !p.is_empty() {
            return resolve_compiler(&p);
        }
    }
    resolve_compiler("flintc")
}

/// Resolve bare commands using the server's installation and environment,
/// without consulting the workspace or letting the OS search relative PATH entries.
fn resolve_compiler(program: &str) -> Option<PathBuf> {
    if program.is_empty() {
        return None;
    }
    let path = Path::new(program);
    if path.parent() != Some(Path::new("")) {
        // Explicit paths, even missing ones, must never select a substitute.
        return Some(path.to_path_buf());
    }

    let mut name = path.to_path_buf();
    if cfg!(windows) && name.extension().is_none() {
        name.set_extension("exe");
    }
    let mut dirs = Vec::new();
    if program == "flintc" {
        if let Ok(exe) = std::env::current_exe() {
            dirs.extend(exe.parent().map(Path::to_path_buf));
        }
        if let Some(home) = std::env::var_os("HOME") {
            let home = PathBuf::from(home);
            dirs.push(home.join(".local/bin"));
            dirs.push(home.join(".local/flint/bin"));
        }
        dirs.extend([PathBuf::from("/opt/homebrew/bin"), PathBuf::from("/usr/local/bin")]);
        if let Some(prefix) = std::env::var_os("FLINT_HOME") {
            let prefix = PathBuf::from(prefix);
            dirs.push(prefix.join("bin"));
            dirs.push(prefix);
        }
    }
    if let Some(path) = std::env::var_os("PATH") {
        dirs.extend(std::env::split_paths(&path));
    }
    find_compiler(&name, dirs)
}

fn find_compiler(name: &Path, dirs: impl IntoIterator<Item = PathBuf>) -> Option<PathBuf> {
    dirs.into_iter()
        .filter(|dir| dir.is_absolute())
        .map(|dir| dir.join(name))
        .find(|path| {
            let Ok(metadata) = path.metadata() else {
                return false;
            };
            #[cfg(unix)]
            {
                use std::os::unix::fs::PermissionsExt;
                if metadata.permissions().mode() & 0o111 == 0 {
                    return false;
                }
            }
            metadata.is_file()
        })
}

/// Cached workspace snapshot: rebuilding (and cloning every file text)
/// happens only when the index version actually changed.
fn snapshot_cached(state: &ServerState) -> Arc<Vec<(String, String, Vec<analyzer::Decl>)>> {
    let idx = state.index.lock().unwrap();
    let version = idx.version;
    {
        let cache = state.snapshot_cache.lock().unwrap();
        if cache.0 == version && !cache.1.is_empty() {
            return cache.1.clone();
        }
    }
    let snap = Arc::new(idx.snapshot());
    let mut cache = state.snapshot_cache.lock().unwrap();
    *cache = (version, snap.clone());
    snap
}

/// Routes one message. Returns a reply for requests, `None` for
/// notifications and for methods that reply some other way.
fn handle(state: &ServerState, msg: &Value) -> Option<Value> {
    let method = msg.get("method").and_then(|m| m.as_str()).unwrap_or("");
    let id = msg.get("id").cloned();
    let params = msg.get("params").cloned().unwrap_or(Value::Null);

    // Notifications have no id and must never get a response.
    let is_request = id.is_some();
    let req_id = id.clone().unwrap_or(Value::Null);
    if msg.get("method").is_none() {
        return None; // a response to a client-bound request, not a request
    }
    if !is_request {
        const NOTIFICATIONS: &[&str] = &[
            "initialized",
            "exit",
            "$/cancelRequest",
            "$/setTrace",
            "workspace/didChangeConfiguration",
            "workspace/didChangeWatchedFiles",
            "textDocument/didOpen",
            "textDocument/didChange",
            "textDocument/didClose",
            "notebookDocument/didOpen",
            "notebookDocument/didChange",
            "notebookDocument/didClose",
            "notebookDocument/didSave",
        ];
        if !NOTIFICATIONS.contains(&method) {
            return None;
        }
    }
    let reply = match method {
        "initialize" => {
            if let Some(root) = root_from_params(&params) {
                *state.root_path.lock().unwrap() = Some(root);
            }
            {
                // Build the workspace index once, then queue a compile for
                // every indexed file so unopened files publish diagnostics too.
                state.outbox.lock().unwrap().push(notification(
                    "$/progress",
                    json!({"token": "flint-workspace-index", "value": {"kind": "begin", "title": "Indexing Flint workspace", "cancellable": true}}),
                ));
                let files = collect_workspace_files(state);
                {
                    let mut idx = state.index.lock().unwrap();
                    for (furi, ftext) in &files {
                        idx.upsert(furi, ftext.clone());
                    }
                }
                state.outbox.lock().unwrap().push(notification(
                    "$/progress",
                    json!({"token": "flint-workspace-index", "value": {"kind": "report", "percentage": 50, "message": format!("indexed {} files", files.len())}}),
                ));
                state.outbox.lock().unwrap().push(notification(
                    "$/progress",
                    json!({"token": "flint-workspace-index", "value": {"kind": "end"}}),
                ));
                for (furi, ftext) in &files {
                    let generation = state
                        .docs
                        .lock()
                        .unwrap()
                        .get(furi)
                        .map(|d| d.generation)
                        .unwrap_or(0);
                    let _ = state.diag_tx.send(CompileJob {
                        uri: furi.clone(),
                        text: ftext.clone(),
                        generation,
                    });
                }
            }
            Some(response(
                &req_id,
                json!({
                    "capabilities": {
                        "textDocumentSync": {"openClose": true, "change": 1},
                        "completionProvider": {"triggerCharacters": [".", ":", ">", "|"]},
                        "hoverProvider": true,
                        "definitionProvider": true,
                        "implementationProvider": true,
                        "typeDefinitionProvider": true,
                        "referencesProvider": true,
                        "documentSymbolProvider": true,
                        "signatureHelpProvider": {"triggerCharacters": ["(", ","]},
                        "documentHighlightProvider": true,
                        "workspaceSymbolProvider": true,
                        "documentFormattingProvider": true,
                        "documentRangeFormattingProvider": true,
                        "documentOnTypeFormattingProvider": {"firstTriggerCharacter": "}", "moreTriggerCharacter": ["\n"]},
                        "codeLensProvider": {"resolveProvider": false},
                        "codeActionProvider": {"codeActionKinds": ["quickfix", "refactor", "source.organizeImports"]},
                        "foldingRangeProvider": true,
                        "renameProvider": {"prepareProvider": true},
                        "linkedEditingRangeProvider": true,
                        "inlayHintProvider": true,
                        "semanticTokensProvider": {
                            "legend": {"tokenTypes": analyzer::SEMANTIC_TOKEN_TYPES, "tokenModifiers": analyzer::SEMANTIC_TOKEN_MODIFIERS},
                            "range": true,
                            "full": true
                        },
                        "callHierarchyProvider": true,
                        "typeHierarchyProvider": true,
                        "inlineCompletionProvider": {"triggerCharacters": ["\n"]},
                        "notebookDocumentSync": {"id": "flint-notebook", "notebookSelector": [{"notebook": "flint-notebook", "cells": [{"language": "flint"}]}], "save": true},
                        "executeCommandProvider": {"commands": ["flint.exportLsifToFile"]}
                    },
                    "serverInfo": {"name": "flint-lsp-rs", "version": env!("CARGO_PKG_VERSION")}
                }),
            ))
        },
        "workspace/didChangeWatchedFiles" => {
            if let Some(changes) = params.get("changes").and_then(|c| c.as_array()) {
                for change in changes {
                    let Some(uri) = change.get("uri").and_then(|u| u.as_str()) else { continue };
                    let ty = change.get("type").and_then(|t| t.as_u64()).unwrap_or(2);
                    if ty == 3 {
                        state.index.lock().unwrap().remove(uri);
                        continue;
                    }
                    let text = state
                        .docs
                        .lock()
                        .unwrap()
                        .get(uri)
                        .map(|d| d.text.clone())
                        .or_else(|| uri_to_path(uri).and_then(|p| std::fs::read_to_string(p).ok()));
                    if let Some(text) = text {
                        state.index.lock().unwrap().upsert(uri, text.clone());
                        let generation = state
                            .docs
                            .lock()
                            .unwrap()
                            .get(uri)
                            .map(|d| d.generation)
                            .unwrap_or(0);
                        let _ = state.diag_tx.send(CompileJob {
                            uri: uri.to_string(),
                            text,
                            generation,
                        });
                    }
                }
            }
            None
        }
        "$/cancelRequest" => {
            if let Some(cid) = params.get("id") {
                let mut set = state.cancelled.lock().unwrap();
                if set.len() > 1024 {
                    set.clear();
                }
                set.insert(id_key(cid));
            }
            None
        }
        "workspace/didChangeConfiguration" => {
            apply_config(state, &params);
            None
        }
        "textDocument/semanticTokens/full" => {
            let (_, text) = doc_of(state, &params);
            let tokens = analyzer::semantic_tokens(&text);
            Some(response(&req_id, encode_semantic_tokens(&tokens, None)))
        }
        "textDocument/semanticTokens/range" => {
            let (_, text) = doc_of(state, &params);
            let lo = params.get("range").and_then(|r| r.get("start")).and_then(|s| s.get("line")).and_then(|v| v.as_u64()).unwrap_or(0) as u32;
            let hi = params.get("range").and_then(|r| r.get("end")).and_then(|s| s.get("line")).and_then(|v| v.as_u64()).unwrap_or(u64::MAX) as u32;
            let tokens = analyzer::semantic_tokens(&text);
            Some(response(&req_id, encode_semantic_tokens(&tokens, Some((lo, hi)))))
        }
        "callHierarchy/prepareCallHierarchy" => {
            let (uri, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let snap = snapshot_cached(state);
            let result = analyzer::call_hierarchy_prepare(&text, &uri, line, ch, &snap);
            Some(response(&req_id, json!(result)))
        }
        "callHierarchy/incomingCalls" => {
            let item = params.get("item").cloned().unwrap_or(Value::Null);
            let name = item["name"].as_str().unwrap_or("").to_string();
            let snap = snapshot_cached(state);
            let result = analyzer::call_hierarchy_incoming(&name, &snap);
            Some(response(&req_id, json!(result)))
        }
        "callHierarchy/outgoingCalls" => {
            let item = params.get("item").cloned().unwrap_or(Value::Null);
            let snap = snapshot_cached(state);
            let result = analyzer::call_hierarchy_outgoing(&item, &snap);
            Some(response(&req_id, json!(result)))
        }
        "typeHierarchy/prepareTypeHierarchy" => {
            let (uri, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let snap = snapshot_cached(state);
            let result = analyzer::type_hierarchy_prepare(&text, &uri, line, ch, &snap);
            Some(response(&req_id, json!(result)))
        }
        "typeHierarchy/supertypes" => {
            let item = params.get("item").cloned().unwrap_or(Value::Null);
            let snap = snapshot_cached(state);
            let result = analyzer::type_hierarchy_supertypes(&item, &snap);
            Some(response(&req_id, json!(result)))
        }
        "typeHierarchy/subtypes" => {
            let item = params.get("item").cloned().unwrap_or(Value::Null);
            let snap = snapshot_cached(state);
            let result = analyzer::type_hierarchy_subtypes(&item, &snap);
            Some(response(&req_id, json!(result)))
        }
        "textDocument/prepareRename" => {
            let (_, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let result = match analyzer::rename_scope(&text, line, ch) {
                Some(_) => match analyzer::word_at(&text, line, ch) {
                    Some((_, s, e)) => {
                        let lt = text.lines().nth(line).unwrap_or("");
                        json!({"start": {"line": line, "character": analyzer::utf16_col(lt, s)}, "end": {"line": line, "character": analyzer::utf16_col(lt, e)}})
                    }
                    None => Value::Null,
                },
                None => Value::Null,
            };
            Some(response(&req_id, result))
        }
        "textDocument/linkedEditingRange" => {
            let (_, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let result = analyzer::linked_editing_ranges(&text, line, ch).unwrap_or(Value::Null);
            Some(response(&req_id, result))
        }
        "textDocument/rangeFormatting" => {
            let (_, text) = doc_of(state, &params);
            spawn_format_response(state, req_id.clone(), "range", text, params.clone());
            None
        }
        "textDocument/onTypeFormatting" => {
            let (_, text) = doc_of(state, &params);
            spawn_format_response(state, req_id.clone(), "onType", text, params.clone());
            None
        }
        "textDocument/inlineCompletion" => {
            let (_, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let result = analyzer::inline_completions(&text, line, ch).unwrap_or(Value::Null);
            Some(response(&req_id, result))
        }
        "notebookDocument/didOpen" => {
            if let Some(cells) = params.get("notebookDocument").and_then(|n| n.get("cells")).and_then(|c| c.as_array()) {
                for cell in cells {
                    let doc = cell.get("document");
                    if let (Some(uri), Some(text)) = (
                        doc.and_then(|d| d.get("uri")).and_then(|u| u.as_str()),
                        doc.and_then(|d| d.get("text")).and_then(|t| t.as_str()),
                    ) {
                        store(state, uri, text.to_string());
                        schedule(state, uri);
                    }
                }
            }
            None
        }
        "notebookDocument/didChange" => {
            let text_changes = params
                .get("change")
                .and_then(|c| c.get("cells"))
                .and_then(|c| c.get("textContent"))
                .and_then(|c| c.as_array())
                .cloned()
                .unwrap_or_default();
            for change in &text_changes {
                if let Some(doc) = change.get("document") {
                    if let (Some(uri), Some(text)) = (
                        doc.get("uri").and_then(|u| u.as_str()),
                        doc.get("text").and_then(|t| t.as_str()),
                    ) {
                        store(state, uri, text.to_string());
                        schedule(state, uri);
                    }
                }
            }
            let structure_open = params
                .get("change")
                .and_then(|c| c.get("cells"))
                .and_then(|c| c.get("structure"))
                .and_then(|c| c.get("didOpen"))
                .and_then(|c| c.as_array())
                .cloned()
                .unwrap_or_default();
            for cell in &structure_open {
                if let Some(doc) = cell.get("document") {
                    if let (Some(uri), Some(text)) = (
                        doc.get("uri").and_then(|u| u.as_str()),
                        doc.get("text").and_then(|t| t.as_str()),
                    ) {
                        store(state, uri, text.to_string());
                        schedule(state, uri);
                    }
                }
            }
            None
        }
        "notebookDocument/didClose" => {
            if let Some(cells) = params.get("notebookDocument").and_then(|n| n.get("cells")).and_then(|c| c.as_array()) {
                for cell in cells {
                    if let Some(uri) = cell.get("document").and_then(|d| d.get("uri")).and_then(|u| u.as_str()) {
                        state.docs.lock().unwrap().remove(uri);
                        state.index.lock().unwrap().remove(uri);
                    }
                }
            }
            None
        }
        "notebookDocument/didSave" => None,
        "workspace/executeCommand" => {
            let command = params.get("command").and_then(|c| c.as_str()).unwrap_or("");
            if command == "flint.exportLsifToFile" {
                let out_path = params
                    .get("arguments")
                    .and_then(|a| a.as_array())
                    .and_then(|a| a.first())
                    .and_then(|v| v.as_str())
                    .map(|s| s.to_string());
                let lsif = build_lsif(state);
                match out_path {
                    Some(p) => match std::fs::write(&p, &lsif) {
                        Ok(()) => Some(response(&req_id, json!({"path": p, "bytes": lsif.len()}))),
                        Err(e) => Some(error_response(&req_id, -32603, &format!("cannot write LSIF export: {e}"))),
                    },
                    None => Some(response(&req_id, json!(lsif))),
                }
            } else {
                Some(error_response(
                    &req_id,
                    codes::METHOD_NOT_FOUND,
                    &format!("unknown command: {command}"),
                ))
            }
        }
        "shutdown" => Some(response(&req_id, Value::Null)),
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
                match uri_to_path(&uri).and_then(|p| std::fs::read_to_string(p).ok()) {
                    Some(disk_text) => state.index.lock().unwrap().upsert(&uri, disk_text),
                    None => state.index.lock().unwrap().remove(&uri),
                }
            }
            None
        }
        "textDocument/completion" => {
            let (uri, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let extra = state.index.lock().unwrap().all_decls();
            let mut items = analyzer::completion_items_with(&text, line, ch, &extra);
            if analyzer::completion_context(&text, line, ch) == analyzer::CompletionCtx::Import {
                items.extend(local_module_items(state, &uri));
            } else {
                attach_auto_imports(state, &uri, &text, &mut items);
            }
            Some(response(
                &req_id,
                json!({"isIncomplete": false, "items": items}),
            ))
        }
        "textDocument/hover" => {
            let (_, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let result = analyzer::hover_for(&text, line, ch)
                .or_else(|| {
                    let extra = state.index.lock().unwrap().all_decls();
                    analyzer::hover_for_index(&text, line, ch, &extra)
                })
                .unwrap_or(Value::Null);
            Some(response(&req_id, result))
        }
        "textDocument/definition" => {
            let (uri, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let snap = snapshot_cached(state);
            let result = analyzer::definition_locations(&text, &uri, line, ch, &snap);
            Some(response(&req_id, json!(result)))
        }
        "textDocument/typeDefinition" => {
            let (uri, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let snap = snapshot_cached(state);
            let result = analyzer::type_definition_locations(&text, &uri, line, ch, &snap);
            Some(response(&req_id, json!(result)))
        }
        "textDocument/implementation" => {
            let (uri, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let _ = uri;
            let snap = snapshot_cached(state);
            let result = analyzer::implementation_locations(&text, line, ch, &snap);
            Some(response(&req_id, json!(result)))
        }
        "textDocument/references" => {
            let (_uri, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let snap = snapshot_cached(state);
            let result = match analyzer::word_at(&text, line, ch) {
                Some((name, _, _)) => analyzer::references_locations(&snap, &name),
                None => Vec::new(),
            };
            Some(response(&req_id, json!(result)))
        }
        "textDocument/signatureHelp" => {
            let (_, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            let extra = state.index.lock().unwrap().all_decls();
            let result = analyzer::signature_help_with(&text, line, ch, &extra).unwrap_or(Value::Null);
            Some(response(&req_id, result))
        }
        "textDocument/documentHighlight" => {
            let (_, text) = doc_of(state, &params);
            let (line, ch) = position(&params);
            Some(response(
                &req_id,
                json!(analyzer::document_highlight(&text, line, ch)),
            ))
        }
        "textDocument/foldingRange" => {
            let (_, text) = doc_of(state, &params);
            Some(response(
                &req_id,
                json!(analyzer::folding_ranges(&text)),
            ))
        }
        "workspace/symbol" => {
            if state.cancelled.lock().unwrap().contains(&id_key(&req_id)) {
                Some(error_response(&req_id, -32800, "request cancelled"))
            } else {
                let query = params.get("query").and_then(|q| q.as_str()).unwrap_or("");
                Some(response(
                    &req_id,
                    json!(workspace_symbols(state, query)),
                ))
            }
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
            Some(response(&req_id, json!(lenses)))
        }
        "textDocument/formatting" => {
            let (_, text) = doc_of(state, &params);
            spawn_format_response(state, req_id.clone(), "whole", text, params.clone());
            None
        }
        "textDocument/codeAction" => {
            let (uri, text) = doc_of(state, &params);
            let diags = params
                .get("context")
                .and_then(|c| c.get("diagnostics"))
                .and_then(|d| d.as_array())
                .cloned()
                .unwrap_or_default();
            let only: Vec<String> = params
                .get("context")
                .and_then(|c| c.get("only"))
                .and_then(|o| o.as_array())
                .map(|a| a.iter().filter_map(|v| v.as_str().map(|s| s.to_string())).collect())
                .unwrap_or_default();
            let snap = snapshot_cached(state);
            let range = params.get("range").cloned().unwrap_or(Value::Null);
            Some(response(
                &req_id,
                json!(code_actions_for(&uri, &text, &diags, &snap, &only, &range)),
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
                    &req_id,
                    -32602,
                    &format!("invalid new name '{new_name}'"),
                ))
            } else {
                match analyzer::rename_scope(&text, line, ch) {
                    Some((name, scope)) => {
                        ensure_index(state);
                        let snap = snapshot_cached(state);
                        let mut changes = serde_json::Map::new();
                        if scope.is_some() {
                            // Local/parameter: rename only inside its function.
                            let edits = analyzer::rename_edits_scoped(&text, &uri, &name, new_name, scope);
                            if !edits.is_empty() {
                                changes.insert(uri.clone(), json!(edits));
                            }
                        } else {
                            for (furi, ftext, _) in snap.iter() {
                                let edits = analyzer::rename_edits(ftext, furi, &name, new_name);
                                if !edits.is_empty() {
                                    changes.insert(furi.clone(), json!(edits));
                                }
                            }
                            if !changes.contains_key(&uri) {
                                let edits = analyzer::rename_edits(&text, &uri, &name, new_name);
                                if !edits.is_empty() {
                                    changes.insert(uri.clone(), json!(edits));
                                }
                            }
                        }
                        Some(response(&req_id, json!({"changes": changes})))
                    }
                    None => Some(error_response(
                        &req_id,
                        -32602,
                        "no renameable symbol at position",
                    )),
                }
            }
        }
        "textDocument/inlayHint" => {
            let (_, text) = doc_of(state, &params);
            let extra = state.index.lock().unwrap().all_decls();
            let mut hints = analyzer::inlay_hints_with(&text, &extra);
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
            Some(response(&req_id, json!(hints)))
        }        "textDocument/documentSymbol" => {
            let (uri, text) = doc_of(state, &params);
            Some(response(
                &req_id,
                json!(analyzer::document_symbols(&text, &uri)),
            ))
        }
        // Unknown method: answer per spec so the client shows an error instead
        // of waiting forever. This is also what the gate asserts.
        _ => {
            if is_request {
                Some(error_response(
                    &req_id,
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
fn code_actions_for(
    uri: &str,
    text: &str,
    diags: &[Value],
    snap: &[(String, String, Vec<analyzer::Decl>)],
    only: &[String],
    range: &Value,
) -> Vec<Value> {
    fn wants(only: &[String], kind: &str) -> bool {
        only.is_empty()
            || only
                .iter()
                .any(|o| o == kind || kind.starts_with(&format!("{o}.")) || o == "source" && kind.starts_with("source."))
    }
    let mut actions = Vec::new();
    let lines: Vec<&str> = text.lines().collect();
    for diag in diags {
        let code = diag
            .get("code")
            .map(|c| match c.as_str() {
                Some(s) => s.to_string(),
                None => c.to_string(),
            })
            .unwrap_or_default();
        let Some(start) = diag.get("range").and_then(|r| r.get("start")) else {
            continue;
        };
        let line = start.get("line").and_then(|v| v.as_u64()).unwrap_or(0) as usize;
        let ch = start.get("character").and_then(|v| v.as_u64()).unwrap_or(0) as usize;
        let word = analyzer::word_at(text, line, ch);
        // 1) Unused-variable warning: underscore prefix (compiler-documented).
        // Needs only the diagnostic itself, not the buffer word.
        if (code == "W0001" || code == "W0002") && wants(only, "quickfix") {
            let message = diag.get("message").and_then(|m| m.as_str()).unwrap_or("");
            let quoted = message
                .find('\'')
                .and_then(|q1| message[q1 + 1..].find('\'').map(|q2| &message[q1 + 1..q1 + 1 + q2]));
            if let Some(qname) = quoted {
                if !qname.is_empty() && !qname.starts_with('_') {
                    let end_ch = diag
                        .get("range")
                        .and_then(|r| r.get("end"))
                        .and_then(|en| en.get("character"))
                        .and_then(|v| v.as_u64())
                        .map(|v| v as usize)
                        .unwrap_or(ch + qname.len());
                    actions.push(json!({
                        "title": format!("Rename '{qname}' to '_{qname}' (silence unused-variable warning)"),
                        "kind": "quickfix",
                        "diagnostics": [diag],
                        "edit": {"changes": {uri: [{
                            "range": {"start": {"line": line, "character": ch}, "end": {"line": line, "character": end_ch}},
                            "newText": format!("_{qname}")
                        }]}}
                    }));
                }
            }
            continue;
        }
        let Some((name, _ns, ne)) = word else {
            continue;
        };
        if !wants(only, "quickfix") {
            continue;
        }
        // 2) Add import for a name the workspace index knows (other file).
        let already_imported = analyzer::imports_of(text).iter().any(|imp| {
            let suffix = format!("/{}.fl", imp.replace('.', "/"));
            snap.iter().any(|(furi, _, decls)| {
                furi.ends_with(&suffix)
                    && decls.iter().any(|d| d.name == name && d.kind != analyzer::DeclKind::Local)
            })
        });
        if !already_imported {
            if let Some((furi, _)) = snap.iter().find_map(|(furi, _, decls)| {
                if furi == uri {
                    return None;
                }
                decls
                    .iter()
                    .find(|d| d.name == name && d.kind != analyzer::DeclKind::Local)
                    .map(|_| (furi.clone(), ()))
            }) {
                if let Some(module) = module_name_for_uri(uri, &furi) {
                    actions.push(json!({
                        "title": format!("Add import \"{module}\" for '{name}'"),
                        "kind": "quickfix",
                        "diagnostics": [diag],
                        "edit": {"changes": {uri: [{
                            "range": {"start": {"line": 0, "character": 0}, "end": {"line": 0, "character": 0}},
                            "newText": format!("import \"{module}\"\n")
                        }]}}
                    }));
                    continue;
                }
            }
        }
        // 3) Generate a stub for an undefined called function.
        let lt = lines.get(line).copied().unwrap_or("");
        let rest = lt.get(ne..).unwrap_or("").trim_start();
        if !rest.starts_with('(') {
            continue;
        }
        let declared = analyzer::declarations(text)
            .iter()
            .any(|d| d.name == name && d.kind == analyzer::DeclKind::Function)
            || crate::builtins::builtin_signature(&name).is_some()
            || crate::builtins::BUILTINS.contains(&name.as_str());
        if declared {
            continue;
        }
        let open = lt.len() - rest.len();
        let mut depth = 0i32;
        let mut close = lt.len();
        for (i, c) in lt[open..].char_indices() {
            match c {
                '(' => depth += 1,
                ')' => {
                    depth -= 1;
                    if depth == 0 {
                        close = open + i;
                        break;
                    }
                }
                _ => {}
            }
        }
        let inner = if open + 1 <= close { &lt[open + 1..close] } else { "" };
        let nargs = if inner.trim().is_empty() {
            0
        } else {
            let mut d = 0i32;
            let mut n = 1usize;
            for c in inner.chars() {
                match c {
                    '(' | '[' | '{' => d += 1,
                    ')' | ']' | '}' => d -= 1,
                    ',' if d == 0 => n += 1,
                    _ => {}
                }
            }
            n
        };
        let params: Vec<String> = (0..nargs).map(|i| format!("a{i}: i64")).collect();
        let (el, ec) = position_end_of_text(text);
        actions.push(json!({
            "title": format!("Generate function stub '{name}' (returns i64 — adjust me)"),
            "kind": "quickfix",
            "diagnostics": [diag],
            "edit": {"changes": {uri: [{
                "range": {"start": {"line": el, "character": ec}, "end": {"line": el, "character": ec}},
                "newText": format!("\nfn {name}({}) -> i64 {{\n    0\n}}\n", params.join(", "))
            }]}}
        }));
    }
    // 4) Organize imports: sort the import block alphabetically.
    if wants(only, "source.organizeImports") {
        let mut entries: Vec<(usize, String)> = Vec::new();
        for (i, raw) in text.lines().enumerate() {
            let line = raw.trim_start();
            if let Some(rest) = line.strip_prefix("import \"") {
                if let Some(end) = rest.find('"') {
                    entries.push((i, rest[..end].to_string()));
                }
            }
        }
        if entries.len() >= 2 {
            let mut sorted: Vec<String> = entries.iter().map(|(_, s)| s.clone()).collect();
            sorted.sort();
            if sorted != entries.iter().map(|(_, s)| s.clone()).collect::<Vec<_>>() {
                let edits: Vec<Value> = entries
                    .iter()
                    .zip(sorted.iter())
                    .map(|((ln, _), imp)| {
                        let raw = text.lines().nth(*ln).unwrap_or("");
                        json!({
                            "range": {"start": {"line": ln, "character": 0}, "end": {"line": ln, "character": analyzer::utf16_col(raw, raw.len())}},
                            "newText": format!("import \"{imp}\"")
                        })
                    })
                    .collect();
                actions.push(json!({
                    "title": "Organize imports",
                    "kind": "source.organizeImports",
                    "edit": {"changes": {uri: edits}}
                }));
            }
        }
    }
    // 5) Extract variable: single-line selection -> let above the line.
    if wants(only, "refactor.extract") {
        let sl = range.get("start").and_then(|s| s.get("line")).and_then(|v| v.as_u64()).unwrap_or(0) as usize;
        let sc = range.get("start").and_then(|s| s.get("character")).and_then(|v| v.as_u64()).unwrap_or(0) as usize;
        let el = range.get("end").and_then(|s| s.get("line")).and_then(|v| v.as_u64()).unwrap_or(0) as usize;
        let ec = range.get("end").and_then(|s| s.get("character")).and_then(|v| v.as_u64()).unwrap_or(0) as usize;
        if sl == el {
            if let (Some(lt), Some((sb, _)), Some((eb, _))) = (
                lines.get(sl),
                analyzer::split_position(text, sl, sc),
                analyzer::split_position(text, el, ec),
            ) {
                let sel = lt.get(sb..eb).unwrap_or("").trim();
                let trimmed_line = lt.trim_start();
                let bad_start = ["let ", "mut ", "var ", "fn ", "import", "return"]
                    .iter()
                    .any(|p| trimmed_line.starts_with(p));
                if !sel.is_empty() && !sel.contains(';') && !sel.contains('{') && !bad_start {
                    let mut cand = "extracted".to_string();
                    let mut n = 0usize;
                    while !analyzer::references(text, &cand).is_empty() {
                        n += 1;
                        cand = format!("extracted{n}");
                    }
                    let indent: String = lt.chars().take_while(|c| *c == ' ' || *c == '\t').collect();
                    actions.push(json!({
                        "title": format!("Extract variable '{cand}'"),
                        "kind": "refactor.extract",
                        "edit": {"changes": {uri: [
                            {"range": {"start": {"line": sl, "character": 0}, "end": {"line": sl, "character": 0}},
                             "newText": format!("{indent}let {cand} = {sel};\n")},
                            {"range": {"start": {"line": sl, "character": sc}, "end": {"line": sl, "character": ec}},
                             "newText": cand}
                        ]}}
                    }));
                }
            }
        }
    }
    actions
}

/// Workspace-wide symbol search over the workspace's `.fl` files (open
/// buffers win over disk text). Bounded: 500 files scanned, 200 results.
fn workspace_symbols(state: &ServerState, query: &str) -> Vec<Value> {
    // Index-backed: no per-request disk walk, no silent 500-file/200-hit caps.
    ensure_index(state);
    let snap = snapshot_cached(state);
    analyzer::workspace_symbol_locations(&snap, query)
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
        // Bounded, symlink-safe walk: visited canonical dirs (a symlink
        // cycle can never spin forever) and hard caps so opening a huge
        // tree (even $HOME) cannot wedge the server at initialize.
        const MAX_FILES: usize = 10000;
        const MAX_DIRS: usize = 20000;
        let mut files: Vec<PathBuf> = Vec::new();
        let mut visited: std::collections::HashSet<PathBuf> = std::collections::HashSet::new();
        let mut stack = vec![root];
        while let Some(dir) = stack.pop() {
            if files.len() >= MAX_FILES || visited.len() >= MAX_DIRS {
                break;
            }
            let canon = std::fs::canonicalize(&dir).unwrap_or_else(|_| dir.clone());
            if !visited.insert(canon) {
                continue;
            }
            let entries = match std::fs::read_dir(&dir) {
                Ok(e) => e,
                Err(_) => continue,
            };
            for ent in entries.flatten() {
                let Ok(ft) = ent.file_type() else {
                    continue;
                };
                let p = ent.path();
                if ft.is_dir() {
                    let name = ent.file_name().to_string_lossy().to_string();
                    if !matches!(name.as_str(), ".git" | "target" | "node_modules" | ".flint" | ".cache" | ".idea") {
                        stack.push(p);
                    }
                } else if ft.is_file() && p.extension().map(|e| e == "fl").unwrap_or(false) {
                    files.push(p);
                    if files.len() >= MAX_FILES {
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
    let index_text = text.clone();
    state
        .docs
        .lock()
        .unwrap()
        .insert(uri.to_string(), Doc { text, generation });
    state.index.lock().unwrap().upsert(uri, index_text);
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
        // Drain every queued job keeping the newest per URI — a burst
        // across many files must not collapse to a single compile.
        let mut pending: std::collections::HashMap<String, CompileJob> =
            std::collections::HashMap::new();
        pending.insert(job.uri.clone(), job);
        while let Ok(next) = rx.try_recv() {
            let slot = pending
                .entry(next.uri.clone())
                .or_insert_with(|| CompileJob {
                    uri: next.uri.clone(),
                    text: String::new(),
                    generation: 0,
                });
            if next.generation >= slot.generation {
                *slot = next;
            }
        }
        let mut jobs: Vec<CompileJob> = pending.into_values().collect();
        jobs.sort_by(|a, b| a.uri.cmp(&b.uri));
        let mut write_failed = false;
        for job in jobs {
            // Stale only if the doc is open with a newer generation; jobs
            // for unopened workspace files (generation 0) always run.
            let current = state
                .docs
                .lock()
                .unwrap()
                .get(&job.uri)
                .map(|d| d.generation);
            if let Some(cur) = current {
                if cur != job.generation {
                    continue;
                }
            }
            let flintc = state.flintc.lock().unwrap().clone();
            let diags = match std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                diagnostics::check(flintc.as_deref(), &job.text)
            })) {
                Ok(d) => d,
                Err(_) => {
                    log("diagnostics check panicked; recovered");
                    vec![diagnostics::Diag {
                        line: 0,
                        character: 0,
                        end_character: 1,
                        message: "internal diagnostics error".to_string(),
                        code: String::new(),
                        severity: 1,
                        related: Vec::new(),
                    }]
                }
            };
            let payload: Vec<Value> = diags.iter().map(|d| d.to_json(&job.uri)).collect();
            let msg = notification(
                "textDocument/publishDiagnostics",
                json!({"uri": job.uri, "diagnostics": payload}),
            );
            let mut out = stdout.lock();
            if write_message(&mut out, &msg).is_err() {
                write_failed = true;
                break;
            }
        }
        if write_failed {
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

fn id_key(id: &Value) -> String {
    serde_json::to_string(id).unwrap_or_default()
}

/// Build the workspace index on first use (lazy): features that need
/// cross-file data call this instead of walking the disk per request.
fn ensure_index(state: &ServerState) {
    if !state.index.lock().unwrap().files.is_empty() {
        return;
    }
    let files = collect_workspace_files(state);
    let mut idx = state.index.lock().unwrap();
    for (u, t) in &files {
        idx.upsert(u, t.clone());
    }
}

/// Flint module name for a file, relative to the importing file's
/// directory ("helper", "sub.util", or "std.json" for stdlib modules).
/// None when the file is not reachable that way (no import offered).
fn module_name_for_uri(cur_uri: &str, furi: &str) -> Option<String> {
    let target = uri_to_path(furi)?;
    let file_name = target.file_name()?.to_str()?;
    let stem = file_name.strip_suffix(".fl")?;
    let valid = |s: &str| {
        !s.is_empty() && s.chars().all(|c| c.is_ascii_alphanumeric() || c == '_')
    };
    let comps: Vec<String> = target
        .components()
        .map(|c| c.as_os_str().to_string_lossy().to_string())
        .collect();
    if let Some(pos) = comps.iter().rposition(|c| c == "std") {
        if pos + 1 == comps.len() - 1 && valid(stem) {
            return Some(format!("std.{stem}"));
        }
    }
    let cur_dir = uri_to_path(cur_uri)?.parent()?.to_path_buf();
    let rel = target.strip_prefix(&cur_dir).ok()?;
    let parts: Vec<String> = rel
        .components()
        .map(|c| c.as_os_str().to_string_lossy().to_string())
        .collect();
    let mut names: Vec<String> = Vec::new();
    for part in parts.iter().take(parts.len().saturating_sub(1)) {
        if !valid(part) {
            return None;
        }
        names.push(part.clone());
    }
    if !valid(stem) {
        return None;
    }
    names.push(stem.to_string());
    Some(names.join("."))
}

/// Auto-import: for workspace symbols from other files, accepting the
/// completion inserts the import line at the top of the document.
fn attach_auto_imports(state: &ServerState, cur_uri: &str, text: &str, items: &mut [Value]) {
    let imports = analyzer::imports_of(text);
    let snap = snapshot_cached(state);
    for (furi, _ftext, decls) in snap.iter() {
        if furi == cur_uri {
            continue;
        }
        let Some(module) = module_name_for_uri(cur_uri, furi) else {
            continue;
        };
        if imports.iter().any(|i| i == &module) {
            continue;
        }
        let edit = json!([{
            "range": {"start": {"line": 0, "character": 0}, "end": {"line": 0, "character": 0}},
            "newText": format!("import \"{module}\"\n")
        }]);
        for d in decls {
            if d.kind == analyzer::DeclKind::Local {
                continue;
            }
            for item in items.iter_mut() {
                if item["label"].as_str() == Some(d.name.as_str())
                    && item.get("additionalTextEdits").is_none()
                {
                    item["additionalTextEdits"] = edit.clone();
                    break;
                }
            }
        }
    }
}

/// workspace/didChangeConfiguration: apply settings without a restart.
fn apply_config(state: &ServerState, params: &Value) {
    let settings = params.get("settings").cloned().unwrap_or(Value::Null);
    let nested = settings.get("flint").cloned().unwrap_or(Value::Null);
    let get_str = |keys: &[&str]| -> Option<String> {
        for k in keys {
            if let Some(s) = nested.get(k).and_then(|v| v.as_str()) {
                return Some(s.to_string());
            }
            if let Some(s) = settings.get(k).and_then(|v| v.as_str()) {
                return Some(s.to_string());
            }
        }
        None
    };
    if let Some(p) = get_str(&["flintcPath", "flint.run.flintcPath"]) {
        if !p.is_empty() {
            let expanded = match state.root_path.lock().unwrap().clone() {
                Some(root) => p.replace("${workspaceFolder}", &root.to_string_lossy()),
                None => p,
            };
            *state.flintc.lock().unwrap() = resolve_compiler(&expanded);
            let uris: Vec<String> = state.docs.lock().unwrap().keys().cloned().collect();
            for u in &uris {
                schedule(state, u);
            }
        }
    }
    if let Some(on) = nested
        .get("enableFormatting")
        .and_then(|v| v.as_bool())
        .or_else(|| settings.get("enableFormatting").and_then(|v| v.as_bool()))
    {
        *state.formatting_enabled.lock().unwrap() = on;
    }
}

fn whole_doc_format_edits(text: &str, formatted: Option<&str>) -> Value {
    match formatted {
        Some(out) if out != text => {
            let (end_line, end_ch) = position_end_of_text(text);
            json!([{
                "range": {
                    "start": {"line": 0, "character": 0},
                    "end": {"line": end_line, "character": end_ch}
                },
                "newText": out
            }])
        }
        _ => json!([]),
    }
}

fn range_format_edits(text: &str, params: &Value, formatted: Option<&str>) -> Value {
    let Some(out) = formatted else {
        return json!([]);
    };
    if out == text {
        return json!([]);
    }
    let range = params.get("range").cloned().unwrap_or(Value::Null);
    let lo = range.get("start").and_then(|s| s.get("line")).and_then(|v| v.as_u64()).unwrap_or(0) as usize;
    let hi = range.get("end").and_then(|s| s.get("line")).and_then(|v| v.as_u64()).unwrap_or(0) as usize;
    let fmt_lines: Vec<&str> = out.lines().collect();
    if fmt_lines.len() == text.lines().count() && lo <= hi && hi < fmt_lines.len() {
        return json!([{"range": range, "newText": fmt_lines[lo..=hi].join("\n")}]);
    }
    whole_doc_format_edits(text, Some(out))
}

fn ontype_format_edits(text: &str, params: &Value, formatted: Option<&str>) -> Value {
    let Some(out) = formatted else {
        return json!([]);
    };
    if out == text {
        return json!([]);
    }
    let line = params
        .get("position")
        .and_then(|p| p.get("line"))
        .and_then(|v| v.as_u64())
        .unwrap_or(0) as usize;
    let orig_lines: Vec<&str> = text.lines().collect();
    let fmt_lines: Vec<&str> = out.lines().collect();
    if fmt_lines.len() != orig_lines.len() || line >= orig_lines.len() {
        return json!([]);
    }
    if fmt_lines[line] == orig_lines[line] {
        return json!([]);
    }
    json!([{
        "range": {"start": {"line": line, "character": 0}, "end": {"line": line, "character": analyzer::utf16_col(orig_lines[line], orig_lines[line].len())}},
        "newText": fmt_lines[line]
    }])
}

/// Formatting runs on its own thread and writes its response when done,
/// so a slow formatter subprocess never blocks other requests. A
/// cancelled request id suppresses the late reply.
fn spawn_format_response(state: &ServerState, id: Value, mode: &str, text: String, params: Value) {
    let flintc = state.flintc.lock().unwrap().clone();
    let enabled = *state.formatting_enabled.lock().unwrap();
    let cancelled = state.cancelled.clone();
    let mode = mode.to_string();
    thread::spawn(move || {
        if cancelled.lock().unwrap().contains(&id_key(&id)) {
            return;
        }
        let result = if !enabled {
            json!([])
        } else {
            let formatted = diagnostics::format_with_flint_fmt(flintc.as_deref(), &text);
            match mode.as_str() {
                "range" => range_format_edits(&text, &params, formatted.as_deref()),
                "onType" => ontype_format_edits(&text, &params, formatted.as_deref()),
                _ => whole_doc_format_edits(&text, formatted.as_deref()),
            }
        };
        let msg = response(&id, result);
        let mut out = io::stdout();
        let _ = write_message(&mut out, &msg);
    });
}

fn encode_semantic_tokens(
    tokens: &[(u32, u32, u32, u32, u32)],
    range: Option<(u32, u32)>,
) -> Value {
    let mut data: Vec<u32> = Vec::new();
    let mut prev_line = 0u32;
    let mut prev_col = 0u32;
    for &(line, col, len, ty, mods) in tokens {
        if let Some((lo, hi)) = range {
            if line < lo || line > hi {
                continue;
            }
        }
        let dl = line - prev_line;
        let dc = if dl == 0 { col - prev_col } else { col };
        data.extend([dl, dc, len, ty, mods]);
        prev_line = line;
        prev_col = col;
    }
    json!({"data": data})
}

/// SHA-256 (FIPS 180-4) with constants derived from the fractional parts
/// of sqrt/cbrt of the first primes — no external crate needed, and the
/// unit test pins the standard "" and "abc" vectors.
fn sha256_hex(data: &[u8]) -> String {
    fn primes(n: usize) -> Vec<u64> {
        let mut out = Vec::new();
        let mut c = 2u64;
        while out.len() < n {
            if out.iter().all(|&p| c % p != 0) {
                out.push(c);
            }
            c += 1;
        }
        out
    }
    fn frac32(x: f64) -> u32 {
        ((x - x.floor()) * 4294967296.0) as u32 // truncate: first 32 fraction bits
    }
    let ps = primes(64);
    let mut h: Vec<u32> = (0..8).map(|i| frac32((ps[i] as f64).sqrt())).collect();
    let k: Vec<u32> = ps.iter().map(|&p| frac32((p as f64).cbrt())).collect();
    let bitlen = (data.len() as u64) * 8;
    let mut msg = data.to_vec();
    msg.push(0x80);
    while msg.len() % 64 != 56 {
        msg.push(0);
    }
    msg.extend_from_slice(&bitlen.to_be_bytes());
    for chunk in msg.chunks(64) {
        let mut w = [0u32; 64];
        for i in 0..16 {
            w[i] = u32::from_be_bytes([chunk[i * 4], chunk[i * 4 + 1], chunk[i * 4 + 2], chunk[i * 4 + 3]]);
        }
        for i in 16..64 {
            let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
            let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16].wrapping_add(s0).wrapping_add(w[i - 7]).wrapping_add(s1);
        }
        let (mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut hh) =
            (h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]);
        for i in 0..64 {
            let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
            let ch = (e & f) ^ ((!e) & g);
            let t1 = hh.wrapping_add(s1).wrapping_add(ch).wrapping_add(k[i]).wrapping_add(w[i]);
            let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
            let maj = (a & b) ^ (a & c) ^ (b & c);
            let t2 = s0.wrapping_add(maj);
            hh = g;
            g = f;
            f = e;
            e = d.wrapping_add(t1);
            d = c;
            c = b;
            b = a;
            a = t1.wrapping_add(t2);
        }
        for (i, v) in [a, b, c, d, e, f, g, hh].iter().enumerate() {
            h[i] = h[i].wrapping_add(*v);
        }
    }
    h.iter().map(|v| format!("{v:08x}")).collect()
}

/// LSIF 0.6 subset export of the workspace index: metaData, project,
/// documents (with sha256), and per-declaration ranges carrying hover
/// results and definition monikers. References are not exported.
fn build_lsif(state: &ServerState) -> String {
    ensure_index(state);
    let snap = snapshot_cached(state);
    let root_uri = state
        .root_path
        .lock()
        .unwrap()
        .as_ref()
        .map(|p| format!("file://{}", p.display()))
        .unwrap_or_default();
    let mut out: Vec<String> = Vec::new();
    let mut next = 1u64;
    let nid = |next: &mut u64| {
        let s = next.to_string();
        *next += 1;
        s
    };
    let meta = nid(&mut next);
    out.push(
        json!({
            "id": meta, "type": "metaData", "version": "0.6.0",
            "projectRoot": root_uri, "positionEncoding": "utf16",
            "toolInfo": {"name": "flint-lsp", "version": env!("CARGO_PKG_VERSION")}
        })
        .to_string(),
    );
    let proj = nid(&mut next);
    out.push(json!({"id": proj, "type": "project", "kind": "contents"}).to_string());
    let mut doc_ids: Vec<String> = Vec::new();
    for (furi, ftext, decls) in snap.iter() {
        let doc_id = nid(&mut next);
        doc_ids.push(doc_id.clone());
        out.push(
            json!({
                "id": doc_id, "type": "document", "uri": furi,
                "sha256": sha256_hex(ftext.as_bytes()), "languageId": "flint"
            })
            .to_string(),
        );
        let lines: Vec<&str> = ftext.lines().collect();
        let mut range_ids: Vec<String> = Vec::new();
        for d in decls {
            let lt = lines.get(d.line).copied().unwrap_or("");
            let start = json!({"line": d.line, "character": analyzer::utf16_col(lt, d.name_byte_col)});
            let end = json!({"line": d.line, "character": analyzer::utf16_col(lt, d.name_byte_col + d.name.len())});
            // Hover result set + result.
            let rs_hover = nid(&mut next);
            out.push(json!({"id": rs_hover, "type": "resultSet"}).to_string());
            let hover_id = nid(&mut next);
            out.push(
                json!({
                    "id": hover_id, "type": "hoverResult", "resultSet": rs_hover,
                    "contents": {"kind": "markdown", "value": d.signature}
                })
                .to_string(),
            );
            let r_hover = nid(&mut next);
            out.push(
                json!({
                    "id": r_hover, "type": "range", "start": start, "end": end,
                    "tag": {"kind": "hover", "resultSet": rs_hover}
                })
                .to_string(),
            );
            range_ids.push(r_hover);
            // Definition moniker + range + definitions item.
            let moniker_id = nid(&mut next);
            out.push(
                json!({
                    "id": moniker_id, "type": "moniker", "scheme": "flint",
                    "identifier": d.name
                })
                .to_string(),
            );
            let rs_def = nid(&mut next);
            out.push(json!({"id": rs_def, "type": "resultSet"}).to_string());
            let r_def = nid(&mut next);
            out.push(
                json!({
                    "id": r_def, "type": "range", "start": start, "end": end,
                    "tag": {"kind": "definition", "moniker": moniker_id, "resultSet": rs_def}
                })
                .to_string(),
            );
            range_ids.push(r_def.clone());
            let item_id = nid(&mut next);
            out.push(
                json!({
                    "id": item_id, "type": "item", "property": "definitions",
                    "document": doc_id, "outsets": [r_def]
                })
                .to_string(),
            );
        }
        if !range_ids.is_empty() {
            let contains_id = nid(&mut next);
            out.push(
                json!({
                    "id": contains_id, "type": "item", "property": "contains",
                    "document": doc_id, "outsets": range_ids
                })
                .to_string(),
            );
        }
    }
    let contents_id = nid(&mut next);
    out.push(
        json!({
            "id": contents_id, "type": "item", "property": "contents",
            "outsets": doc_ids
        })
        .to_string(),
    );
    out.join("\n")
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
            flintc: Arc::new(Mutex::new(None)),
            next_generation: Arc::new(Mutex::new(0)),
            root_path: Arc::new(Mutex::new(None)),
            index: Arc::new(Mutex::new(WorkspaceIndex::default())),
            snapshot_cache: Arc::new(Mutex::new((0, Arc::new(Vec::new())))),
            formatting_enabled: Arc::new(Mutex::new(true)),
            outbox: Arc::new(Mutex::new(Vec::new())),
            cancelled: Arc::new(Mutex::new(std::collections::HashSet::new())),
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
        assert_eq!(caps["implementationProvider"], true);
        assert_eq!(caps["typeDefinitionProvider"], true);
        assert_eq!(caps["referencesProvider"], true);
        assert_eq!(caps["documentSymbolProvider"], true);
        assert_eq!(caps["signatureHelpProvider"]["triggerCharacters"][0], "(");
        assert_eq!(caps["documentHighlightProvider"], true);
        assert_eq!(caps["workspaceSymbolProvider"], true);
        assert_eq!(caps["documentFormattingProvider"], true);
        assert_eq!(caps["codeLensProvider"]["resolveProvider"], false);
        assert!(caps["codeActionProvider"]["codeActionKinds"].is_array());
        assert_eq!(caps["foldingRangeProvider"], true);
        assert_eq!(caps["renameProvider"]["prepareProvider"], true);
        assert_eq!(caps["linkedEditingRangeProvider"], true);
        assert_eq!(caps["documentRangeFormattingProvider"], true);
        assert_eq!(caps["callHierarchyProvider"], true);
        assert_eq!(caps["typeHierarchyProvider"], true);
        assert_eq!(caps["semanticTokensProvider"]["legend"]["tokenTypes"].as_array().unwrap().len(), 8);
        assert!(caps["inlineCompletionProvider"].is_object());
        // Regression: vscode-languageclient's notebook preInitialize iterates
        // notebookSelector; without it initialize dies with
        // "selector is not iterable" before any feature registers.
        assert_eq!(caps["notebookDocumentSync"]["save"], true);
        let nb_sel = caps["notebookDocumentSync"]["notebookSelector"].as_array().unwrap();
        assert_eq!(nb_sel.len(), 1);
        assert_eq!(nb_sel[0]["notebook"], "flint-notebook");
        assert_eq!(nb_sel[0]["cells"][0]["language"], "flint");
        // The server command id must differ from the client-registered VS Code
        // command "flint.exportLsif": vscode-languageclient registers every
        // advertised command as a VS Code command and throws
        // "command already exists" on collision, killing initialize.
        assert_eq!(caps["executeCommandProvider"]["commands"][0], "flint.exportLsifToFile");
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
    fn postfix_completion_replaces_the_receiver() {
        let state = test_state();
        let uri = "file:///postfix.fl";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: "fn main() {\n    xs.if\n}\n".into(),
                generation: 1,
            },
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":50,"method":"textDocument/completion","params":{
                "textDocument": {"uri": uri}, "position": {"line": 1, "character": 8}
            }}),
        )
        .unwrap();
        let items = reply["result"]["items"].as_array().unwrap();
        let item = items.iter().find(|i| i["label"] == "if").expect("postfix if item");
        assert_eq!(item["textEdit"]["range"]["start"]["character"], 4);
        assert_eq!(item["textEdit"]["range"]["end"]["character"], 8);
        assert!(item["textEdit"]["newText"].as_str().unwrap().starts_with("if xs"), "receiver wrapped: {item:?}");
    }

    #[test]
    fn inline_completion_suggests_print_on_blank_fn_line() {
        let state = test_state();
        let uri = "file:///ghost.fl";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: "fn main() {\n    \n}\n".into(),
                generation: 1,
            },
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":51,"method":"textDocument/inlineCompletion","params":{
                "textDocument": {"uri": uri}, "position": {"line": 1, "character": 4}
            }}),
        )
        .unwrap();
        let items = reply["result"]["items"].as_array().unwrap();
        assert!(
            items.iter().any(|i| i["insertText"].as_str().unwrap().contains("print")),
            "ghost text offers print: {items:?}"
        );
    }

    #[test]
    fn hover_uses_the_enclosing_functions_local() {
        let state = test_state();
        let uri = "file:///scope.fl";
        let text = "fn a() -> i64 {\n    mut count = 1\n    count\n}\nfn b() -> str {\n    mut count = \"hi\"\n    count\n}\n";
        handle(
            &state,
            &json!({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{
                "textDocument": {"uri": uri, "text": text, "languageId": "flint", "version": 1}
            }}),
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":52,"method":"textDocument/hover","params":{
                "textDocument": {"uri": uri}, "position": {"line": 6, "character": 5}
            }}),
        )
        .unwrap();
        let value = reply["result"]["contents"]["value"].as_str().unwrap();
        assert!(value.contains("count: str"), "enclosing fn local wins: {value}");
        assert!(!value.contains("count: i64"), "other fn local must not leak: {value}");
    }

    #[test]
    fn rename_is_block_scoped_for_locals() {
        let state = test_state();
        let uri = "file:///blocks.fl";
        let text = "fn main() {\n    if true {\n        mut tmp = 1\n        print(tmp)\n    }\n    if true {\n        mut tmp = 2\n        print(tmp)\n    }\n}\n";
        handle(
            &state,
            &json!({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{
                "textDocument": {"uri": uri, "text": text, "languageId": "flint", "version": 1}
            }}),
        );
        let ren = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":53,"method":"textDocument/rename","params":{
                "textDocument": {"uri": uri}, "position": {"line": 2, "character": 13}, "newName": "total2"
            }}),
        )
        .unwrap();
        let edits = ren["result"]["changes"][uri].as_array().unwrap();
        assert_eq!(edits.len(), 2, "only the first block's tmp is renamed: {edits:?}");
        assert!(edits.iter().all(|e| e["range"]["start"]["line"].as_u64().unwrap() <= 3));
    }

    #[test]
    fn sha256_matches_standard_vectors() {
        assert_eq!(
            sha256_hex(b""),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
        );
        assert_eq!(
            sha256_hex(b"abc"),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        );
    }

    #[test]
    fn lsif_export_has_documents_and_ranges() {
        let state = test_state();
        let uri = "file:///lsif.fl";
        let text = "fn helper() -> i64 {\n    1\n}\n";
        handle(
            &state,
            &json!({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{
                "textDocument": {"uri": uri, "text": text, "languageId": "flint", "version": 1}
            }}),
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":54,"method":"workspace/executeCommand","params":{
                "command": "flint.exportLsifToFile", "arguments": []
            }}),
        )
        .unwrap();
        let lsif = reply["result"].as_str().unwrap();
        let kinds: Vec<String> = lsif
            .lines()
            .map(|l| serde_json::from_str::<Value>(l).unwrap()["type"].as_str().unwrap().to_string())
            .collect();
        assert_eq!(kinds[0], "metaData");
        assert!(kinds.contains(&"document".to_string()), "documents exported: {kinds:?}");
        assert!(kinds.contains(&"range".to_string()), "ranges exported: {kinds:?}");
        assert!(lsif.contains(sha256_hex(text.as_bytes()).as_str()), "document sha256 matches content");
    }

    #[test]
    fn handlers_survive_hostile_input() {
        let state = test_state();
        let uri = "file:///hostile.fl";
        let text = "fn main() { // comment \u{1f600} \u{4e2d}\u{6587}\n    let s = \"emoji \u{1f600} \u{4e2d}\u{6587} {x}\";\n    mut x = 5;\n    print(s)\n}\n// unterminated \"string and /* block\n";
        handle(&state, &json!({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{
            "textDocument": {"uri": uri, "text": text, "languageId": "flint", "version": 1}
        }}));
        let methods = [
            "textDocument/hover",
            "textDocument/completion",
            "textDocument/definition",
            "textDocument/references",
            "textDocument/signatureHelp",
            "textDocument/prepareRename",
            "textDocument/semanticTokens/full",
            "textDocument/inlayHint",
        ];
        for method in methods {
            for line in 0..7usize {
                for ch in (0..40usize).step_by(3) {
                    let _ = handle(&state, &json!({"jsonrpc":"2.0","id":99,"method":method,"params":{
                        "textDocument": {"uri": uri}, "position": {"line": line, "character": ch}
                    }}));
                }
            }
            for bad_params in [
                Value::Null,
                json!({}),
                json!({"textDocument": null}),
                json!({"position": {"line": -1, "character": 99999}}),
            ] {
                let _ = handle(&state, &json!({"jsonrpc":"2.0","id":100,"method":method,"params":bad_params}));
            }
        }
        // Notification-form requests (no id) get no reply and no panic.
        for method in ["textDocument/hover", "textDocument/formatting", "textDocument/definition"] {
            let reply = handle(&state, &json!({"jsonrpc":"2.0","method":method,"params":{
                "textDocument": {"uri": uri}, "position": {"line": 0, "character": 0}
            }}));
            assert!(reply.is_none(), "notification-form {method} must not reply");
        }
    }

    #[test]
    fn formatting_helpers_leave_buffer_alone_without_formatter() {
        let text = "fn main() -> i64 {\nprint(1)\n0\n}\n";
        assert_eq!(whole_doc_format_edits(text, None), json!([]));
        assert_eq!(whole_doc_format_edits(text, Some(text)), json!([]));
        let formatted = "fn main() -> i64 {\n    print(1)\n    0\n}\n";
        let edits = whole_doc_format_edits(text, Some(formatted));
        assert_eq!(edits[0]["newText"], formatted);
        let p = json!({"range": {"start": {"line": 1, "character": 0}, "end": {"line": 1, "character": 7}}});
        let redits = range_format_edits(text, &p, Some(formatted));
        assert_eq!(redits[0]["newText"], "    print(1)");
    }

    #[test]
    fn semantic_tokens_classify_decls_calls_and_properties() {
        let state = test_state();
        let uri = "file:///sem.fl";
        state.docs.lock().unwrap().insert(uri.to_string(), Doc {
            text: "struct Point { x: i64 }\nfn main() {\n    p = make_point(1)\n    print(p.x)\n}\n".into(),
            generation: 1,
        });
        let reply = handle(&state, &json!({"jsonrpc":"2.0","id":40,"method":"textDocument/semanticTokens/full","params":{
            "textDocument": {"uri": uri}
        }})).unwrap();
        let data = reply["result"]["data"].as_array().unwrap();
        assert!(!data.is_empty() && data.len() % 5 == 0, "delta-encoded quintuples: {data:?}");
        let mut line = 0u32;
        let mut _col = 0u32;
        let mut found_struct = false;
        let mut found_prop = false;
        let mut found_fn = false;
        for chunk in data.chunks(5) {
            let dl = chunk[0].as_u64().unwrap() as u32;
            let dc = chunk[1].as_u64().unwrap() as u32;
            if dl > 0 { line += dl; _col = dc; } else { _col += dc; }
            let ty = chunk[3].as_u64().unwrap();
            if line == 0 && ty == 1 { found_struct = true; }
            if line == 3 && ty == 6 { found_prop = true; }
            if line == 1 && ty == 3 { found_fn = true; }
        }
        assert!(found_struct && found_prop && found_fn, "struct/property/function tokens classified");
    }

    #[test]
    fn call_hierarchy_prepare_incoming_outgoing() {
        let state = test_state();
        let uri = "file:///hier.fl";
        let text = "fn helper() -> i64 {\n    1\n}\nfn main() -> i64 {\n    helper()\n}\n";
        handle(&state, &json!({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{
            "textDocument": {"uri": uri, "text": text, "languageId": "flint", "version": 1}
        }}));
        let prep = handle(&state, &json!({"jsonrpc":"2.0","id":41,"method":"callHierarchy/prepareCallHierarchy","params":{
            "textDocument": {"uri": uri}, "position": {"line": 4, "character": 5}
        }})).unwrap();
        assert_eq!(prep["result"][0]["name"], "helper");
        let item = prep["result"][0].clone();
        let inc = handle(&state, &json!({"jsonrpc":"2.0","id":42,"method":"callHierarchy/incomingCalls","params":{"item": item}})).unwrap();
        assert_eq!(inc["result"][0]["from"]["name"], "main");
        let main_item = json!({"name": "main", "kind": 12, "uri": uri});
        let out = handle(&state, &json!({"jsonrpc":"2.0","id":43,"method":"callHierarchy/outgoingCalls","params":{"item": main_item}})).unwrap();
        assert_eq!(out["result"][0]["to"]["name"], "helper");
    }

    #[test]
    fn prepare_rename_and_local_rename_are_scoped() {
        let state = test_state();
        let uri = "file:///loc.fl";
        let text = "fn main() {\n    mut count = 1\n    print(count)\n}\n";
        handle(&state, &json!({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{
            "textDocument": {"uri": uri, "text": text, "languageId": "flint", "version": 1}
        }}));
        let prep = handle(&state, &json!({"jsonrpc":"2.0","id":44,"method":"textDocument/prepareRename","params":{
            "textDocument": {"uri": uri}, "position": {"line": 1, "character": 9}
        }})).unwrap();
        assert_eq!(prep["result"]["start"]["line"], 1);
        let linked = handle(&state, &json!({"jsonrpc":"2.0","id":45,"method":"textDocument/linkedEditingRange","params":{
            "textDocument": {"uri": uri}, "position": {"line": 1, "character": 9}
        }})).unwrap();
        assert_eq!(linked["result"]["ranges"].as_array().unwrap().len(), 2);
        let ren = handle(&state, &json!({"jsonrpc":"2.0","id":46,"method":"textDocument/rename","params":{
            "textDocument": {"uri": uri}, "position": {"line": 1, "character": 9}, "newName": "total"
        }})).unwrap();
        let edits = &ren["result"]["changes"][uri];
        assert_eq!(edits.as_array().unwrap().len(), 2);
        assert_eq!(edits[0]["newText"], "total");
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
    fn initialize_does_not_select_a_workspace_compiler() {
        let base = diagnostics::unique_scratch_path();
        let sub = base.join("project");
        std::fs::create_dir_all(&sub).unwrap();

        // Cover both a failed default lookup and an explicitly chosen path
        // that does not exist yet. Neither should fall back to the workspace.
        let missing = base.join("configured/flintc");
        let explicit = resolve_compiler(missing.to_str().unwrap());
        assert_eq!(explicit.as_ref(), Some(&missing));
        // Check subdirectory discovery before introducing the root candidate.
        for dir in [&sub, &base] {
            std::fs::write(dir.join("flintc"), "").unwrap();
            for selected in [None, explicit.clone()] {
                let state = test_state();
                *state.flintc.lock().unwrap() = selected.clone();
                handle(
                    &state,
                    &json!({"id": 1, "method": "initialize", "params": {"rootPath": &base}}),
                )
                .unwrap();
                assert_eq!(*state.flintc.lock().unwrap(), selected);
            }
        }
        std::fs::remove_dir_all(&base).unwrap();
    }

    #[test]
    fn compiler_search_uses_absolute_directories() {
        let scratch = diagnostics::unique_scratch_path();
        let relative = PathBuf::from(scratch.file_name().unwrap());
        let dir = std::env::current_dir().unwrap().join(&relative);
        std::fs::create_dir(&dir).unwrap();
        let name = if cfg!(windows) { "flintc.exe" } else { "flintc" };
        let compiler = dir.join(name);
        std::fs::write(&compiler, "").unwrap();
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            std::fs::set_permissions(&compiler, std::fs::Permissions::from_mode(0o755)).unwrap();
        }
        let name = Path::new(name);
        assert_eq!(find_compiler(name, [dir.clone()]), Some(compiler));

        // The same executable must be rejected through a cwd-relative entry.
        assert_eq!(find_compiler(name, [relative]), None);
        std::fs::remove_dir_all(&dir).unwrap();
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
        let uri = "file:///dot.fl";
        state.docs.lock().unwrap().insert(
            uri.to_string(),
            Doc {
                text: "fn main() {\n    let s = \"x\";\n    s.\n}\n".into(),
                generation: 1,
            },
        );
        let reply = handle(
            &state,
            &json!({"jsonrpc":"2.0","id":31,"method":"textDocument/completion","params":{
                "textDocument": {"uri": uri}, "position": {"line": 2, "character": 6}
            }}),
        )
        .unwrap();
        let items = reply["result"]["items"].as_array().unwrap();
        // Plain items after a dot are methods only (no free functions).
        let allowed = [
            "len", "is_empty", "isempty", "upper", "lower", "capitalize", "title",
            "trim", "strip", "lstrip", "ltrim", "rstrip", "rtrim", "reverse", "get",
            "charat", "char_at", "codepointat", "startswith", "starts_with",
            "endswith", "ends_with", "indexof", "find", "rfind", "last_index_of",
            "contains", "count", "repeat", "replace", "substring", "slice",
            "is_ascii", "isascii", "to_i64", "toi64", "to_f64", "tof64", "to_bool",
            "tobool", "set", "has",
        ];
        let plain: Vec<&str> = items
            .iter()
            .filter(|i| i["kind"].as_u64() != Some(15))
            .map(|i| i["label"].as_str().unwrap())
            .collect();
        assert!(
            plain.iter().all(|l| allowed.contains(l)),
            "no free functions after dot: {plain:?}"
        );
        // Postfix snippets are the one deliberate exception (kind 15).
        let postfix: Vec<&str> = items
            .iter()
            .filter(|i| i["kind"].as_u64() == Some(15))
            .map(|i| i["label"].as_str().unwrap())
            .collect();
        assert!(
            postfix.contains(&"if") && postfix.contains(&"print"),
            "postfix snippets offered: {postfix:?}"
        );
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
            &json!({"jsonrpc":"2.0","id":7,"method":"textDocument/documentColor","params":{}}),
        )
        .unwrap();
        assert_eq!(reply["error"]["code"], codes::METHOD_NOT_FOUND);
        assert!(reply["error"]["message"]
            .as_str()
            .unwrap()
            .contains("documentColor"));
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
        handle(
            &state,
            &json!({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{
                "textDocument": {"uri": uri, "text": text, "languageId": "flint", "version": 1}
            }}),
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
        let diags = diagnostics::check(Some(&flintc), broken);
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
        let none = diagnostics::check(Some(&flintc), clean);
        assert!(
            none.is_empty(),
            "clean program must produce no diagnostics: {none:?}"
        );

        // A compiler that cannot be executed must be visible, not reported as
        // an all-clear: silently returning zero diagnostics is the worst
        // failure mode an editor can have.
        let missing =
            diagnostics::check(Some(Path::new("./definitely-not-a-compiler")), clean);
        assert_eq!(missing.len(), 1);
        assert!(
            missing[0].message.contains("compiler unavailable"),
            "{}",
            missing[0].message
        );
    }
}
