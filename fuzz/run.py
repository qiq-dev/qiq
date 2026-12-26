#!/usr/bin/env python3
"""Fuzzes the standard library's parsers with libFuzzer.

Each target in targets.qiq gives the fuzzer's inputs to one parser: JSON,
CSV, URLs, dates, base64, compressed data, PEM keys, and sealed data. The
fuzzer starts from the examples in fuzz/seeds/<target>, and keeps changing
them, guided by which branches of the runtime and the target each input
reaches. It stops at the first input that:

  - makes AddressSanitizer report a read or write outside a block of
    memory, or of one already freed;
  - makes a parser throw an exception it doesn't document, or fail an
    internal check, or crash;
  - is accepted but doesn't survive being written out and read again;
  - leaks memory, or runs longer than 10 seconds, or uses more than 2 GB.

That input is saved in target/fuzz/crashes/<target>/, and running the
script with it (--reproduce <file>) shows the failure again. Inputs that
reached new branches are kept in target/fuzz/corpus/<target>, so a later run
carries on from them.

The programs are built as tests/sanitize.py builds them, with libFuzzer's
coverage instrumentation as well: it needs clang 18 and a cargo build
--release. Usage, from the repository root:

    python3 fuzz/run.py <target> [seconds]       fuzz one target (default 60 s)
    python3 fuzz/run.py all [seconds]            each target in turn
    python3 fuzz/run.py <target> --reproduce <file>
"""

import gzip
import os
import subprocess
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
import sanitize  # noqa: E402

TARGETS = ["json", "csv", "url", "datetime", "base64", "gz", "pem", "decrypt"]
WORK = ROOT / "target" / "fuzz"
FLAGS = ["-fsanitize=address,fuzzer-no-link", "-fno-omit-frame-pointer", "-g", "-O1"]


def build():
    """The fuzzer, built again from targets.qiq, driver.c and the runtime."""
    link = sanitize.compile_runtime(sanitize.build_directory(), FLAGS, WORK / "runtime")
    ir = WORK / "targets.ll"
    result = subprocess.run([str(sanitize.QIQ), "build", "fuzz/targets.qiq", "-o", str(WORK / "targets"), "--emit-llvm"], cwd=ROOT)
    if result.returncode != 0:
        sys.exit(1)
    # libFuzzer has the main function: the program's is renamed for the
    # driver to call.
    text = ir.read_text()
    if text.count("define i32 @main(") != 1:
        sys.exit("fuzz/targets.ll has no main function to rename")
    ir.write_text(text.replace("define i32 @main(", "define i32 @qiq_fuzz_main("))
    fuzzer = WORK / "fuzzer"
    for command in [
        [sanitize.CLANG, *FLAGS, "-Wno-override-module", "-c", str(ir), "-o", str(WORK / "targets.o")],
        [sanitize.CLANG, *FLAGS, "-Istdlib/runtime", "-c", "fuzz/driver.c", "-o", str(WORK / "driver.o")],
        [sanitize.CLANG, "-fsanitize=address,fuzzer", "-o", str(fuzzer), str(WORK / "targets.o"), str(WORK / "driver.o"), *map(str, link), "-lm", "-lpthread"],
    ]:
        if subprocess.run(command, cwd=ROOT).returncode != 0:
            sys.exit(1)
    return fuzzer


def generated_seeds(target, corpus):
    """Binary examples, made here rather than kept in the repository."""
    if target == "gz":
        for index, text in enumerate([b"", b"hello", b"hello hello hello hello", bytes(range(256)) * 4]):
            (corpus / f"seed-gzip-{index}").write_bytes(gzip.compress(text))
            (corpus / f"seed-zlib-{index}").write_bytes(zlib.compress(text))
            deflate = zlib.compressobj(wbits=-15)
            (corpus / f"seed-deflate-{index}").write_bytes(deflate.compress(text) + deflate.flush())
    elif target == "decrypt":
        # The format: a version byte, a 24-byte nonce, the data, and a 16-byte tag.
        for length in [0, 1, 16, 100]:
            (corpus / f"seed-{length}").write_bytes(bytes([1]) + bytes(24) + bytes(length) + bytes(16))


def environment(target):
    variables = dict(os.environ, QIQ_FUZZ_TARGET=target)
    variables.pop("QIQ_DEBUG_MEMORY", None)
    variables["ASAN_SYMBOLIZER_PATH"] = "/usr/lib/llvm-18/bin/llvm-symbolizer"
    return variables


def fuzz(fuzzer, target, seconds):
    corpus = WORK / "corpus" / target
    crashes = WORK / "crashes" / target
    corpus.mkdir(parents=True, exist_ok=True)
    crashes.mkdir(parents=True, exist_ok=True)
    generated_seeds(target, corpus)
    seeds = ROOT / "fuzz" / "seeds" / target
    directories = [str(corpus)] + ([str(seeds)] if seeds.is_dir() else [])
    print(f"== {target}: {seconds} s", flush=True)
    command = [str(fuzzer), *directories, f"-artifact_prefix={crashes}/", f"-max_total_time={seconds}", "-timeout=10", "-rss_limit_mb=2048", "-print_final_stats=1"]
    return subprocess.run(command, cwd=ROOT, env=environment(target)).returncode


def main():
    arguments = sys.argv[1:]
    if not arguments or arguments[0] not in TARGETS + ["all"]:
        sys.exit(__doc__)
    target = arguments[0]
    WORK.mkdir(parents=True, exist_ok=True)
    fuzzer = build()
    if len(arguments) >= 3 and arguments[1] == "--reproduce":
        sys.exit(subprocess.run([str(fuzzer), arguments[2]], cwd=ROOT, env=environment(target)).returncode)
    seconds = int(arguments[1]) if len(arguments) > 1 else 60
    failed = [name for name in (TARGETS if target == "all" else [target]) if fuzz(fuzzer, name, seconds) != 0]
    if failed:
        print("failed:", " ".join(failed), "(the inputs are in target/fuzz/crashes)")
        sys.exit(1)


if __name__ == "__main__":
    main()
