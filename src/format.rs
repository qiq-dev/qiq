//! `qiq fmt`: formats qiq source in one style, as gofmt does for Go.
//!
//! It works on the source's tokens, not on the parsed program, which loses
//! comments and rewrites some code (compound assignments, f-strings). Each
//! token keeps its text exactly as written, so strings, raw strings, and
//! comments never change. What it does change:
//!
//! - Indentation: four spaces for each bracket still open at the start of a
//!   line (counted once per line that opened them), one more for a line
//!   that continues the statement above, and one more for the statements
//!   under a `case` or `default` in a switch.
//! - Spacing on a line: one space around binary operators and after commas,
//!   none inside brackets or around `->` and `::`, and so on (see `space`).
//! - Blank lines: at most one in a row, none at the start or end of a block
//!   or of the file. Trailing whitespace goes, and the file ends with a line
//!   break.
//!
//! Lines are never joined or split. Spacing around `<` and `>` is kept as
//! written, since a token alone can't tell a generic `Box<int>` from a
//! comparison. Before giving its result, `format` checks that the compiler
//! reads the same tokens from it as from the original, so formatting can't
//! change what a program means.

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

/// What's known about a line's tokens while spacing them.
struct LineState {
    /// `?` of a ternary waiting for its `:`.
    ternaries: usize,
}

/// The space to put between two tokens on a line. `before_previous` is the
/// token before `previous` (for unary operators), `brace_is_block` whether a
/// `{` or `}` here is a block's (not a map literal's).
fn space(previous: &Token, before_previous: Option<&Token>, current: &Token, brace_is_block: bool, state: &mut LineState) -> String {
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
    if cp && matches!(c, "," | ";") {
        return none;
    }
    if pp && matches!(p, "," | ";") {
        return one;
    }
    if pp && matches!(p, "->" | "?->" | "::") || cp && matches!(c, "->" | "?->" | "::") {
        return none;
    }
    // Kept as written: a generic's angle brackets look like comparisons.
    if (pp && matches!(p, "<" | ">" | "<<" | ">>")) || (cp && matches!(c, "<" | ">" | "<<" | ">>")) {
        return if current.space_before.is_empty() { none } else { one };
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
    // ?int: a nullable type, written against its type.
    if pp && p == "?" && current.kind == Kind::Word && current.space_before.is_empty() && matches!(c, "int" | "double" | "bool" | "byte") {
        return none;
    }
    // Two of these together would read as another operator: - -1 isn't --1.
    if (p.ends_with('-') && c.starts_with('-')) || (p.ends_with('+') && c.starts_with('+')) {
        return one;
    }
    if cp && c == ":" {
        if state.ternaries > 0 {
            state.ternaries -= 1;
            return one;
        }
        return none;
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
}

/// `source` formatted, or why it can't be.
pub fn format(source: &str) -> Result<String, String> {
    let tokens = scan(source)?;
    // A file can ask to be left as written (a test of odd spacing, say).
    if tokens.iter().any(|token| token.kind == Kind::LineComment && token.text.trim_end() == "// qiq fmt: off") {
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
    let mut out = String::new();
    let mut stack: Vec<Opener> = Vec::new();
    // The last token that isn't a comment, of the code so far.
    let mut last_code: Option<Token> = None;
    let mut previous_line_ended: Option<Token> = None;
    let mut blank_pending = false;
    let mut wrote_any = false;
    let mut line_indents: Vec<Option<usize>> = Vec::new();
    let mut rendered: Vec<String> = Vec::new();
    // First pass: each line's text after its indentation, and its indent
    // (None for a comment-only line, which takes the next line's).
    let mut comment_bases: Vec<usize> = Vec::new();
    for line in &lines {
        if line.is_empty() {
            line_indents.push(None);
            rendered.push(String::new());
            comment_bases.push(0);
            continue;
        }
        let first = &line[0];
        let innermost = stack.last();
        let base = innermost.map_or(0, |opener| opener.indent + 4);
        let in_switch = innermost.is_some_and(|opener| opener.switch);
        let starts_case = first.is_word("case") || first.is_word("default");
        let closes = first.kind == Kind::Punct && matches!(first.text.as_str(), ")" | "]" | "}");
        let body = if in_switch && !starts_case { base + 4 } else { base };
        let indent = if closes {
            innermost.map_or(0, |opener| opener.indent)
        } else if first.is_comment() && line.iter().all(Token::is_comment) {
            comment_bases.push(body);
            line_indents.push(None);
            rendered.push(render(line, &mut stack, &mut last_code, 0)?);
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
                && innermost.map_or(true, |opener| opener.closer == "}");
            body + if continues { 4 } else { 0 }
        };
        comment_bases.push(body);
        line_indents.push(Some(indent));
        rendered.push(render(line, &mut stack, &mut last_code, indent)?);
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

/// A line's tokens, spaced, without its indentation; updates the open
/// brackets.
fn render(line: &[Token], stack: &mut Vec<Opener>, last_code: &mut Option<Token>, indent: usize) -> Result<String, String> {
    let mut text = String::new();
    let mut state = LineState { ternaries: 0 };
    let switch_line = line.iter().any(|token| token.is_word("switch"));
    let match_line = line.iter().any(|token| token.is_word("match"));
    // What came before the line, for an operator starting it: `+ "b"` on a
    // line continuing `string s = "a"` is a binary plus.
    let before_line = last_code.clone();
    // The indentation of the line where the last `)` closed was opened.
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
            text.push_str(&space(&line[index - 1], before_previous, token, block, &mut state));
        }
        // A ternary's `?`, not a nullable type's (?int), so its `:` is spaced.
        let nullable = line.get(index + 1).is_some_and(|next| {
            next.kind == Kind::Word && next.space_before.is_empty() && matches!(next.text.as_str(), "int" | "double" | "bool" | "byte")
        });
        if token.is("?") && !nullable {
            state.ternaries += 1;
        }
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
                    // `if (a\n    || b) {`: the block is the `if` line's.
                    let indent = match closed_indent {
                        Some(opened) if block && last_code.as_ref().is_some_and(|last| last.is(")")) => opened.min(indent),
                        _ => indent,
                    };
                    stack.push(Opener { closer, indent, switch: switch_line && token.is("{"), block, arms: match_line && token.is("{") });
                }
                ")" | "]" | "}" => match stack.pop() {
                    None => return Err(format!("'{}' closes nothing", token.text)),
                    Some(opener) => closed_indent = Some(opener.indent),
                },
                _ => {}
            }
        }
        if !token.is_comment() {
            *last_code = Some(token.clone());
        }
    }
    Ok(text)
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
    fn leaves_files_that_ask_alone() {
        check("// qiq fmt: off\nint x=1+2;\n", "// qiq fmt: off\nint x=1+2;\n");
    }

    #[test]
    fn refuses_what_it_cannot_read() {
        assert!(format("s = \"open;\n").is_err());
        assert!(format("x = (1;\n").is_err());
    }
}
