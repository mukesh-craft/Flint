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
            out.push(if c == '\t' { '\t' } else { ' ' });
            i += 1;
            continue;
        }
        if in_string {
            if c == '\\' {
                out.push(' ');
                out.push(if next == '\t' { '\t' } else { ' ' });
                i += 2;
                continue;
            }
            if c == '"' {
                out.push('"');
                in_string = false;
                i += 1;
                continue;
            }
            out.push(if c == '\t' { '\t' } else { ' ' });
            i += 1;
            continue;
        }
        if c == '#' || (c == '/' && next == '/') {
            for _ in i..bytes.len() {
                out.push(' ');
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

/// Completion items: keywords, literals, declarations in the buffer, then
/// registered builtins. Sorted by kind so the list is stable across keystrokes.
pub fn completion_items(text: &str) -> Vec<Value> {
    let mut items: Vec<Value> = Vec::new();

    for (kw, role) in KEYWORDS {
        items.push(
            json!({"label": kw, "kind": super::protocol::completion_kind::KEYWORD, "detail": role}),
        );
    }
    for (lit, role) in LITERALS {
        items.push(json!({"label": lit, "kind": super::protocol::completion_kind::KEYWORD, "detail": role}));
    }
    for decl in declarations(text) {
        let mut item = json!({
            "label": decl.name,
            "kind": decl.kind.completion_kind(),
            "detail": format!("{} declared at line {}", decl.kind.label(), decl.line + 1),
        });
        item["documentation"] = json!(decl.signature);
        items.push(item);
    }
    for b in crate::builtins::BUILTINS {
        items.push(json!({"label": b, "kind": super::protocol::completion_kind::FUNCTION, "detail": "builtin"}));
    }
    // The short AI/tensor families (ag_*, adam_*, ...) are registered without
    // a prefix, so they are completed as externals with their own detail.
    for b in crate::builtins::RAW_EXTERNALS {
        items.push(json!({"label": b, "kind": super::protocol::completion_kind::FUNCTION, "detail": "C-ABI external"}));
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
    if let Some(b) = crate::builtins::BUILTINS.iter().find(|b| **b == name) {
        return Some(
            json!({"contents": {"kind": "markdown", "value": format!("`{b}` — Flint runtime builtin")}}),
        );
    }
    if let Some(b) = crate::builtins::RAW_EXTERNALS.iter().find(|b| **b == name) {
        return Some(
            json!({"contents": {"kind": "markdown", "value": format!("`{b}` — C-ABI external")}}),
        );
    }
    let decls = declarations(text);
    if let Some(decl) = decls.iter().find(|d| d.name == name) {
        let mut value = String::new();
        if !decl.doc.is_empty() {
            value.push_str(&decl.doc.join("\n"));
            value.push_str("\n\n");
        }
        value.push_str(&format!("```flint\n{}\n```", decl.signature));
        return Some(json!({"contents": {"kind": "markdown", "value": value}}));
    }
    None
}

pub fn definition_for(text: &str, uri: &str, line: usize, character: usize) -> Option<Value> {
    let (name, _, _) = word_at(text, line, character)?;
    let lines: Vec<&str> = text.lines().collect();
    let decl = declarations(text).into_iter().find(|d| d.name == name)?;
    let line_text = lines.get(decl.line).copied().unwrap_or("");
    Some(json!([location(
        uri,
        decl.line,
        line_text,
        decl.name_byte_col,
        decl.name_byte_col + name.len()
    )]))
}

pub fn references_for(text: &str, uri: &str, line: usize, character: usize) -> Vec<Value> {
    let lines: Vec<&str> = text.lines().collect();
    let Some((name, _, _)) = word_at(text, line, character) else {
        return Vec::new();
    };
    references(text, &name)
        .into_iter()
        .map(|(l, start, end)| {
            let line_text = lines.get(l).copied().unwrap_or("");
            location(uri, l, line_text, start, end)
        })
        .collect()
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
pub fn signature_help(text: &str, line: usize, character: usize) -> Option<Value> {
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
    let decls = declarations(text);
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
        return Some(json!({
            "signatures": [{"label": format!("{}(…)", callee), "parameters": []}],
            "activeSignature": 0,
            "activeParameter": 0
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
/// The renameable symbol under the cursor: a top-level `fn`/`struct`/`enum`
/// name. Locals are refused on purpose — another same-named local in a
/// different scope is a different binding, and whole-word renaming it would
/// silently corrupt the other scope. (Rust-analyzer/gopls refuse or scope
/// renames the same way; a wrong rename is worse than no rename.)
pub fn rename_target(text: &str, line: usize, character: usize) -> Option<String> {
    let (name, _, _) = word_at(text, line, character)?;
    let decl = declarations(text).into_iter().find(|d| d.name == name)?;
    if decl.kind == DeclKind::Local {
        return None;
    }
    Some(name)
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
pub fn inlay_hints(text: &str) -> Vec<Value> {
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
    let fn_params: HashMap<String, Vec<String>> = declarations(text)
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
        "kind": 1
    }));
}
