//! Flint source analysis for the editor features: declarations, the symbol
//! under the cursor, references, and hover text.
//!
//! Flint's grammar is line-oriented in practice (`fn`, `struct`, `enum`,
//! `let`/`var`/`mut`, closing `}`), so a line scanner that understands
//! comments and strings is both sufficient and predictable — a full parse per
//! keystroke would be wasted work in a latency-sensitive path.
//!
//! Two rules that are easy to get wrong and expensive when wrong:
//!   1. Positions are UTF-16 code units, not bytes (LSP 3.17 §Position).
//!      ASCII sources hide the bug; any emoji in a string literal exposes it.
//!   2. Comment and string bodies must not produce symbol or reference hits.

use serde_json::{json, Value};

/// The complete Flint keyword set, taken from the compiler's own lexer
/// (src/main.cpp, `Lexer::readIdentifier`). A world-class server cannot
/// invent a keyword list: `tests/test_lsp.sh` fails if this drifts from the
/// lexer, because a missing keyword means missing completion forever.
pub const KEYWORDS: &[(&str, &str)] = &[
    // (keyword, role shown in hover/completion detail)
    ("mut", "mutable binding"),
    ("var", "binding"),
    ("let", "immutable binding"),
    ("def", "definition"),
    ("fn", "function"),
    ("if", "conditional"),
    ("elif", "conditional branch"),
    ("else", "conditional branch"),
    ("while", "loop"),
    ("break", "loop exit"),
    ("continue", "loop next iteration"),
    ("return", "return"),
    ("and", "boolean operator"),
    ("or", "boolean operator"),
    ("not", "boolean negation"),
    ("extern", "external declaration"),
    ("i64", "type: 64-bit signed integer"),
    ("f64", "type: 64-bit float"),
    ("str", "type: string"),
    ("bool", "type: boolean"),
    ("ptr", "type: raw pointer"),
    ("python", "embedded Python block"),
    ("struct", "struct declaration"),
    ("enum", "enum declaration"),
    ("match", "pattern match"),
    ("import", "module import"),
    ("for", "loop"),
    ("in", "loop iterator"),
    ("parallel", "parallel construct"),
    ("try", "error handling"),
];

pub const LITERALS: &[(&str, &str)] = &[("true", "constant: true"), ("false", "constant: false")];

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DeclKind {
    Function,
    Struct,
    Enum,
    Local,
}

impl DeclKind {
    pub fn completion_kind(self) -> u64 {
        match self {
            DeclKind::Function => super::protocol::completion_kind::FUNCTION,
            DeclKind::Struct => super::protocol::completion_kind::STRUCT,
            DeclKind::Enum => super::protocol::completion_kind::ENUM,
            DeclKind::Local => super::protocol::completion_kind::VARIABLE,
        }
    }

    pub fn symbol_kind(self) -> u64 {
        match self {
            DeclKind::Function => super::protocol::symbol_kind::FUNCTION,
            DeclKind::Struct => super::protocol::symbol_kind::STRUCT,
            DeclKind::Enum => super::protocol::symbol_kind::ENUM,
            DeclKind::Local => super::protocol::symbol_kind::VARIABLE,
        }
    }

    pub fn label(self) -> &'static str {
        match self {
            DeclKind::Function => "fn",
            DeclKind::Struct => "struct",
            DeclKind::Enum => "enum",
            DeclKind::Local => "let",
        }
    }
}

#[derive(Debug, Clone)]
pub struct Decl {
    pub name: String,
    pub kind: DeclKind,
    /// 0-based line of the declaration keyword.
    pub line: usize,
    /// Byte offset of the name within that line (converted to UTF-16 on use).
    pub name_byte_col: usize,
    /// Full declaration text, e.g. `fn add(a: i64, b: i64) -> i64`.
    pub signature: String,
    /// Doc comment lines (`#` or `//`) immediately above, oldest first.
    pub doc: Vec<String>,
}

/// Converts a byte offset within a line into a UTF-16 code-unit offset, which
/// is what LSP clients send and expect.
pub fn utf16_col(line: &str, byte_col: usize) -> usize {
    line.get(..byte_col)
        .map(|s| s.chars().map(|c| c.len_utf16()).sum())
        .unwrap_or_else(|| line.chars().map(|c| c.len_utf16()).sum())
}

/// A code position split into the pieces both the scanner and the wire need.
pub fn split_position(text: &str, line: usize, character: usize) -> Option<(usize, usize)> {
    let raw = text.lines().nth(line)?;
    let mut utf16_seen = 0usize;
    for (byte_idx, ch) in raw.char_indices() {
        if utf16_seen >= character {
            return Some((byte_idx, line));
        }
        if ch == '\n' {
            break;
        }
        utf16_seen += ch.len_utf16();
    }
    // Clamp to end of line instead of failing: clients legitimately send a
    // character past the last column (e.g. cursor at end of line).
    Some((raw.len(), line))
}

/// Replaces comment and string bodies with spaces, preserving byte offsets so
/// every index computed on the result maps back to the original line.
pub fn blank_comments_and_strings(line: &str) -> String {
    let bytes: Vec<char> = line.chars().collect();
    let mut out = String::with_capacity(line.len());
    let mut in_string = false;
    let mut in_block_comment = false;
    let mut i = 0usize;
    while i < bytes.len() {
        let c = bytes[i];
        let next = bytes.get(i + 1).copied().unwrap_or('\0');
        if in_block_comment {
            if c == '*' && next == '/' {
                out.push(' ');
                out.push(' ');
                i += 2;
                in_block_comment = false;
                continue;
            }
            if c == '\t' { out.push('\t'); } else { for _ in 0..c.len_utf8() { out.push(' '); } }
            i += 1;
            continue;
        }
        if in_string {
            if c == '\\' {
                out.push(' ');
                if next == '\t' {
                    out.push('\t');
                } else {
                    for _ in 0..next.len_utf8() {
                        out.push(' ');
                    }
                }
                i += 2;
                continue;
            }
            if c == '"' {
                out.push('"');
                in_string = false;
                i += 1;
                continue;
            }
            if c == '\t' { out.push('\t'); } else { for _ in 0..c.len_utf8() { out.push(' '); } }
            i += 1;
            continue;
        }
        if c == '#' || (c == '/' && next == '/') {
            for ch in &bytes[i..] {
                for _ in 0..ch.len_utf8() {
                    out.push(' ');
                }
            }
            break;
        }
        if c == '/' && next == '*' {
            in_block_comment = true;
            out.push(' ');
            out.push(' ');
            i += 2;
            continue;
        }
        if c == '"' {
            in_string = true;
            out.push('"');
            i += 1;
            continue;
        }
        out.push(c);
        i += 1;
    }
    out
}

fn is_ident_start(c: char) -> bool {
    c.is_ascii_alphabetic() || c == '_'
}

fn is_ident_char(c: char) -> bool {
    c.is_ascii_alphanumeric() || c == '_'
}

/// Extracts the doc comment block directly above `line_index`, if any.
fn doc_above(lines: &[&str], line_index: usize) -> Vec<String> {
    let mut doc: Vec<String> = Vec::new();
    let mut i = line_index;
    while i > 0 {
        let prev = lines[i - 1].trim();
        let body = if let Some(rest) = prev.strip_prefix('#') {
            rest
        } else if let Some(rest) = prev.strip_prefix("//") {
            rest
        } else if let Some(rest) = prev.strip_prefix("/*") {
            rest.strip_suffix("*/").unwrap_or(rest)
        } else {
            break;
        };
        doc.push(body.trim_start().to_string());
        i -= 1;
    }
    doc.reverse();
    doc
}

/// Scans a whole document for declarations, in document order.
pub fn declarations(text: &str) -> Vec<Decl> {
    let lines: Vec<&str> = text.lines().collect();
    let mut decls = Vec::new();
    for (line_index, raw) in lines.iter().enumerate() {
        let code = blank_comments_and_strings(raw);
        let trimmed = code.trim_start();
        let indent = code.len() - trimmed.len();

        let keyword = if trimmed.starts_with("fn ") {
            "fn"
        } else if trimmed.starts_with("struct ") {
            "struct"
        } else if trimmed.starts_with("enum ") {
            "enum"
        } else if trimmed.starts_with("let ")
            || trimmed.starts_with("var ")
            || trimmed.starts_with("mut ")
        {
            "let"
        } else {
            continue;
        };

        let after = &trimmed[trimmed.find(char::is_whitespace).unwrap_or(trimmed.len())..];
        let name: String = after
            .trim_start()
            .chars()
            .take_while(|c| is_ident_char(*c))
            .collect();
        if name.is_empty() || !name.chars().next().map(is_ident_start).unwrap_or(false) {
            continue;
        }
        let name_byte_col = raw
            .char_indices()
            .nth(indent + (trimmed.len() - after.len()) + (after.len() - after.trim_start().len()))
            .map(|(b, _)| b)
            .unwrap_or(indent);
        let kind = match keyword {
            "fn" => DeclKind::Function,
            "struct" => DeclKind::Struct,
            "enum" => DeclKind::Enum,
            _ => DeclKind::Local,
        };
        decls.push(Decl {
            name,
            kind,
            line: line_index,
            name_byte_col,
            signature: raw.trim().to_string(),
            doc: doc_above(&lines, line_index),
        });
    }
    decls
}

/// The identifier under the cursor, as (name, byte_col_start, byte_col_end).
pub fn word_at(text: &str, line: usize, character: usize) -> Option<(String, usize, usize)> {
    let raw = text.lines().nth(line)?;
    let (byte_col, _) = split_position(text, line, character)?;
    let chars: Vec<(usize, char)> = raw.char_indices().collect();
    let idx = chars
        .iter()
        .position(|(b, _)| *b >= byte_col)
        .unwrap_or(chars.len());

    let mut start = idx;
    while start > 0 {
        let c = chars[start - 1].1;
        if is_ident_char(c) {
            start -= 1;
        } else {
            break;
        }
    }
    let mut end = idx.min(chars.len());
    while end < chars.len() && is_ident_char(chars[end].1) {
        end += 1;
    }
    if start == end {
        return None;
    }
    let start_byte = chars[start].0;
    let end_byte = if end < chars.len() {
        chars[end].0
    } else {
        raw.len()
    };
    let name: String = chars[start..end].iter().map(|(_, c)| *c).collect();
    Some((name, start_byte, end_byte))
}

/// Every occurrence of `name` as a whole word, outside comments and strings.
pub fn references(text: &str, name: &str) -> Vec<(usize, usize, usize)> {
    let mut hits = Vec::new();
    if name.is_empty() {
        return hits;
    }
    for (line_index, raw) in text.lines().enumerate() {
        let code = blank_comments_and_strings(raw);
        let bytes: Vec<(usize, char)> = code.char_indices().collect();
        let mut i = 0usize;
        while i < bytes.len() {
            let (_, c) = bytes[i];
            if is_ident_start(c) {
                let start = i;
                while i < bytes.len() && is_ident_char(bytes[i].1) {
                    i += 1;
                }
                let word: String = bytes[start..i].iter().map(|(_, c)| *c).collect();
                if word == name {
                    let start_byte = bytes[start].0;
                    let end_byte = if i < bytes.len() {
                        bytes[i].0
                    } else {
                        code.len()
                    };
                    hits.push((line_index, start_byte, end_byte));
                }
            } else {
                i += 1;
            }
        }
    }
    hits
}

pub fn location(
    uri: &str,
    line: usize,
    line_text: &str,
    byte_start: usize,
    byte_end: usize,
) -> Value {
    let start = utf16_col(line_text, byte_start);
    let end = utf16_col(line_text, byte_end);
    json!({
        "uri": uri,
        "range": {
            "start": {"line": line, "character": start},
            "end": {"line": line, "character": end}
        }
    })
}

/// Where the cursor sits, for completion filtering. A completion list that
/// ignores context suggests functions where types belong (the classic
/// "abs_f64 offered as a datatype" bug) — clients fuzzy-filter by prefix,
/// so wrong-context items are exactly the ones that surface.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum CompletionCtx {
    /// Inside a comment: offer nothing.
    None,
    /// Type position (`-> T`, `x: T`, param/struct-field types, `::<T>`):
    /// types and type declarations only.
    Type,
    /// After `.`: method names only.
    Member,
    /// Inside an `import "..."` string: module names.
    Import,
    /// Ordinary expression/statement position.
    General,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum ScanState {
    Code,
    Str,
    LineComment,
    BlockComment,
}

/// Lexical state at byte offset `end` in `text` (comments/strings aware).
fn scan_state_at(text: &str, end: usize) -> ScanState {
    let mut state = ScanState::Code;
    let mut chars = text[..end].chars().peekable();
    while let Some(c) = chars.next() {
        match state {
            ScanState::LineComment => {
                if c == '\n' {
                    state = ScanState::Code;
                }
            }
            ScanState::BlockComment => {
                if c == '*' && chars.peek() == Some(&'/') {
                    chars.next();
                    state = ScanState::Code;
                }
            }
            ScanState::Str => {
                if c == '\\' {
                    chars.next();
                } else if c == '"' {
                    state = ScanState::Code;
                }
            }
            ScanState::Code => {
                if c == '#' || (c == '/' && chars.peek() == Some(&'/')) {
                    state = ScanState::LineComment;
                } else if c == '/' && chars.peek() == Some(&'*') {
                    state = ScanState::BlockComment;
                } else if c == '"' {
                    state = ScanState::Str;
                }
            }
        }
    }
    state
}

/// Is the colon at byte `colon` in masked `prefix` (within one line) a type
/// colon? Covers fn parameters, variable declarations, struct fields and
/// top-level globals. Literal colons (`map{"k": v}`, `Pt { x: v }`) are
/// excluded by the brace-before-colon rule.
fn is_type_colon(prefix: &str, colon: usize) -> bool {
    let bytes = prefix.as_bytes();
    if colon > 0 && bytes[colon - 1] == b':' {
        return false;
    }
    if bytes.get(colon + 1) == Some(&b'=') {
        return false;
    }
    let before = &prefix[..colon];
    let trimmed = before.trim_start();
    if trimmed.starts_with("fn ") {
        let mut depth = 0i32;
        for c in before.chars() {
            match c {
                '(' => depth += 1,
                ')' => depth -= 1,
                _ => {}
            }
        }
        if depth > 0 {
            return true;
        }
    }
    if before.contains('{') {
        return false;
    }
    // Declaration pattern: [mut|let|var] name <spaces> :
    let mut s = trimmed;
    for kw in ["mut ", "let ", "var "] {
        if let Some(rest) = s.strip_prefix(kw) {
            s = rest.trim_start();
            break;
        }
    }
    let name_len_chars = s.chars().take_while(|c| is_ident_char(*c)).count();
    let name_bytes = s
        .char_indices()
        .nth(name_len_chars)
        .map(|(b, _)| b)
        .unwrap_or(s.len());
    if name_bytes == 0 {
        return false;
    }
    let after_name = &s[name_bytes..];
    if !after_name.trim_start().starts_with(':') {
        return false;
    }
    // The colon we found is the one right after the name.
    let colon_in_trimmed = (before.len() - before.trim_start().len())
        + (trimmed.len() - s.len())
        + name_bytes
        + (after_name.len() - after_name.trim_start().len());
    colon_in_trimmed == colon
}

/// Classifies the completion context at (line, character).
pub fn completion_context(text: &str, line: usize, character: usize) -> CompletionCtx {
    let Some((byte_col, _)) = split_position(text, line, character) else {
        return CompletionCtx::General;
    };
    let mut offset = 0usize;
    for l in text.lines().take(line) {
        offset += l.len() + 1;
    }
    offset = offset.saturating_add(byte_col).min(text.len());
    match scan_state_at(text, offset) {
        ScanState::LineComment | ScanState::BlockComment => return CompletionCtx::None,
        ScanState::Str => {
            let raw = text.lines().nth(line).unwrap_or("");
            let upto = &raw[..byte_col.min(raw.len())];
            return if upto.trim_start().starts_with("import") {
                CompletionCtx::Import
            } else {
                CompletionCtx::None
            };
        }
        ScanState::Code => {}
    }
    let raw = text.lines().nth(line).unwrap_or("");
    let masked = blank_comments_and_strings(raw);
    let prefix = &masked[..byte_col.min(masked.len())];
    let trimmed_end = prefix.trim_end();
    if trimmed_end.ends_with("::") {
        return CompletionCtx::Type;
    }
    if let Some(arrow) = prefix.rfind("->") {
        let after = &prefix[arrow + 2..];
        if after.trim().chars().all(|c| is_ident_char(c) || c.is_whitespace()) {
            return CompletionCtx::Type;
        }
    }
    // Member access, including a partially typed method (`s.up`): the
    // suffix after the last dot is a (possibly empty) identifier fragment
    // whose receiver ends in an identifier, `)` or `]`.
    if let Some(dot) = trimmed_end.rfind('.') {
        let after = &trimmed_end[dot + 1..];
        let before_ok = dot > 0
            && (trimmed_end[..dot].chars().last().map(is_ident_char).unwrap_or(false)
                || trimmed_end[..dot].ends_with(')')
                || trimmed_end[..dot].ends_with(']'));
        if before_ok && after.chars().all(is_ident_char) {
            return CompletionCtx::Member;
        }
    }
    if let Some(colon) = prefix.rfind(':') {
        let after = &prefix[colon + 1..];
        if after.chars().all(|c| is_ident_char(c) || c.is_whitespace()) && is_type_colon(prefix, colon) {
            return CompletionCtx::Type;
        }
    }
    CompletionCtx::General
}

const STRING_METHODS: &[&str] = &[
    "len", "is_empty", "isempty", "upper", "lower", "capitalize", "title",
    "trim", "strip", "lstrip", "ltrim", "rstrip", "rtrim", "reverse", "get",
    "charat", "char_at", "codepointat", "startswith", "starts_with",
    "endswith", "ends_with", "indexof", "find", "rfind", "last_index_of",
    "contains", "count", "repeat", "replace", "substring", "slice",
    "is_ascii", "isascii", "to_i64", "toi64", "to_f64", "tof64", "to_bool",
    "tobool",
];
const MAP_METHODS: &[&str] = &["get", "set", "len", "has"];

/// Completion items filtered by context at the cursor (see CompletionCtx).
/// The client fuzzy-filters by the typed prefix; the server's job is to
/// never offer items that are syntactically impossible here.
pub fn completion_items_with(text: &str, line: usize, character: usize, extra: &[Decl]) -> Vec<Value> {
    let mut items: Vec<Value> = Vec::new();
    let mut seen = std::collections::HashSet::new();
    fn push(items: &mut Vec<Value>, seen: &mut std::collections::HashSet<String>, item: Value) {
        if let Some(label) = item["label"].as_str() {
            if seen.insert(label.to_string()) {
                items.push(item);
            }
        }
    }
    match completion_context(text, line, character) {
        CompletionCtx::None => {}
        CompletionCtx::Import => {
            for m in ["std.json", "std.toml", "std.yaml", "std.dataframe"] {
                push(&mut items, &mut seen, json!({"label": m, "kind": super::protocol::completion_kind::MODULE, "detail": "Flint stdlib module"}));
            }
        }
        CompletionCtx::Type => {
            for (kw, role) in KEYWORDS.iter().filter(|(_, role)| role.starts_with("type:")) {
                push(&mut items, &mut seen, json!({"label": kw, "kind": super::protocol::completion_kind::KEYWORD, "detail": role, "sortText": format!("3{kw}")}));
            }
            for extra in ["bytes", "void"] {
                push(&mut items, &mut seen, json!({"label": extra, "kind": super::protocol::completion_kind::KEYWORD, "detail": "type"}));
            }
            let mut type_decls = declarations(text);
            type_decls.extend(extra.iter().cloned());
            for decl in &type_decls {
                if decl.kind == DeclKind::Struct || decl.kind == DeclKind::Enum {
                    push(&mut items, &mut seen, json!({"label": decl.name.clone(), "kind": decl.kind.completion_kind(), "detail": format!("{} declared at line {}", decl.kind.label(), decl.line + 1)}));
                }
            }
        }
        CompletionCtx::Member => {
            // Postfix snippets: `expr.if` / `.while` / `.for` / `.return` /
            // `.print` / `.match` replace the whole receiver expression.
            if let Some((byte_col, _)) = split_position(text, line, character) {
                let raw_line = text.lines().nth(line).unwrap_or("");
                let masked_line = blank_comments_and_strings(raw_line);
                let upto = &masked_line[..byte_col.min(masked_line.len())];
                let trimmed_end = upto.trim_end();
                if let Some(dot) = trimmed_end.rfind('.') {
                    if let Some((rs, re)) = receiver_span(&masked_line, dot) {
                        let receiver = raw_line[rs..re].trim().to_string();
                        if !receiver.is_empty() {
                            let start_ch = utf16_col(raw_line, rs);
                            let end_ch = utf16_col(raw_line, byte_col.min(raw_line.len()));
                            for (pname, body) in postfix_bodies(&receiver) {
                                push(&mut items, &mut seen, json!({
                                    "label": pname,
                                    "kind": 15,
                                    "insertTextFormat": 2,
                                    "textEdit": {
                                        "range": {"start": {"line": line, "character": start_ch}, "end": {"line": line, "character": end_ch}},
                                        "newText": body
                                    },
                                    "detail": format!("postfix: {pname}"),
                                    "sortText": format!("9{pname}")
                                }));
                            }
                        }
                    }
                }
            }
            for m in STRING_METHODS.iter().chain(MAP_METHODS.iter()) {
                push(&mut items, &mut seen, json!({"label": m, "kind": super::protocol::completion_kind::FUNCTION, "detail": "method"}));
            }
        }
        CompletionCtx::General => {
            for (label, body) in [
                ("fn", "fn ${1:name}(${2}) -> ${3:i64} {\n\t$0\n}"),
                ("if", "if ${1:cond} {\n\t$0\n}"),
                ("while", "while ${1:cond} {\n\t$0\n}"),
                ("for", "for ${1:x} in ${2:xs} {\n\t$0\n}"),
                ("match", "match ${1:x} {\n\t$0\n}"),
            ] {
                push(&mut items, &mut seen, json!({"label": label, "kind": 15, "insertTextFormat": 2, "insertText": body, "detail": "snippet", "sortText": format!("0{label}")}));
            }
            for (kw, role) in KEYWORDS.iter().filter(|(_, role)| !role.starts_with("type:")) {
                push(&mut items, &mut seen, json!({"label": kw, "kind": super::protocol::completion_kind::KEYWORD, "detail": role, "sortText": format!("3{kw}")}));
            }
            for (lit, role) in LITERALS {
                push(&mut items, &mut seen, json!({"label": lit, "kind": super::protocol::completion_kind::KEYWORD, "detail": role, "sortText": format!("3{lit}")}));
            }
            let mut all_decls = declarations(text);
            let local_decls = all_decls.len();
            all_decls.extend(extra.iter().cloned());
            for (idx, decl) in all_decls.iter().enumerate() {
                let rank = if decl.kind == DeclKind::Local { 1 } else if idx >= local_decls { 4 } else { 2 };
                let mut item = json!({
                    "label": decl.name.clone(),
                    "kind": decl.kind.completion_kind(),
                    "detail": format!("{} declared at line {}", decl.kind.label(), decl.line + 1),
                    "sortText": format!("{rank}{}", decl.name),
                });
                item["documentation"] = json!(decl.signature);
                push(&mut items, &mut seen, item);
            }
            for b in crate::builtins::BUILTINS {
                let mut item = json!({"label": b, "kind": super::protocol::completion_kind::FUNCTION, "sortText": format!("5{b}")});
                match crate::builtins::builtin_signature(b) {
                    Some(sig) => {
                        item["detail"] = json!(sig);
                        item["documentation"] = json!({"kind": "markdown", "value": sig});
                    }
                    None => item["detail"] = json!("builtin"),
                }
                push(&mut items, &mut seen, item);
            }
            for b in crate::builtins::RAW_EXTERNALS {
                push(&mut items, &mut seen, json!({"label": b, "kind": super::protocol::completion_kind::FUNCTION, "detail": "C-ABI external"}));
            }
        }
    }
    items
}

pub fn hover_for(text: &str, line: usize, character: usize) -> Option<Value> {
    let (name, _, _) = word_at(text, line, character)?;
    if let Some((kw, role)) = KEYWORDS.iter().find(|(k, _)| *k == name) {
        return Some(
            json!({"contents": {"kind": "markdown", "value": format!("`{kw}` — {role}")}}),
        );
    }
    if let Some((lit, role)) = LITERALS.iter().find(|(k, _)| *k == name) {
        return Some(
            json!({"contents": {"kind": "markdown", "value": format!("`{lit}` — {role}")}}),
        );
    }
    // Scoped lookup first: a parameter or local of the enclosing
    // function shadows any same-named declaration elsewhere.
    if let Some(enc) = enclosing_fn_decl(text, line) {
        for p in split_params(&enc.signature) {
            let pname = p.split(':').next().unwrap_or("").trim().trim_start_matches("mut ").trim();
            if pname == name {
                let ty = p
                    .split(':')
                    .nth(1)
                    .map(|t| t.split('=').next().unwrap_or("").trim().to_string())
                    .filter(|t| !t.is_empty());
                let mut value = String::new();
                if let Some(ty) = ty {
                    value.push_str(&format!("`{name}: {ty}`\n\n"));
                }
                value.push_str(&format!("```flint\n{}\n```", enc.signature.trim_end_matches('{').trim()));
                return Some(json!({"contents": {"kind": "markdown", "value": value}}));
            }
        }
        let (lo, hi) = fn_body_range(text, enc.line);
        if let Some(d) = declarations(text)
            .into_iter()
            .find(|d| d.kind == DeclKind::Local && d.name == name && d.line >= lo && d.line <= hi)
        {
            return Some(hover_decl_value(&d, text, &[]));
        }
    }
    // User declarations shadow builtin aliases (compiler rule), so they win.
    let decls = declarations(text);
    if let Some(decl) = decls.iter().find(|d| d.name == name) {
        return Some(hover_decl_value(decl, text, &[]));
    }
    if let Some(sig) = crate::builtins::builtin_signature(&name) {
        return Some(json!({"contents": {"kind": "markdown", "value": format!("```flint\n{sig}\n```\nFlint runtime builtin")}}));
    }
    if crate::builtins::BUILTINS.contains(&name.as_str()) {
        return Some(
            json!({"contents": {"kind": "markdown", "value": format!("`{name}` — Flint runtime builtin")}}),
        );
    }
    if let Some(b) = crate::builtins::RAW_EXTERNALS.iter().find(|b| **b == name) {
        return Some(
            json!({"contents": {"kind": "markdown", "value": format!("`{b}` — C-ABI external")}}),
        );
    }
    None
}

/// Hover for a declaration found in another file (workspace index).
pub fn hover_for_index(
    text: &str,
    line: usize,
    character: usize,
    extra: &[Decl],
) -> Option<Value> {
    let (name, _, _) = word_at(text, line, character)?;
    let decl = extra.iter().find(|d| d.name == name)?;
    Some(hover_decl_value(decl, text, extra))
}

fn hover_decl_value(decl: &Decl, text: &str, extra: &[Decl]) -> Value {
    let mut value = String::new();
    if !decl.doc.is_empty() {
        value.push_str(&decl.doc.join("\n"));
        value.push_str("\n\n");
    }
    if decl.kind == DeclKind::Local {
        if let Some(ty) = local_decl_type(decl, text, extra) {
            value.push_str(&format!("`{}: {}`\n\n", decl.name, ty));
        }
    }
    value.push_str(&format!("```flint\n{}\n```", decl.signature));
    json!({"contents": {"kind": "markdown", "value": value}})
}

/// The explicit type annotation on a declaration line (`x: i64 = ...`,
/// `fn f(a: i64)`), as a bare type name without generic arguments.
pub fn annotated_type(decl: &Decl) -> Option<String> {
    let after = decl.signature.get(decl.name.len()..)?;
    let after = after.trim_start().strip_prefix(':')?;
    let ty: String = after
        .trim_start()
        .chars()
        .take_while(|c| is_ident_char(*c))
        .collect();
    if ty.is_empty() {
        None
    } else {
        Some(ty)
    }
}

/// Type of a local declaration: annotation if present, else inferred
/// from its initializer expression.
pub fn local_decl_type(decl: &Decl, text: &str, extra: &[Decl]) -> Option<String> {
    if let Some(t) = annotated_type(decl) {
        return Some(t);
    }
    let sig = &decl.signature;
    let eq = sig.char_indices().find(|(i, c)| {
        *c == '='
            && !sig[..*i].ends_with(['<', '>', '!', '='])
            && !sig[*i..].starts_with("==")
    })?;
    let expr = sig[eq.0 + 1..].trim();
    infer_expr_type(expr, text, extra, 0)
}

const METHOD_RETURN_TYPES: &[(&str, &str)] = &[
    ("upper", "str"), ("lower", "str"), ("capitalize", "str"), ("title", "str"),
    ("trim", "str"), ("strip", "str"), ("lstrip", "str"), ("ltrim", "str"),
    ("rstrip", "str"), ("rtrim", "str"), ("reverse", "str"), ("replace", "str"),
    ("substring", "str"), ("slice", "str"), ("repeat", "str"),
    ("len", "i64"), ("count", "i64"), ("indexof", "i64"), ("find", "i64"),
    ("rfind", "i64"), ("last_index_of", "i64"), ("get", "i64"), ("charat", "i64"),
    ("char_at", "i64"), ("codepointat", "i64"), ("codepoint_at", "i64"),
    ("startswith", "i64"), ("starts_with", "i64"), ("endswith", "i64"),
    ("ends_with", "i64"), ("contains", "i64"), ("is_empty", "i64"),
    ("isempty", "i64"), ("is_ascii", "i64"), ("isascii", "i64"),
    ("to_i64", "i64"), ("toi64", "i64"), ("to_bool", "i64"), ("tobool", "i64"),
    ("to_f64", "f64"), ("tof64", "f64"),
];

fn return_type_of_signature(sig: &str) -> Option<String> {
    let arrow = sig.rfind("->")?;
    let rest = sig[arrow + 2..].trim();
    let ty: String = rest
        .chars()
        .take_while(|c| is_ident_char(*c) || *c == '(')
        .collect();
    let ty = ty.trim_end_matches('{').trim().to_string();
    if ty.is_empty() {
        None
    } else {
        Some(ty)
    }
}

/// Conservative type inference for simple initializer expressions.
/// Returns None whenever the type cannot be determined confidently —
/// hover and inlay hints must never guess wrong in public.
pub fn infer_expr_type(expr: &str, text: &str, extra: &[Decl], depth: usize) -> Option<String> {
    if depth > 3 {
        return None;
    }
    let e = expr.trim().trim_end_matches(';').trim();
    if e.is_empty() {
        return None;
    }
    let mut e = e.trim();
    loop {
        if e.starts_with('(') && e.ends_with(')') && e.len() >= 2 {
            // only strip when the first '(' matches the final ')'
            let mut d = 0i32;
            let mut whole = true;
            for (i, c) in e.char_indices() {
                match c {
                    '(' => d += 1,
                    ')' => {
                        d -= 1;
                        if d == 0 && i != e.len() - 1 {
                            whole = false;
                            break;
                        }
                    }
                    _ => {}
                }
            }
            if whole && d == 0 {
                e = e[1..e.len() - 1].trim();
                continue;
            }
        }
        break;
    }
    if e.starts_with('"') {
        return Some("str".to_string());
    }
    if e == "true" || e == "false" {
        return Some("bool".to_string());
    }
    if !e.is_empty() && e.chars().all(|c| c.is_ascii_digit() || c == '-') && e != "-" {
        return Some("i64".to_string());
    }
    if !e.is_empty()
        && e.chars().all(|c| c.is_ascii_digit() || c == '.' || c == '-')
        && e.contains('.')
    {
        return Some("f64".to_string());
    }
    // Method call: receiver.method(...)
    if let Some(paren) = e.find('(') {
        let callee = e[..paren].trim();
        if let Some((recv, meth)) = callee.rsplit_once('.') {
            let _ = recv;
            if let Some((_, ret)) = METHOD_RETURN_TYPES.iter().find(|(m, _)| *m == meth) {
                return Some(ret.to_string());
            }
            return None;
        }
        // Plain call: return type from the declaration or builtin table.
        let fname = callee
            .rsplit(|c: char| !is_ident_char(c))
            .next()
            .unwrap_or(callee);
        let mut extra_iter = extra.iter();
        let found = declarations(text)
            .into_iter()
            .chain(extra_iter.by_ref().cloned())
            .find(|d| d.kind == DeclKind::Function && d.name == fname);
        if let Some(d) = found {
            return return_type_of_signature(&d.signature);
        }
        if let Some(sig) = crate::builtins::builtin_signature(fname) {
            return return_type_of_signature(sig);
        }
        return None;
    }
    // Top-level comparison -> bool; arithmetic -> promoted operand type.
    let masked = blank_comments_and_strings(e);
    let ops = ["==", "!=", "<=", ">=", "<", ">"];
    let mut nesting = 0i32;
    let bytes: Vec<char> = masked.chars().collect();
    let mut i = 0usize;
    while i < bytes.len() {
        match bytes[i] {
            '(' | '[' => nesting += 1,
            ')' | ']' => nesting -= 1,
            _ if nesting == 0 => {
                for op in ops {
                    let oplen = op.chars().count();
                    if bytes[i..].iter().take(oplen).collect::<String>() == *op {
                        return Some("bool".to_string());
                    }
                }
            }
            _ => {}
        }
        i += 1;
    }
    // Single identifier: resolve through its declaration.
    if !e.is_empty() && e.chars().all(is_ident_char) {
        let mut all: Vec<Decl> = declarations(text);
        all.extend(extra.iter().cloned());
        if let Some(d) = all.iter().find(|d| d.name == e) {
            if d.kind == DeclKind::Local {
                return local_decl_type(d, text, extra);
            }
            return annotated_type(d);
        }
        if let Some(enclosing) = enclosing_fn_decl(text, 0) {
            let _ = enclosing;
        }
        return None;
    }
    // Arithmetic: split on the last top-level operator.
    let mut nesting = 0i32;
    let mut last_op: Option<(usize, usize)> = None;
    let mut idx = 0usize;
    let chars: Vec<(usize, char)> = masked.char_indices().collect();
    while idx < chars.len() {
        let (bpos, c) = chars[idx];
        match c {
            '(' | '[' => nesting += 1,
            ')' | ']' => nesting -= 1,
            '+' | '-' | '*' | '/' | '%' if nesting == 0 && idx > 0 => {
                last_op = Some((bpos, c.len_utf8()));
            }
            _ => {}
        }
        idx += 1;
    }
    if let Some((pos, len)) = last_op {
        let lhs = &e[..pos];
        let rhs = &e[pos + len..];
        let lt = infer_expr_type(lhs, text, extra, depth + 1);
        let rt = infer_expr_type(rhs, text, extra, depth + 1);
        if lt.as_deref() == Some("str") && rt.as_deref() == Some("str") {
            return Some("str".to_string());
        }
        if lt.as_deref() == Some("f64") || rt.as_deref() == Some("f64") {
            return Some("f64".to_string());
        }
        if lt.as_deref() == Some("i64") && rt.as_deref() == Some("i64") {
            return Some("i64".to_string());
        }
    }
    None
}

pub fn document_symbols(text: &str, uri: &str) -> Vec<Value> {
    let lines: Vec<&str> = text.lines().collect();
    declarations(text)
        .into_iter()
        .map(|decl| {
            let line_text = lines.get(decl.line).copied().unwrap_or("");
            json!({
                "name": decl.name,
                "kind": decl.kind.symbol_kind(),
                "location": location(uri, decl.line, line_text, decl.name_byte_col, decl.name_byte_col + decl.name.len()),
                // Container is the enclosing `fn` when a local sits inside one,
                // which is what makes the outline readable.
                "containerName": enclosing_function(text, decl.line).unwrap_or_default(),
            })
        })
        .collect()
}

fn enclosing_function(text: &str, line: usize) -> Option<String> {
    let lines: Vec<&str> = text.lines().collect();
    for i in (0..line).rev() {
        let code = blank_comments_and_strings(lines[i]);
        let t = code.trim_start();
        if let Some(rest) = t.strip_prefix("fn ") {
            let name: String = rest
                .trim_start()
                .chars()
                .take_while(|c| is_ident_char(*c))
                .collect();
            if !name.is_empty() {
                return Some(name);
            }
        }
    }
    None
}

/// Blanks comment/string contents in `text[..byte_end]`, preserving byte
/// offsets and newlines. Whole-text version of
/// [blank_comments_and_strings], for scanners that work across lines.
fn mask_prefix(text: &str, byte_end: usize) -> Vec<char> {
    let mut out: Vec<char> = Vec::with_capacity(byte_end);
    let mut chars = text[..byte_end].chars().peekable();
    let mut in_string = false;
    let mut in_block = false;
    let mut in_line = false;
    while let Some(c) = chars.next() {
        if in_line {
            out.push(if c == '\n' { '\n' } else { ' ' });
            if c == '\n' {
                in_line = false;
            }
            continue;
        }
        if in_block {
            if c == '*' && chars.peek() == Some(&'/') {
                chars.next();
                out.push(' ');
                out.push(' ');
                in_block = false;
                continue;
            }
            out.push(if c == '\n' { '\n' } else { ' ' });
            continue;
        }
        if in_string {
            if c == '\\' {
                out.push(' ');
                if let Some(n) = chars.next() {
                    out.push(if n == '\n' { '\n' } else { ' ' });
                }
                continue;
            }
            if c == '"' {
                out.push('"');
                in_string = false;
                continue;
            }
            out.push(if c == '\n' { '\n' } else { ' ' });
            continue;
        }
        if c == '#' || (c == '/' && chars.peek() == Some(&'/')) {
            in_line = true;
            out.push(' ');
            continue;
        }
        if c == '/' && chars.peek() == Some(&'*') {
            in_block = true;
            out.push(' ');
            continue;
        }
        out.push(c);
        if c == '"' {
            in_string = true;
        }
    }
    out
}

/// String-method spellings that lower to a `str_*` builtin (README:
/// `s.upper()` is exactly `str_to_upper(s)`).
const METHOD_ALIASES: &[(&str, &str)] = &[
    ("upper", "str_to_upper"),
    ("lower", "str_to_lower"),
    ("len", "str_length"),
    ("reverse", "str_reverse"),
    ("trim", "str_trim"),
    ("strip", "str_trim"),
    ("ltrim", "str_lstrip"),
    ("lstrip", "str_lstrip"),
    ("rtrim", "str_rstrip"),
    ("rstrip", "str_rstrip"),
    ("capitalize", "str_capitalize"),
    ("title", "str_title"),
    ("startswith", "str_starts_with"),
    ("starts_with", "str_starts_with"),
    ("endswith", "str_ends_with"),
    ("ends_with", "str_ends_with"),
    ("indexof", "str_index_of"),
    ("index_of", "str_index_of"),
    ("find", "str_index_of"),
    ("rfind", "str_last_index_of"),
    ("last_index_of", "str_last_index_of"),
    ("contains", "str_contains"),
    ("count", "str_count"),
    ("replace", "str_replace"),
    ("repeat", "str_repeat"),
    ("substring", "str_substring"),
    ("slice", "str_substring"),
    ("get", "str_char_at"),
    ("charat", "str_char_at"),
    ("char_at", "str_char_at"),
    ("is_empty", "str_is_empty"),
    ("isempty", "str_is_empty"),
    ("is_ascii", "str_is_ascii"),
    ("isascii", "str_is_ascii"),
    ("to_i64", "str_to_i64"),
    ("toi64", "str_to_i64"),
    ("to_f64", "str_to_f64"),
    ("tof64", "str_to_f64"),
    ("to_bool", "str_to_bool"),
    ("tobool", "str_to_bool"),
];

fn split_params(signature: &str) -> Vec<String> {
    let Some(open) = signature.find('(') else {
        return Vec::new();
    };
    let mut depth = 0i32;
    let mut close = None;
    for (i, c) in signature[open..].char_indices() {
        match c {
            '(' => depth += 1,
            ')' => {
                depth -= 1;
                if depth == 0 {
                    close = Some(open + i);
                    break;
                }
            }
            _ => {}
        }
    }
    let Some(close) = close else {
        return Vec::new();
    };
    let inner = &signature[open + 1..close];
    let mut parts = Vec::new();
    let mut cur = String::new();
    let mut d = 0i32;
    for c in inner.chars() {
        match c {
            '(' | '[' | '{' => {
                d += 1;
                cur.push(c);
            }
            ')' | ']' | '}' => {
                d -= 1;
                cur.push(c);
            }
            ',' if d == 0 => {
                parts.push(cur.trim().to_string());
                cur = String::new();
            }
            _ => cur.push(c),
        }
    }
    if !cur.trim().is_empty() {
        parts.push(cur.trim().to_string());
    }
    parts.into_iter().filter(|p| !p.is_empty()).collect()
}

/// Signature help at the cursor: the innermost unclosed call's signature
/// with the active parameter from comma counting. User functions get real
/// parameters from their declaration; builtins (names-only table) get a
/// generic label.
pub fn signature_help_with(text: &str, line: usize, character: usize, extra: &[Decl]) -> Option<Value> {
    let (byte_col, _) = split_position(text, line, character)?;
    let mut offset = 0usize;
    for l in text.lines().take(line) {
        offset += l.len() + 1;
    }
    offset = offset.saturating_add(byte_col).min(text.len());
    let masked = mask_prefix(text, offset);
    let mut depth = 0i32;
    let mut open: Option<usize> = None;
    for i in (0..masked.len()).rev() {
        match masked[i] {
            ')' => depth += 1,
            '(' => {
                if depth == 0 {
                    open = Some(i);
                    break;
                }
                depth -= 1;
            }
            _ => {}
        }
    }
    let open = open?;
    let mut end = open;
    while end > 0 && (masked[end - 1] == ' ' || masked[end - 1] == '\t') {
        end -= 1;
    }
    let mut start = end;
    while start > 0 && (is_ident_char(masked[start - 1]) || masked[start - 1] == '.') {
        start -= 1;
    }
    if start == end {
        return None;
    }
    let callee: String = masked[start..end].iter().collect();
    let method = callee.rsplit('.').next().unwrap_or(&callee);
    let mut active = 0usize;
    let mut d = 0i32;
    for &c in &masked[open + 1..] {
        match c {
            '(' | '[' | '{' => d += 1,
            ')' | ']' | '}' => d -= 1,
            ',' if d == 0 => active += 1,
            _ => {}
        }
    }
    let mut decls = declarations(text);
    decls.extend(extra.iter().cloned());
    if !callee.contains('.') {
        if let Some(decl) = decls
            .iter()
            .find(|x| x.kind == DeclKind::Function && x.name == method)
        {
            let label = decl
                .signature
                .trim()
                .trim_end_matches('{')
                .trim()
                .to_string();
            let parameters: Vec<Value> = split_params(&decl.signature)
                .iter()
                .map(|p| json!({"label": p}))
                .collect();
            let mut sig = json!({"label": label, "parameters": parameters});
            if !decl.doc.is_empty() {
                sig["documentation"] =
                    json!({"kind": "markdown", "value": decl.doc.join("\n")});
            }
            return Some(
                json!({"signatures": [sig], "activeSignature": 0, "activeParameter": active}),
            );
        }
    }
    let is_builtin = crate::builtins::BUILTINS.contains(&method)
        || crate::builtins::RAW_EXTERNALS.contains(&method)
        || METHOD_ALIASES
            .iter()
            .any(|(m, b)| *m == method && crate::builtins::BUILTINS.contains(b));
    if is_builtin {
        let alias_target = METHOD_ALIASES.iter().find(|(m, _)| *m == method).map(|(_, b)| *b);
        let sig = crate::builtins::builtin_signature(method)
            .or_else(|| alias_target.and_then(crate::builtins::builtin_signature));
        let (label, parameters) = match sig {
            Some(sig) => (
                sig.trim().trim_end_matches('{').trim().to_string(),
                split_params(sig).iter().map(|p| json!({"label": p})).collect::<Vec<Value>>(),
            ),
            None => (format!("{}(…)", callee), Vec::new()),
        };
        return Some(json!({
            "signatures": [{"label": label, "parameters": parameters}],
            "activeSignature": 0,
            "activeParameter": active
        }));
    }
    None
}

/// Every occurrence of the word under the cursor, for editor highlighting.
pub fn document_highlight(text: &str, line: usize, character: usize) -> Vec<Value> {
    let Some((name, _, _)) = word_at(text, line, character) else {
        return Vec::new();
    };
    let lines: Vec<&str> = text.lines().collect();
    references(text, &name)
        .into_iter()
        .map(|(l, start, end)| {
            let lt = lines.get(l).copied().unwrap_or("");
            json!({
                "range": {
                    "start": {"line": l, "character": utf16_col(lt, start)},
                    "end": {"line": l, "character": utf16_col(lt, end)}
                },
                "kind": 1
            })
        })
        .collect()
}

/// Brace/paren/bracket folding ranges (multi-line spans only). Tolerant of
/// imbalance mid-typing: unmatched closers are ignored.
pub fn folding_ranges(text: &str) -> Vec<Value> {
    let mut stack: Vec<(usize, char)> = Vec::new();
    let mut out: Vec<Value> = Vec::new();
    for (ln, raw) in text.lines().enumerate() {
        let code = blank_comments_and_strings(raw);
        for c in code.chars() {
            match c {
                '{' | '(' | '[' => stack.push((ln, c)),
                '}' | ')' | ']' => {
                    let want = match c {
                        '}' => '{',
                        ')' => '(',
                        _ => '[',
                    };
                    if let Some(pos) = stack.iter().rposition(|&(_, k)| k == want) {
                        let (start, _) = stack.remove(pos);
                        if ln > start {
                            out.push(json!({"startLine": start, "endLine": ln - 1}));
                        }
                    }
                }
                _ => {}
            }
        }
    }
    out.sort_by_key(|r| r["startLine"].as_u64().unwrap_or(0));
    out
}
/// Whole-word edits renaming `name` to `new_name` in one document,
/// outside comments and strings (via [references]).
pub fn rename_edits(text: &str, uri: &str, name: &str, new_name: &str) -> Vec<Value> {
    let lines: Vec<&str> = text.lines().collect();
    references(text, name)
        .into_iter()
        .map(|(l, start, end)| {
            let lt = lines.get(l).copied().unwrap_or("");
            json!({
                "range": location(uri, l, lt, start, end)["range"],
                "newText": new_name
            })
        })
        .collect()
}

/// Parameter-name inlay hints at user-function call sites
/// (`add(a: 1, b: 2)`), in the style of rust-analyzer/TypeScript.
/// Only arguments of functions declared in this document are hinted;
/// arguments already starting with `name:` and empty slots are skipped.
pub fn inlay_hints_with(text: &str, extra: &[Decl]) -> Vec<Value> {
    use std::collections::HashMap;
    let masked = mask_prefix(text, text.len());
    let lines: Vec<&str> = text.lines().collect();
    let mut line_starts: Vec<usize> = vec![0];
    for (i, c) in masked.iter().enumerate() {
        if *c == '\n' {
            line_starts.push(i + 1);
        }
    }
    let pos_of = |char_idx: usize| -> (usize, usize) {
        let line = match line_starts.binary_search(&char_idx) {
            Ok(l) => l,
            Err(l) => l.saturating_sub(1),
        };
        let lt = lines.get(line).copied().unwrap_or("");
        let col_chars = char_idx - line_starts.get(line).copied().unwrap_or(0);
        let byte_col = lt
            .char_indices()
            .nth(col_chars)
            .map(|(b, _)| b)
            .unwrap_or(lt.len());
        (line, utf16_col(lt, byte_col))
    };
    let mut param_decls: Vec<Decl> = extra.to_vec();
    param_decls.extend(declarations(text));
    let fn_params: HashMap<String, Vec<String>> = param_decls
        .into_iter()
        .filter(|d| d.kind == DeclKind::Function)
        .map(|d| (d.name.clone(), split_params(&d.signature)))
        .collect();
    let mut hints: Vec<Value> = Vec::new();
    let mut i = 0usize;
    'outer: while i < masked.len() {
        if !is_ident_start(masked[i]) {
            i += 1;
            continue;
        }
        let start = i;
        while i < masked.len() && is_ident_char(masked[i]) {
            i += 1;
        }
        let name: String = masked[start..i].iter().collect();
        let prev_ok = start == 0 || !(is_ident_char(masked[start - 1]) || masked[start - 1] == '.');
        let mut j = i;
        while j < masked.len() && (masked[j] == ' ' || masked[j] == '\t') {
            j += 1;
        }
        if !prev_ok || j >= masked.len() || masked[j] != '(' {
            continue;
        }
        let Some(params) = fn_params.get(&name) else {
            continue;
        };
        let mut depth = 0i32;
        let mut arg_start = j + 1;
        let mut arg_idx = 0usize;
        let mut k = j + 1;
        while k < masked.len() {
            match masked[k] {
                '(' | '[' | '{' => depth += 1,
                ')' | ']' | '}' => {
                    if depth == 0 {
                        break;
                    }
                    depth -= 1;
                }
                ',' if depth == 0 => {
                    if hints.len() >= 200 {
                        break 'outer;
                    }
                    push_arg_hint(&masked, &mut hints, params, arg_start, k, arg_idx, &pos_of);
                    arg_idx += 1;
                    arg_start = k + 1;
                }
                _ => {}
            }
            k += 1;
        }
        if k < masked.len() && hints.len() < 200 {
            push_arg_hint(&masked, &mut hints, params, arg_start, k, arg_idx, &pos_of);
        }
    }
    // Type hints for inferred locals, then closing-brace labels.
    {
        for decl in declarations(text) {
            if hints.len() >= 200 { break; }
            if decl.kind != DeclKind::Local || annotated_type(&decl).is_some() { continue; }
            let Some(ty) = local_decl_type(&decl, text, extra) else { continue; };
            let lt = lines.get(decl.line).copied().unwrap_or("");
            hints.push(json!({
                "position": {"line": decl.line, "character": utf16_col(lt, decl.name_byte_col + decl.name.len())},
                "label": format!(": {ty}"),
                "kind": 1
            }));
        }
        for decl in declarations(text) {
            if hints.len() >= 200 { break; }
            if decl.kind != DeclKind::Function { continue; }
            let (lo, hi) = fn_body_range(text, decl.line);
            if hi <= lo + 2 { continue; }
            let raw = text.lines().nth(hi).unwrap_or("");
            if !raw.trim_start().starts_with('}') { continue; }
            if let Some(bpos) = raw.find('}') {
                hints.push(json!({
                    "position": {"line": hi, "character": utf16_col(raw, bpos + 1)},
                    "label": format!(" {}", decl.name)
                }));
            }
        }
    }
    hints
}

fn push_arg_hint<F: Fn(usize) -> (usize, usize)>(
    masked: &[char],
    hints: &mut Vec<Value>,
    params: &[String],
    span_start: usize,
    span_end: usize,
    arg_idx: usize,
    pos_of: &F,
) {
    let Some(param) = params.get(arg_idx) else {
        return;
    };
    let param_name = param.split(':').next().unwrap_or("").trim();
    if param_name.is_empty() {
        return;
    }
    let mut p = span_start;
    while p < span_end && (masked[p] == ' ' || masked[p] == '\t' || masked[p] == '\n' || masked[p] == '\r') {
        p += 1;
    }
    if p >= span_end {
        return;
    }
    let arg_text: String = masked[p..span_end].iter().collect();
    if arg_text.trim_start().starts_with(&format!("{param_name}:")) {
        return;
    }
    let (line, character) = pos_of(p);
    hints.push(json!({
        "position": {"line": line, "character": character},
        "label": format!("{param_name}: "),
        "kind": 2
    }));
}
/// Raw import strings in the document, in order (`import "helper"` ->
/// `helper`, `import "std.json"` -> `std.json`).
pub fn imports_of(text: &str) -> Vec<String> {
    let mut out = Vec::new();
    for raw in text.lines() {
        let t = raw.trim_start();
        if let Some(rest) = t.strip_prefix("import") {
            let rest = rest.trim_start();
            if let Some(stripped) = rest.strip_prefix('"') {
                if let Some(end) = stripped.find('"') {
                    out.push(stripped[..end].to_string());
                }
            }
        }
    }
    out
}

/// Occurrences of `name` immediately called (`name(` after optional
/// whitespace), as (line, start_byte, end_byte) within their lines.
pub fn call_sites(text: &str, name: &str) -> Vec<(usize, usize, usize)> {
    let lines: Vec<&str> = text.lines().collect();
    references(text, name)
        .into_iter()
        .filter(|(l, _s, e)| {
            let lt = lines.get(*l).copied().unwrap_or("");
            let masked = blank_comments_and_strings(lt);
            masked[*e..]
                .chars()
                .find(|c| !c.is_whitespace())
                .map(|c| c == '(')
                .unwrap_or(false)
        })
        .collect()
}

/// (first_line, last_line) of a function body: from its declaration line
/// to the matching closing brace (brace scan over masked text).
pub fn fn_body_range(text: &str, decl_line: usize) -> (usize, usize) {
    let masked = mask_prefix(text, text.len());
    let mut line_starts: Vec<usize> = vec![0];
    for (i, c) in masked.iter().enumerate() {
        if *c == '\n' {
            line_starts.push(i + 1);
        }
    }
    let start_char = line_starts.get(decl_line).copied().unwrap_or(0);
    let mut open = None;
    for i in start_char..masked.len() {
        if masked[i] == '{' {
            open = Some(i);
            break;
        }
    }
    let Some(open) = open else {
        return (decl_line, decl_line);
    };
    let mut depth = 0i32;
    let mut j = open;
    while j < masked.len() {
        match masked[j] {
            '{' => depth += 1,
            '}' => {
                depth -= 1;
                if depth == 0 {
                    break;
                }
            }
            _ => {}
        }
        j += 1;
    }
    let close_char = j.min(masked.len().saturating_sub(1));
    let end_line = line_starts
        .partition_point(|&s| s <= close_char)
        .saturating_sub(1);
    (decl_line, end_line)
}

/// The function declaration whose body contains `line`, if any.
pub fn enclosing_fn_decl(text: &str, line: usize) -> Option<Decl> {
    declarations(text)
        .into_iter()
        .filter(|d| d.kind == DeclKind::Function)
        .find(|d| {
            let (_s, e) = fn_body_range(text, d.line);
            line >= d.line && line <= e
        })
}

fn decl_location(
    files: &[(String, String, Vec<Decl>)],
    furi: &str,
    decl: &Decl,
) -> Value {
    let text = files
        .iter()
        .find(|(u, _, _)| u == furi)
        .map(|(_, t, _)| t.as_str())
        .unwrap_or("");
    let lt = text.lines().nth(decl.line).unwrap_or("");
    location(furi, decl.line, lt, decl.name_byte_col, decl.name_byte_col + decl.name.len())
}

/// Best declaration location(s) for `name`: same file first, then files
/// the current document imports, then anywhere in the workspace index.
pub fn definition_locations(
    text: &str,
    uri: &str,
    line: usize,
    character: usize,
    files: &[(String, String, Vec<Decl>)],
) -> Vec<Value> {
    let Some((name, _, _)) = word_at(text, line, character) else {
        return Vec::new();
    };
    let here = declarations(text);
    if let Some(d) = here.iter().find(|d| d.name == name) {
        let lt = text.lines().nth(d.line).unwrap_or("");
        return vec![location(uri, d.line, lt, d.name_byte_col, d.name_byte_col + d.name.len())];
    }
    // Imported files: dotted/bare names resolve to a path suffix.
    let cur_dir = uri.rsplit_once('/').map(|(d, _)| d).unwrap_or("");
    for imp in imports_of(text) {
        let mod_path = imp.replace('.', "/");
        let suffix = format!("/{}.fl", mod_path);
        let same_dir_suffix = format!("{}/{}.fl", cur_dir, mod_path);
        let mut hits: Vec<&(String, String, Vec<Decl>)> = files
            .iter()
            .filter(|(u, _, _)| u.ends_with(&suffix) || u.ends_with(&same_dir_suffix) || u == &same_dir_suffix)
            .collect();
        hits.sort_by(|a, b| a.0.cmp(&b.0));
        for (furi, _ft, decls) in hits {
            if let Some(d) = decls.iter().find(|d| d.name == name) {
                return vec![decl_location(files, furi, d)];
            }
        }
    }
    // Anywhere in the workspace (first by uri).
    let mut all: Vec<&(String, String, Vec<Decl>)> = files
        .iter()
        .filter(|(_, _, decls)| decls.iter().any(|d| d.name == name))
        .collect();
    all.sort_by(|a, b| a.0.cmp(&b.0));
    match all.first() {
        Some((furi, _, decls)) => match decls.iter().find(|d| d.name == name) {
            Some(d) => vec![decl_location(files, furi, d)],
            None => Vec::new(),
        },
        None => Vec::new(),
    }
}

/// Locations of every occurrence of `name` across the given files.
pub fn references_locations(files: &[(String, String, Vec<Decl>)], name: &str) -> Vec<Value> {
    let mut out = Vec::new();
    for (furi, ftext, _) in files {
        let lines: Vec<&str> = ftext.lines().collect();
        for (l, s, e) in references(ftext, name) {
            let lt = lines.get(l).copied().unwrap_or("");
            out.push(location(furi, l, lt, s, e));
        }
    }
    out
}

/// Type-definition: if the word is a type name, its declaration; if it is
/// a variable, the declaration of its annotated/inferred type when known.
pub fn type_definition_locations(
    text: &str,
    uri: &str,
    line: usize,
    character: usize,
    files: &[(String, String, Vec<Decl>)],
) -> Vec<Value> {
    let Some((name, _, _)) = word_at(text, line, character) else {
        return Vec::new();
    };
    let here = declarations(text);
    let type_name_of = |decl: &Decl| -> Option<String> {
        // `name: Type = ...` / `name: Type,` / param `name: Type`
        let sig = &decl.signature;
        let after = sig.get(decl.name.len()..).unwrap_or("");
        let after = after.trim_start();
        let after = after.strip_prefix(':')?;
        after
            .trim_start()
            .chars()
            .take_while(|c| is_ident_char(*c) || *c == '<')
            .take_while(|c| *c != '<' || true)
            .collect::<String>()
            .split('<')
            .next()
            .map(|s| s.trim().to_string())
            .filter(|s| !s.is_empty())
    };
    let lookup_type = |tname: &str| -> Vec<Value> {
        if let Some(d) = here
            .iter()
            .find(|d| d.name == tname && (d.kind == DeclKind::Struct || d.kind == DeclKind::Enum))
        {
            let lt = text.lines().nth(d.line).unwrap_or("");
            return vec![location(uri, d.line, lt, d.name_byte_col, d.name_byte_col + d.name.len())];
        }
        let mut all: Vec<&(String, String, Vec<Decl>)> = files
            .iter()
            .filter(|(_, _, decls)| {
                decls.iter().any(|d| {
                    d.name == tname && (d.kind == DeclKind::Struct || d.kind == DeclKind::Enum)
                })
            })
            .collect();
        all.sort_by(|a, b| a.0.cmp(&b.0));
        match all.first() {
            Some((furi, _, decls)) => match decls
                .iter()
                .find(|d| d.name == tname && (d.kind == DeclKind::Struct || d.kind == DeclKind::Enum))
            {
                Some(d) => vec![decl_location(files, furi, d)],
                None => Vec::new(),
            },
            None => Vec::new(),
        }
    };
    // Word is itself a type name?
    let direct = lookup_type(&name);
    if !direct.is_empty() {
        return direct;
    }
    // Word is a variable: resolve through its declaration/parameter type.
    if let Some(d) = here.iter().find(|d| d.name == name) {
        if let Some(t) = type_name_of(d) {
            return lookup_type(&t);
        }
    }
    if let Some(enclosing) = enclosing_fn_decl(text, line) {
        for p in split_params(&enclosing.signature) {
            let pname = p.split(':').next().unwrap_or("").trim();
            if pname == name {
                if let Some(t) = p.split(':').nth(1).map(|s| {
                    s.trim()
                        .chars()
                        .take_while(|c| is_ident_char(*c))
                        .collect::<String>()
                }) {
                    if !t.is_empty() {
                        return lookup_type(&t);
                    }
                }
            }
        }
    }
    Vec::new()
}

/// Go-to-implementation for trait methods: free functions with the same
/// name (and at least one typed parameter), excluding the trait's own
/// signature declaration (which carries `self`).
pub fn implementation_locations(
    text: &str,
    line: usize,
    character: usize,
    files: &[(String, String, Vec<Decl>)],
) -> Vec<Value> {
    let Some((name, _, _)) = word_at(text, line, character) else {
        return Vec::new();
    };
    let mut out = Vec::new();
    for (furi, _ft, decls) in files {
        for d in decls {
            if d.kind != DeclKind::Function || d.name != name {
                continue;
            }
            if d.signature.contains("(self)") {
                continue;
            }
            if split_params(&d.signature).is_empty() {
                continue;
            }
            out.push(decl_location(files, furi, d));
        }
    }
    out.sort_by(|a, b| {
        let ua = a["uri"].as_str().unwrap_or("");
        let ub = b["uri"].as_str().unwrap_or("");
        let la = a["range"]["start"]["line"].as_u64().unwrap_or(0);
        let lb = b["range"]["start"]["line"].as_u64().unwrap_or(0);
        (ua, la).cmp(&(ub, lb))
    });
    out
}

// ---- Semantic tokens -------------------------------------------------
// Legend indices: 0 type, 1 struct, 2 enum, 3 function, 4 parameter,
// 5 variable, 6 property, 7 keyword. Modifier bit 0 (value 1) =
// declaration. Classification is declaration-driven over masked text
// (comments/strings blanked), so it stays correct on half-typed code.
pub const SEMANTIC_TOKEN_TYPES: &[&str] = &[
    "type", "struct", "enum", "function", "parameter", "variable", "property", "keyword",
];
pub const SEMANTIC_TOKEN_MODIFIERS: &[&str] = &["declaration"];

pub fn semantic_tokens(text: &str) -> Vec<(u32, u32, u32, u32, u32)> {
    use std::collections::{HashMap, HashSet};
    let decls = declarations(text);
    let mut decl_at: HashMap<(usize, usize), (u32, u32)> = HashMap::new();
    let mut struct_names: HashSet<&str> = HashSet::new();
    let mut enum_names: HashSet<&str> = HashSet::new();
    let mut fn_names: HashSet<&str> = HashSet::new();
    let mut fn_param_ranges: Vec<(usize, usize, Vec<String>)> = Vec::new();
    for d in &decls {
        let ty = match d.kind {
            DeclKind::Function => 3,
            DeclKind::Struct => 1,
            DeclKind::Enum => 2,
            DeclKind::Local => 5,
        };
        decl_at.insert((d.line, d.name_byte_col), (ty, 1));
        match d.kind {
            DeclKind::Struct => {
                struct_names.insert(d.name.as_str());
            }
            DeclKind::Enum => {
                enum_names.insert(d.name.as_str());
            }
            DeclKind::Function => {
                fn_names.insert(d.name.as_str());
                let params: Vec<String> = split_params(&d.signature)
                    .iter()
                    .map(|p| p.split(':').next().unwrap_or("").trim().to_string())
                    .filter(|s| !s.is_empty())
                    .collect();
                let (_s, e) = fn_body_range(text, d.line);
                fn_param_ranges.push((d.line, e, params));
            }
            DeclKind::Local => {}
        }
    }
    let lines: Vec<&str> = text.lines().collect();
    let mut out: Vec<(u32, u32, u32, u32, u32)> = Vec::new();
    for (ln, raw) in lines.iter().enumerate() {
        let masked = blank_comments_and_strings(raw);
        let mut param_decl_cols: HashSet<usize> = HashSet::new();
        for (lo, _hi, params) in &fn_param_ranges {
            if *lo == ln {
                if let Some(open) = masked.find('(') {
                    let mut from = open;
                    for pname in params {
                        if let Some(rel) = masked[from..].find(pname.as_str()) {
                            let bcol = from + rel;
                            let before_ok = bcol == 0
                                || !masked[..bcol].chars().last().map(is_ident_char).unwrap_or(false);
                            let after_ok = masked[bcol + pname.len()..]
                                .chars()
                                .next()
                                .map(|c| !is_ident_char(c))
                                .unwrap_or(true);
                            if before_ok && after_ok {
                                param_decl_cols.insert(bcol);
                                from = bcol + pname.len();
                            }
                        }
                    }
                }
            }
        }
        let chars: Vec<(usize, char)> = masked.char_indices().collect();
        let mut i = 0usize;
        while i < chars.len() {
            let (bstart, c) = chars[i];
            if !is_ident_start(c) {
                i += 1;
                continue;
            }
            let start = i;
            while i < chars.len() && is_ident_char(chars[i].1) {
                i += 1;
            }
            let bend = if i < chars.len() { chars[i].0 } else { masked.len() };
            let word: String = chars[start..i].iter().map(|(_, ch)| *ch).collect();
            let prev = masked[..bstart].trim_end().chars().last();
            let next = masked[bend..].chars().find(|ch| !ch.is_whitespace());
            let (ty, mods): (u32, u32) = if let Some(&(t, m)) = decl_at.get(&(ln, bstart)) {
                (t, m)
            } else if param_decl_cols.contains(&bstart) {
                (4, 1)
            } else if KEYWORDS.iter().any(|(k, role)| *k == word && role.starts_with("type:"))
                || word == "bytes"
                || word == "void"
            {
                (0, 0)
            } else if KEYWORDS.iter().any(|(k, _)| *k == word) {
                (7, 0)
            } else if prev == Some('.') {
                (6, 0)
            } else if next == Some('(') {
                (3, 0)
            } else if fn_param_ranges
                .iter()
                .any(|(lo, hi, ps)| ln >= *lo && ln <= *hi && ps.iter().any(|p| p == &word))
            {
                (4, 0)
            } else if struct_names.contains(word.as_str()) {
                (1, 0)
            } else if enum_names.contains(word.as_str()) {
                (2, 0)
            } else if fn_names.contains(word.as_str()) {
                (3, 0)
            } else {
                (5, 0)
            };
            let col = utf16_col(raw, bstart) as u32;
            let end = utf16_col(raw, bend) as u32;
            out.push((ln as u32, col, end - col, ty, mods));
        }
    }
    out
}

// ---- Scoped rename (locals + parameters) -----------------------------
/// The renameable symbol at the cursor and its scope: None scope =
/// whole file (top-level decls, top-level locals); Some((lo, hi)) =
/// only lines lo..=hi (the enclosing function body) for locals/params.
pub fn rename_scope(
    text: &str,
    line: usize,
    character: usize,
) -> Option<(String, Option<(usize, usize)>)> {
    let (name, _, _) = word_at(text, line, character)?;
    let decls = declarations(text);
    // A local: prefer the declaration inside the cursor's function
    // (same-named locals elsewhere are different bindings), and scope
    // the rename to the innermost enclosing block.
    if let Some(enc) = enclosing_fn_decl(text, line) {
        let (lo, hi) = fn_body_range(text, enc.line);
        if let Some(d) = decls
            .iter()
            .find(|d| d.kind == DeclKind::Local && d.name == name && d.line >= lo && d.line <= hi)
        {
            return Some((name, Some(innermost_block_range(text, d.line))));
        }
    }
    if let Some(d) = decls.iter().find(|d| d.name == name) {
        if d.kind != DeclKind::Local {
            return Some((name, None));
        }
        if enclosing_fn_decl(text, d.line).is_some() {
            return Some((name, Some(innermost_block_range(text, d.line))));
        }
        return Some((name, None));
    }
    if let Some(enc) = enclosing_fn_decl(text, line) {
        let is_param = split_params(&enc.signature)
            .iter()
            .any(|p| p.split(':').next().unwrap_or("").trim() == name);
        if is_param {
            return Some((name, Some(fn_body_range(text, enc.line))));
        }
    }
    None
}

pub fn scoped_references(
    text: &str,
    name: &str,
    scope: Option<(usize, usize)>,
) -> Vec<(usize, usize, usize)> {
    references(text, name)
        .into_iter()
        .filter(|(l, _, _)| match scope {
            Some((lo, hi)) => *l >= lo && *l <= hi,
            None => true,
        })
        .collect()
}

pub fn rename_edits_scoped(
    text: &str,
    uri: &str,
    name: &str,
    new_name: &str,
    scope: Option<(usize, usize)>,
) -> Vec<Value> {
    let lines: Vec<&str> = text.lines().collect();
    scoped_references(text, name, scope)
        .into_iter()
        .map(|(l, start, end)| {
            let lt = lines.get(l).copied().unwrap_or("");
            json!({
                "range": location(uri, l, lt, start, end)["range"],
                "newText": new_name
            })
        })
        .collect()
}

/// Linked-editing ranges for the symbol at the cursor (its scope only).
pub fn linked_editing_ranges(text: &str, line: usize, character: usize) -> Option<Value> {
    let (name, scope) = rename_scope(text, line, character)?;
    let lines: Vec<&str> = text.lines().collect();
    let ranges: Vec<Value> = scoped_references(text, &name, scope)
        .into_iter()
        .map(|(l, s, e)| {
            let lt = lines.get(l).copied().unwrap_or("");
            location("", l, lt, s, e)["range"].clone()
        })
        .collect();
    if ranges.is_empty() {
        None
    } else {
        Some(json!({"ranges": ranges}))
    }
}

// ---- Call hierarchy ---------------------------------------------------
fn hierarchy_item(uri: &str, decl: &Decl, text: &str) -> Value {
    let lt = text.lines().nth(decl.line).unwrap_or("");
    let loc = location(
        uri,
        decl.line,
        lt,
        decl.name_byte_col,
        decl.name_byte_col + decl.name.len(),
    );
    json!({
        "name": decl.name,
        "kind": decl.kind.symbol_kind(),
        "uri": uri,
        "range": loc["range"],
        "selectionRange": loc["range"],
        "detail": decl.signature
    })
}

fn call_sites_in(
    text: &str,
    name: &str,
    lo: usize,
    hi: usize,
) -> Vec<(usize, usize, usize)> {
    call_sites(text, name)
        .into_iter()
        .filter(|(l, _, _)| *l >= lo && *l <= hi)
        .collect()
}

fn sites_as_ranges(text: &str, sites: &[(usize, usize, usize)]) -> Vec<Value> {
    let lines: Vec<&str> = text.lines().collect();
    sites
        .iter()
        .map(|&(l, s, e)| {
            let lt = lines.get(l).copied().unwrap_or("");
            location("", l, lt, s, e)["range"].clone()
        })
        .collect()
}

pub fn call_hierarchy_prepare(
    text: &str,
    uri: &str,
    line: usize,
    character: usize,
    files: &[(String, String, Vec<Decl>)],
) -> Vec<Value> {
    let Some((name, _, _)) = word_at(text, line, character) else {
        return Vec::new();
    };
    if let Some(d) = declarations(text)
        .iter()
        .find(|d| d.kind == DeclKind::Function && d.name == name)
    {
        return vec![hierarchy_item(uri, d, text)];
    }
    for (furi, ftext, decls) in files {
        if let Some(d) = decls
            .iter()
            .find(|d| d.kind == DeclKind::Function && d.name == name)
        {
            return vec![hierarchy_item(furi, d, ftext)];
        }
    }
    Vec::new()
}

pub fn call_hierarchy_incoming(
    name: &str,
    files: &[(String, String, Vec<Decl>)],
) -> Vec<Value> {
    let mut out = Vec::new();
    for (furi, ftext, decls) in files {
        let decl_sites: std::collections::HashSet<(usize, usize)> = decls
            .iter()
            .filter(|d| d.kind == DeclKind::Function)
            .map(|d| (d.line, d.name_byte_col))
            .collect();
        let sites: Vec<(usize, usize, usize)> = call_sites(ftext, name)
            .into_iter()
            .filter(|(l, s, _)| !decl_sites.contains(&(*l, *s)))
            .collect();
        if sites.is_empty() {
            continue;
        }
        for d in decls.iter().filter(|d| d.kind == DeclKind::Function) {
            let (lo, hi) = fn_body_range(ftext, d.line);
            let mine: Vec<(usize, usize, usize)> = sites
                .iter()
                .copied()
                .filter(|(l, _, _)| *l >= lo && *l <= hi)
                .collect();
            if mine.is_empty() {
                continue;
            }
            out.push(json!({
                "from": hierarchy_item(furi, d, ftext),
                "fromRanges": sites_as_ranges(ftext, &mine)
            }));
        }
    }
    out
}

pub fn call_hierarchy_outgoing(
    item: &Value,
    files: &[(String, String, Vec<Decl>)],
) -> Vec<Value> {
    let name = item["name"].as_str().unwrap_or("");
    let uri = item["uri"].as_str().unwrap_or("");
    let Some((furi, ftext, decls)) = files.iter().find(|(u, _, _)| u == uri) else {
        return Vec::new();
    };
    let _ = furi;
    let Some(target) = decls
        .iter()
        .find(|d| d.kind == DeclKind::Function && d.name == name)
    else {
        return Vec::new();
    };
    let (lo, hi) = fn_body_range(ftext, target.line);
    let mut callees: Vec<String> = Vec::new();
    {
        let masked = mask_prefix(ftext, ftext.len());
        let mut line_starts: Vec<usize> = vec![0];
        for (i, c) in masked.iter().enumerate() {
            if *c == '\n' {
                line_starts.push(i + 1);
            }
        }
        let start_at = line_starts.get(lo).copied().unwrap_or(0);
        let end_at = line_starts.get(hi + 1).copied().unwrap_or(masked.len());
        let mut i = start_at;
        while i < end_at && i < masked.len() {
            if is_ident_start(masked[i]) {
                let s = i;
                while i < masked.len() && is_ident_char(masked[i]) {
                    i += 1;
                }
                let w: String = masked[s..i].iter().collect();
                let prev_ok = s == 0 || !(is_ident_char(masked[s - 1]) || masked[s - 1] == '.');
                let mut j = i;
                while j < masked.len() && (masked[j] == ' ' || masked[j] == '\t') {
                    j += 1;
                }
                if prev_ok && j < masked.len() && masked[j] == '(' && !callees.contains(&w) {
                    callees.push(w);
                }
            } else {
                i += 1;
            }
        }
    }
    callees
        .iter()
        .filter_map(|callee| {
            let sites: Vec<(usize, usize, usize)> = call_sites_in(ftext, callee, lo, hi)
                .into_iter()
                .filter(|(l, s, _)| !(*l == target.line && *s == target.name_byte_col))
                .collect();
            if sites.is_empty() {
                return None;
            }
            let from_ranges = sites_as_ranges(ftext, &sites);
            let to = files
                .iter()
                .find_map(|(furi, ft, ds)| {
                    ds.iter()
                        .find(|d| d.kind == DeclKind::Function && &d.name == callee)
                        .map(|d| hierarchy_item(furi, d, ft))
                })
                .unwrap_or_else(|| {
                    json!({
                        "name": callee,
                        "kind": 12,
                        "uri": uri,
                        "range": from_ranges.first().cloned().unwrap_or(Value::Null),
                        "selectionRange": from_ranges.first().cloned().unwrap_or(Value::Null),
                        "detail": "builtin or unresolved in the workspace index"
                    })
                });
            Some(json!({"to": to, "fromRanges": from_ranges}))
        })
        .collect()
}

// ---- Traits + type hierarchy ------------------------------------------
pub struct TraitBlock {
    pub name: String,
    pub line: usize,
    pub name_byte_col: usize,
    pub methods: Vec<String>,
}

pub fn trait_blocks(text: &str) -> Vec<TraitBlock> {
    let lines: Vec<&str> = text.lines().collect();
    let mut out = Vec::new();
    let mut i = 0usize;
    while i < lines.len() {
        let masked = blank_comments_and_strings(lines[i]);
        let t = masked.trim_start();
        if let Some(rest) = t.strip_prefix("trait ") {
            let name: String = rest
                .trim_start()
                .chars()
                .take_while(|c| is_ident_char(*c))
                .collect();
            if !name.is_empty() {
                let indent = masked.len() - t.len();
                let skipped = rest.len() - rest.trim_start().len();
                let name_byte_col = lines[i]
                    .char_indices()
                    .nth(indent + 6 + skipped)
                    .map(|(b, _)| b)
                    .unwrap_or(indent + 6);
                let mut depth = 0i32;
                let mut started = false;
                let mut methods = Vec::new();
                let mut j = i;
                while j < lines.len() {
                    let m = blank_comments_and_strings(lines[j]);
                    for c in m.chars() {
                        if c == '{' {
                            depth += 1;
                            started = true;
                        } else if c == '}' {
                            depth -= 1;
                        }
                    }
                    if j > i {
                        let tt = m.trim_start();
                        if let Some(r) = tt.strip_prefix("fn ") {
                            let mn: String = r
                                .trim_start()
                                .chars()
                                .take_while(|c| is_ident_char(*c))
                                .collect();
                            if !mn.is_empty() {
                                methods.push(mn);
                            }
                        }
                    }
                    if started && depth <= 0 {
                        break;
                    }
                    j += 1;
                }
                out.push(TraitBlock {
                    name,
                    line: i,
                    name_byte_col,
                    methods,
                });
                i = j + 1;
                continue;
            }
        }
        i += 1;
    }
    out
}

fn first_param_type(sig: &str) -> Option<String> {
    let params = split_params(sig);
    let first = params.first()?;
    let ty = first.split(':').nth(1)?;
    let name: String = ty
        .trim()
        .trim_start_matches('&')
        .chars()
        .take_while(|c| is_ident_char(*c))
        .collect();
    if name.is_empty() {
        None
    } else {
        Some(name)
    }
}

fn trait_item_value(uri: &str, tb: &TraitBlock, text: &str) -> Value {
    let lt = text.lines().nth(tb.line).unwrap_or("");
    let loc = location(
        uri,
        tb.line,
        lt,
        tb.name_byte_col,
        tb.name_byte_col + tb.name.len(),
    );
    json!({
        "name": tb.name,
        "kind": 8,
        "uri": uri,
        "range": loc["range"],
        "selectionRange": loc["range"],
        "detail": "trait"
    })
}

pub fn type_hierarchy_prepare(
    text: &str,
    uri: &str,
    line: usize,
    character: usize,
    files: &[(String, String, Vec<Decl>)],
) -> Vec<Value> {
    let Some((name, _, _)) = word_at(text, line, character) else {
        return Vec::new();
    };
    if let Some(d) = declarations(text)
        .iter()
        .find(|d| d.name == name && (d.kind == DeclKind::Struct || d.kind == DeclKind::Enum))
    {
        return vec![hierarchy_item(uri, d, text)];
    }
    if let Some(tb) = trait_blocks(text).iter().find(|t| t.name == name) {
        return vec![trait_item_value(uri, tb, text)];
    }
    for (furi, ftext, decls) in files {
        if let Some(d) = decls
            .iter()
            .find(|d| d.name == name && (d.kind == DeclKind::Struct || d.kind == DeclKind::Enum))
        {
            return vec![hierarchy_item(furi, d, ftext)];
        }
        if let Some(tb) = trait_blocks(ftext).iter().find(|t| t.name == name) {
            return vec![trait_item_value(furi, tb, ftext)];
        }
    }
    Vec::new()
}

pub fn type_hierarchy_supertypes(
    item: &Value,
    files: &[(String, String, Vec<Decl>)],
) -> Vec<Value> {
    let name = item["name"].as_str().unwrap_or("");
    let mut impl_methods: Vec<String> = Vec::new();
    for (_, _, decls) in files {
        for d in decls.iter().filter(|d| d.kind == DeclKind::Function) {
            if first_param_type(&d.signature).as_deref() == Some(name)
                && !impl_methods.contains(&d.name)
            {
                impl_methods.push(d.name.clone());
            }
        }
    }
    let mut out = Vec::new();
    for (furi, ftext, _) in files {
        for tb in trait_blocks(ftext) {
            if tb.methods.iter().any(|m| impl_methods.contains(m)) {
                out.push(trait_item_value(furi, &tb, ftext));
            }
        }
    }
    out
}

pub fn type_hierarchy_subtypes(
    item: &Value,
    files: &[(String, String, Vec<Decl>)],
) -> Vec<Value> {
    let name = item["name"].as_str().unwrap_or("");
    let mut trait_methods: Vec<String> = Vec::new();
    for (_, ftext, _) in files {
        for tb in trait_blocks(ftext) {
            if tb.name == name {
                for m in tb.methods {
                    if !trait_methods.contains(&m) {
                        trait_methods.push(m);
                    }
                }
            }
        }
    }
    if trait_methods.is_empty() {
        return Vec::new();
    }
    let mut out = Vec::new();
    for (furi, ftext, decls) in files {
        for d in decls.iter().filter(|d| d.kind == DeclKind::Struct) {
            let implements = decls.iter().any(|f| {
                f.kind == DeclKind::Function
                    && first_param_type(&f.signature).as_deref() == Some(d.name.as_str())
                    && trait_methods.contains(&f.name)
            });
            if implements {
                out.push(hierarchy_item(furi, d, ftext));
            }
        }
    }
    out
}

// ---- Workspace symbols over the index ----------------------------------
pub fn workspace_symbol_locations(
    files: &[(String, String, Vec<Decl>)],
    query: &str,
) -> Vec<Value> {
    let q = query.to_lowercase();
    let mut out = Vec::new();
    for (furi, ftext, decls) in files {
        for d in decls {
            if !q.is_empty() && !d.name.to_lowercase().contains(&q) {
                continue;
            }
            out.push(json!({
                "name": d.name,
                "kind": d.kind.symbol_kind(),
                "location": decl_location(files, furi, d),
                "containerName": enclosing_function(ftext, d.line).unwrap_or_default()
            }));
            if out.len() >= 10000 {
                return out;
            }
        }
    }
    out
}
// ---- Scoped symbols, postfix receiver, inline completion --------------
/// Innermost brace block (line range) containing `target_line`.
pub fn innermost_block_range(text: &str, target_line: usize) -> (usize, usize) {
    let masked = mask_prefix(text, text.len());
    let mut stack: Vec<usize> = Vec::new();
    let mut best: Option<(usize, usize)> = None;
    let mut line = 0usize;
    for c in &masked {
        match c {
            '\n' => line += 1,
            '{' => stack.push(line),
            '}' => {
                if let Some(open) = stack.pop() {
                    if target_line >= open && target_line <= line {
                        let better = match best {
                            None => true,
                            Some((o, cl)) => (line - open) < (cl - o),
                        };
                        if better {
                            best = Some((open, line));
                        }
                    }
                }
            }
            _ => {}
        }
    }
    best.unwrap_or((0, usize::MAX))
}

/// Byte span of the receiver expression ending just before the dot at
/// `end` (an identifier, call/index chain, on one line), if simple.
pub fn receiver_span(line: &str, end: usize) -> Option<(usize, usize)> {
    let bytes = line.as_bytes();
    if end == 0 || end > bytes.len() {
        return None;
    }
    let mut i = end;
    loop {
        let mut j = i;
        while j > 0 && (bytes[j - 1].is_ascii_alphanumeric() || bytes[j - 1] == b'_') {
            j -= 1;
        }
        if j < i {
            i = j;
        } else if i > 0 && (bytes[i - 1] == b')' || bytes[i - 1] == b']') {
            let (open, close) = if bytes[i - 1] == b')' {
                (b'(', b')')
            } else {
                (b'[', b']')
            };
            let mut depth = 0i32;
            let mut k = i;
            while k > 0 {
                k -= 1;
                if bytes[k] == close {
                    depth += 1;
                } else if bytes[k] == open {
                    depth -= 1;
                    if depth == 0 {
                        break;
                    }
                }
            }
            if depth != 0 {
                return None;
            }
            i = k;
            let mut j = i;
            while j > 0 && (bytes[j - 1].is_ascii_alphanumeric() || bytes[j - 1] == b'_') {
                j -= 1;
            }
            i = j;
        } else {
            return None;
        }
        if i > 0 && bytes[i - 1] == b'.' {
            i -= 1;
            continue;
        }
        break;
    }
    if i == end {
        None
    } else {
        Some((i, end))
    }
}

fn postfix_bodies(recv: &str) -> Vec<(&'static str, String)> {
    vec![
        ("if", format!("if {recv} {{\n\t$0\n}}")),
        ("while", format!("while {recv} {{\n\t$0\n}}")),
        ("for", format!("for ${{1:x}} in {recv} {{\n\t$0\n}}")),
        ("return", format!("return {recv}")),
        ("print", format!("print({recv})")),
        ("match", format!("match {recv} {{\n\t$0\n}}")),
    ]
}

/// Ghost-text inline completion (LSP 3.18): small context suggestions
/// for blank lines inside a function and just after an opening brace.
pub fn inline_completions(text: &str, line: usize, character: usize) -> Option<Value> {
    let (byte_col, _) = split_position(text, line, character)?;
    let mut offset = 0usize;
    for l in text.lines().take(line) {
        offset += l.len() + 1;
    }
    offset = offset.saturating_add(byte_col).min(text.len());
    if !matches!(scan_state_at(text, offset), ScanState::Code) {
        return None;
    }
    let raw = text.lines().nth(line).unwrap_or("");
    let before = &raw[..byte_col.min(raw.len())];
    let mut items: Vec<Value> = Vec::new();
    if before.trim().is_empty() && enclosing_fn_decl(text, line).is_some() {
        items.push(json!({
            "insertText": "print($0)",
            "insertTextFormat": 2,
            "filterText": "print",
            "kind": 3,
            "detail": "ghost text: print a value"
        }));
    }
    if before.trim_end().ends_with('{') {
        items.push(json!({
            "insertText": "\n\t$0\n}",
            "insertTextFormat": 2,
            "filterText": "block",
            "detail": "ghost text: block body"
        }));
    }
    if items.is_empty() {
        None
    } else {
        Some(json!({"items": items}))
    }
}