//! qiq.mod files, which make a directory a module (a package of qiq files
//! that other modules can import):
//!
//!     module github.com/you/myapp
//!
//!     qiq 1.0
//!
//!     require github.com/ada/web v1.4.2
//!     require (
//!         github.com/lin/slug v0.3.0
//!     )
//!
//!     replace github.com/ada/web => ../web
//!
//! `module` names the module: its import path. `qiq` is the oldest compiler
//! version the module works with. `require` lists the modules it imports
//! and the minimum version of each. `replace` uses a local directory instead
//! of a downloaded module (only in the main module's qiq.mod).

use std::cmp::Ordering;
use std::collections::HashSet;
use std::fmt;
use std::path::PathBuf;

pub const MOD_FILE: &str = "qiq.mod";

/// A semantic version: v1.4.2, or v2.0.0-beta.1.
#[derive(Debug, Clone, PartialEq, Eq, Hash)]
pub struct Version {
    major: u64,
    minor: u64,
    patch: u64,
    /// The prerelease part after "-", or empty for a release.
    prerelease: String,
}

impl Version {
    pub fn is_prerelease(&self) -> bool {
        !self.prerelease.is_empty()
    }

    pub fn major(&self) -> u64 {
        self.major
    }

    /// Whether it matches a partial version: v1 (major 1) or v1.2 (major 1,
    /// minor 2).
    pub fn matches(&self, major: u64, minor: Option<u64>) -> bool {
        self.major == major && minor.map_or(true, |minor| self.minor == minor)
    }

    /// A partial version, as `qiq get module@v1` or `@v1.2` takes it:
    /// (major, minor). A full version such as v1.2.3 isn't one.
    pub fn parse_partial(text: &str) -> Option<(u64, Option<u64>)> {
        let numbers: Vec<&str> = text.strip_prefix('v')?.split('.').collect();
        if numbers.len() > 2 || !numbers.iter().all(|number| number_without_leading_zeros(number)) {
            return None;
        }
        let major = numbers[0].parse().ok()?;
        let minor = match numbers.get(1) {
            Some(number) => Some(number.parse().ok()?),
            None => None,
        };
        Some((major, minor))
    }

    pub fn parse(text: &str) -> Option<Version> {
        let rest = text.strip_prefix('v')?;
        let (core, prerelease) = match rest.split_once('-') {
            Some((core, prerelease)) => (core, prerelease),
            None => (rest, ""),
        };
        let numbers: Vec<&str> = core.split('.').collect();
        if numbers.len() != 3 {
            return None;
        }
        let number = |text: &str| if number_without_leading_zeros(text) { text.parse::<u64>().ok() } else { None };
        let prerelease_valid = !rest.contains('-')
            || (!prerelease.is_empty()
                && prerelease
                    .split('.')
                    .all(|part| !part.is_empty() && part.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'-')));
        if !prerelease_valid {
            return None;
        }
        Some(Version {
            major: number(numbers[0])?,
            minor: number(numbers[1])?,
            patch: number(numbers[2])?,
            prerelease: prerelease.to_string(),
        })
    }
}

impl fmt::Display for Version {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "v{}.{}.{}", self.major, self.minor, self.patch)?;
        if !self.prerelease.is_empty() {
            write!(f, "-{}", self.prerelease)?;
        }
        Ok(())
    }
}

impl Ord for Version {
    /// Semantic version precedence: a prerelease comes before its release,
    /// and prerelease parts compare numerically when both are numbers.
    fn cmp(&self, other: &Self) -> Ordering {
        let core = (self.major, self.minor, self.patch).cmp(&(other.major, other.minor, other.patch));
        if core != Ordering::Equal {
            return core;
        }
        match (self.prerelease.is_empty(), other.prerelease.is_empty()) {
            (true, true) => return Ordering::Equal,
            (true, false) => return Ordering::Greater,
            (false, true) => return Ordering::Less,
            (false, false) => {}
        }
        let mut left = self.prerelease.split('.');
        let mut right = other.prerelease.split('.');
        loop {
            match (left.next(), right.next()) {
                (None, None) => return Ordering::Equal,
                (None, Some(_)) => return Ordering::Less,
                (Some(_), None) => return Ordering::Greater,
                (Some(a), Some(b)) => {
                    let order = match (a.parse::<u64>(), b.parse::<u64>()) {
                        (Ok(a), Ok(b)) => a.cmp(&b),
                        (Ok(_), Err(_)) => Ordering::Less,
                        (Err(_), Ok(_)) => Ordering::Greater,
                        (Err(_), Err(_)) => a.cmp(b),
                    };
                    if order != Ordering::Equal {
                        return order;
                    }
                }
            }
        }
    }
}

impl PartialOrd for Version {
    fn partial_cmp(&self, other: &Self) -> Option<Ordering> {
        Some(self.cmp(other))
    }
}

#[derive(Debug, Default)]
pub struct ModFile {
    pub module: String,
    /// The `qiq` line: the oldest compiler version (major.minor) it needs.
    pub qiq: Option<(u64, u64)>,
    pub requires: Vec<(String, Version)>,
    /// Module path -> local directory (relative to the qiq.mod's directory).
    pub replaces: Vec<(String, String)>,
    /// Requirements marked `// indirect`: needed by other required modules,
    /// not imported by this one.
    pub indirect: HashSet<String>,
    /// `command <name> <program>`: `qiq <name> args...` runs the program, a
    /// file of this module (`./migrations/main.qiq`) or a program of a
    /// required module, by its import path (`github.com/you/tool/cmd/tool`).
    pub commands: Vec<(String, String)>,
}

/// qiq's own commands, which a `command` in qiq.mod can't take the name of.
pub const BUILT_IN_COMMANDS: &[&str] = &["run", "build", "check", "fmt", "test", "serve", "server", "mod", "get", "help", "version"];

/// Digits, with no leading zero unless it's just "0".
fn number_without_leading_zeros(text: &str) -> bool {
    !text.is_empty() && text.bytes().all(|b| b.is_ascii_digit()) && (text == "0" || !text.starts_with('0'))
}

/// The major version a path element such as "v2" stands for, as the last
/// element of a module path: 2 and up, written without leading zeros.
pub fn major_suffix(element: &str) -> Option<u64> {
    let digits = element.strip_prefix('v')?;
    if !number_without_leading_zeros(digits) {
        return None;
    }
    digits.parse::<u64>().ok().filter(|major| *major >= 2)
}

/// A module path split into the path without its major version suffix and
/// that major version, as in Go: github.com/ada/web/v2 is major version 2 of
/// github.com/ada/web, and a module of its own. A path without a suffix has
/// the v0 and v1 versions.
pub fn split_major(path: &str) -> (&str, Option<u64>) {
    match path.rsplit_once('/') {
        Some((base, last)) => match major_suffix(last) {
            Some(major) => (base, Some(major)),
            None => (path, None),
        },
        None => (path, None),
    }
}

/// The module path of major version `major` of the module at `path`:
/// github.com/ada/web for v0 and v1, github.com/ada/web/v3 for v3.
pub fn path_for_major(path: &str, major: u64) -> String {
    let base = split_major(path).0;
    if major <= 1 { base.to_string() } else { format!("{base}/v{major}") }
}

/// Whether `major` is a major version of the module at `path`.
pub fn has_major(path: &str, major: u64) -> bool {
    match split_major(path).1 {
        Some(suffix) => major == suffix,
        None => major <= 1,
    }
}

/// Why a version with major version `major` isn't one of `path`'s, naming
/// the module it belongs to.
pub fn wrong_major(path: &str, major: u64, version: &str) -> String {
    let range = match split_major(path).1 {
        Some(suffix) => format!("v{suffix}.x.x"),
        None => "v0.x.x and v1.x.x".to_string(),
    };
    format!("{path} has only {range} versions; {version} is a version of {}", path_for_major(path, major))
}

/// When a module's qiq.mod declares `declared` but it's required as
/// `required`, and the two differ only in their major version suffix, what
/// to do about it; otherwise "".
pub fn major_suffix_hint(required: &str, declared: &str) -> String {
    if split_major(required).0 != split_major(declared).0 {
        return String::new();
    }
    match split_major(required).1 {
        Some(major) => format!(": a module's v{major} versions must declare 'module {required}' in their {MOD_FILE}"),
        None => format!(": {declared} is a module of its own; require it as {declared}"),
    }
}

/// When `import` is inside the module at `module` only because its next
/// path element is a major version suffix (github.com/ada/web/v2/mux in
/// github.com/ada/web), the module it's really in: github.com/ada/web/v2.
pub fn major_version_import(module: &str, import: &str) -> Option<String> {
    let rest = import.strip_prefix(module)?.strip_prefix('/')?;
    let first = rest.split('/').next()?;
    let major = major_suffix(first)?;
    if split_major(module).1.is_some() {
        return None;
    }
    Some(format!("{module}/v{major}"))
}

/// What's wrong with a module path's major version suffix, if anything:
/// v0 and v1 modules have none, so a path ending in /v0, /v1, or a number
/// with a leading zero such as /v02 isn't valid.
pub fn bad_major_suffix(path: &str) -> Option<String> {
    let last = path.rsplit('/').next().unwrap_or(path);
    let digits = last.strip_prefix('v')?;
    if !path.contains('/') || digits.is_empty() || !digits.bytes().all(|b| b.is_ascii_digit()) || major_suffix(last).is_some() {
        return None;
    }
    let base = &path[..path.len() - last.len() - 1];
    Some(format!(
        "invalid module path '{path}': a major version suffix is /v2 or later, without leading zeros; v0 and v1 versions have none, so their module path is {base}"
    ))
}

/// Whether `path` is a valid module path. Modules that can be required must
/// start with a domain name (`github.com/ada/web`), because that's where
/// they're downloaded from; a main module can be named anything (`myapp`).
pub fn valid_module_path(path: &str, needs_domain: bool) -> bool {
    let segments: Vec<&str> = path.split('/').collect();
    let segments_valid = segments.iter().all(|segment| {
        !segment.is_empty()
            && *segment != "."
            && *segment != ".."
            && segment.bytes().all(|b| b.is_ascii_alphanumeric() || b"._~-".contains(&b))
    });
    let domain = segments[0].contains('.') && !segments[0].starts_with('.') && !segments[0].ends_with('.');
    segments_valid && (!needs_domain || domain) && bad_major_suffix(path).is_none()
}

/// The compiler's own version as (major, minor).
pub fn compiler_version() -> (u64, u64) {
    let mut parts = env!("CARGO_PKG_VERSION").split('.').map(|part| part.parse::<u64>().unwrap_or(0));
    (parts.next().unwrap_or(0), parts.next().unwrap_or(0))
}

/// Parses a qiq.mod file; errors are prefixed with `name:line: `.
pub fn parse(text: &str, name: &str) -> Result<ModFile, String> {
    let mut file = ModFile::default();
    // Inside `require (` or `replace (`: which one.
    let mut block: Option<&str> = None;
    for (index, raw) in text.lines().enumerate() {
        let line_number = index + 1;
        let error = |message: String| format!("{name}:{line_number}: {message}");
        let (line, comment) = match raw.find("//") {
            Some(position) => (&raw[..position], raw[position + 2..].trim()),
            None => (raw, ""),
        };
        let line = line.trim();
        if line.is_empty() {
            continue;
        }
        let (directive, arguments) = match block {
            Some(directive) => {
                if line == ")" {
                    block = None;
                    continue;
                }
                (directive, line)
            }
            None => {
                let (directive, arguments) = line.split_once(char::is_whitespace).unwrap_or((line, ""));
                let arguments = arguments.trim();
                if arguments == "(" && matches!(directive, "require" | "replace" | "command") {
                    block = Some(match directive {
                        "require" => "require",
                        "replace" => "replace",
                        _ => "command",
                    });
                    continue;
                }
                (directive, arguments)
            }
        };
        let words: Vec<&str> = arguments.split_whitespace().collect();
        match directive {
            "module" => {
                if !file.module.is_empty() {
                    return Err(error("'module' is repeated".to_string()));
                }
                if let Some(problem) = words.first().and_then(|word| bad_major_suffix(word)) {
                    return Err(error(problem));
                }
                if words.len() != 1 || !valid_module_path(words[0], false) {
                    return Err(error(format!(
                        "invalid module path '{arguments}': use letters, digits, and . _ ~ -, separated by /, such as github.com/you/project"
                    )));
                }
                file.module = words[0].to_string();
            }
            "qiq" => {
                let version = words.first().and_then(|word| {
                    let (major, minor) = word.split_once('.')?;
                    Some((major.parse::<u64>().ok()?, minor.parse::<u64>().ok()?))
                });
                match version {
                    Some(version) if words.len() == 1 && file.qiq.is_none() => file.qiq = Some(version),
                    _ => return Err(error(format!("invalid qiq version '{arguments}': expected a version such as 0.1"))),
                }
            }
            "require" => {
                if words.len() != 2 {
                    return Err(error("expected 'require <module path> <version>'".to_string()));
                }
                if let Some(problem) = bad_major_suffix(words[0]) {
                    return Err(error(problem));
                }
                if !valid_module_path(words[0], true) {
                    return Err(error(format!(
                        "invalid module path '{}': a required module's path starts with a domain name, such as github.com/ada/web",
                        words[0]
                    )));
                }
                let version = Version::parse(words[1]).ok_or_else(|| {
                    error(format!("invalid version '{}': expected a version such as v1.2.3", words[1]))
                })?;
                if !has_major(words[0], version.major) {
                    return Err(error(wrong_major(words[0], version.major, words[1])));
                }
                if file.requires.iter().any(|(path, _)| path == words[0]) {
                    return Err(error(format!("{} is required more than once", words[0])));
                }
                if comment == "indirect" {
                    file.indirect.insert(words[0].to_string());
                }
                file.requires.push((words[0].to_string(), version));
            }
            "replace" => {
                if words.len() != 3 || words[1] != "=>" {
                    return Err(error("expected 'replace <module path> => <directory>'".to_string()));
                }
                let target = words[2];
                if !(target.starts_with("./") || target.starts_with("../") || target.starts_with('/') || target == "." || target == "..") {
                    return Err(error(format!(
                        "replace target '{target}' must be a local directory starting with ./, ../, or /"
                    )));
                }
                if file.replaces.iter().any(|(path, _)| path == words[0]) {
                    return Err(error(format!("{} is replaced more than once", words[0])));
                }
                file.replaces.push((words[0].to_string(), target.to_string()));
            }
            "command" => {
                if words.len() != 2 {
                    return Err(error("expected 'command <name> <program>', such as 'command migrate ./migrations/main.qiq'".to_string()));
                }
                let (command, program) = (words[0], words[1]);
                let named = command.starts_with(|c: char| c.is_ascii_alphabetic())
                    && command.bytes().all(|b| b.is_ascii_alphanumeric() || b"-_:".contains(&b));
                if !named {
                    return Err(error(format!("invalid command name '{command}': use letters, digits, and - _ :, starting with a letter")));
                }
                if BUILT_IN_COMMANDS.contains(&command) {
                    return Err(error(format!("a command can't be named '{command}': that's qiq's own 'qiq {command}'")));
                }
                if file.commands.iter().any(|(existing, _)| existing == command) {
                    return Err(error(format!("command '{command}' is declared more than once")));
                }
                let local = program.starts_with("./") || program.starts_with("../");
                if !local && !valid_module_path(program, true) {
                    return Err(error(format!(
                        "invalid program '{program}': give a file of this module, starting with ./ (./tools/migrate.qiq), or a module's program by its import path (github.com/you/tool/cmd/tool)"
                    )));
                }
                file.commands.push((command.to_string(), program.to_string()));
            }
            _ => return Err(error(format!("unknown directive '{directive}': expected module, qiq, require, replace, or command"))),
        }
    }
    if block.is_some() {
        return Err(format!("{name}: missing ')' to end a block"));
    }
    if file.module.is_empty() {
        return Err(format!("{name}: missing 'module' line naming the module"));
    }
    if let Some((major, minor)) = file.qiq {
        let (have_major, have_minor) = compiler_version();
        if (major, minor) > (have_major, have_minor) {
            return Err(format!(
                "{name}: the module needs qiq {major}.{minor} or newer, but this is qiq {}",
                env!("CARGO_PKG_VERSION")
            ));
        }
    }
    for (path, _) in &file.replaces {
        if !file.requires.iter().any(|(required, _)| required == path) {
            return Err(format!("{name}: {path} is replaced but not required; add 'require {path} <version>'"));
        }
    }
    Ok(file)
}

/// The `command` lines of a qiq.mod, as written back when qiq rewrites it.
pub fn format_commands(commands: &[(String, String)]) -> String {
    match commands.len() {
        0 => String::new(),
        1 => format!("\ncommand {} {}\n", commands[0].0, commands[0].1),
        _ => {
            let width = commands.iter().map(|(name, _)| name.len()).max().unwrap_or(0);
            let lines: String = commands.iter().map(|(name, program)| format!("    {name:width$} {program}\n")).collect();
            format!("\ncommand (\n{lines})\n")
        }
    }
}

/// The text of a new qiq.mod.
pub fn new_file(module: &str) -> String {
    let (major, minor) = compiler_version();
    format!("module {module}\n\nqiq {major}.{minor}\n")
}

/// Where downloaded modules are kept: $QIQ_MODCACHE, or qiq/mod in the
/// user's cache directory.
pub fn cache_directory() -> PathBuf {
    if let Some(directory) = std::env::var_os("QIQ_MODCACHE").filter(|value| !value.is_empty()) {
        return PathBuf::from(directory);
    }
    if let Some(directory) = std::env::var_os("XDG_CACHE_HOME").filter(|value| !value.is_empty()) {
        return PathBuf::from(directory).join("qiq").join("mod");
    }
    let home = std::env::var_os("HOME").unwrap_or_default();
    PathBuf::from(home).join(".cache").join("qiq").join("mod")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn versions_order_like_semver() {
        let order = ["v0.1.0", "v0.9.0", "v0.10.0", "v1.0.0-alpha", "v1.0.0-alpha.2", "v1.0.0-alpha.10", "v1.0.0-beta", "v1.0.0", "v1.0.1", "v2.0.0"];
        let versions: Vec<Version> = order.iter().map(|text| Version::parse(text).unwrap()).collect();
        for pair in versions.windows(2) {
            assert!(pair[0] < pair[1], "{} < {}", pair[0], pair[1]);
        }
        for bad in ["1.0.0", "v1.0", "v1.0.0.0", "v01.0.0", "v1.0.0-", "v1.0.0-a..b", "vx.y.z"] {
            assert!(Version::parse(bad).is_none(), "{bad}");
        }
        assert_eq!(Version::parse("v1.2.3-rc.1").unwrap().to_string(), "v1.2.3-rc.1");
    }

    #[test]
    fn major_version_suffixes() {
        assert_eq!(split_major("github.com/ada/web/v2"), ("github.com/ada/web", Some(2)));
        assert_eq!(split_major("github.com/ada/web/v10"), ("github.com/ada/web", Some(10)));
        for path in ["github.com/ada/web", "github.com/ada/v2web", "github.com/ada/web/v1", "github.com/ada/web/v02", "v2"] {
            assert_eq!(split_major(path), (path, None), "{path}");
        }
        assert!(has_major("github.com/ada/web", 0) && has_major("github.com/ada/web", 1) && !has_major("github.com/ada/web", 2));
        assert!(has_major("github.com/ada/web/v3", 3) && !has_major("github.com/ada/web/v3", 1));
        assert_eq!(path_for_major("github.com/ada/web/v2", 1), "github.com/ada/web");
        assert_eq!(path_for_major("github.com/ada/web", 3), "github.com/ada/web/v3");
        assert_eq!(
            wrong_major("github.com/ada/web", 2, "v2.0.0"),
            "github.com/ada/web has only v0.x.x and v1.x.x versions; v2.0.0 is a version of github.com/ada/web/v2"
        );
        assert_eq!(wrong_major("github.com/ada/web/v2", 1, "v1"), "github.com/ada/web/v2 has only v2.x.x versions; v1 is a version of github.com/ada/web");

        // v0 and v1 have no suffix.
        assert!(valid_module_path("github.com/ada/web/v2", true));
        for path in ["github.com/ada/web/v0", "github.com/ada/web/v1", "github.com/ada/web/v02"] {
            assert!(!valid_module_path(path, true), "{path}");
            assert!(bad_major_suffix(path).unwrap().ends_with("so their module path is github.com/ada/web"), "{path}");
        }
        for path in ["github.com/ada/web", "github.com/ada/web/v2", "github.com/ada/version", "v1"] {
            assert!(bad_major_suffix(path).is_none(), "{path}");
        }

        assert_eq!(major_version_import("github.com/ada/web", "github.com/ada/web/v2/mux"), Some("github.com/ada/web/v2".to_string()));
        assert_eq!(major_version_import("github.com/ada/web", "github.com/ada/web/v2"), Some("github.com/ada/web/v2".to_string()));
        assert_eq!(major_version_import("github.com/ada/web", "github.com/ada/web/mux"), None);
        assert_eq!(major_version_import("github.com/ada/web", "github.com/ada/web/v1/mux"), None);
        assert_eq!(major_version_import("github.com/ada/web/v2", "github.com/ada/web/v2/mux"), None);

        assert_eq!(major_suffix_hint("github.com/ada/web/v2", "github.com/ada/web"), ": a module's v2 versions must declare 'module github.com/ada/web/v2' in their qiq.mod");
        assert_eq!(major_suffix_hint("github.com/ada/web", "github.com/ada/web/v2"), ": github.com/ada/web/v2 is a module of its own; require it as github.com/ada/web/v2");
        assert_eq!(major_suffix_hint("github.com/ada/web", "github.com/lin/web"), "");

        // Partial versions, for qiq get module@v1 and @v1.2.
        assert_eq!(Version::parse_partial("v1"), Some((1, None)));
        assert_eq!(Version::parse_partial("v1.2"), Some((1, Some(2))));
        for bad in ["v1.2.3", "1", "v", "v01", "v1.", "v1.x", "latest"] {
            assert_eq!(Version::parse_partial(bad), None, "{bad}");
        }
        let v = Version::parse("v1.2.3").unwrap();
        assert!(v.matches(1, None) && v.matches(1, Some(2)) && !v.matches(1, Some(3)) && !v.matches(2, None));

        // Both major versions can be required at once.
        let file = parse("module app\nrequire (\n    x.com/a v1.4.0\n    x.com/a/v2 v2.1.0\n)\n", "qiq.mod").unwrap();
        assert_eq!(file.requires.len(), 2);
    }

    #[test]
    fn parses_mod_files() {
        let file = parse(
            "// my app\nmodule github.com/you/myapp\n\nqiq 0.1\n\nrequire github.com/ada/web v1.4.2\nrequire (\n    github.com/lin/slug v0.3.0 // slugs\n)\nreplace github.com/ada/web => ../web\n",
            "qiq.mod",
        )
        .unwrap();
        assert_eq!(file.module, "github.com/you/myapp");
        assert_eq!(file.qiq, Some((0, 1)));
        assert_eq!(file.requires.len(), 2);
        assert_eq!(file.requires[1].0, "github.com/lin/slug");
        assert_eq!(file.replaces, vec![("github.com/ada/web".to_string(), "../web".to_string())]);
        assert!(file.indirect.is_empty());
        let file = parse("module app\nrequire (\n    x.com/a v1.0.0\n    x.com/b v1.0.0 // indirect\n)\n", "qiq.mod").unwrap();
        assert_eq!(file.indirect.iter().collect::<Vec<_>>(), vec!["x.com/b"]);
        // Commands, on a line or in a block, and written back the same way.
        let file = parse("module app\ncommand migrate ./migrations/main.qiq\ncommand (\n    wisp github.com/qiq-dev/wisp/cmd/wisp\n    db:seed ../tools/seed.qiq\n)\n", "qiq.mod").unwrap();
        let commands: Vec<(&str, &str)> = file.commands.iter().map(|(name, program)| (name.as_str(), program.as_str())).collect();
        assert_eq!(commands, vec![("migrate", "./migrations/main.qiq"), ("wisp", "github.com/qiq-dev/wisp/cmd/wisp"), ("db:seed", "../tools/seed.qiq")]);
        assert_eq!(format_commands(&file.commands[..1]), "\ncommand migrate ./migrations/main.qiq\n");
        let block = format_commands(&file.commands);
        assert_eq!(parse(&format!("module app\n{block}"), "qiq.mod").unwrap().commands, file.commands);

        let errors = [
            ("qiq 0.1\n", "qiq.mod: missing 'module' line naming the module"),
            ("module a b\n", "qiq.mod:1: invalid module path 'a b'"),
            ("module app\nrequire web v1.0.0\n", "qiq.mod:2: invalid module path 'web'"),
            ("module app\nrequire x.com/web 1.0\n", "qiq.mod:2: invalid version '1.0'"),
            ("module app\nrequire x.com/web v2.0.0\n", "qiq.mod:2: x.com/web has only v0.x.x and v1.x.x versions; v2.0.0 is a version of x.com/web/v2"),
            ("module app\nrequire x.com/web/v2 v1.3.0\n", "qiq.mod:2: x.com/web/v2 has only v2.x.x versions; v1.3.0 is a version of x.com/web"),
            ("module app\nrequire x.com/web/v1 v1.3.0\n", "qiq.mod:2: invalid module path 'x.com/web/v1': a major version suffix is /v2 or later"),
            ("module x.com/app/v1\n", "qiq.mod:1: invalid module path 'x.com/app/v1'"),
            ("module app\nrequire x.com/a v1.0.0\nrequire x.com/a v1.1.0\n", "qiq.mod:3: x.com/a is required more than once"),
            ("module app\nreplace x.com/a => ../a\n", "qiq.mod: x.com/a is replaced but not required"),
            ("module app\nrequire x.com/a v1.0.0\nreplace x.com/a => elsewhere\n", "qiq.mod:3: replace target 'elsewhere'"),
            ("module app\nrequire (\nx.com/a v1.0.0\n", "qiq.mod: missing ')'"),
            ("module app\nqiq 99.0\n", "qiq.mod: the module needs qiq 99.0 or newer"),
            ("module app\nversion 1\n", "qiq.mod:2: unknown directive 'version'"),
            ("module app\ncommand migrate\n", "qiq.mod:2: expected 'command <name> <program>'"),
            ("module app\ncommand build ./b.qiq\n", "qiq.mod:2: a command can't be named 'build'"),
            ("module app\ncommand 9x ./b.qiq\n", "qiq.mod:2: invalid command name '9x'"),
            ("module app\ncommand a ./a.qiq\ncommand a ./b.qiq\n", "qiq.mod:3: command 'a' is declared more than once"),
            ("module app\ncommand a tools/a.qiq\n", "qiq.mod:2: invalid program 'tools/a.qiq'"),
        ];
        for (text, expected) in errors {
            let error = parse(text, "qiq.mod").unwrap_err();
            assert!(error.starts_with(expected), "{text:?}: {error}");
        }
    }
}
