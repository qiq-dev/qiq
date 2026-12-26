#!/usr/bin/env python3
"""Runs the test programs in tests/ with AddressSanitizer.

qiq's own builds link statically against its embedded musl, which the
sanitizer doesn't support, so this builds each program another way: qiq
writes the program's LLVM IR (qiq build --emit-llvm), and the system's
clang compiles it, and the C runtime from its sources, with
-fsanitize=address, against glibc. Compiled that way, the runtime takes
every block from malloc and frees it at once, and tells the sanitizer when
tasks switch stacks (QIQ_ADDRESS_SANITIZER in qiq_runtime.h), so a read or
write outside a block, or of one already freed, stops the program with a
report of where.

Each program must print what its .out and .err files say and end with the
status its `// test: exit` asks for, as tests/programs.rs checks, and the
sanitizer must report nothing. Programs run with `qiq test`, and those that
need a server or the network (`// test: needs`) when the variable isn't
set, are skipped.

Needs clang 18 with its sanitizer runtime, and a release build of qiq
(cargo build --release), whose build directory has the C libraries'
sources and archives. Usage, from the repository root:

    python3 tests/sanitize.py [name ...]

With names, only the programs whose paths contain one of them run. The
runtime is compiled once into target/sanitize and again only when a file in
stdlib/runtime changes. A failing program's sanitizer report is printed and
kept in target/sanitize/reports.
"""

import os
import shlex
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WORK = ROOT / "target" / "sanitize"
QIQ = ROOT / "target" / "release" / "qiq"
CLANG = os.environ.get("CLANG", "clang")
SANITIZE = ["-fsanitize=address", "-fno-omit-frame-pointer", "-g", "-O1"]

# Defined by qiq's musl and by qiq's linker, which these builds use neither of.
SHIM = """\
#include <stdint.h>
int (*__qiq_poll_hook)(void *, unsigned long, int);
const int32_t qiq_cpu_level = 1;
"""


def build_directory():
    """The newest of build.rs's output directories with the x86-64 libraries."""
    found = [path.parent.parent for path in (ROOT / "target" / "release" / "build").glob("qiq*/*/out/x86_64/libsqlite3.a")]
    if not found:
        sys.exit("no build of qiq's C libraries: run cargo build --release first")
    return max(found, key=lambda path: path.stat().st_mtime)


def runtime_sources():
    """build.rs's RUNTIME_SOURCES, in its order."""
    text = (ROOT / "build.rs").read_text()
    block = text[text.index("const RUNTIME_SOURCES") :]
    block = block[: block.index("];")]
    return [part.split('"')[1] for part in block.split(",") if '"' in part]


def compile_runtime(out, flags=SANITIZE, objects_dir=None):
    """The runtime's objects, compiled with `flags` into `objects_dir`, again
    if a file in stdlib/runtime is newer, then the libraries to link."""
    libraries = out / "x86_64"
    includes = [
        "-Istdlib/runtime",
        f"-I{libraries / 'mbedtls-3.6.8' / 'include'}",
        f"-I{libraries / 'sqlite-autoconf-3540100'}",
        f"-I{libraries / 'zlib-1.3.2'}",
        f"-I{libraries / 'pcre2-10.49' / 'src'}",
        f"-I{out}",
    ]
    objects_dir = objects_dir or WORK / "runtime"
    objects_dir.mkdir(parents=True, exist_ok=True)
    newest = max(path.stat().st_mtime for path in (ROOT / "stdlib" / "runtime").rglob("*") if path.is_file())
    jobs = []
    objects = []
    for source in runtime_sources():
        object_file = objects_dir / source.replace("/", "_").replace(".c", ".o")
        objects.append(object_file)
        if not object_file.exists() or object_file.stat().st_mtime < newest:
            command = [CLANG, "-D_GNU_SOURCE", "-fsigned-char", *flags, "-c", *includes]
            command += ["-DPCRE2_CODE_UNIT_WIDTH=8", "-DPCRE2_STATIC", f"stdlib/runtime/{source}", "-o", str(object_file)]
            jobs.append(command)
    shim_source = objects_dir / "shim.c"
    shim_source.write_text(SHIM)
    jobs.append([CLANG, "-c", str(shim_source), "-o", str(objects_dir / "shim.o")])
    with ThreadPoolExecutor() as pool:
        for result in pool.map(lambda command: subprocess.run(command, cwd=ROOT, capture_output=True, text=True), jobs):
            if result.returncode != 0:
                sys.exit(f"compiling the runtime failed:\n{result.stderr}")
    archives = [libraries / name for name in ["libsqlite3.a", "libpcre2.a", "libmbedtls.a", "libmlkem.a", "libz.a"]]
    return objects + [objects_dir / "shim.o"] + archives


def directives(source):
    """What a test's header comments ask for (see tests/programs.rs)."""
    found = {"args": [], "exit": 0, "needs": None, "qiq_test": False}
    for line in source.splitlines():
        line = line.strip()
        if not line.startswith("//"):
            break
        rest = line.lstrip("/").strip()
        if not rest.startswith("test:"):
            continue
        name, _, value = rest[len("test:") :].strip().partition(" ")
        if name == "args":
            found["args"] = shlex.split(value)
        elif name == "exit":
            found["exit"] = int(value)
        elif name == "needs":
            found["needs"] = value.strip()
        elif name == "qiq-test":
            found["qiq_test"] = True
    return found


def programs():
    found = []
    for directory in ["tests", "tests/stdlib"]:
        for path in sorted((ROOT / directory).iterdir()):
            if path.suffix == ".qiq":
                found.append(path.relative_to(ROOT))
            elif path.is_dir() and (path / "main.qiq").is_file():
                found.append((path / "main.qiq").relative_to(ROOT))
    return sorted(found)


def check(program, link):
    """None if it passed, "skipped", or what went wrong."""
    wanted = directives((ROOT / program).read_text())
    if wanted["qiq_test"] or (wanted["needs"] and wanted["needs"] not in os.environ):
        return "skipped"
    name = str(program).replace("/", "_").removesuffix(".qiq")
    build = WORK / "programs" / name
    build.mkdir(parents=True, exist_ok=True)
    executable = build / "program"
    result = subprocess.run([str(QIQ), "build", str(program), "-o", str(executable), "--emit-llvm"], cwd=ROOT, capture_output=True, text=True)
    if result.returncode != 0:
        return f"  qiq build failed:\n{result.stderr}"
    for command in [
        [CLANG, *SANITIZE, "-Wno-override-module", "-c", str(executable.with_suffix(".ll")), "-o", str(build / "program.o")],
        [CLANG, "-fsanitize=address", "-o", str(executable), str(build / "program.o"), *map(str, link), "-lm", "-lpthread"],
    ]:
        result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True)
        if result.returncode != 0:
            return f"  {Path(command[0]).name} failed:\n{result.stderr}"
    reports = WORK / "reports"
    reports.mkdir(exist_ok=True)
    for old in reports.glob(f"{name}.*"):
        old.unlink()
    environment = {key: value for key, value in os.environ.items() if key not in ("VERBOSE", "QIQ_UNSET_VAR", "QIQ_DEBUG_MEMORY")}
    # The report goes to its own file, so standard error is the program's.
    environment["ASAN_OPTIONS"] = f"log_path={reports / name}:detect_leaks=0:abort_on_error=0"
    symbolizer = shutil.which("llvm-symbolizer") or "/usr/lib/llvm-18/bin/llvm-symbolizer"
    environment["ASAN_SYMBOLIZER_PATH"] = symbolizer
    try:
        # Named by its source file, as qiq run names it.
        result = subprocess.run([str(program), *wanted["args"]], executable=executable, cwd=ROOT, capture_output=True, env=environment, timeout=600)
    except subprocess.TimeoutExpired:
        return "  timed out after 10 minutes"
    stdout = result.stdout.decode(errors="replace")
    stderr = result.stderr.decode(errors="replace")
    problems = ""
    for report in sorted(reports.glob(f"{name}.*")):
        problems += f"  sanitizer report ({report.relative_to(ROOT)}):\n" + "".join(f"    {line}\n" for line in report.read_text().splitlines())
    if result.returncode != wanted["exit"]:
        problems += f"  exit status {result.returncode}, expected {wanted['exit']}\n"
        if wanted["exit"] == 0 and stderr:
            problems += "  standard error:\n" + "".join(f"    {line}\n" for line in stderr.splitlines())
    if wanted["needs"]:
        return problems or None
    out_file = (ROOT / program).with_suffix(".out")
    err_file = (ROOT / program).with_suffix(".err")
    expected_out = out_file.read_text() if out_file.exists() else ""
    expected_err = err_file.read_text() if err_file.exists() else ""
    if stdout != expected_out:
        problems += "  standard output differs from " + str(out_file.relative_to(ROOT)) + "\n"
    if stderr != expected_err:
        problems += "  standard error differs" + (f" from {err_file.relative_to(ROOT)}" if err_file.exists() else "") + ":\n"
        problems += "".join(f"    {line}\n" for line in stderr.splitlines()[:20])
    return problems or None


def main():
    if not QIQ.exists():
        sys.exit("no target/release/qiq: run cargo build --release first")
    link = compile_runtime(build_directory())
    chosen = [program for program in programs() if not sys.argv[1:] or any(name in str(program) for name in sys.argv[1:])]
    with ThreadPoolExecutor(max_workers=min(os.cpu_count() or 4, 8)) as pool:
        results = list(pool.map(lambda program: (program, check(program, link)), chosen))
    failures = [(program, problem) for program, problem in results if problem not in (None, "skipped")]
    skipped = sum(1 for _, problem in results if problem == "skipped")
    for program, problem in failures:
        print(f"{program}:\n{problem}")
    print(f"{len(chosen) - skipped - len(failures)} passed, {len(failures)} failed, {skipped} skipped")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
