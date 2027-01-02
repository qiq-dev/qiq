//! `qiq run` and `qiq build` with a program's import path and a version
//! (`github.com/ada/tool@latest`), with git repositories made here in place
//! of GitHub's.

use std::path::{Path, PathBuf};
use std::process::{Command, Output};

struct World(PathBuf);

impl World {
    fn new(name: &str) -> Self {
        let root = std::env::temp_dir().join(format!("qiq-modules-{name}-{}", std::process::id()));
        for directory in ["here", "github.com/ada"] {
            std::fs::create_dir_all(root.join(directory)).unwrap();
        }
        World(root)
    }

    /// A command that reads https://github.com/... from this directory, and
    /// has a module cache of its own.
    fn command(&self, program: &str, directory: &Path) -> Command {
        let mut command = Command::new(program);
        command
            .current_dir(directory)
            .env("QIQ_MODCACHE", self.0.join("cache"))
            .env("GIT_CONFIG_GLOBAL", "/dev/null")
            .env("GIT_CONFIG_COUNT", "1")
            .env("GIT_CONFIG_KEY_0", format!("url.file://{}/.insteadOf", self.0.display()))
            .env("GIT_CONFIG_VALUE_0", "https://");
        command
    }

    /// Commits `files` to github.com/ada/<name>, and tags them.
    fn publish(&self, name: &str, version: &str, files: &[(&str, &str)]) {
        let root = self.0.join("github.com/ada").join(name);
        let git = |arguments: &[&str]| {
            let output = self.command("git", &root).args(["-c", "user.name=a", "-c", "user.email=a@example.com"]).args(arguments).output().unwrap();
            assert!(output.status.success(), "{}", String::from_utf8_lossy(&output.stderr));
        };
        if !root.exists() {
            std::fs::create_dir_all(&root).unwrap();
            git(&["init", "-q"]);
        }
        for (file, text) in files {
            let path = root.join(file);
            std::fs::create_dir_all(path.parent().unwrap()).unwrap();
            std::fs::write(path, text).unwrap();
        }
        git(&["add", "-A"]);
        git(&["commit", "-qm", version]);
        git(&["tag", version]);
    }

    fn qiq(&self, arguments: &[&str]) -> Output {
        self.command(env!("CARGO_BIN_EXE_qiq"), &self.0.join("here")).args(arguments).output().unwrap()
    }

    fn prints(&self, arguments: &[&str], expected: &str) {
        let output = self.qiq(arguments);
        let errors = String::from_utf8_lossy(&output.stderr);
        assert_eq!(String::from_utf8_lossy(&output.stdout), expected, "{arguments:?}: {errors}");
        assert!(output.status.success(), "{errors}");
    }

    fn fails(&self, arguments: &[&str], expected: &str) {
        let output = self.qiq(arguments);
        let errors = String::from_utf8_lossy(&output.stderr);
        assert!(!output.status.success() && errors.contains(expected), "{arguments:?}: {errors}");
    }
}

impl Drop for World {
    fn drop(&mut self) {
        // Downloaded files are read-only, but their directories aren't.
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

#[test]
fn programs_run_without_a_project() {
    let world = World::new("run");
    let tool = "import argv from \"std/os\"; import name from \"../tool\"; println(name(), json_encode(array_slice(argv(), 1)));";
    world.publish("tool", "v1.0.0", &[
        ("qiq.mod", "module github.com/ada/tool\n"),
        ("tool.qiq", "function name(): string { return \"one\"; }\n"),
        ("cmd/show.qiq", tool),
    ]);
    world.prints(&["run", "github.com/ada/tool/cmd/show@latest", "a", "-b"], "one [\"a\",\"-b\"]\n");
    // A newer release, a prerelease, and a main.qiq that the module's path names.
    world.publish("tool", "v1.1.0", &[("tool.qiq", "function name(): string { return \"two\"; }\n"), ("main.qiq", "println(\"main\");")]);
    world.publish("tool", "v1.2.0-rc.1", &[("tool.qiq", "function name(): string { return \"rc\"; }\n")]);
    world.prints(&["run", "github.com/ada/tool/cmd/show@latest"], "two []\n");
    world.prints(&["run", "github.com/ada/tool/cmd/show@v1"], "two []\n");
    world.prints(&["run", "github.com/ada/tool/cmd/show@v1.0.0"], "one []\n");
    world.prints(&["run", "github.com/ada/tool/cmd/show@v1.2.0-rc.1"], "rc []\n");
    world.prints(&["run", "github.com/ada/tool@latest"], "main\n");

    // The programs built are kept, so each is only optimized once.
    let kept = || std::fs::read_dir(world.0.join("cache/programs")).unwrap().map(|entry| entry.unwrap().path()).collect::<Vec<PathBuf>>();
    let programs = kept();
    assert_eq!(programs.len(), 4, "{programs:?}");
    // One that hasn't been used for a month goes when another is made.
    let month = std::time::SystemTime::now() - std::time::Duration::from_secs(31 * 24 * 60 * 60);
    for program in &programs {
        std::fs::File::open(program).unwrap().set_modified(month).unwrap();
    }
    world.prints(&["run", "github.com/ada/tool@latest"], "main\n");
    assert_eq!(kept().len(), 4);
    world.publish("other", "v1.0.0", &[("other.qiq", "println(\"other\");")]);
    world.prints(&["run", "github.com/ada/other@v1.0.0"], "other\n");
    assert_eq!(kept().len(), 2);

    // Building one names the executable after it.
    world.prints(&["build", "github.com/ada/tool@v1.1.0"], "");
    world.prints(&["build", "github.com/ada/tool/cmd/show@v1.0.0"], "");
    assert!(world.0.join("here/tool").is_file() && world.0.join("here/show").is_file());
    // Nothing else is written here.
    assert_eq!(std::fs::read_dir(world.0.join("here")).unwrap().count(), 2);

    world.fails(&["run", "github.com/ada/tool/cmd/nope@latest"], "github.com/ada/tool v1.1.0 has no cmd/nope.qiq; its programs are github.com/ada/tool, github.com/ada/tool/cmd/show");
    world.fails(&["run", "github.com/ada/tool@v3.0.0"], "github.com/ada/tool/v3");
    world.fails(&["run", "github.com/ada/tool@v1.9.9"], "has no version v1.9.9");
    world.fails(&["run", "github.com/ada/tool@"], "invalid version ''");
    world.fails(&["run", "github.com/ada/nope@latest"], "could not list the versions of github.com/ada/nope");
    world.fails(&["run", "github.com/ada@latest"], "invalid program");
    world.fails(&["run", "github.com/ada/tool/../../x@latest"], "invalid program");
    world.fails(&["run", "github.com/ada/tool/cmd/show"], "add a version: github.com/ada/tool/cmd/show@latest");

    // A version that's been downloaded runs without the network.
    std::fs::rename(world.0.join("github.com"), world.0.join("gone")).unwrap();
    world.prints(&["run", "github.com/ada/tool/cmd/show@v1.0.0"], "one []\n");
    world.fails(&["run", "github.com/ada/tool/cmd/show@latest"], "could not list the versions");
}

#[test]
fn a_programs_own_module_chooses_its_dependencies() {
    let world = World::new("dependencies");
    for (version, text) in [("v1.0.0", "old"), ("v1.1.0", "new")] {
        world.publish("text", version, &[
            ("qiq.mod", "module github.com/ada/text\n"),
            ("text.qiq", &format!("function text(): string {{ return \"{text}\"; }}\n")),
        ]);
    }
    // A project here that requires the newer one, which the program ignores.
    world.prints(&["mod", "init", "app"], "qiq: created qiq.mod for module app\n");
    world.prints(&["get", "github.com/ada/text@v1.0.0"], "");
    let here = world.0.join("here");
    let sums = std::fs::read_to_string(here.join("qiq.sum")).unwrap();
    world.publish("user", "v0.1.0", &[
        ("qiq.mod", "module github.com/ada/user\nrequire github.com/ada/text v1.0.0\n"),
        ("qiq.sum", &sums),
        ("main.qiq", "import text from \"github.com/ada/text\"; println(text());"),
    ]);
    world.prints(&["get", "github.com/ada/text@v1.1.0"], "");
    let before = std::fs::read_to_string(here.join("qiq.mod")).unwrap();
    std::fs::remove_dir_all(world.0.join("cache")).unwrap();
    world.prints(&["run", "github.com/ada/user@latest"], "old\n");
    assert_eq!(std::fs::read_to_string(here.join("qiq.mod")).unwrap(), before);
    world.fails(&["run", "github.com/ada/user"], "add a version");

    // Its checksums are checked, as they'd be in its own project.
    world.publish("user", "v0.1.1", &[("qiq.sum", "github.com/ada/text v1.0.0 h1:AAAA\n")]);
    std::fs::remove_dir_all(world.0.join("cache")).unwrap();
    world.fails(&["run", "github.com/ada/user@latest"], "checksum mismatch for github.com/ada/text v1.0.0");

    world.publish("user", "v0.1.2", &[("qiq.mod", "module github.com/ada/user\nrequire github.com/ada/text v1.0.0\nreplace github.com/ada/text => ../text\n")]);
    world.fails(&["run", "github.com/ada/user@latest"], "replaces github.com/ada/text with the directory ../text");
    world.publish("user", "v0.1.3", &[("qiq.mod", "module github.com/ada/other\n")]);
    world.fails(&["run", "github.com/ada/user@latest"], "says it's module github.com/ada/other");

    // A major version's module, and a required module's program without a version.
    world.publish("user", "v2.0.0", &[("qiq.mod", "module github.com/ada/user/v2\n"), ("main.qiq", "println(\"v2\");")]);
    world.prints(&["run", "github.com/ada/user/v2@latest"], "v2\n");
    world.prints(&["get", "github.com/ada/user/v2"], "");
    world.prints(&["run", "github.com/ada/user/v2"], "v2\n");
}
