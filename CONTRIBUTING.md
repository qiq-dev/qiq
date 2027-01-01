# Contributing to qiq

This guide covers how qiq works inside and how to work on it. To learn the language itself, read the manual at [qiq-lang.com](https://qiq-lang.com/). For build requirements, see the [README](README.md#building-from-source).

## How qiq builds executables

Building happens entirely inside the `qiq` process and never runs another program. The one exception is downloading packages, which uses `git`.

1. The compiler (`src/compiler.rs`) turns the qiq source into LLVM IR.
2. LLVM is linked into qiq. It loads the IR together with the qiq runtime, which `build.rs` precompiled from `stdlib/runtime/*.c` to LLVM bitcode, and optimizes the two as one module. That lets runtime helpers such as checked division be inlined into the program. LLVM then emits an object file for the target: x86-64 or arm64. Everything except `main` is made internal first, because the module is the whole program. The optimizer can then remove any runtime and standard library code the program doesn't use, so a hello-world executable is about 11 KB.
3. [Wild](https://github.com/davidlattimore/wild), a linker written in Rust that is also linked into qiq, links the object statically against musl libc. `build.rs` built musl from the vendored source and embedded it in qiq.

Programs are built for x86-64 or arm64 Linux: the machine qiq runs on, or the other with `--target linux/amd64` or `linux/arm64` (`Arch` in `src/qiq.rs`). `build.rs` builds musl, Mbed TLS, SQLite, PCRE2, zlib, mlkem-native, and the runtime's bitcode once for each architecture (in `out/x86_64` and `out/aarch64`), and qiq embeds both sets; `Arch::platform` picks one. On arm64, musl's `long double` is 128 bits and its arithmetic needs compiler-rt's software routines (`__addtf3` and so on), as does PCRE2's JIT (`__clear_cache`), so `build.rs` also builds compiler-rt's builtins for it, from `vendor/`; the linker only takes the few a program calls. The runtime is compiled with `-fsigned-char` on arm64, where C's `char` is otherwise unsigned, so it behaves as on x86-64. The two machine-specific parts of the runtime are the stack switch between tasks (`qiq_fiber_switch` and `qiq_initial_frame` in `fiber.c`, in assembly for each), and the CPU check below, which is x86-64 only. `qiq run` and `qiq test` check that this machine can run a program built for the other one (`can_run`), since Linux would otherwise fail with "Exec format error" and the C library would then try the program as a shell script.

Programs are compiled with `-O2` for the `x86_64-unknown-linux-musl` or `aarch64-unknown-linux-musl` target. Before the `-O2` passes, LLVM's hot/cold splitting moves the code that only runs when an exception is thrown into functions of its own. The compiler marks those paths by making their calls `cold`: placing an exception, building and throwing one, a failed bounds check, and a null error. A function such as `if (len(a) != len(b)) { throw ... }` is then small enough to inline, so its callers know what it checked, which lets LLVM remove bounds checks and vectorize their loops. With the exception paths out of the way, functions look smaller, so LLVM would inline far more and make executables 5 to 30% larger: `emit_object` lowers the inlining threshold from -O2's 225 to 100, which keeps them within a few percent of their size without splitting, at the same speed. It also merges functions that compile to the same code, and makes the split-off functions (`name.cold.1`) private, so they stay out of the symbol table.

Array loops are where most of the speed is. Each access checks its index against the array's length and then reads the array's data pointer, both from the array's header. Those accesses are tagged for LLVM's type-based alias analysis, so it knows a store to an element doesn't change a header. A loop that runs none of the program's code (no calls, closures, `try` or `throw`: see `loop_is_simple`) can't resize or free an array, so `emit_array_cache` loads the length and data pointer of each array variable the loop doesn't assign, once, before the loop, and the loop's accesses use them. LLVM can then work out which iterations are in range and vectorize the loop, even for an index such as `c[i * m + j]`, as it does for C. It couldn't move those loads out of the loop itself: they come after bounds checks that may leave it, and it doesn't know the array is readable before them. `qiq build hello.qiq --emit-llvm` writes the generated IR to `hello.ll`, which helps when debugging code generation.

On x86-64, the CPU is baseline x86-64 unless `--cpu` (or `QIQ_CPU`) chooses a higher level, such as `x86-64-v3`; on arm64 it's ARMv8-A (LLVM's `generic`) unless `--cpu native`. The runtime's bitcode names the baseline in each function's `target-cpu` and `target-features` attributes, so `emit_object` in `src/qiq.rs` removes them for another level, letting the runtime use the newer instructions too. The exception is the CPU check in `stdlib/runtime/program.c`, a constructor that runs before `main` and must run on any x86-64 CPU. It reads `qiq_cpu_level`, which `emit_object` defines in every program, and exits with a message when the CPU lacks the level the program was built for, where the program would otherwise die of SIGILL.

## The standard library and runtime

```
stdlib/
  string.qiq        declarations of the string functions
  exceptions.qiq    the exception classes
  file.qiq          the file functions and the File class
  date.qiq          the date and time functions
  memory.qiq        gc_collect_cycles
  program.qiq       argv, exit, and getenv
  net.qiq           the Socket class
  http.qiq          the HTTP client, Response, and URL encoding (written in qiq)
  server.qiq        the HTTP server and router (written in qiq)
  websocket.qiq     WebSockets: the client, and websocket_accept for the server (written in qiq)
  bytes.qiq         copying bytes, and converting between bytes and numbers (runtime/bytes.c)
  compress.qiq      gzip, zlib, raw deflate, and the GzipReader class, with zlib (runtime/compress.c)
  runtime/          the C runtime linked into every program
    qiq_runtime.h   shared declarations, and the exception kinds the runtime raises
    core.c          raising exceptions and reporting uncaught ones
    memory.c        allocation, reference counting, and the cycle collector
    map.c           maps
    strings.c       UTF-8 string support and the string functions
    arithmetic.c    checked integer division, remainder, power, and shifts
    file.c          the file functions
    array.c         array allocation, length, and bounds checks
    print.c         printing arrays, maps, objects, and several values
    conversions.c   to_int, to_double, to_byte, and to_string
    time.c          the date and time functions
    json.c          json_encode and json_decode, and the results of std/async's parallel
    program.c       argv, exit, and getenv
    net.c           sockets, TLS, and the server's listening and worker processes
```

Each `.qiq` file in `stdlib/` is a module. There are two ways to write a standard library function:

- Write it in qiq, like `str_starts_with`.
- Declare it with `extern function name(params): type;` and implement it in C as `qiq_stdlib_<name>`.

Only the standard library may use `extern function`. Extern functions can take and return only `int`, `double`, `bool`, `byte`, `string` and `char`, and one-dimensional arrays of those.

The standard library and the runtime are embedded in the compiler when it's built, so `qiq` works from any directory. While you work on the `.qiq` files, set `QIQ_STDLIB=stdlib` to load them from disk without rebuilding:

```sh
QIQ_STDLIB=stdlib ./target/release/qiq run tests/stdlib/strings.qiq
```

If you change the C runtime, you still need to run `cargo build`.

Some notes on specific parts of the runtime:

- **Maps** (`map.c`) use the same layout as Python's dict. Entries are kept in an array in insertion order, with an open-addressing index of positions into that array. Removed entries stay in place, marked dead, until the array is rebuilt when it fills up.
- **JSON** (`json.c`) parses in one pass straight into typed values. It's driven by a type descriptor and by a table of each class's public properties, which the compiler generates. `parallel` sends a worker's result through the same code, so it follows the same rules, with arrays of scalars and strings as raw bytes in between ("Between processes" in the file). It was checked against PHP's `json_encode` and `json_decode` on thousands of random values and corrupted documents.
- **Sockets** (`net.c`) are non-blocking, and every operation waits at most the timeout, using `poll`. TLS 1.2 and 1.3 come from Mbed TLS 3.6, which `build.rs` builds from `vendor/` into a static library that is linked only into programs that use sockets. Certificates are verified against the system's CA certificates, found the way Go finds them. `SSL_CERT_FILE` and `SSL_CERT_DIR` override that.
- **Cryptography** (`crypto.c`) uses Mbed TLS for hashing, AES-256-GCM, ECDSA, and RSA. Sealed boxes are HPKE (RFC 9180) with X-Wing, the hybrid of X25519 (from Mbed TLS) and ML-KEM-768. ML-KEM comes from mlkem-native: `build.rs` compiles `stdlib/runtime/mlkem/qiq_mlkem.c`, which includes all of mlkem-native as one unit with only its deterministic API, into `libmlkem.a`, which is linked only into programs that seal or open boxes. `tests/stdlib/crypto_keys.qiq` and `crypto_seal.qiq` check the results against fixtures made by other implementations, so a change that breaks compatibility fails them.

## Memory management

Strings, arrays, maps and objects are reference counted. Each one has a 16-byte header, holding the reference count and the value's kind, just before the address the program uses. A string is therefore still a plain `char *`, and an array still points at its length. See `stdlib/runtime/memory.c`.

The compiler tracks who owns each value:

- Function results and new values are owned temporaries.
- Values read from properties, elements and maps are retained.
- Storing a value either hands over a temporary or retains the value.
- Parameters that a function doesn't reassign are borrowed, which costs nothing.
- Temporaries are released at the end of each statement, or before an exception jumps to a handler.

Each class gets a generated table that records which of its fields hold references and which of those can be part of a cycle. The runtime uses it to release an object's fields.

Cycles are freed by Bacon and Rajan's synchronous cycle collector:

- When a count drops to a value above zero, the value is recorded as a possible root.
- After 10,000 possible roots, the next allocation runs the collector.
- The collector subtracts the references that come from inside the graph below the roots, then frees whatever has no references left.

Only values that can be part of a cycle are tracked: objects whose class has a field that can hold an object, and arrays and maps that can hold objects. When a collection finds little garbage, the next one waits longer. Graph walks use an explicit stack instead of recursion.

Set `QIQ_DEBUG_MEMORY=1` to check a program for memory bugs. Freed values are kept and marked, so a program that uses one stops with an error. At exit, after a final collection, the program prints how many values were allocated and freed:

```sh
QIQ_DEBUG_MEMORY=1 ./target/release/qiq run tests/memory.qiq
# 75005
# qiq memory: 84996 allocated, 84996 freed, 0 still referenced
```

Run this after any change to code generation or the runtime that touches reference counts. It should end with nothing still referenced.

## Closures

Before the compiler emits a function, it finds the variables that the function's anonymous functions use (`captured_names`). It keeps those variables in heap cells, which are one-field objects, instead of in stack slots. The function and its closures then read and write the same storage, and that storage outlives the call.

A function value is an object. It holds a pointer to the anonymous function's code, emitted as `@qiq.closure.N` with the object as its first argument. It also holds the cells it captured, or `this`. Cells and closures are reference-counted objects, so the cycle collector frees the cycles that closures often form. When no function type is expected, an arrow function's return type comes from emitting its expression once in a scratch context. See `tests/closures.qiq`.

## Modules and packages

- `src/modfile.rs` parses `qiq.mod` and orders versions. Version selection is Go's minimal version selection.
- `src/fetch.rs` downloads modules and checks hashes. `qiq get` lists versions with `git ls-remote` and clones the tag from `https://<module path>`, leaving out a major version suffix: `github.com/ada/web/v2` is cloned from `https://github.com/ada/web`, with only its `v2.x.x` tags (`split_major` and `has_major` in `src/modfile.rs`). It records each version's hash in `qiq.sum`, computed like Go's `h1:` hashes.
- The compiler's `Loader` resolves imports.

Downloaded modules are cached in `~/.cache/qiq/mod/` (or `$XDG_CACHE_HOME/qiq/mod`). To test against a clean cache, set `QIQ_MODCACHE` to an empty directory.

## The formatter

`qiq fmt` (`src/format.rs`) works on tokens, not a syntax tree, so it can format any file the lexer reads, including code that doesn't type-check. Its own scanner keeps comments, strings and f-strings, and the spaces written before each token. Each line is indented by the brackets still open at its start, plus four for a statement continued from the line before, plus four for each body without braces it's in (`braceless_bodies` follows which `if`, `else`, `while`, or `foreach` is still waiting for its statement, and which `if` an `else` belongs to), and the tokens on it are spaced by rules about the pair either side (a `-` after a value is binary, otherwise unary, for example). A line of code longer than `WIDTH` (120) is split by `break_at`, after a comma or before `&&`, `||`, `??` or `+`, preferring the fewest brackets open and then the last place that fits; `format` lays the file out again after each round of splits until none is left, and it never joins lines. Whether a `<` is a generic's or a comparison needs the parser, which knows the class names, so `angle_roles` guesses from the tokens: a name, `<`, only type tokens up to the matching `>`, then something that can follow a type; it's sure when the first type is built in or capitalized, and otherwise keeps the spacing as written. As a safety net, `format` lexes the result with the compiler's lexer (`token_kinds` in `src/compiler.rs`) and refuses to write it unless it has exactly the same tokens as the original. It leaves generated files alone (a `// Code generated ... DO NOT EDIT.` line in the comments before the code, Go's convention, which wisp follows), since their generator rewrites them and they can hold code copied as written. A `// qiq fmt: off` comment anywhere in a file makes it leave the file alone too, as `tests/types.qiq` does to keep testing code without spaces. `stdlib/` and `tests/` are kept formatted, and a unit test (`repository_is_formatted`) fails when they aren't: run `qiq fmt stdlib tests` after changing them. Running it over `tests/`, `stdlib/` and the module repositories should change very little; that's a quick way to try a change to its rules.

## Tests

```sh
cargo test
```

`cargo test` runs the unit tests in `src/compiler.rs`, `src/modfile.rs` and `src/fetch.rs`, and then every program in `tests/` and `tests/stdlib/` (and each `main.qiq` in a directory below them). Each program must print exactly what its `.out` file says, write to standard error only what its `.err` file says, and exit with status 0. A few comments at the top of a program change that: `// test: exit 1` for a program that should fail, `// test: args a "b c"` for arguments, and `// test: needs QIQ_TEST_MYSQL` for one that runs only when that variable is set (the HTTP test needs `QIQ_TEST_NETWORK`, and the database tests need `QIQ_TEST_MYSQL` or `QIQ_TEST_POSTGRES` set to a database URL). [tests/programs.rs](tests/programs.rs) has the details.

When you add a language feature, add a test program for it, and add a unit test where the behaviour can be checked inside the compiler. To record a new program's output, or update one after a change, check the output is right, then run:

```sh
QIQ_UPDATE_TESTS=1 cargo test --release --test programs
git diff tests/          # review what changed
```

Everything else a test builds or writes under `tests/` is ignored by git.

`tests/async_dns/run.sh` checks that DNS lookups let other tasks run, against a slow DNS server. musl only asks the servers in `/etc/resolv.conf`, so the script runs in a private user, mount, and network namespace (it needs `unshare`, `ip`, and `python3`, but not root); it isn't part of `cargo test`.

A program must print the same however it's optimized. `QIQ_PASSES=none cargo test --release --test programs` runs the programs built without any optimization, and `QIQ_PASSES='default<O3>'` (or any other LLVM pass pipeline) with other optimization in place of qiq's own. `QIQ_PASSES` works for `qiq build` and `qiq run` too, and for `docs/generate.py --check`. Run these after changing the code the compiler generates; they aren't part of `cargo test`.

`python3 tests/sanitize.py` runs the same programs with AddressSanitizer, which stops a program at the first read or write outside a block of memory, or of one already freed, and reports where. qiq's static musl builds can't use the sanitizer, so the script compiles each program's LLVM IR, and the C runtime from its sources, with the system's clang against glibc. It needs clang 18 and a `cargo build --release`. Give it names to run only the programs whose paths contain them, for example `python3 tests/sanitize.py strings async`. Run it after changing the C runtime; it isn't part of `cargo test`.

`python3 fuzz/run.py <target> [seconds]` fuzzes one of the standard library's parsers with libFuzzer: `json`, `csv`, `url`, `datetime`, `base64`, `gz` (the three compressed formats), `pem` (keys), or `decrypt`; `all` runs each in turn. The fuzzer starts from the examples in `fuzz/seeds/<target>` and keeps changing them, guided by which branches each input reaches, and it's built as `tests/sanitize.py` builds programs. It stops at an input that AddressSanitizer reports, that makes the parser throw anything but the exception it documents, that the parser accepts but that changes when written out and read again, or that leaks, hangs, or uses too much memory. That input is saved in `target/fuzz/crashes/<target>/`; `python3 fuzz/run.py <target> --reproduce <file>` runs it again. The targets are in [fuzz/targets.qiq](fuzz/targets.qiq). Fuzz a parser after changing it, and when a run finds something, add the input to its test program once it's fixed.

## Documentation

The manual at [qiq-lang.com](https://qiq-lang.com/) lives in its own repository. When you change the language or the standard library, update the manual too.

## Releasing

The version comes from `version` in `Cargo.toml`. It's compiled into the binary, so `qiq version` reports it. New `qiq.mod` files get their `qiq X.Y` line from it, and a module that requires a newer qiq than the running compiler is rejected. The Git tag doesn't affect the binary, so the tag and `Cargo.toml` must match.

1. Set `version` in `Cargo.toml` to the new version.
2. Run `cargo build --release`, which also updates `Cargo.lock`. Commit both files.
3. Check that `./target/release/qiq version` prints the new version.
4. Tag the commit and push the tag:
   ```sh
   git tag v1.4.0
   git push origin v1.4.0
   ```
5. The tag starts the build workflow ([.github/workflows/build.yml](.github/workflows/build.yml)). It builds and tests qiq on x86-64 and on arm64 (GitHub's `ubuntu-24.04-arm` runners), checks that the tag matches `Cargo.toml`'s version, and makes a draft release with both binaries attached: `qiq-1.4.0-x86_64-linux` and `qiq-1.4.0-aarch64-linux`. If a release for the tag already exists, it attaches the binaries to that one instead.
6. Write the release notes in the draft, and publish it.

Versions follow semantic versioning (MAJOR.MINOR.PATCH):

- Bump the patch number (1.0.0 → 1.0.1) for bug fixes.
- Bump the minor number (1.0 → 1.1) for new language or standard library features that existing programs keep working with.
- Bump the major number (1.x → 2.0) for a change that can break existing programs: one that stops some code compiling, or changes what it does.

`qiq.mod` checks only the major and minor numbers, so a module that uses a new feature can declare `qiq 1.1`. An older compiler then rejects it with a clear message.
