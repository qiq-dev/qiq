//! `qiq fmt`: formats qiq source in one style, as gofmt does for Go.
//!
//! It works on the source's tokens, not on the parsed program, which loses
//! comments and rewrites some code (compound assignments, f-strings). Each
//! token keeps its text exactly as written, so strings, raw strings, and
//! comments never change. What it does change:
//!
//! - Indentation: four spaces for each bracket still open at the start of a
//!   line (counted once per line that opened them), one more for a line
//!   that continues the statement above, one more for the statements
//!   under a `case` or `default` in a switch, and one more for each body
//!   without braces (`if (done)` with `return;` on the next line) that the
//!   line is in, an `else` going under its `if` (see `braceless_bodies`).
//! - Spacing on a line: one space around binary operators and after commas,
//!   none inside brackets or around `->` and `::`, and so on (see `space`).
//! - Blank lines: at most one in a row, none at the start or end of a block
//!   or of the file. Trailing whitespace goes, and the file ends with a line
//!   break.
//!
//! - Long lines: a line of code longer than `WIDTH` is split after a comma
//!   or before `&&`, `||`, `??`, or `+`, preferring the fewest brackets
//!   open, and filling each line as far as it fits (see `break_at`). Lines
//!   are never joined.
//!
//! A generic's angle brackets are written against what they hold
//! (`Box<int>`) and comparisons are spaced (`a < b`); which is which is
//! worked out from the tokens around them (see `angle_roles`), and where
//! that's unclear the spacing is kept as written. Before giving its result,
//! `format` checks that the compiler reads the same tokens from it as from
//! the original, so formatting can't change what a program means.

/// The longest a line of code should be.
const WIDTH: usize = 120;
/// The least a split line should leave for the next line, where it can.
const MIN_TAIL: usize = 16;

/// A token as written.
#[derive(Debug, Clone, PartialEq)]
enum Kind {
    /// An identifier or keyword.
    Word,
    Number,
    /// A string, f-string, raw string, or char literal.
    Text,
    Punct,
    /// `// ...`, without its line break.
    LineComment,
    /// `/* ... */`, which may span lines.
    BlockComment,
    Newline,
}

#[derive(Debug, Clone)]
struct Token {
    kind: Kind,
    text: String,
    /// The whitespace written before it on its line ("" at a line's start).
    space_before: String,
}

impl Token {
    fn is(&self, text: &str) -> bool {
        self.kind == Kind::Punct && self.text == text
    }

    fn is_word(&self, word: &str) -> bool {
        self.kind == Kind::Word && self.text == word
    }

    fn is_comment(&self) -> bool {
        matches!(self.kind, Kind::LineComment | Kind::BlockComment)
    }
}

/// Punctuation, longest first, so that `->` is one token and not `-` `>`.
const PUNCTUATION: &[&str] = &[
    "<<=", ">>=", "**=", "...", "?->", "??=", "->", "::", "=>", "==", "!=", "<=", ">=", "&&", "||", "??", "++", "--", "+=", "-=",
    "*=", "/=", "%=", "&=", "|=", "^=", "<<", ">>", "**", "(", ")", "[", "]", "{", "}", ",", ";", ":", "?", "=", "<", ">", "+", "-",
];
const SINGLE: &str = "*/%!~&|^.@#$\\";

/// The source's tokens, line breaks included.
fn scan(source: &str) -> Result<Vec<Token>, String> {
    let chars: Vec<char> = source.chars().collect();
    let mut tokens = Vec::new();
    let mut space = String::new();
    let mut at = 0;
    let mut line = 1;
    let text = |from: usize, to: usize| chars[from..to].iter().collect::<String>();
    while at < chars.len() {
        let c = chars[at];
        if c == '\n' {
            tokens.push(Token { kind: Kind::Newline, text: "\n".to_string(), space_before: String::new() });
            space.clear();
            at += 1;
            line += 1;
            continue;
        }
        if c == ' ' || c == '\t' || c == '\r' {
            if c != '\r' {
                space.push(c);
            }
            at += 1;
            continue;
        }
        let start = at;
        let kind = if c == '/' && chars.get(at + 1) == Some(&'/') {
            while at < chars.len() && chars[at] != '\n' {
                at += 1;
            }
            Kind::LineComment
        } else if c == '/' && chars.get(at + 1) == Some(&'*') {
            at += 2;
            while at < chars.len() && !(chars[at] == '*' && chars.get(at + 1) == Some(&'/')) {
                at += 1;
            }
            if at >= chars.len() {
                return Err(format!("line {line}: this /* comment isn't closed"));
            }
            at += 2;
            Kind::BlockComment
        } else if c == '"' || (c == 'f' && chars.get(at + 1) == Some(&'"')) {
            at = skip_string(&chars, at).ok_or_else(|| format!("line {line}: this string isn't closed"))?;
            Kind::Text
        } else if c == '`' {
            at += 1;
            while at < chars.len() && chars[at] != '`' {
                at += 1;
            }
            if at >= chars.len() {
                return Err(format!("line {line}: this raw string isn't closed"));
            }
            at += 1;
            Kind::Text
        } else if c == '\'' {
            at += 1;
            loop {
                match chars.get(at) {
                    None | Some('\n') => return Err(format!("line {line}: this char literal isn't closed")),
                    Some('\\') => at += 2,
                    Some('\'') => {
                        at += 1;
                        break;
                    }
                    Some(_) => at += 1,
                }
            }
            Kind::Text
        } else if c.is_ascii_alphabetic() || c == '_' {
            while at < chars.len() && (chars[at].is_ascii_alphanumeric() || chars[at] == '_') {
                at += 1;
            }
            Kind::Word
        } else if c.is_ascii_digit() {
            while at < chars.len() {
                let d = chars[at];
                let exponent_sign = (d == '+' || d == '-') && matches!(chars[at - 1], 'e' | 'E') && !text(start, at).starts_with("0x");
                if d.is_ascii_alphanumeric() || d == '_' || exponent_sign || (d == '.' && chars.get(at + 1).is_some_and(char::is_ascii_digit)) {
                    at += 1;
                } else {
                    break;
                }
            }
            Kind::Number
        } else if let Some(punct) = PUNCTUATION.iter().find(|punct| chars[at..].starts_with(&punct.chars().collect::<Vec<_>>())) {
            at += punct.chars().count();
            Kind::Punct
        } else if SINGLE.contains(c) {
            at += 1;
            Kind::Punct
        } else {
            // Anything else (it can only be in a string or comment in a
            // program that compiles) is kept as a token of its own.
            at += 1;
            Kind::Punct
        };
        let written = text(start, at);
        line += written.matches('\n').count();
        tokens.push(Token { kind, text: written, space_before: std::mem::take(&mut space) });
    }
    Ok(tokens)
}

/// Where the string, or f-string, starting at `at` ends (just past its
/// closing quote), or None if it doesn't. An f-string's `{...}` can hold
/// strings, f-strings, and chars of their own, with quotes in them.
fn skip_string(chars: &[char], at: usize) -> Option<usize> {
    let interpolated = chars[at] == 'f';
    let mut at = at + if interpolated { 2 } else { 1 };
    let mut depth = 0;
    loop {
        match *chars.get(at)? {
            '\n' if depth == 0 => return None,
            '\\' => at += 2,
            '"' if depth == 0 => return Some(at + 1),
            '{' if interpolated && depth == 0 && chars.get(at + 1) == Some(&'{') => at += 2,
            '}' if interpolated && depth == 0 && chars.get(at + 1) == Some(&'}') => at += 2,
            '{' if interpolated => {
                depth += 1;
                at += 1;
            }
            '}' if interpolated && depth > 0 => {
                depth -= 1;
                at += 1;
            }
            '"' => at = skip_string(chars, at)?,
            'f' if depth > 0 && chars.get(at + 1) == Some(&'"') && !chars.get(at.wrapping_sub(1)).is_some_and(|c| c.is_ascii_alphanumeric() || *c == '_') => {
                at = skip_string(chars, at)?
            }
            '\'' if depth > 0 => {
                at += 1;
                while *chars.get(at)? != '\'' {
                    at += if chars[at] == '\\' { 2 } else { 1 };
                }
                at += 1;
            }
            _ => at += 1,
        }
    }
}

/// Words after which a value follows, so a `-` or `+` after one is unary.
const BEFORE_VALUE: [&str; 11] = ["return", "case", "throw", "new", "as", "else", "do", "in", "print", "println", "yield"];
/// Words followed by a space before `(`: control flow, not calls.
const BEFORE_PARENTHESES: [&str; 18] = [
    "if", "while", "for", "foreach", "switch", "catch", "return", "throw", "case", "as", "in", "else", "yield", "private", "public",
    "protected", "static", "readonly",
];

/// Whether a token ends a value, so what follows is an operator.
fn ends_value(token: &Token) -> bool {
    match token.kind {
        Kind::Word => !BEFORE_VALUE.contains(&token.text.as_str()) && !BEFORE_PARENTHESES.contains(&token.text.as_str()),
        Kind::Number | Kind::Text => true,
        Kind::Punct => matches!(token.text.as_str(), ")" | "]"),
        _ => false,
    }
}

/// What a `<`, `>`, or `>>` is.
#[derive(Debug, Clone, Copy, PartialEq)]
enum Angle {
    /// Not an angle bracket, or a comparison or shift.
    No,
    /// A generic's brackets: `Box<int>`.
    Open,
    Close,
    /// Maybe a generic's (`box<item>`): spaced as written.
    Keep,
}

/// What each of a line's tokens is, as an angle bracket. `<` after a name
/// starts a generic's brackets when only types follow it up to a matching
/// `>`, and what comes after that can follow a type. It's taken for sure
/// when the first type is a built-in one, a tuple or nullable, or a name
/// with a capital (classes and type parameters, by convention).
fn angle_roles(line: &[Token]) -> Vec<Angle> {
    let mut roles = vec![Angle::No; line.len()];
    let mut index = 1;
    while index < line.len() {
        if line[index].is("<") && line[index - 1].kind == Kind::Word {
            if let Some((end, sure)) = generic_at(line, index) {
                for at in index..=end {
                    if line[at].is("<") {
                        roles[at] = if sure { Angle::Open } else { Angle::Keep };
                    } else if line[at].is(">") || line[at].is(">>") {
                        roles[at] = if sure { Angle::Close } else { Angle::Keep };
                    }
                }
                index = end + 1;
                continue;
            }
        }
        index += 1;
    }
    roles
}

/// For a `<` at `at` that may open a generic's brackets: where they close,
/// and whether it's sure that they're a generic's.
fn generic_at(line: &[Token], at: usize) -> Option<(usize, bool)> {
    let first = line.get(at + 1)?;
    let sure = match first.kind {
        Kind::Word => {
            matches!(first.text.as_str(), "int" | "double" | "bool" | "string" | "char" | "byte" | "void" | "function")
                || first.text.starts_with(|c: char| c.is_ascii_uppercase())
        }
        Kind::Punct if first.is("?") || first.is("(") => true,
        _ => return None,
    };
    let mut depth = 0isize;
    for (offset, token) in line[at..].iter().enumerate() {
        match token.kind {
            Kind::Word => {}
            Kind::Punct => match token.text.as_str() {
                "<" => depth += 1,
                ">" => depth -= 1,
                ">>" => depth -= 2,
                "," | "?" | "[" | "]" | "(" | ")" | ":" => {}
                _ => return None,
            },
            _ => return None,
        }
        if depth < 0 {
            return None;
        }
        if depth == 0 {
            let end = at + offset;
            let follows_type = line.get(end + 1).map_or(true, |next| {
                next.kind == Kind::Word
                    || next.is_comment()
                    || (next.kind == Kind::Punct && matches!(next.text.as_str(), "(" | "::" | "[" | "]" | ")" | "," | ";" | "{" | ">" | ">>"))
            });
            return follows_type.then_some((end, sure));
        }
    }
    None
}

/// What's known about a line's tokens while spacing them.
struct LineState {
    /// `?` of a ternary waiting for its `:`.
    ternaries: usize,
    /// The innermost open bracket is an index's `[`: a `:` there that isn't
    /// a ternary's is a slice's, as in `text[1:4]`.
    in_brackets: bool,
    /// The previous token is a slice's `:`, written against what follows.
    after_slice: bool,
}

/// Whether `mark` is a `?` that makes the type after it allow null (`?int`,
/// `?User`, `?map[...]`, `?(int[])`), rather than a ternary's: written
/// against the type, which is a built-in one or a name with a capital (or,
/// for `?(`, where a type goes, after `(`, `,`, `:`, `<`, a modifier, `new`,
/// or at a statement's start).
fn marks_null(before: Option<&Token>, mark: &Token, next: &Token) -> bool {
    if !mark.is("?") || !next.space_before.is_empty() {
        return false;
    }
    match next.kind {
        Kind::Word => {
            matches!(next.text.as_str(), "int" | "double" | "bool" | "byte" | "string" | "char" | "map" | "function")
                || next.text.starts_with(|c: char| c.is_ascii_uppercase())
        }
        Kind::Punct if next.is("(") => before.is_none_or(|before| {
            matches!(before.text.as_str(), "(" | "," | ":" | "<" | ";" | "{" | "}" | "public" | "private" | "protected" | "static" | "readonly" | "final" | "late" | "new")
        }),
        _ => false,
    }
}

/// The space to put between two tokens on a line. `before_previous` is the
/// token before `previous` (for unary operators), `brace_is_block` whether a
/// `{` or `}` here is a block's (not a map literal's), and `angles` what
/// `previous` and `current` are as angle brackets.
fn space(
    previous: &Token,
    before_previous: Option<&Token>,
    current: &Token,
    brace_is_block: bool,
    angles: (Angle, Angle),
    state: &mut LineState,
) -> String {
    let (p, c) = (previous.text.as_str(), current.text.as_str());
    let pp = previous.kind == Kind::Punct;
    let cp = current.kind == Kind::Punct;
    if current.is_comment() {
        return if current.space_before.is_empty() { " ".to_string() } else { current.space_before.clone() };
    }
    if previous.is_comment() {
        return " ".to_string();
    }
    let none = String::new();
    let one = " ".to_string();
    if std::mem::take(&mut state.after_slice) && pp && p == ":" {
        return none;
    }
    if cp && matches!(c, "," | ";") {
        return none;
    }
    // `for (;;)` and `for (int i = 0; ; i++)`: nothing between the parts.
    if pp && p == ";" && cp && c == ")" {
        return none;
    }
    if pp && matches!(p, "," | ";") {
        return one;
    }
    if cp && c == ":" {
        if state.ternaries > 0 {
            state.ternaries -= 1;
            return one;
        }
        // `text[1:4]`: a slice's colon has no space on either side.
        state.after_slice = state.in_brackets;
        return none;
    }
    if pp && matches!(p, "->" | "?->" | "::") || cp && matches!(c, "->" | "?->" | "::") {
        return none;
    }
    match angles {
        (Angle::Keep, _) | (_, Angle::Keep) => return if current.space_before.is_empty() { none } else { one },
        (_, Angle::Open | Angle::Close) | (Angle::Open, _) => return none,
        (Angle::Close, _) => return if cp && matches!(c, "(" | "[" | ")" | "]" | ">" | ">>") { none } else { one },
        _ => {}
    }
    if pp && matches!(p, "(" | "[") {
        return none;
    }
    if cp && matches!(c, ")" | "]") {
        return none;
    }
    if cp && c == "}" {
        return if p == "{" || !brace_is_block { none } else { one };
    }
    if pp && p == "{" {
        return if brace_is_block { one } else { none };
    }
    // Unary operators bind to what follows.
    let unary_position = before_previous.map_or(true, |token| !ends_value(token));
    if pp && (matches!(p, "!" | "~" | "...") || (matches!(p, "-" | "+") && before_previous.map_or(true, |token| !ends_value(token)))) {
        return none;
    }
    if pp && matches!(p, "++" | "--") && before_previous.map_or(true, |token| !ends_value(token)) {
        return none;
    }
    if cp && matches!(c, "++" | "--") && ends_value(previous) {
        return none;
    }
    if cp && c == "..." {
        return one;
    }
    // ?int, ?User, ?(int[]): a type that allows null, written against its type.
    if pp && p == "?" && marks_null(before_previous, previous, current) {
        return none;
    }
    // Two of these together would read as another operator: - -1 isn't --1.
    if (p.ends_with('-') && c.starts_with('-')) || (p.ends_with('+') && c.starts_with('+')) {
        return one;
    }
    if cp && c == "(" {
        return match previous.kind {
            Kind::Word if BEFORE_PARENTHESES.contains(&p) && !(p == "static" && before_previous.is_some_and(|token| token.is_word("new"))) => one,
            // `match (x) {` or a function named match: kept as written.
            Kind::Word if p == "match" => if current.space_before.is_empty() { none } else { one },
            Kind::Word | Kind::Number | Kind::Text => none,
            _ if matches!(p, ")" | "]" | "!" | "~") => none,
            _ if matches!(p, "-" | "+") && unary_position => none,
            _ => one,
        };
    }
    if cp && c == "[" {
        return match previous.kind {
            Kind::Word if BEFORE_VALUE.contains(&p) || BEFORE_PARENTHESES.contains(&p) => one,
            Kind::Word => none,
            _ if matches!(p, ")" | "]") => none,
            _ => one,
        };
    }
    if cp && c == "{" {
        return one;
    }
    if cp && matches!(c, "!" | "~") {
        return one;
    }
    one
}

/// Whether the `{` after `previous` opens a block (a body), rather than a
/// map literal: after `)`, or a word such as a class name, else, or try.
fn opens_block(previous: Option<&Token>) -> bool {
    match previous {
        None => true,
        Some(token) if token.kind == Kind::Word => !matches!(token.text.as_str(), "return" | "yield"),
        // A return type's `T[]` or `Iterator<T>`.
        Some(token) => token.is(")") || token.is("}") || token.is("]") || token.is(">") || token.is_comment(),
    }
}

struct Opener {
    closer: &'static str,
    /// The indentation of the line that opened it.
    indent: usize,
    /// A switch's braces: its cases' statements are indented under them.
    switch: bool,
    block: bool,
    /// A match's braces: its arms end in commas.
    arms: bool,
    /// An index's brackets (`text[`, `items()[`), which can hold a slice's
    /// `:`; not a list's (`[1, 2]`) or a map type's (`map[string, ...]`).
    index: bool,
}

/// `source` formatted, or why it can't be.
pub fn format(source: &str) -> Result<String, String> {
    let tokens = scan(source)?;
    // A file can ask to be left as written (a test of odd spacing, say).
    if tokens.iter().any(|token| token.kind == Kind::LineComment && token.text.trim_end() == "// qiq fmt: off") {
        return Ok(source.to_string());
    }
    // Generated code, marked as Go marks it in a comment before the code:
    // `// Code generated by wisp from page.wisp. DO NOT EDIT.` It's rewritten
    // by its generator, and may hold code copied as written from elsewhere.
    let generated = tokens.iter().take_while(|token| token.is_comment() || token.kind == Kind::Newline).any(|token| {
        let text = token.text.trim_end();
        token.kind == Kind::LineComment && text.starts_with("// Code generated ") && text.ends_with(" DO NOT EDIT.")
    });
    if generated {
        return Ok(source.to_string());
    }
    let mut lines: Vec<Vec<Token>> = vec![Vec::new()];
    for token in tokens {
        if token.kind == Kind::Newline {
            lines.push(Vec::new());
        } else {
            lines.last_mut().expect("a line").push(token);
        }
    }
    // Lay the lines out, split the ones that are too long, and again, until
    // none can be split.
    let out = loop {
        let layout = lay_out(&lines)?;
        let mut split = false;
        for index in (0..lines.len()).rev() {
            let (Some(indent), false) = (layout.indents[index], layout.comments_only[index]) else { continue };
            if let Some(at) = break_at(&lines[index], indent, &layout.offsets[index]) {
                let mut rest = lines[index].split_off(at);
                rest[0].space_before.clear();
                lines.insert(index + 1, rest);
                split = true;
            }
        }
        if !split {
            break layout.out;
        }
    };
    let formatted = out;
    // The compiler must read the same tokens from both.
    let before = crate::compiler::token_kinds(source).map_err(|error| format!("can't format code the compiler can't read: {error}"))?;
    let after = crate::compiler::token_kinds(&formatted).map_err(|error| format!("internal error: formatting made code the compiler can't read: {error}"))?;
    if before != after {
        let at = before.iter().zip(&after).position(|(a, b)| a != b).unwrap_or(before.len().min(after.len()));
        let show = |tokens: &[String]| tokens[at.saturating_sub(2)..(at + 3).min(tokens.len())].join(" ");
        return Err(format!(
            "internal error: formatting would change the code's tokens (`{}` became `{}`), so nothing was changed; please report it",
            show(&before),
            show(&after)
        ));
    }
    Ok(formatted)
}

/// Lines laid out: the text, and for each line its indentation (None for a
/// blank one), where its tokens start after the indentation, and whether
/// it holds only comments.
struct Layout {
    out: String,
    indents: Vec<Option<usize>>,
    offsets: Vec<Vec<usize>>,
    comments_only: Vec<bool>,
}

fn lay_out(lines: &[Vec<Token>]) -> Result<Layout, String> {
    let (bodies, after_header) = braceless_bodies(lines);
    let mut out = String::new();
    let mut stack: Vec<Opener> = Vec::new();
    // The last token that isn't a comment, of the code so far.
    let mut last_code: Option<Token> = None;
    let mut previous_line_ended: Option<Token> = None;
    let mut blank_pending = false;
    let mut wrote_any = false;
    let mut line_indents: Vec<Option<usize>> = Vec::new();
    let mut rendered: Vec<String> = Vec::new();
    let mut offsets: Vec<Vec<usize>> = Vec::new();
    let mut comments_only: Vec<bool> = Vec::new();
    // First pass: each line's text after its indentation, and its indent
    // (None for a comment-only line, which takes the next line's).
    let mut comment_bases: Vec<usize> = Vec::new();
    for (index, line) in lines.iter().enumerate() {
        comments_only.push(line.iter().all(Token::is_comment));
        if line.is_empty() {
            line_indents.push(None);
            rendered.push(String::new());
            offsets.push(Vec::new());
            comment_bases.push(0);
            continue;
        }
        let first = &line[0];
        let innermost = stack.last();
        let base = innermost.map_or(0, |opener| opener.indent + 4);
        let in_switch = innermost.is_some_and(|opener| opener.switch);
        let starts_case = first.is_word("case") || first.is_word("default");
        let closes = first.kind == Kind::Punct && matches!(first.text.as_str(), ")" | "]" | "}");
        let body = if in_switch && !starts_case { base + 4 } else { base } + 4 * bodies[index];
        let indent = if closes {
            innermost.map_or(0, |opener| opener.indent)
        } else if first.is_comment() && line.iter().all(Token::is_comment) {
            comment_bases.push(body);
            line_indents.push(None);
            let (text, at) = render(line, &mut stack, &mut last_code, 0)?;
            rendered.push(text);
            offsets.push(at);
            continue;
        } else {
            // A statement's line ending in a comma continues it (`import a,`),
            // unlike a match's arm.
            let comma_continues = innermost.map_or(true, |opener| opener.block && !opener.arms);
            let continues = previous_line_ended.as_ref().is_some_and(|last| {
                !(last.kind == Kind::Punct && matches!(last.text.as_str(), ";" | "{" | "}" | ":" | "(" | "["))
                    && !(last.is(",") && !comma_continues)
            }) && !first.is("{")
                && !starts_case
                && !after_header[index]
                && innermost.map_or(true, |opener| opener.closer == "}");
            body + if continues { 4 } else { 0 }
        };
        comment_bases.push(body);
        line_indents.push(Some(indent));
        let (text, at) = render(line, &mut stack, &mut last_code, indent)?;
        rendered.push(text);
        offsets.push(at);
        previous_line_ended = line.iter().rev().find(|token| !token.is_comment()).cloned().or(previous_line_ended);
    }
    // Comment-only lines take the indentation of the code after them
    // (unless that closes a block: then the block's body's).
    let mut next_code: Option<(usize, bool)> = None;
    for index in (0..lines.len()).rev() {
        if lines[index].is_empty() {
            continue;
        }
        match line_indents[index] {
            Some(indent) => {
                let closes = lines[index][0].kind == Kind::Punct && matches!(lines[index][0].text.as_str(), ")" | "]" | "}");
                next_code = Some((indent, closes));
            }
            None => {
                line_indents[index] = Some(match next_code {
                    Some((indent, false)) => indent,
                    _ => comment_bases[index],
                });
            }
        }
    }
    // Second pass: write the lines, with blank lines between them only
    // where they separate code (not after a `{` or before a `}`).
    for (index, line) in lines.iter().enumerate() {
        if line.is_empty() {
            blank_pending = wrote_any;
            continue;
        }
        let opens_after_blank = lines[..index].iter().rev().find(|line| !line.is_empty()).and_then(|line| line.last()).is_some_and(|token| token.is("{"));
        let closes = line[0].kind == Kind::Punct && matches!(line[0].text.as_str(), "}" | ")" | "]");
        if blank_pending && !opens_after_blank && !closes {
            out.push('\n');
        }
        blank_pending = false;
        out.push_str(&" ".repeat(line_indents[index].unwrap_or(0)));
        out.push_str(&rendered[index]);
        out.push('\n');
        wrote_any = true;
    }
    if !stack.is_empty() {
        return Err("a bracket isn't closed".to_string());
    }
    Ok(Layout { out, indents: line_indents, offsets, comments_only })
}

/// For each line, how many bodies without braces it's in, counting those
/// started on an earlier line than their `if`, `else`, `while`, or
/// `foreach` (and at the same brace depth: a block's own indentation counts
/// the ones outside it); and whether it starts such a body, so it isn't also
/// indented as continuing the line before. A body ends with its statement:
/// at a `;`, or at the `}` of a block. When an `if`'s body ends, the `else`
/// that may follow belongs to it, so it goes back to the `if`'s indentation.
fn braceless_bodies(lines: &[Vec<Token>]) -> (Vec<usize>, Vec<bool>) {
    struct Pending {
        /// The brace depth of the header.
        depth: usize,
        is_if: bool,
        /// The body starts on a later line: it's indented under the header.
        counted: bool,
        /// The body is a block: it ends at the `}` that ends the block.
        block: bool,
    }
    let code: Vec<(usize, &Token)> = lines
        .iter()
        .enumerate()
        .flat_map(|(index, line)| line.iter().filter(|token| !token.is_comment()).map(move |token| (index, token)))
        .collect();
    let mut bodies = vec![0; lines.len()];
    let mut after_header = vec![false; lines.len()];
    let mut pending: Vec<Pending> = Vec::new();
    let mut depth = 0;
    let mut parens = 0;
    // An `if`, `while`, or `foreach` whose condition is still open, and the
    // paren depth outside it.
    let mut header: Option<(bool, usize)> = None;
    let mut counted_line = 0;
    // The statement ending at `depth` ends the bodies it was; an if's ends
    // its statement unless an else follows.
    let finish = |pending: &mut Vec<Pending>, depth: usize, next: Option<&(usize, &Token)>| {
        while let Some(last) = pending.last() {
            if last.depth != depth {
                break;
            }
            let is_if = last.is_if;
            pending.pop();
            if is_if && next.is_some_and(|(_, token)| token.is_word("else")) {
                break;
            }
        }
    };
    for (at, &(line, token)) in code.iter().enumerate() {
        while counted_line <= line {
            bodies[counted_line] = pending.iter().filter(|body| body.depth == depth && body.counted).count();
            counted_line += 1;
        }
        let next = code.get(at + 1);
        let mut header_ends = None;
        if token.kind == Kind::Word && matches!(token.text.as_str(), "if" | "while" | "foreach") && next.is_some_and(|(_, token)| token.is("(")) {
            header = Some((token.text == "if", parens));
        } else if token.is_word("else") {
            header_ends = Some(false);
        } else if token.is("(") || token.is("[") {
            parens += 1;
        } else if token.is(")") || token.is("]") {
            parens = parens.saturating_sub(1);
            if let Some((is_if, outside)) = header {
                if token.is(")") && parens == outside {
                    header = None;
                    // `} while (...);` ends a do-while; it has no body.
                    if !next.is_some_and(|(_, token)| token.is(";")) {
                        header_ends = Some(is_if);
                    }
                }
            }
        } else if token.is("{") {
            depth += 1;
        } else if token.is("}") {
            depth = depth.saturating_sub(1);
            pending.retain(|body| body.depth <= depth);
            if pending.last().is_some_and(|body| body.depth == depth && body.block) {
                finish(&mut pending, depth, next);
            }
        } else if token.is(";") && header.is_none() {
            finish(&mut pending, depth, next);
        }
        if let Some(is_if) = header_ends {
            let (next_line, starts_block) = next.map_or((line, false), |(next_line, token)| (*next_line, token.is("{")));
            pending.push(Pending { depth, is_if, counted: next_line > line && !starts_block, block: starts_block });
            if next_line > line {
                after_header[next_line] = true;
            }
        }
    }
    while counted_line < lines.len() {
        bodies[counted_line] = pending.iter().filter(|body| body.depth == depth && body.counted).count();
        counted_line += 1;
    }
    (bodies, after_header)
}

/// A line's tokens, spaced, without its indentation, and where each starts
/// in that; updates the open brackets.
fn render(line: &[Token], stack: &mut Vec<Opener>, last_code: &mut Option<Token>, indent: usize) -> Result<(String, Vec<usize>), String> {
    let mut text = String::new();
    // Where each token starts in `text`, in chars.
    let mut offsets = Vec::with_capacity(line.len());
    let angles = angle_roles(line);
    let mut state = LineState { ternaries: 0, in_brackets: false, after_slice: false };
    let switch_line = line.iter().any(|token| token.is_word("switch"));
    let match_line = line.iter().any(|token| token.is_word("match"));
    // What came before the line, for an operator starting it: `+ "b"` on a
    // line continuing `string s = "a"` is a binary plus.
    let before_line = last_code.clone();
    // The least indentation of the lines where the brackets this line
    // closes were opened.
    let mut closed_indent: Option<usize> = None;
    for (index, token) in line.iter().enumerate() {
        if index > 0 {
            // Whether a brace here is a block's: a `{` by what's before it,
            // a `}` by the `{` it closes.
            let block = if token.is("}") {
                stack.last().map_or(true, |opener| opener.block)
            } else if line[index - 1].is("{") {
                stack.last().map_or(true, |opener| opener.block)
            } else {
                true
            };
            let before_previous = if index >= 2 { Some(&line[index - 2]) } else { before_line.as_ref() };
            state.in_brackets = stack.last().is_some_and(|opener| opener.index);
            text.push_str(&space(&line[index - 1], before_previous, token, block, (angles[index - 1], angles[index]), &mut state));
        }
        // A ternary's `?`, not a nullable type's (?int), so its `:` is spaced.
        let before = if index >= 1 { Some(&line[index - 1]) } else { before_line.as_ref() };
        let nullable = line.get(index + 1).is_some_and(|next| marks_null(before, token, next));
        if token.is("?") && !nullable {
            state.ternaries += 1;
        }
        offsets.push(text.chars().count());
        text.push_str(&token.text);
        if token.kind == Kind::Punct {
            match token.text.as_str() {
                "(" | "[" | "{" => {
                    let closer = match token.text.as_str() {
                        "(" => ")",
                        "[" => "]",
                        _ => "}",
                    };
                    let block = token.is("{") && opens_block(last_code.as_ref());
                    // `if (a\n    || b) {`, or a declaration's parameters on
                    // more than one line: the block is the first line's.
                    let indent = match closed_indent {
                        Some(opened) if block => opened.min(indent),
                        _ => indent,
                    };
                    let index = token.is("[") && last_code.as_ref().is_some_and(|before| ends_value(before) && !before.is_word("map"));
                    stack.push(Opener { closer, indent, switch: switch_line && token.is("{"), block, arms: match_line && token.is("{"), index });
                }
                ")" | "]" | "}" => match stack.pop() {
                    None => return Err(format!("'{}' closes nothing", token.text)),
                    Some(opener) => closed_indent = Some(closed_indent.map_or(opener.indent, |closed| closed.min(opener.indent))),
                },
                _ => {}
            }
        }
        if !token.is_comment() {
            *last_code = Some(token.clone());
        }
    }
    Ok((text, offsets))
}

/// Where to split a line of code that's longer than `WIDTH`: the index of
/// the token to start a new line with, after a comma or before `&&`, `||`,
/// `??`, or a binary `+`. Not in a generic's brackets or in a block written
/// on the line. Of the places, those inside the fewest brackets are taken
/// first, and commas and logical operators before `+`; of those, the last
/// that leaves the line short enough, or if none does, the first.
fn break_at(line: &[Token], indent: usize, offsets: &[usize]) -> Option<usize> {
    let end_of = |at: usize| indent + offsets[at] + line[at].text.chars().count();
    let last_code = line.iter().rposition(|token| !token.is_comment())?;
    if end_of(last_code) <= WIDTH || line.iter().any(|token| token.text.contains('\n')) {
        return None;
    }
    let angles = angle_roles(line);
    // Whether each bracket opened on the line so far is to be kept whole:
    // a block's, or a function type's or anonymous function's parameters.
    let mut open: Vec<bool> = Vec::new();
    let mut generic = 0isize;
    // (where the new line starts, brackets open there, 0 for a comma or
    // logical operator and 1 for `+`)
    let mut places: Vec<(usize, usize, u8)> = Vec::new();
    for (at, token) in line.iter().enumerate().take(last_code + 1) {
        let free = generic == 0 && !open.iter().any(|block| *block);
        if at > 0 && free && token.kind == Kind::Punct {
            if matches!(token.text.as_str(), "&&" | "||" | "??") {
                places.push((at, open.len(), 0));
            } else if token.is("+") && ends_value(&line[at - 1]) {
                places.push((at, open.len(), 1));
            }
        }
        if token.is(",") && free && at < last_code && !line[at + 1].is_comment() {
            places.push((at + 1, open.len(), 0));
        }
        match angles[at] {
            Angle::No => {}
            _ if token.is("<") => generic += 1,
            _ if token.is(">>") => generic = (generic - 2).max(0),
            _ => generic = (generic - 1).max(0),
        }
        if token.kind == Kind::Punct {
            match token.text.as_str() {
                "(" => open.push(at > 0 && line[at - 1].is_word("function")),
                "[" => open.push(false),
                "{" => open.push(at == 0 || opens_block(Some(&line[at - 1]))),
                ")" | "]" | "}" => {
                    open.pop();
                }
                _ => {}
            }
        }
    }
    // Not leaving a scrap such as `+ ")";` for the next line, if there's
    // another place.
    let tail = |place: &(usize, usize, u8)| end_of(last_code) - (indent + offsets[place.0]);
    if places.iter().any(|place| tail(place) >= MIN_TAIL) {
        places.retain(|place| tail(place) >= MIN_TAIL);
    }
    let fits = |place: &&(usize, usize, u8)| end_of(place.0 - 1) <= WIDTH;
    let rank = |place: &(usize, usize, u8)| (place.1, place.2);
    match places.iter().filter(fits).map(rank).min() {
        Some(best) => places.iter().filter(fits).filter(|place| rank(place) == best).last().map(|place| place.0),
        None => {
            let best = places.iter().map(rank).min()?;
            places.iter().find(|place| rank(place) == best).map(|place| place.0)
        }
    }
}

#[cfg(test)]
mod tests {
    use super::format;

    fn check(source: &str, expected: &str) {
        let formatted = format(source).unwrap_or_else(|error| panic!("{source}: {error}"));
        assert_eq!(formatted, expected, "formatting:\n{source}");
        assert_eq!(format(&formatted).unwrap(), formatted, "formatting again changed:\n{formatted}");
    }

    #[test]
    fn spaces_operators_and_punctuation() {
        check("int x=1+2*3;\n", "int x = 1 + 2 * 3;\n");
        check("print( a ,b );\n", "print(a, b);\n");
        check("x=-1; y = x- -2; z=!ok&&b;\n", "x = -1; y = x - -2; z = !ok && b;\n");
        check("i ++ ;\n", "i++;\n");
        check("obj -> m ( ) ;Cls :: run();\n", "obj->m(); Cls::run();\n");
        check("int [ ] xs = [ 1,2 ] ;\n", "int[] xs = [1, 2];\n");
        check("map[string,int] m = {\"a\"=>1};\n", "map[string, int] m = {\"a\" => 1};\n");
        check("x = a?b:c;\n", "x = a ? b : c;\n");
        check("function f(?int a,string ...rest):?int { return a; }\n", "function f(?int a, string ...rest): ?int { return a; }\n");
        check("function f(?User a,?string b,?map[string, int] m):?User { return a; }\n", "function f(?User a, ?string b, ?map[string, int] m): ?User { return a; }\n");
        check("?(int[])  a = null;\nfunction g(?(int, string) t):?(int[]) { return null; }\n", "?(int[]) a = null;\nfunction g(?(int, string) t): ?(int[]) { return null; }\n");
        check("int y = ok ?(1) : 2;\nBox<?User> b = null;\n", "int y = ok ? (1) : 2;\nBox<?User> b = null;\n");
        check("class A { public late  ?(int[]) xs; }\nxs = new ?(int[])[2];\n", "class A { public late ?(int[]) xs; }\nxs = new ?(int[])[2];\n");
        check("f(times:2);\n", "f(times: 2);\n");
        check("if(x){y();}else{z();}\n", "if (x) { y(); } else { z(); }\n");
        check("foreach(xs as k=>v){}\n", "foreach (xs as k => v) {}\n");
        check("f(...xs);\n", "f(...xs);\n");
        check("x = obj?->name ?? \"none\";\n", "x = obj?->name ?? \"none\";\n");
    }

    #[test]
    fn keeps_literals_comments_and_angle_brackets_as_written() {
        check("s = \"a  ,  b\"+f\"{x  +  1}\";\n", "s = \"a  ,  b\" + f\"{x  +  1}\";\n");
        // An f-string's expressions can hold strings and chars of their own.
        check("x = a + (b) - (c);\nf(-(x), +(y));\n", "x = a + (b) - (c);\nf(-(x), +(y));\n");
        check("foreach (xs as (string a, int b)) {}\nclass C { private (int, int) p; function f(byte[] ...a): T[] { return a; } }\n",
            "foreach (xs as (string a, int b)) {}\nclass C { private (int, int) p; function f(byte[] ...a): T[] { return a; } }\n");
        check("function match(int x): int { return match(x); }\n", "function match(int x): int { return match(x); }\n");
        check("if (a\n|| b) {\nc();\n}\n", "if (a\n    || b) {\n    c();\n}\n");
        check("import a,\nb from \"x\";\nx = new static();\ny = match (z) {\n1 => 2,\n3 => 4,\n};\n",
            "import a,\n    b from \"x\";\nx = new static();\ny = match (z) {\n    1 => 2,\n    3 => 4,\n};\n");
        check("s = \"f\"+f(\"f\");\n", "s = \"f\" + f(\"f\");\n");
        check("s = f\"{a ? \"x\" : \"y\"} {f\"{b}\"} {'}'}\"+t;\n", "s = f\"{a ? \"x\" : \"y\"} {f\"{b}\"} {'}'}\" + t;\n");
        check("r = `a\n   b`;\n", "r = `a\n   b`;\n");
        check("x = 1;    // aligned\n", "x = 1;    // aligned\n");
        check("x = 1;// tight\n", "x = 1; // tight\n");
        check("Box<int> b = new Box<int>(1); bool c = a < b;\n", "Box<int> b = new Box<int>(1); bool c = a < b;\n");
        check("char c = '\\'';\n", "char c = '\\'';\n");
    }

    #[test]
    fn indents_by_brackets() {
        check(
            "class A {\nfunction f(): void {\nif (x) {\ny();\n}\n}\n}\n",
            "class A {\n    function f(): void {\n        if (x) {\n            y();\n        }\n    }\n}\n",
        );
        // Brackets opened on one line indent what follows once.
        check("foo(function(): void {\nbar();\n});\n", "foo(function(): void {\n    bar();\n});\n");
        check("x = [\n1,\n2\n];\n", "x = [\n    1,\n    2\n];\n");
        check("call(a,\nb);\n", "call(a,\n    b);\n");
    }

    #[test]
    fn indents_continued_statements_and_cases() {
        check("string s = \"a\"\n+ \"b\";\n", "string s = \"a\"\n    + \"b\";\n");
        check("Node n = Node::mapping()\n->set(x)\n->set(y);\n", "Node n = Node::mapping()\n    ->set(x)\n    ->set(y);\n");
        check(
            "switch (x) {\ncase 1:\na();\nb();\ndefault:\nc();\n}\n",
            "switch (x) {\n    case 1:\n        a();\n        b();\n    default:\n        c();\n}\n",
        );
        check("m = {\n\"a\" => 1,\n\"b\" => 2\n};\n", "m = {\n    \"a\" => 1,\n    \"b\" => 2\n};\n");
    }

    #[test]
    fn writes_slices_without_spaces() {
        check("x = s[0 : 4] + s[ : 4] + s[i+1 :] + s[: -1];\n", "x = s[0:4] + s[:4] + s[i + 1:] + s[:-1];\n");
        // A ternary's colon is spaced, in brackets too, and so is a type's.
        check("x = s[a?1:0:3];\ny = [a ? 1 : 2];\n", "x = s[a ? 1 : 0:3];\ny = [a ? 1 : 2];\n");
        check("map[string, function(int): int] m = {};\n", "map[string, function(int): int] m = {};\n");
    }

    #[test]
    fn indents_bodies_without_braces() {
        // A body on the next line goes under its header, an else under its if.
        check("if (x)\nreturn;\nb();\n", "if (x)\n    return;\nb();\n");
        check(
            "foreach (xs as x)\nif (x > 0)\nif (x > 9) a();\nelse b();\nelse\nc();\nd();\n",
            "foreach (xs as x)\n    if (x > 0)\n        if (x > 9) a();\n        else b();\n    else\n        c();\nd();\n",
        );
        // On the header's line, or as a block, it changes nothing.
        check("while (x) x--;\nif (x) {\na();\n} else if (y)\nb();\nelse {\nc();\n}\n", "while (x) x--;\nif (x) {\n    a();\n} else if (y)\n    b();\nelse {\n    c();\n}\n");
        check("foreach (xs as x)\nif (x) {\na();\n}\nb();\n", "foreach (xs as x)\n    if (x) {\n        a();\n    }\nb();\n");
        // A do-while's while has no body; a body's statement can continue.
        check("do {\nx--;\n} while (x > 0);\ny();\n", "do {\n    x--;\n} while (x > 0);\ny();\n");
        check("if (x)\ntotal = a\n+ b;\nc();\n", "if (x)\n    total = a\n        + b;\nc();\n");
    }

    #[test]
    fn tidies_blank_lines_and_line_ends() {
        check("\n\nx = 1;   \n\n\n\ny = 2;\n\n", "x = 1;\n\ny = 2;\n");
        check("if (a) {\n\n    b();\n\n}\n", "if (a) {\n    b();\n}\n");
        check("x = 1;\r\ny = 2;", "x = 1;\ny = 2;\n");
        check("\tx = 1;\n", "x = 1;\n");
    }

    #[test]
    fn comment_lines_take_the_next_lines_indentation() {
        check("if (a) {\n// first\nb();\n    // last\n}\n", "if (a) {\n    // first\n    b();\n    // last\n}\n");
        check("switch (x) {\n// a case\ncase 1:\na();\n}\n", "switch (x) {\n    // a case\n    case 1:\n        a();\n}\n");
    }

    /// The standard library and the test programs are kept formatted:
    /// after changing them, or the formatter, run `qiq fmt stdlib tests`.
    #[test]
    fn repository_is_formatted() {
        let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR"));
        let mut files = Vec::new();
        for directory in ["stdlib", "tests"] {
            crate::find_qiq_files(&root.join(directory), &mut files).expect("listing files");
        }
        assert!(files.len() > 50);
        let unformatted: Vec<String> = files
            .iter()
            .filter(|file| {
                let source = std::fs::read_to_string(file).expect("reading a file");
                format(&source).as_deref() != Ok(source.as_str())
            })
            .map(|file| file.strip_prefix(root).unwrap_or(file).display().to_string())
            .collect();
        assert!(unformatted.is_empty(), "not formatted (run `qiq fmt stdlib tests`): {unformatted:?}");
    }

    #[test]
    fn spaces_comparisons_but_not_generics() {
        check("if (a<b && c>d) { x = y<<2; }\n", "if (a < b && c > d) { x = y << 2; }\n");
        check(
            "Box < int > b = new Box < int >(1);\nmap[string, Box<Map<K,V>>] m;\nfunction f < T: key >(Sequence < (T, U) > s): Iterator<string[]> {}\n",
            "Box<int> b = new Box<int>(1);\nmap[string, Box<Map<K, V>>] m;\nfunction f<T: key>(Sequence<(T, U)> s): Iterator<string[]> {}\n",
        );
        // A lowercase name could be a variable or a class: kept as written.
        check("x = f(a < b, c > d);\ny = box<item>(1);\n", "x = f(a < b, c > d);\ny = box<item>(1);\n");
    }

    #[test]
    fn splits_long_lines() {
        let long = |n: usize| (0..n).map(|i| format!("argument{i}")).collect::<Vec<_>>().join(", ");
        // Filled: as much on each line as fits, after the commas.
        let source = format!("result = compute({});\n", long(14));
        let formatted = format(&source).unwrap();
        assert!(formatted.lines().all(|line| line.len() <= super::WIDTH), "{formatted}");
        assert_eq!(formatted.lines().count(), 2, "{formatted}");
        assert!(formatted.lines().nth(1).unwrap().starts_with("    argument"), "{formatted}");
        check(&source, &formatted);
        // The fewest brackets open first: the `&&`, not the commas inside.
        let condition = format!("if (ready && check({}) && done) {{\nrun();\n}}\n", long(11));
        let formatted = format(&condition).unwrap();
        assert!(formatted.contains("\n    && "), "{formatted}");
        assert!(formatted.ends_with(") {\n    run();\n}\n"), "{formatted}");
        // A declaration's parameters: its body is indented from its first line.
        let declaration = format!("function f({}): int {{\nreturn 1;\n}}\n", long(12).replace("argument", "int a"));
        let formatted = format(&declaration).unwrap();
        assert!(formatted.ends_with("): int {\n    return 1;\n}\n"), "{formatted}");
        // Nowhere to split: left long.
        let text = format!("print(\"{}\");\n", "x".repeat(130));
        check(&text, &text);
    }

    #[test]
    fn leaves_files_that_ask_alone() {
        check("// qiq fmt: off\nint x=1+2;\n", "// qiq fmt: off\nint x=1+2;\n");
        let generated = "// Code generated by wisp from a.wisp. DO NOT EDIT.\n\nint x=1+2;\n";
        check(generated, generated);
        // Only before the code.
        check("int x=1+2;\n// Code generated by hand. DO NOT EDIT.\n", "int x = 1 + 2;\n// Code generated by hand. DO NOT EDIT.\n");
    }

    #[test]
    fn refuses_what_it_cannot_read() {
        assert!(format("s = \"open;\n").is_err());
        assert!(format("x = (1;\n").is_err());
    }
}
