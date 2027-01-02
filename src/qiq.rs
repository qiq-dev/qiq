mod compiler;
mod fetch;
mod format;
mod modfile;
mod regex_check;

use std::env;
use std::path::{Path, PathBuf};
use std::process;

// The precompiled runtime bitcode and musl libc, embedded by build.rs.
mod embedded {
    include!(concat!(env!("OUT_DIR"), "/embedded.rs"));
}

use inkwell::context::Context;
use inkwell::memory_buffer::MemoryBuffer;
use inkwell::module::Linkage;
use inkwell::passes::PassBuilderOptions;
use inkwell::attributes::AttributeLoc;
use inkwell::targets::{CodeModel, FileType, InitializationConfig, RelocMode, Target, TargetMachine, TargetTriple};
use inkwell::OptimizationLevel;

/// What qiq builds programs for: static Linux executables, linked against
/// musl, for x86-64 or arm64. Programs are built for the machine qiq runs
/// on unless `--target` (or QIQ_TARGET) says otherwise.
#[derive(Clone, Copy, Debug, PartialEq)]
enum Arch {
    X86_64,
    Aarch64,
}

const TARGETS: &str = "linux/amd64 or linux/arm64";

impl Arch {
    /// The machine qiq runs on.
    fn host() -> Self {
        if cfg!(target_arch = "aarch64") {
            Arch::Aarch64
        } else {
            Arch::X86_64
        }
    }

    /// `linux/amd64` or `linux/arm64`, as Docker names them, or the
    /// architecture alone, by either of its names.
    fn parse(value: &str) -> Result<Self, String> {
        match value.strip_prefix("linux/").unwrap_or(value) {
            "amd64" | "x86_64" | "x86-64" => Ok(Arch::X86_64),
            "arm64" | "aarch64" => Ok(Arch::Aarch64),
            _ => Err(format!("unknown target '{value}': use {TARGETS}")),
        }
    }

    fn name(self) -> &'static str {
        match self {
            Arch::X86_64 => "linux/amd64",
            Arch::Aarch64 => "linux/arm64",
        }
    }

    fn triple(self) -> &'static str {
        match self {
            Arch::X86_64 => "x86_64-unknown-linux-musl",
            Arch::Aarch64 => "aarch64-unknown-linux-musl",
        }
    }

    /// The runtime, musl, and libraries built for it (see build.rs).
    fn platform(self) -> &'static embedded::Platform {
        match self {
            Arch::X86_64 => &embedded::X86_64,
            Arch::Aarch64 => &embedded::AARCH64,
        }
    }

    /// The linker's name for its executables.
    fn emulation(self) -> &'static str {
        match self {
            Arch::X86_64 => "elf_x86_64",
            Arch::Aarch64 => "aarch64linux",
        }
    }
}

const USAGE: &str = "\
Usage:
  qiq run [--target <os/arch>] [--cpu <level>] <file.qiq> [arguments...]
                                             compile and run a program
  qiq build <file.qiq> [-o <output>] [--emit-llvm] [--target <os/arch>] [--cpu <level>]
                                             compile a program to an executable
  qiq test [paths...] [-run <text>] [-v] [--target <os/arch>] [--cpu <level>]
                                             run the test_ functions in files or directories
  qiq check <file.qiq> [--stdin]             report compile errors without building
  qiq fmt [paths...] [--check] [--stdin]     format .qiq files in the standard style
                                             (--stdin: read the file's text from stdin)
  qiq serve [directory] [--host <host>] [--port <port>] [--workers <n>]
                                             serve a directory's files over HTTP
  qiq mod init <module path>                 make this directory a module (qiq.mod)
  qiq get [-u] [module[@version]]...         add, update, or download required modules
  qiq mod tidy                               require exactly the modules that are imported
  qiq <command> [arguments...]               run a program qiq.mod names with 'command <name> <program>'
  qiq help                                   show this help
  qiq version                                show the qiq version

`qiq build main.qiq` writes ./main. The executable is statically linked, so it
runs on any Linux machine of its architecture without qiq or any libraries
installed. qiq needs no other tools: LLVM, the runtime, libc, and the linker
are built in. --emit-llvm also writes the generated LLVM IR next to the output
(<output>.ll).

--target chooses the machines to build for: linux/amd64 (x86-64) or
linux/arm64 (AArch64), as Docker names them. The default is this machine's;
QIQ_TARGET changes it.

--cpu chooses the CPUs to build for. On x86-64: x86-64 (the default, any
x86-64 machine), x86-64-v2, x86-64-v3 (AVX2 and FMA, most CPUs since about
2015), x86-64-v4 (AVX-512), or native (this machine's). A higher level makes
numeric loops faster; a program built for one checks the CPU when it starts,
and on an older one exits with a message saying so. On arm64: generic (the
default, any arm64 machine) or native. QIQ_CPU sets the default.

`qiq fmt` formats the files given, or every .qiq file below the current
directory, in place, and names the ones it changed. --check changes nothing:
it names the files that aren't formatted and exits with 1 if there are any.
--stdin formats standard input to standard output, for editors.

`qiq test` runs each top-level function named test_... that takes a Test from
std/testing, in the files given, or in every .qiq file below the current
directory that has one. A file's own top-level code doesn't run. -run runs only
the tests whose names contain <text>; -v lists every test, not just failures.

`qiq run` and `qiq build` also take a program by its import path in a
required module, such as github.com/qiq-dev/wisp/cmd/wisp. With a version,
it's downloaded and needs no qiq.mod: github.com/qiq-dev/wisp/cmd/wisp@latest,
or @v1.0.0.

`qiq serve` serves the current directory (or the one given) at
http://127.0.0.1:8000/, logging each request. --host 0.0.0.0 makes it
reachable from other machines; --workers sets how many processes serve
requests (default: one per CPU).";

/// The CPUs a program is built for: `--target` and `--cpu`, or QIQ_TARGET
/// and QIQ_CPU. On x86-64 the baseline runs on every x86-64 machine; the
/// psABI's higher levels add instructions LLVM can use, such as AVX2 and FMA
/// at x86-64-v3 (most CPUs since about 2015). On arm64 the baseline is
/// ARMv8-A, which every arm64 machine runs. `native` is the machine qiq runs
/// on.
#[derive(Clone, Debug, PartialEq)]
struct Cpu {
    arch: Arch,
    /// LLVM's name for it: x86-64, x86-64-v3, generic (arm64), or the
    /// host's (znver3).
    name: String,
    /// For `native`, the host's features; otherwise the name implies them.
    features: String,
    /// On x86-64, 1 to 4 for x86-64 to x86-64-v4, or 0 for native: the
    /// level the program checks the CPU for when it starts
    /// (stdlib/runtime/program.c). Always 1 on arm64, which has no check.
    level: i32,
}

fn cpu_levels(arch: Arch) -> &'static str {
    match arch {
        Arch::X86_64 => "x86-64, x86-64-v2, x86-64-v3, x86-64-v4, or native",
        Arch::Aarch64 => "generic or native",
    }
}

impl Cpu {
    fn baseline(arch: Arch) -> Self {
        let name = match arch {
            Arch::X86_64 => "x86-64",
            Arch::Aarch64 => "generic",
        };
        Cpu { arch, name: name.to_string(), features: String::new(), level: 1 }
    }

    fn parse(value: &str, arch: Arch) -> Result<Self, String> {
        if value == "native" {
            if arch != Arch::host() {
                return Err(format!(
                    "--cpu native means this machine's CPU, which isn't {}: leave --cpu out to build for any {} machine",
                    arch.name(),
                    arch.name()
                ));
            }
            return Ok(Cpu {
                arch,
                name: TargetMachine::get_host_cpu_name().to_string(),
                features: TargetMachine::get_host_cpu_features().to_string(),
                level: 0,
            });
        }
        let x86_level = match value {
            "x86-64" | "x86-64-v1" | "v1" => Some(1),
            "x86-64-v2" | "v2" => Some(2),
            "x86-64-v3" | "v3" => Some(3),
            "x86-64-v4" | "v4" => Some(4),
            _ => None,
        };
        match (arch, x86_level) {
            (Arch::X86_64, Some(level)) => {
                let name = if level == 1 { "x86-64".to_string() } else { format!("x86-64-v{level}") };
                Ok(Cpu { arch, name, features: String::new(), level })
            }
            (Arch::Aarch64, None) if matches!(value, "generic" | "armv8-a") => Ok(Cpu::baseline(arch)),
            (Arch::Aarch64, Some(_)) => Err(format!("'{value}' is an x86-64 CPU level, and this builds for linux/arm64: use {}", cpu_levels(arch))),
            _ => Err(format!("unknown CPU '{value}' for {}: use {}", arch.name(), cpu_levels(arch))),
        }
    }
}

/// `--target` and `--cpu`, which can come in either order: read them all,
/// then `resolve` them together.
#[derive(Default)]
struct BuildOptions {
    target: Option<String>,
    cpu: Option<String>,
}

impl BuildOptions {
    /// Reads `--cpu <level>` or `--cpu=<level>`, and `--target` the same
    /// way, when `argument` is one, taking its value from `args`. Returns
    /// whether it was.
    fn read(&mut self, argument: &str, args: &mut impl Iterator<Item = String>) -> Result<bool, String> {
        for (option, slot, expected) in [("--cpu", &mut self.cpu, "a CPU level"), ("--target", &mut self.target, TARGETS)] {
            if let Some(value) = argument.strip_prefix(option).and_then(|rest| rest.strip_prefix('=')) {
                *slot = Some(value.to_string());
                return Ok(true);
            }
            if argument == option {
                *slot = Some(args.next().ok_or(format!("{option} needs a value: {expected}"))?);
                return Ok(true);
            }
        }
        Ok(false)
    }

    /// The CPU to build for: the options given, then QIQ_TARGET and
    /// QIQ_CPU, then this machine's architecture and its baseline.
    fn resolve(&self) -> Result<Cpu, String> {
        let from_environment = |variable: &str| env::var(variable).ok().filter(|value| !value.is_empty());
        let arch = match (&self.target, from_environment("QIQ_TARGET")) {
            (Some(target), _) => Arch::parse(target)?,
            (None, Some(target)) => Arch::parse(&target).map_err(|error| format!("QIQ_TARGET: {error}"))?,
            (None, None) => Arch::host(),
        };
        match (&self.cpu, from_environment("QIQ_CPU")) {
            (Some(cpu), _) => Cpu::parse(cpu, arch),
            (None, Some(cpu)) => Cpu::parse(&cpu, arch).map_err(|error| format!("QIQ_CPU: {error}")),
            (None, None) => Ok(Cpu::baseline(arch)),
        }
    }
}

/// A directory for intermediate files, removed when dropped.
struct TempDir(PathBuf);

impl TempDir {
    fn new(purpose: &str) -> Result<Self, String> {
        let path = env::temp_dir().join(format!("qiq-{purpose}-{}", process::id()));
        std::fs::create_dir_all(&path)
            .map_err(|error| format!("could not create {}: {error}", path.display()))?;
        Ok(Self(path))
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

/// Compiles `input` to a statically linked executable at `output`, optionally
/// keeping the LLVM IR at `emit_llvm`. Everything happens in this process:
/// LLVM optimizes the program together with the runtime and emits an object
/// file, and the embedded linker links it against the embedded musl libc.
fn build(input: &str, output: &Path, emit_llvm: Option<&Path>, cpu: &Cpu) -> Result<(), String> {
    // Errors from compile_file already name the file they occurred in.
    let ir = compiler::compile_file(input)?;
    build_ir(&ir, output, emit_llvm, cpu)
}

/// Builds an executable from a program's LLVM IR.
fn build_ir(ir: &str, output: &Path, emit_llvm: Option<&Path>, cpu: &Cpu) -> Result<(), String> {
    if let Some(path) = emit_llvm {
        std::fs::write(path, &ir).map_err(|error| format!("could not write {}: {error}", path.display()))?;
    }
    let work = TempDir::new("build")?;
    let object = work.0.join("program.o");
    emit_object(ir, &object, cpu)?;
    link(&work.0, &object, output, cpu.arch)
}

/// How long a program that `qiq run path@version` built is kept without
/// being run.
const KEEP_PROGRAMS: std::time::Duration = std::time::Duration::from_secs(30 * 24 * 60 * 60);

/// Builds `input`, a program at a version (`name`, for `qiq run name`), or finds
/// the executable from the last time, since optimizing a large one takes a
/// while. They're kept in the module cache, each named by a hash of all it's
/// made from: the program's IR, the options, and this qiq. So one is only
/// used again if building would make the same. None if it can't be kept
/// there, such as on a read-only disk.
fn build_kept(input: &str, name: &str, cpu: &Cpu) -> Result<Option<PathBuf>, String> {
    let ir = compiler::compile_file(input)?;
    let Some(qiq) = env::current_exe().and_then(std::fs::metadata).ok() else { return Ok(None) };
    let changed = qiq.modified().ok().and_then(|time| time.duration_since(std::time::UNIX_EPOCH).ok()).unwrap_or_default();
    let options = format!("{} {} {:?} {} {} {}", env!("CARGO_PKG_VERSION"), qiq.len(), changed, cpu.arch.triple(), cpu.name, cpu.features);
    let passes = optimization_passes().unwrap_or_default();
    let directory = modfile::cache_directory().join("programs");
    let program = directory.join(fetch::digest(&[ir.as_bytes(), options.as_bytes(), passes.as_bytes()]));
    let now = std::time::SystemTime::now();
    if let Ok(file) = std::fs::File::open(&program) {
        // When it was last used.
        let _ = file.set_modified(now);
        return Ok(Some(program));
    }
    if std::fs::create_dir_all(&directory).is_err() {
        return Ok(None);
    }
    for entry in std::fs::read_dir(&directory).into_iter().flatten().flatten() {
        let used = entry.metadata().and_then(|metadata| metadata.modified());
        if used.is_ok_and(|used| now.duration_since(used).is_ok_and(|unused| unused > KEEP_PROGRAMS)) {
            let _ = std::fs::remove_file(entry.path());
        }
    }
    // Moved into place once it's whole, as another qiq may look for it.
    let temporary = directory.join(format!("building-{}", process::id()));
    if std::fs::write(&temporary, b"").is_err() {
        return Ok(None);
    }
    eprintln!("qiq: building {name}");
    let built = build_ir(&ir, &temporary, None, cpu);
    if built.is_err() || std::fs::rename(&temporary, &program).is_err() {
        let _ = std::fs::remove_file(&temporary);
        return built.map(|()| None);
    }
    Ok(Some(program))
}

/// How much code LLVM inlines: less than -O2's 225. Hot/cold splitting
/// makes functions look small (their exception paths are elsewhere), so at
/// 225 LLVM inlined much more than before, making executables 5 to 30%
/// larger; at 100 they're within a few percent of what they were, and as
/// fast. Small functions, such as a helper that checks lengths and throws,
/// are still inlined.
const INLINE_THRESHOLD: i32 = 100;

/// The optimizer's options: the inlining threshold, and merging functions
/// that compile to the same code (as copies of generic code often do).
fn pass_options() -> PassBuilderOptions {
    let options = PassBuilderOptions::create();
    options.set_merge_functions(true);
    unsafe { llvm_sys::transforms::pass_builder::LLVMPassBuilderOptionsSetInlinerThreshold(options.as_mut_ptr(), INLINE_THRESHOLD) };
    options
}

/// The optimizer's passes. Hot/cold splitting first moves what only runs
/// when an exception is thrown (code around the calls the compiler marks
/// cold) into functions of its own, so that what's left inlines well. It
/// runs after SROA, so that locals are values rather than stack slots the
/// moved code would need the address of.
const PASSES: &str = "function(sroa,early-cse,simplifycfg),hotcoldsplit,default<O2>";

/// The passes to run: PASSES, unless QIQ_PASSES names others, for testing
/// that programs behave the same however they're optimized (see
/// tests/programs.rs). `none` means no optimization at all, the program's
/// code compiled as the compiler wrote it; None then.
fn optimization_passes() -> Option<String> {
    match env::var("QIQ_PASSES") {
        Ok(passes) if passes == "none" => None,
        Ok(passes) if !passes.is_empty() => Some(passes),
        _ => Some(PASSES.to_string()),
    }
}

/// Optimizes the program's IR, with the runtime linked in, into an object file.
fn emit_object(ir: &str, object: &Path, cpu: &Cpu) -> Result<(), String> {
    match cpu.arch {
        Arch::X86_64 => Target::initialize_x86(&InitializationConfig::default()),
        Arch::Aarch64 => Target::initialize_aarch64(&InitializationConfig::default()),
    }
    let name = cpu.arch.triple();
    let triple = TargetTriple::create(name);
    let target = Target::from_triple(&triple).map_err(|error| format!("LLVM could not set up the {name} target: {error}"))?;
    let passes = optimization_passes();
    let level = if passes.is_none() { OptimizationLevel::None } else { OptimizationLevel::Default };
    let machine = target
        .create_target_machine(&triple, &cpu.name, &cpu.features, level, RelocMode::Static, CodeModel::Default)
        .ok_or_else(|| format!("LLVM could not create a {name} target machine"))?;
    let context = Context::create();
    // An error here is a compiler bug: qiq generated IR that LLVM rejects.
    let internal = |stage: &str, error: String| format!("internal compiler error ({stage}): {error}");
    let module = context
        .create_module_from_ir(MemoryBuffer::create_from_memory_range_copy(ir.as_bytes(), "program"))
        .map_err(|error| internal("parsing the generated IR", error.to_string()))?;
    module.set_triple(&triple);
    module.set_data_layout(&machine.get_target_data().get_data_layout());
    // The runtime is optimized together with the program, so small helpers
    // such as checked division can be inlined.
    for (name, bitcode) in cpu.arch.platform().runtime {
        let runtime = context
            .create_module_from_ir(MemoryBuffer::create_from_memory_range_copy(bitcode, name))
            .map_err(|error| internal("loading the runtime", error.to_string()))?;
        module
            .link_in_module(runtime)
            .map_err(|error| internal("linking the runtime", error.to_string()))?;
    }
    // The level the program checks the CPU for before main.
    // The runtime, linked in above, declares it.
    let level = module
        .get_global("qiq_cpu_level")
        .unwrap_or_else(|| module.add_global(context.i32_type(), None, "qiq_cpu_level"));
    level.set_initializer(&context.i32_type().const_int(cpu.level as u64, false));
    level.set_constant(true);
    // The runtime was compiled for the baseline, which its functions name.
    // For another CPU they take the target machine's instead, so the runtime
    // uses the newer instructions too, except the check that the CPU has
    // them, which must run on any x86-64 CPU.
    if *cpu != Cpu::baseline(cpu.arch) {
        const BASELINE_ONLY: [&str; 4] = ["qiq_check_cpu", "qiq_supported_level", "qiq_cpuid", "qiq_saved_state"];
        for function in module.get_functions() {
            let name = function.get_name().to_string_lossy();
            if function.count_basic_blocks() == 0 || BASELINE_ONLY.iter().any(|kept| name.starts_with(kept)) {
                continue;
            }
            for attribute in ["target-cpu", "target-features", "tune-cpu"] {
                function.remove_string_attribute(AttributeLoc::Function, attribute);
            }
        }
    }
    // The module is the whole program, so everything but `main` can be
    // internal. The optimizer then drops what nothing uses: runtime helpers
    // and standard library methods the program never calls.
    for function in module.get_functions() {
        if function.count_basic_blocks() > 0 && function.get_name().to_bytes() != b"main" {
            function.set_linkage(Linkage::Internal);
        }
    }
    let mut global = module.get_first_global();
    while let Some(value) = global {
        // Not LLVM's own, such as llvm.global_ctors (the runtime's CPU check).
        if value.get_initializer().is_some() && !value.get_name().to_bytes().starts_with(b"llvm.") {
            value.set_linkage(Linkage::Internal);
        }
        global = value.get_next_global();
    }
    module
        .verify()
        .map_err(|error| internal("verifying the generated IR", error.to_string()))?;
    if let Some(passes) = passes {
        module
            .run_passes(&passes, &machine, pass_options())
            .map_err(|error| internal("optimizing", error.to_string()))?;
    }
    // Hot/cold splitting's functions (`f.cold.1`) are private: left out of
    // the symbol table, where hundreds of them would add tens of kilobytes,
    // while the program's own functions keep their names for profilers.
    for function in module.get_functions() {
        if function.count_basic_blocks() > 0 && function.get_name().to_bytes().windows(6).any(|part| part == b".cold.") {
            function.set_linkage(Linkage::Private);
        }
    }
    machine
        .write_to_file(&module, FileType::Object, object)
        .map_err(|error| format!("could not write {}: {error}", object.display()))
}

/// Links the object statically against the embedded musl libc built for
/// `arch`.
fn link(work: &Path, object: &Path, output: &Path, arch: Arch) -> Result<(), String> {
    let platform = arch.platform();
    let write = |name: &str, bytes: &[u8]| -> Result<String, String> {
        let path = work.join(name);
        std::fs::write(&path, bytes).map_err(|error| format!("could not write {}: {error}", path.display()))?;
        Ok(path.display().to_string())
    };
    let mut arguments: Vec<String> = vec!["ld".into(), "-m".into(), arch.emulation().into(), "-static".into(), "-o".into(), output.display().to_string()];
    arguments.push(write("crt1.o", platform.crt1)?);
    arguments.push(write("crti.o", platform.crti)?);
    arguments.push(object.display().to_string());
    // Archives contribute only the members a program uses, so programs
    // without HTTPS, SQL, regular expressions, sealed boxes, or compression
    // don't grow.
    arguments.push(write("libpcre2.a", platform.pcre2)?);
    arguments.push(write("libsqlite3.a", platform.sqlite)?);
    // Before Mbed TLS: nothing in it uses ML-KEM, but X-Wing's code in the
    // runtime uses both.
    arguments.push(write("libmlkem.a", platform.mlkem)?);
    arguments.push(write("libz.a", platform.zlib)?);
    arguments.push(write("libmbedtls.a", platform.mbedtls)?);
    arguments.push(write("libc.a", platform.libc)?);
    if !platform.builtins.is_empty() {
        arguments.push(write("libbuiltins.a", platform.builtins)?);
    }
    arguments.push(write("crtn.o", platform.crtn)?);
    let failed = |error: String| format!("could not link {}: {error}", output.display());
    let mut args = libwild::Args::new(|| arguments.iter()).map_err(|error| failed(error.to_string()))?;
    args.parse(|| arguments.iter()).map_err(|error| failed(error.to_string()))?;
    libwild::run(args).map_err(|error| failed(error.to_string()))
}

/// What to call the executable of a program named by its import path: its
/// last element, without a version or a major version suffix: `web` for
/// github.com/ada/web/v2@latest.
fn program_name(import: &str) -> &str {
    let path = import.split('@').next().unwrap_or(import);
    modfile::split_major(path).0.rsplit('/').next().unwrap_or(path)
}

/// `qiq build <file> [-o <output>] [--emit-llvm] [--target <os/arch>] [--cpu <level>]`
fn command_build(mut args: impl Iterator<Item = String>) -> Result<(), String> {
    let mut input = None;
    let mut output = None;
    let mut emit_llvm = false;
    let mut options = BuildOptions::default();
    while let Some(argument) = args.next() {
        if options.read(&argument, &mut args)? {
            continue;
        }
        match argument.as_str() {
            "-o" => output = Some(args.next().ok_or("missing output after -o")?),
            "--emit-llvm" => emit_llvm = true,
            _ if argument.starts_with('-') => return Err(format!("unknown option '{argument}'\n\n{USAGE}")),
            _ if input.is_none() => input = Some(argument),
            _ => return Err(format!("unexpected argument '{argument}'\n\n{USAGE}")),
        }
    }
    let input = input.ok_or(format!("missing input file\n\n{USAGE}"))?;
    let cpu = options.resolve()?;
    // A module's program by its import path: ./tool for .../cmd/tool.
    let source = if compiler::is_module_program(&input) { compiler::module_program(&input)?.display().to_string() } else { input.clone() };
    // Like `go build main.go`: ./main by default.
    let output = match output {
        Some(output) => PathBuf::from(output),
        None if compiler::is_module_program(&input) => PathBuf::from(program_name(&input)),
        None => PathBuf::from(
            Path::new(&input)
                .file_stem()
                .ok_or_else(|| format!("cannot name an executable after '{input}'; use -o"))?,
        ),
    };
    let ir_path = emit_llvm.then(|| output.with_extension("ll"));
    build(&source, &output, ir_path.as_deref(), &cpu)
}

/// `qiq check <file> [--stdin]`: compile without optimizing or linking, to
/// report errors quickly. With --stdin the file's text comes from standard
/// input (an editor's unsaved buffer); imports still resolve from `<file>`.
fn command_check(args: impl Iterator<Item = String>) -> Result<(), String> {
    let mut input = None;
    let mut stdin = false;
    for argument in args {
        match argument.as_str() {
            "--stdin" => stdin = true,
            _ if argument.starts_with('-') => return Err(format!("unknown option '{argument}'\n\n{USAGE}")),
            _ if input.is_none() => input = Some(argument),
            _ => return Err(format!("unexpected argument '{argument}'\n\n{USAGE}")),
        }
    }
    let input = input.ok_or(format!("missing input file\n\n{USAGE}"))?;
    if stdin {
        let mut source = String::new();
        std::io::Read::read_to_string(&mut std::io::stdin(), &mut source)
            .map_err(|error| format!("could not read standard input: {error}"))?;
        compiler::compile_file_with_source(&input, &source)?;
    } else {
        compiler::compile_file(&input)?;
    }
    Ok(())
}

/// `qiq fmt [paths...] [--check] [--stdin]`: formats files in place (see
/// src/format.rs), naming those it changed. With --check it only names the
/// files that aren't formatted, and exits with 1 if there are any.
fn command_fmt(args: impl Iterator<Item = String>) -> Result<i32, String> {
    let mut paths = Vec::new();
    let mut check = false;
    let mut stdin = false;
    for argument in args {
        match argument.as_str() {
            "--check" | "-l" => check = true,
            "--stdin" => stdin = true,
            _ if argument.starts_with('-') => return Err(format!("unknown option '{argument}'\n\n{USAGE}")),
            _ => paths.push(argument),
        }
    }
    if stdin {
        let mut source = String::new();
        std::io::Read::read_to_string(&mut std::io::stdin(), &mut source)
            .map_err(|error| format!("could not read standard input: {error}"))?;
        print!("{}", format::format(&source)?);
        return Ok(0);
    }
    if paths.is_empty() {
        paths.push(".".to_string());
    }
    let mut files = Vec::new();
    for path in &paths {
        let path = Path::new(path);
        if path.is_dir() {
            find_qiq_files(path, &mut files)?;
        } else if path.is_file() {
            files.push(path.to_path_buf());
        } else {
            return Err(format!("{} doesn't exist", path.display()));
        }
    }
    let mut failed = false;
    for file in files {
        let shown = file.strip_prefix("./").unwrap_or(&file).display().to_string();
        let source = std::fs::read_to_string(&file).map_err(|error| format!("could not read {shown}: {error}"))?;
        let formatted = match format::format(&source) {
            Ok(formatted) => formatted,
            Err(error) => {
                eprintln!("qiq: {shown}: {error}");
                failed = true;
                continue;
            }
        };
        if formatted != source {
            if check {
                failed = true;
            } else {
                std::fs::write(&file, formatted).map_err(|error| format!("could not write {shown}: {error}"))?;
            }
            println!("{shown}");
        }
    }
    Ok(if failed { 1 } else { 0 })
}

/// Every .qiq file below `directory`, in order, skipping hidden directories
/// and build output.
fn find_qiq_files(directory: &Path, files: &mut Vec<PathBuf>) -> Result<(), String> {
    let mut entries: Vec<PathBuf> = std::fs::read_dir(directory)
        .map_err(|error| format!("could not read {}: {error}", directory.display()))?
        .filter_map(|entry| entry.ok().map(|entry| entry.path()))
        .collect();
    entries.sort();
    for path in entries {
        let name = path.file_name().unwrap_or_default().to_string_lossy().to_string();
        if path.is_dir() {
            if !name.starts_with('.') && name != "target" && name != "node_modules" {
                find_qiq_files(&path, files)?;
            }
        } else if name.ends_with(".qiq") {
            files.push(path);
        }
    }
    Ok(())
}

/// `qiq run <file> [arguments...]`: build into a temporary directory, run the
/// program with the arguments, and exit with its status.
fn command_run(mut args: impl Iterator<Item = String>) -> Result<i32, String> {
    // Options for qiq come before the file; the arguments after it are the
    // program's.
    let mut options = BuildOptions::default();
    let input = loop {
        let argument = args.next().ok_or(format!("missing input file\n\n{USAGE}"))?;
        if options.read(&argument, &mut args)? {
            continue;
        }
        if argument.starts_with('-') {
            return Err(format!("unknown option '{argument}'\n\n{USAGE}"));
        }
        break argument;
    };
    let cpu = options.resolve()?;
    let work = TempDir::new("run")?;
    let executable = work.0.join("program");
    // A module's program by its import path, as Go's `go run` takes one.
    let from_module = compiler::is_module_program(&input);
    let source = if from_module { compiler::module_program(&input)?.display().to_string() } else { input.clone() };
    let kept = if from_module && input.contains('@') { build_kept(&source, &input, &cpu)? } else { None };
    let executable = match kept {
        Some(kept) => kept,
        None => {
            build(&source, &executable, None, &cpu)?;
            executable
        }
    };
    // The program sees the source file as its name (argv()[0]), not the
    // temporary executable.
    if !can_run(&executable, cpu.arch) {
        return Err(cannot_run(&input, cpu.arch));
    }
    run_executable(&executable, &input, args)
}

/// Whether this machine can run an executable built for `arch`: one of its
/// own, or one that Linux hands to an emulator such as QEMU or Rosetta
/// (binfmt_misc, which matches the executable's first bytes). Otherwise
/// running it fails, and the C library then tries it as a shell script.
fn can_run(executable: &Path, arch: Arch) -> bool {
    if arch == Arch::host() {
        return true;
    }
    use std::io::Read;
    let mut header = [0u8; 128];
    let Ok(read) = std::fs::File::open(executable).and_then(|mut file| file.read(&mut header)) else { return false };
    let header = &header[..read];
    let Ok(entries) = std::fs::read_dir("/proc/sys/fs/binfmt_misc") else { return false };
    let hex = |text: &str| -> Vec<u8> {
        (0..text.len() / 2).filter_map(|at| u8::from_str_radix(text.get(at * 2..at * 2 + 2)?, 16).ok()).collect()
    };
    entries.flatten().any(|entry| {
        let Ok(text) = std::fs::read_to_string(entry.path()) else { return false };
        let field = |name: &str| text.lines().find_map(|line| line.strip_prefix(name)).map(str::trim);
        let Some(magic) = field("magic ").map(hex) else { return false };
        let mask = field("mask ").map(hex).unwrap_or_default();
        let offset = field("offset ").and_then(|offset| offset.parse::<usize>().ok()).unwrap_or(0);
        text.starts_with("enabled")
            && header.len() >= offset + magic.len()
            && magic.iter().enumerate().all(|(at, byte)| header[offset + at] & mask.get(at).copied().unwrap_or(0xff) == *byte)
    })
}

/// Why a program built for another machine (`--target`) can't run here.
fn cannot_run(what: &str, arch: Arch) -> String {
    format!(
        "{what} is built for {}, which this machine ({}) can't run: leave out --target (or QIQ_TARGET) to run it here, or run it on a {} machine or container",
        arch.name(),
        Arch::host().name(),
        arch.name()
    )
}

/// Runs a built program and returns its exit status. Ctrl-C reaches the
/// program (the terminal sends it to both processes); qiq ignores it, so it
/// waits for the program to finish and then removes the temporary directory.
fn run_executable(executable: &Path, name: &str, args: impl Iterator<Item = String>) -> Result<i32, String> {
    extern "C" {
        fn signal(number: i32, handler: usize) -> usize;
    }
    const SIGINT: i32 = 2;
    const SIG_IGN: usize = 1;
    use std::os::unix::process::CommandExt;
    let mut command = process::Command::new(executable);
    command.arg0(name).args(args);
    // The child starts with the default handler again.
    let previous = unsafe { signal(SIGINT, SIG_IGN) };
    unsafe {
        command.pre_exec(|| {
            signal(SIGINT, 0);
            Ok(())
        });
    }
    let status = command.status();
    unsafe { signal(SIGINT, previous) };
    let status = status.map_err(|error| format!("could not run the program: {error}"))?;
    // A program killed by a signal exits like a shell would report it.
    use std::os::unix::process::ExitStatusExt;
    Ok(status.code().unwrap_or_else(|| 128 + status.signal().unwrap_or(0)))
}

/// `qiq test [paths...] [-run <text>] [-v]`: builds each file with tests in
/// test mode (see compiler::compile_tests) and runs it in the file's own
/// directory, as Go does, reporting each file as ok or FAIL. Exits with 1 if
/// any test failed or a file didn't compile.
fn command_test(mut args: impl Iterator<Item = String>) -> Result<i32, String> {
    let mut paths = Vec::new();
    let mut filter = None;
    let mut verbose = false;
    let mut options = BuildOptions::default();
    while let Some(argument) = args.next() {
        if options.read(&argument, &mut args)? {
            continue;
        }
        match argument.as_str() {
            "-run" | "--run" => filter = Some(args.next().ok_or("missing text after -run")?),
            "-v" | "--verbose" => verbose = true,
            _ if argument.starts_with('-') => return Err(format!("unknown option '{argument}'\n\n{USAGE}")),
            _ => paths.push(argument),
        }
    }
    let cpu = options.resolve()?;
    let explicit = !paths.is_empty();
    if paths.is_empty() {
        paths.push(".".to_string());
    }
    // Files named on the command line, and those found in directories that
    // declare a test function.
    let mut files = Vec::new();
    for path in &paths {
        let path = Path::new(path);
        if path.is_dir() {
            find_test_files(path, &mut files)?;
        } else if path.is_file() {
            files.push(path.to_path_buf());
        } else {
            return Err(format!("{} doesn't exist", path.display()));
        }
    }
    if files.is_empty() {
        println!("qiq: no test files found (a test is a function named test_... that takes a Test from std/testing)");
        return Ok(0);
    }
    let work = TempDir::new("test")?;
    let mut failed = false;
    for (index, file) in files.iter().enumerate() {
        let shown = file.strip_prefix("./").unwrap_or(file).display().to_string();
        let start = std::time::Instant::now();
        let program = match compiler::compile_tests(&file.display().to_string(), filter.as_deref(), verbose) {
            Ok(Some(program)) => program,
            Ok(None) => {
                if explicit {
                    println!("?   \t{shown}\t[no tests]");
                }
                continue;
            }
            Err(error) => {
                eprintln!("qiq: {error}");
                println!("FAIL\t{shown}\t[build failed]");
                failed = true;
                continue;
            }
        };
        if program.tests.is_empty() {
            println!("ok  \t{shown}\t[no tests match -run]");
            continue;
        }
        let executable = work.0.join(format!("test{index}"));
        if let Err(error) = build_ir(&program.ir, &executable, None, &cpu) {
            eprintln!("qiq: {error}");
            println!("FAIL\t{shown}\t[build failed]");
            failed = true;
            continue;
        }
        if !can_run(&executable, cpu.arch) {
            return Err(cannot_run(&format!("the test program for {shown}"), cpu.arch));
        }
        let directory = file.parent().filter(|parent| !parent.as_os_str().is_empty()).unwrap_or(Path::new("."));
        use std::os::unix::process::CommandExt;
        let status = process::Command::new(&executable)
            .arg0(file.file_name().unwrap_or_default())
            .current_dir(directory)
            .status()
            .map_err(|error| format!("could not run the tests of {shown}: {error}"))?;
        let seconds = start.elapsed().as_secs_f64();
        if status.success() {
            println!("ok  \t{shown}\t{seconds:.2}s");
        } else {
            println!("FAIL\t{shown}\t{seconds:.2}s");
            failed = true;
        }
    }
    Ok(if failed { 1 } else { 0 })
}

/// The .qiq files below `directory` that declare a test function, in order,
/// skipping hidden directories and build output.
fn find_test_files(directory: &Path, files: &mut Vec<PathBuf>) -> Result<(), String> {
    let mut entries: Vec<PathBuf> = std::fs::read_dir(directory)
        .map_err(|error| format!("could not read {}: {error}", directory.display()))?
        .filter_map(|entry| entry.ok().map(|entry| entry.path()))
        .collect();
    entries.sort();
    for path in entries {
        let name = path.file_name().unwrap_or_default().to_string_lossy().to_string();
        if path.is_dir() {
            if !name.starts_with('.') && name != "target" && name != "node_modules" {
                find_test_files(&path, files)?;
            }
        } else if name.ends_with(".qiq") {
            let declares_test = std::fs::read_to_string(&path).is_ok_and(|source| {
                source.lines().any(|line| {
                    let line = line.trim_start();
                    line.starts_with("function test_") || line.starts_with("private function test_")
                })
            });
            if declares_test {
                files.push(path);
            }
        }
    }
    Ok(())
}

/// The program behind `qiq serve`; its arguments are the directory, host,
/// port, and number of workers.
const SERVE_PROGRAM: &str = r#"
import File, is_dir from "std/file";
import argv, exit from "std/os";
import http_file_server, http_log, http_serve from "std/net/http/server";

string[] args = argv();
string directory = args[1];
if (!is_dir(directory)) {
    File::stderr()->write("qiq: " + directory + " is not a directory\n");
    exit(1);
}
string host = args[2];
if (str_contains(host, ":")) {
    host = "[" + host + "]";
}
string shown = host;
if (shown == "" || shown == "0.0.0.0" || shown == "[::]") {
    shown = "localhost";
}
print("Serving " + directory + " at http://" + shown + ":" + args[3] + "/ (press Ctrl-C to stop)");
http_serve(host + ":" + args[3], http_log(http_file_server(directory)), to_int(args[4]));
"#;

/// `qiq serve [directory] [--host <host>] [--port <port>] [--workers <n>]`:
/// a static file server, like `php -S` or `python -m http.server`.
fn command_serve(mut args: impl Iterator<Item = String>) -> Result<i32, String> {
    let mut directory = None;
    let mut host = "127.0.0.1".to_string();
    let mut port = "8000".to_string();
    let mut workers = "0".to_string();
    while let Some(arg) = args.next() {
        let (flag, inline) = match arg.split_once('=') {
            Some((flag, value)) if arg.starts_with("--") => (flag.to_string(), Some(value.to_string())),
            _ => (arg.clone(), None),
        };
        let mut value = |name: &str| {
            inline.clone().or_else(|| args.next()).ok_or(format!("{name} needs a value\n\n{USAGE}"))
        };
        match flag.as_str() {
            "--host" | "-H" => host = value("--host")?,
            "--port" | "-p" => port = value("--port")?,
            "--workers" | "-w" => workers = value("--workers")?,
            _ if flag.starts_with('-') && flag != "-" => return Err(format!("unknown option '{flag}'\n\n{USAGE}")),
            _ if directory.is_none() => directory = Some(arg),
            _ => return Err(format!("unexpected argument '{arg}'\n\n{USAGE}")),
        }
    }
    if port.parse::<u16>().is_err() {
        return Err(format!("invalid port '{port}'"));
    }
    if workers.parse::<u16>().is_err() {
        return Err(format!("invalid number of workers '{workers}'"));
    }
    let directory = directory.unwrap_or_else(|| ".".to_string());
    let ir = compiler::compile_source(SERVE_PROGRAM)?;
    let work = TempDir::new("serve")?;
    let executable = work.0.join("server");
    build_ir(&ir, &executable, None, &Cpu::baseline(Arch::host()))?;
    run_executable(&executable, "qiq serve", [directory, host, port, workers].into_iter())
}

/// `qiq mod init <module path>`: writes qiq.mod in the current directory.
fn command_mod(mut args: impl Iterator<Item = String>) -> Result<(), String> {
    let usage = "usage: qiq mod init <module path>   create qiq.mod, such as: qiq mod init github.com/you/project\n       qiq mod tidy                 require exactly the modules that are imported";
    match args.next().as_deref() {
        Some("init") => {}
        Some("tidy") => {
            if let Some(extra) = args.next() {
                return Err(format!("unexpected argument '{extra}'\n{usage}"));
            }
            return fetch::command_tidy();
        }
        Some(other) => return Err(format!("unknown 'qiq mod' command '{other}'\n{usage}")),
        None => return Err(usage.to_string()),
    }
    let module = args.next().ok_or(usage.to_string())?;
    if let Some(extra) = args.next() {
        return Err(format!("unexpected argument '{extra}'\n{usage}"));
    }
    if let Some(problem) = modfile::bad_major_suffix(&module) {
        return Err(problem);
    }
    if !modfile::valid_module_path(&module, false) {
        return Err(format!(
            "invalid module path '{module}': use letters, digits, and . _ ~ -, separated by /, such as github.com/you/project"
        ));
    }
    let path = Path::new(modfile::MOD_FILE);
    if path.exists() {
        return Err(format!("{} already exists", modfile::MOD_FILE));
    }
    std::fs::write(path, modfile::new_file(&module))
        .map_err(|error| format!("could not write {}: {error}", modfile::MOD_FILE))?;
    println!("qiq: created {} for module {module}", modfile::MOD_FILE);
    Ok(())
}

fn run() -> Result<i32, String> {
    let mut args = env::args().skip(1);
    let command = args.next().ok_or(USAGE.to_string())?;
    match command.as_str() {
        "run" => command_run(args),
        "build" => command_build(args).map(|()| 0),
        "check" => command_check(args).map(|()| 0),
        "fmt" => command_fmt(args),
        "test" => command_test(args),
        "serve" | "server" => command_serve(args),
        "mod" => command_mod(args).map(|()| 0),
        "get" => fetch::command_get(args).map(|()| 0),
        "help" | "-h" | "--help" => {
            println!("{USAGE}");
            Ok(0)
        }
        "version" | "--version" => {
            println!("qiq {}", env!("CARGO_PKG_VERSION"));
            Ok(0)
        }
        // The original form, `qiq <file.qiq> -o <output>`, is `qiq build`.
        _ if command.ends_with(".qiq") => command_build(std::iter::once(command).chain(args)).map(|()| 0),
        _ => command_project(&command, args),
    }
}

/// `qiq <name> [arguments...]` for a `command <name> <program>` in the
/// qiq.mod of the current directory or the nearest one above it: builds
/// the program, as `qiq run` does, and runs it with the arguments. A
/// program starting with ./ or ../ is a file, relative to the qiq.mod;
/// otherwise it's an import path.
fn command_project(name: &str, args: impl Iterator<Item = String>) -> Result<i32, String> {
    let unknown = || format!("unknown command '{name}'\n\n{USAGE}");
    let Ok(mut directory) = env::current_dir() else { return Err(unknown()) };
    let (root, modfile) = loop {
        let file = directory.join(modfile::MOD_FILE);
        if let Ok(text) = std::fs::read_to_string(&file) {
            break (directory, modfile::parse(&text, &file.display().to_string())?);
        }
        if !directory.pop() {
            return Err(unknown());
        }
    };
    let Some((_, program)) = modfile.commands.iter().find(|(command, _)| command == name) else {
        let declared: Vec<&str> = modfile.commands.iter().map(|(command, _)| command.as_str()).collect();
        if declared.is_empty() {
            return Err(unknown());
        }
        return Err(format!("unknown command '{name}': qiq.mod declares {}, and qiq's own are in 'qiq help'", declared.join(", ")));
    };
    let file = if program.starts_with("./") || program.starts_with("../") {
        let mut file = root.join(program);
        if file.extension().is_none() {
            file.set_extension("qiq");
        }
        // Without the `./` and `../` steps: `/app/tools/x.qiq`, not `/app/./tools/x.qiq`.
        std::fs::canonicalize(&file).map_err(|_| format!("command '{name}' runs {program}, which doesn't exist ({})", file.display()))?
    } else {
        compiler::module_program(program).map_err(|error| format!("command '{name}': {error}"))?
    };
    // The program sees its file as its name (argv()[0]), relative to the
    // current directory when it's below it, so it can find files next to it.
    let shown = env::current_dir()
        .ok()
        .and_then(|current| file.strip_prefix(&current).ok().map(Path::to_path_buf))
        .unwrap_or_else(|| file.clone())
        .display()
        .to_string();
    let cpu = BuildOptions::default().resolve()?;
    let work = TempDir::new("run")?;
    let executable = work.0.join("program");
    build(&file.display().to_string(), &executable, None, &cpu)?;
    run_executable(&executable, &shown, args)
}

fn main() {
    match run() {
        Ok(code) => process::exit(code),
        Err(error) => {
            eprintln!("qiq: {error}");
            process::exit(1);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cpu_levels_parse() {
        let x86 = Arch::X86_64;
        assert_eq!(Cpu::parse("x86-64", x86).unwrap(), Cpu::baseline(x86));
        assert_eq!(Cpu::parse("v1", x86).unwrap(), Cpu::baseline(x86));
        let v3 = Cpu::parse("x86-64-v3", x86).unwrap();
        assert_eq!((v3.name.as_str(), v3.features.as_str(), v3.level), ("x86-64-v3", "", 3));
        assert_eq!(Cpu::parse("v4", x86).unwrap().name, "x86-64-v4");
        let native = Cpu::parse("native", Arch::host()).unwrap();
        assert_eq!(native.level, 0, "a native build has no CPU check");
        assert!(!native.name.is_empty());
        assert!(Cpu::parse("x86-64-v5", x86).unwrap_err().contains("unknown CPU 'x86-64-v5' for linux/amd64: use x86-64, x86-64-v2"));
        // arm64 has its own levels, and native is only this machine.
        let arm = Arch::Aarch64;
        assert_eq!(Cpu::parse("generic", arm).unwrap(), Cpu::baseline(arm));
        assert_eq!(Cpu::baseline(arm).name, "generic");
        assert!(Cpu::parse("x86-64-v3", arm).unwrap_err().contains("is an x86-64 CPU level"));
        assert!(Cpu::parse("generic", x86).unwrap_err().contains("unknown CPU 'generic' for linux/amd64"));
        let other = if Arch::host() == x86 { arm } else { x86 };
        assert!(Cpu::parse("native", other).unwrap_err().contains("--cpu native means this machine's CPU"));
    }

    #[test]
    fn targets_parse() {
        for name in ["linux/arm64", "arm64", "aarch64", "linux/aarch64"] {
            assert_eq!(Arch::parse(name).unwrap(), Arch::Aarch64, "{name}");
        }
        for name in ["linux/amd64", "amd64", "x86_64", "x86-64"] {
            assert_eq!(Arch::parse(name).unwrap(), Arch::X86_64, "{name}");
        }
        assert!(Arch::parse("linux/riscv64").unwrap_err().contains("use linux/amd64 or linux/arm64"));
    }

    #[test]
    fn build_options_read_either_form_in_either_order() {
        let mut options = BuildOptions::default();
        let mut rest = vec!["v2".to_string(), "main.qiq".to_string()].into_iter();
        assert!(options.read("--cpu", &mut rest).unwrap());
        assert_eq!(rest.next().as_deref(), Some("main.qiq"));
        assert!(options.read("--target=linux/amd64", &mut std::iter::empty()).unwrap());
        assert!(!options.read("-o", &mut std::iter::empty()).unwrap());
        assert!(!options.read("--cpus", &mut std::iter::empty()).unwrap());
        let cpu = options.resolve().unwrap();
        assert_eq!((cpu.arch, cpu.level), (Arch::X86_64, 2));
        let mut options = BuildOptions::default();
        options.read("--target", &mut vec!["linux/arm64".to_string()].into_iter()).unwrap();
        assert_eq!(options.resolve().unwrap(), Cpu::baseline(Arch::Aarch64));
        assert!(BuildOptions::default().read("--target", &mut std::iter::empty()).unwrap_err().contains("--target needs a value"));
    }
}
