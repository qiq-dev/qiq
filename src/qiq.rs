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

/// Compiled programs are static x86-64 Linux executables linked against musl.
const TARGET_TRIPLE: &str = "x86_64-unknown-linux-musl";

const USAGE: &str = "\
Usage:
  qiq run [--cpu <level>] <file.qiq> [arguments...]
                                             compile and run a program
  qiq build <file.qiq> [-o <output>] [--emit-llvm] [--cpu <level>]
                                             compile a program to an executable
  qiq test [paths...] [-run <text>] [-v] [--cpu <level>]
                                             run the test_ functions in files or directories
  qiq check <file.qiq> [--stdin]             report compile errors without building
  qiq fmt [paths...] [--check] [--stdin]     format .qiq files in the standard style
                                             (--stdin: read the file's text from stdin)
  qiq serve [directory] [--host <host>] [--port <port>] [--workers <n>]
                                             serve a directory's files over HTTP
  qiq mod init <module path>                 make this directory a module (qiq.mod)
  qiq get [-u] [module[@version]]...         add, update, or download required modules
  qiq mod tidy                               require exactly the modules that are imported
  qiq help                                   show this help
  qiq version                                show the qiq version

`qiq build main.qiq` writes ./main. The executable is statically linked, so it
runs on any x86-64 Linux machine without qiq or any libraries installed. qiq
needs no other tools: LLVM, the runtime, libc, and the linker are built in.
--emit-llvm also writes the generated LLVM IR next to the output (<output>.ll).

--cpu chooses the x86-64 CPUs to build for: x86-64 (the default, any x86-64
machine), x86-64-v2, x86-64-v3 (AVX2 and FMA, most CPUs since about 2015),
x86-64-v4 (AVX-512), or native (this machine's). A higher level makes
numeric loops faster; a program built for one checks the CPU when it starts,
and on an older one exits with a message saying so. QIQ_CPU sets the default.

`qiq fmt` formats the files given, or every .qiq file below the current
directory, in place, and names the ones it changed. --check changes nothing:
it names the files that aren't formatted and exits with 1 if there are any.
--stdin formats standard input to standard output, for editors.

`qiq test` runs each top-level function named test_... that takes a Test from
std/testing, in the files given, or in every .qiq file below the current
directory that has one. A file's own top-level code doesn't run. -run runs only
the tests whose names contain <text>; -v lists every test, not just failures.

`qiq serve` serves the current directory (or the one given) at
http://127.0.0.1:8000/, logging each request. --host 0.0.0.0 makes it
reachable from other machines; --workers sets how many processes serve
requests (default: one per CPU).";

/// The x86-64 CPUs a program is built for: `--cpu`, or QIQ_CPU. The
/// baseline runs on every x86-64 machine; the psABI's higher levels add
/// instructions LLVM can use, such as AVX2 and FMA at x86-64-v3 (most CPUs
/// since about 2015), and `native` is the machine qiq runs on.
#[derive(Clone, Debug, PartialEq)]
struct Cpu {
    /// LLVM's name for it: x86-64, x86-64-v3, or the host's (znver3).
    name: String,
    /// For `native`, the host's features; otherwise the name implies them.
    features: String,
    /// 1 to 4 for x86-64 to x86-64-v4, or 0 for native: the level the
    /// program checks the CPU for when it starts (stdlib/runtime/program.c).
    level: i32,
}

const CPU_LEVELS: &str = "x86-64, x86-64-v2, x86-64-v3, x86-64-v4, or native";

impl Cpu {
    fn baseline() -> Self {
        Cpu { name: "x86-64".to_string(), features: String::new(), level: 1 }
    }

    fn parse(value: &str) -> Result<Self, String> {
        let level = match value {
            "x86-64" | "x86-64-v1" | "v1" => 1,
            "x86-64-v2" | "v2" => 2,
            "x86-64-v3" | "v3" => 3,
            "x86-64-v4" | "v4" => 4,
            "native" => {
                return Ok(Cpu {
                    name: TargetMachine::get_host_cpu_name().to_string(),
                    features: TargetMachine::get_host_cpu_features().to_string(),
                    level: 0,
                })
            }
            _ => return Err(format!("unknown CPU '{value}': use {CPU_LEVELS}")),
        };
        let name = if level == 1 { "x86-64".to_string() } else { format!("x86-64-v{level}") };
        Ok(Cpu { name, features: String::new(), level })
    }

    /// QIQ_CPU, or the baseline.
    fn from_environment() -> Result<Self, String> {
        match env::var("QIQ_CPU") {
            Ok(value) if !value.is_empty() => Cpu::parse(&value).map_err(|error| format!("QIQ_CPU: {error}")),
            _ => Ok(Cpu::baseline()),
        }
    }
}

/// Reads `--cpu <level>` or `--cpu=<level>` when `argument` is one, taking
/// its value from `args`.
fn cpu_option(argument: &str, args: &mut impl Iterator<Item = String>) -> Result<Option<Cpu>, String> {
    if let Some(value) = argument.strip_prefix("--cpu=") {
        return Cpu::parse(value).map(Some);
    }
    if argument == "--cpu" {
        let value = args.next().ok_or(format!("--cpu needs a value: {CPU_LEVELS}"))?;
        return Cpu::parse(&value).map(Some);
    }
    Ok(None)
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
    link(&work.0, &object, output)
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

/// Optimizes the program's IR, with the runtime linked in, into an object file.
fn emit_object(ir: &str, object: &Path, cpu: &Cpu) -> Result<(), String> {
    Target::initialize_x86(&InitializationConfig::default());
    let triple = TargetTriple::create(TARGET_TRIPLE);
    let target = Target::from_triple(&triple)
        .map_err(|error| format!("LLVM could not set up the {TARGET_TRIPLE} target: {error}"))?;
    let machine = target
        .create_target_machine(&triple, &cpu.name, &cpu.features, OptimizationLevel::Default, RelocMode::Static, CodeModel::Default)
        .ok_or_else(|| format!("LLVM could not create a {TARGET_TRIPLE} target machine"))?;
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
    for (name, bitcode) in embedded::RUNTIME_BITCODE {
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
    if *cpu != Cpu::baseline() {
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
    module
        // Hot/cold splitting first moves what only runs when an exception is
        // thrown (code around the calls the compiler marks cold) into
        // functions of its own, so that what's left inlines well. It runs
        // after SROA, so that locals are values rather than stack slots the
        // moved code would need the address of.
        .run_passes("function(sroa,early-cse,simplifycfg),hotcoldsplit,default<O2>", &machine, pass_options())
        .map_err(|error| internal("optimizing", error.to_string()))?;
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

/// Links the object statically against the embedded musl libc.
fn link(work: &Path, object: &Path, output: &Path) -> Result<(), String> {
    let mut paths = Vec::new();
    for (name, bytes) in [
        ("crt1.o", embedded::MUSL_CRT1),
        ("crti.o", embedded::MUSL_CRTI),
        ("libc.a", embedded::MUSL_LIBC),
        ("crtn.o", embedded::MUSL_CRTN),
        ("libmbedtls.a", embedded::MBEDTLS),
        ("libsqlite3.a", embedded::SQLITE),
        ("libpcre2.a", embedded::PCRE2),
    ] {
        let path = work.join(name);
        std::fs::write(&path, bytes).map_err(|error| format!("could not write {}: {error}", path.display()))?;
        paths.push(path.display().to_string());
    }
    let arguments: Vec<String> = vec![
        "ld".into(),
        "-static".into(),
        "-o".into(),
        output.display().to_string(),
        paths[0].clone(),
        paths[1].clone(),
        object.display().to_string(),
        // Archives contribute only the members a program uses, so programs
        // without HTTPS, SQL, or regular expressions don't grow.
        paths[6].clone(),
        paths[5].clone(),
        paths[4].clone(),
        paths[2].clone(),
        paths[3].clone(),
    ];
    let failed = |error: String| format!("could not link {}: {error}", output.display());
    let mut args = libwild::Args::new(|| arguments.iter()).map_err(|error| failed(error.to_string()))?;
    args.parse(|| arguments.iter()).map_err(|error| failed(error.to_string()))?;
    libwild::run(args).map_err(|error| failed(error.to_string()))
}

/// `qiq build <file> [-o <output>] [--emit-llvm] [--cpu <level>]`
fn command_build(mut args: impl Iterator<Item = String>) -> Result<(), String> {
    let mut input = None;
    let mut output = None;
    let mut emit_llvm = false;
    let mut cpu = Cpu::from_environment()?;
    while let Some(argument) = args.next() {
        if let Some(chosen) = cpu_option(&argument, &mut args)? {
            cpu = chosen;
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
    // Like `go build main.go`: ./main by default.
    let output = match output {
        Some(output) => PathBuf::from(output),
        None => PathBuf::from(
            Path::new(&input)
                .file_stem()
                .ok_or_else(|| format!("cannot name an executable after '{input}'; use -o"))?,
        ),
    };
    let ir_path = emit_llvm.then(|| output.with_extension("ll"));
    build(&input, &output, ir_path.as_deref(), &cpu)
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
    let mut cpu = Cpu::from_environment()?;
    let input = loop {
        let argument = args.next().ok_or(format!("missing input file\n\n{USAGE}"))?;
        match cpu_option(&argument, &mut args)? {
            Some(chosen) => cpu = chosen,
            None if argument.starts_with('-') => return Err(format!("unknown option '{argument}'\n\n{USAGE}")),
            None => break argument,
        }
    };
    let work = TempDir::new("run")?;
    let executable = work.0.join("program");
    build(&input, &executable, None, &cpu)?;
    // The program sees the source file as its name (argv()[0]), not the
    // temporary executable.
    run_executable(&executable, &input, args)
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
    let mut cpu = Cpu::from_environment()?;
    while let Some(argument) = args.next() {
        if let Some(chosen) = cpu_option(&argument, &mut args)? {
            cpu = chosen;
            continue;
        }
        match argument.as_str() {
            "-run" | "--run" => filter = Some(args.next().ok_or("missing text after -run")?),
            "-v" | "--verbose" => verbose = true,
            _ if argument.starts_with('-') => return Err(format!("unknown option '{argument}'\n\n{USAGE}")),
            _ => paths.push(argument),
        }
    }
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
    build_ir(&ir, &executable, None, &Cpu::baseline())?;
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
        _ => Err(format!("unknown command '{command}'\n\n{USAGE}")),
    }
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
        assert_eq!(Cpu::parse("x86-64").unwrap(), Cpu::baseline());
        assert_eq!(Cpu::parse("v1").unwrap(), Cpu::baseline());
        let v3 = Cpu::parse("x86-64-v3").unwrap();
        assert_eq!((v3.name.as_str(), v3.features.as_str(), v3.level), ("x86-64-v3", "", 3));
        assert_eq!(Cpu::parse("v4").unwrap().name, "x86-64-v4");
        let native = Cpu::parse("native").unwrap();
        assert_eq!(native.level, 0, "a native build has no CPU check");
        assert!(!native.name.is_empty());
        assert!(Cpu::parse("x86-64-v5").unwrap_err().contains("unknown CPU 'x86-64-v5': use x86-64, x86-64-v2"));
    }

    #[test]
    fn cpu_options_read_either_form() {
        let mut rest = vec!["x86-64-v2".to_string(), "main.qiq".to_string()].into_iter();
        assert_eq!(cpu_option("--cpu", &mut rest).unwrap().unwrap().level, 2);
        assert_eq!(rest.next().as_deref(), Some("main.qiq"));
        assert_eq!(cpu_option("--cpu=v3", &mut std::iter::empty()).unwrap().unwrap().level, 3);
        assert_eq!(cpu_option("-o", &mut std::iter::empty()).unwrap(), None);
        assert!(cpu_option("--cpu", &mut std::iter::empty()).unwrap_err().contains("--cpu needs a value"));
    }
}
