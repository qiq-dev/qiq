# qiq

qiq (pronounced "quick") is a statically typed programming language with a syntax familiar to PHP developers. Its compiler, written in Rust, uses LLVM to turn qiq programs into optimized native executables. The executables are statically linked, so they run on any Linux machine of their architecture, x86-64 or arm64, without qiq or any libraries installed.

```qiq
class Greeter {
    private string greeting;

    public function __construct(string greeting = "Hello") {
        this->greeting = greeting;
    }

    public function greet(string name): string {
        return sprintf("%s, %s!", this->greeting, name);
    }
}

Greeter greeter = new Greeter();
foreach (["Ada", "Linus"] as name) {
    println(greeter->greet(name));
}
```

```sh
$ qiq run hello.qiq
Hello, Ada!
Hello, Linus!
```

The language has classes with inheritance, interfaces, static members, anonymous functions and exceptions. It also has modules and packages, and memory is managed automatically with reference counting. The standard library covers strings, regular expressions, math, files, CSV, dates, JSON, running other programs, an HTTP client and an HTTP server.

**Documentation:** [qiq-lang.com](https://qiq-lang.com/) has the manual and the standard library reference.

## Install

Download the binary from the [Releases](../../releases) page. Its file name includes the version and platform: for example `qiq-0.11.0-x86_64-linux`, or `qiq-0.11.0-aarch64-linux` for arm64 (AWS Graviton, Raspberry Pi, or Docker on an Apple Silicon Mac). Rename it to `qiq`, make it executable, and put it on your `PATH`:

```sh
mv qiq-0.11.0-x86_64-linux qiq
chmod +x qiq
sudo mv qiq /usr/local/bin/
qiq version
```

The `qiq` binary runs on x86-64 or arm64 Linux with glibc and needs nothing else. LLVM, the qiq runtime, musl libc, Mbed TLS, SQLite, PCRE2, zlib, mlkem-native and a linker are all built into it. The programs it builds don't even need glibc. Programs that make HTTPS requests read the system's CA certificates (the `ca-certificates` package) when they run.

## Using qiq on a Mac

qiq runs on Linux, and the programs it builds are Linux executables, so on a Mac you use it in Docker ([Docker Desktop](https://www.docker.com/products/docker-desktop/) or [OrbStack](https://orbstack.dev)). On an Apple Silicon Mac, Docker's Linux is arm64, so qiq and your programs run natively there, without emulation. Save this as `Dockerfile`, in an empty directory or your project's:

```dockerfile
FROM debian:stable-slim
RUN apt-get update \
    && apt-get install -y --no-install-recommends ca-certificates curl git \
    && rm -rf /var/lib/apt/lists/*
# The latest release, or the one given with --build-arg QIQ_VERSION=0.11.0,
# for the Mac's architecture: arm64 on Apple Silicon, x86-64 on Intel.
ARG QIQ_VERSION
ARG TARGETARCH
RUN version=${QIQ_VERSION:-$(curl -fsSL https://api.github.com/repos/qiq-dev/qiq/releases/latest \
        | sed -n 's/.*"tag_name": *"v\([^"]*\)".*/\1/p')} \
    && arch=$([ "$TARGETARCH" = arm64 ] && echo aarch64 || echo x86_64) \
    && curl -fsSL -o /usr/local/bin/qiq \
        "https://github.com/qiq-dev/qiq/releases/download/v$version/qiq-$version-$arch-linux" \
    && chmod +x /usr/local/bin/qiq
WORKDIR /app
```

Then build the image and use qiq through it, with your current directory mounted at `/app` and downloaded modules kept in a Docker volume between runs:

```sh
docker build -t qiq .                     # once, and again to upgrade
alias qiq='docker run --rm -it -v "$PWD":/app -v qiq-cache:/root/.cache/qiq qiq qiq'
qiq run hello.qiq                         # now qiq works as on Linux
qiq test
qiq build main.qiq                        # writes ./main, a Linux executable
```

The executables `qiq build` writes run in Linux, not in macOS: in a container, or on your servers. Apple Silicon builds arm64 programs by default; for x86-64 servers, add `--target linux/amd64`. A program that listens for connections needs its port published, and must listen on all of the container's addresses (`http_serve(":8080")` does; for `qiq serve`, pass `--host 0.0.0.0`):

```sh
docker run --rm -it -p 8080:8080 -v "$PWD":/app qiq qiq run server.qiq
```

In VS Code, the qiq extension's highlighting, completion, and hovers work on their own. For compile errors as you type, which need `qiq` itself, open the project in the container with the [Dev Containers](https://code.visualstudio.com/docs/devcontainers/containers) extension.

## Usage

```sh
qiq run hello.qiq [arguments...]     # compile and run, like `go run` or `php hello.php`
qiq build hello.qiq                  # write the executable ./hello
qiq build hello.qiq -o app           # choose the output name
qiq build hello.qiq --emit-llvm      # also write the generated LLVM IR (app.ll)
qiq build hello.qiq --cpu x86-64-v3  # use AVX2 and FMA (CPUs since about 2015)
qiq build hello.qiq --target linux/arm64  # build for arm64 Linux (or linux/amd64)
qiq check hello.qiq                  # report compile errors without building
qiq test                             # run the test_ functions in the .qiq files here
qiq fmt                              # format the .qiq files here (--check: only list them)
qiq serve public --port 8080         # serve a directory over HTTP, like `php -S`
qiq mod init github.com/you/app      # make this directory a module (writes qiq.mod)
qiq get github.com/ada/web           # add a dependency (downloaded with git)
qiq mod tidy                         # require exactly the modules that are imported
qiq migrate status                   # run a program qiq.mod names with `command migrate ./migrations/main.qiq`
qiq help
```

## Building from source

You need:

- Rust 1.99 or newer (for example via [rustup](https://rustup.rs))
- the LLVM 18 development libraries (`llvm-config-18`)
- clang, llvm-ar, llvm-ranlib, make, tar, bzip2 and xz

```sh
cargo build --release        # builds ./target/release/qiq
```

The first build also compiles musl, Mbed TLS, SQLite, PCRE2, zlib and mlkem-native from the tarballs in `vendor/`, for both x86-64 and arm64, which adds a few minutes. Later builds reuse them.

The `qiq` it builds runs on the machine you build it on. The arm64 release binary is built on GitHub's arm64 runners (see [.github/workflows/build.yml](.github/workflows/build.yml)), which also build and test both architectures on every push and pull request.

## Tests

```sh
cargo test --release                            # unit tests, and every program in tests/
./target/release/qiq run tests/classes.qiq      # one program, from the repository root
```

The programs in `tests/` cover one feature each, and the ones in `tests/stdlib/` cover the standard library. `cargo test` runs them all and checks what each prints against its `.out` file (see [tests/programs.rs](tests/programs.rs)). The HTTP and database tests run only when `QIQ_TEST_NETWORK`, `QIQ_TEST_MYSQL` or `QIQ_TEST_POSTGRES` is set.

## Repository layout

```
src/
  qiq.rs        the command-line tool: run, build, check, fmt, serve, mod, get
  format.rs     the formatter behind qiq fmt
  compiler.rs   lexer, parser, type checker, and LLVM code generation
  modfile.rs    qiq.mod parsing and version ordering
  fetch.rs      downloading modules and checking qiq.sum
build.rs        builds the C runtime and libraries for x86-64 and arm64, which get embedded in qiq
stdlib/         the standard library: qiq modules, plus the C runtime in stdlib/runtime/
tests/          example programs, one per feature
vendor/         source tarballs: musl, Mbed TLS, SQLite, PCRE2, zlib, mlkem-native, compiler-rt
.github/        the workflow that builds and tests qiq on x86-64 and arm64, and makes releases
```

[CONTRIBUTING.md](CONTRIBUTING.md) explains how the compiler, the runtime and the standard library fit together, and how to cut a release.

## License

The qiq compiler is licensed under either of these, at your option:

- the [MIT license](LICENSE-MIT)
- the [Apache License, Version 2.0](LICENSE-APACHE)

The standard library and runtime in `stdlib/` are compiled into every program qiq builds, so they use the [Zero-Clause BSD license](stdlib/LICENSE). It has no attribution requirement, so your programs carry no license obligations from qiq itself.

Unless you say otherwise, any contribution you submit for inclusion in qiq is licensed the same way: dual MIT and Apache-2.0 for the compiler, and 0BSD for `stdlib/`.

### Third-party code

The `qiq` binary includes:

- [LLVM](https://llvm.org/), under the Apache License 2.0 with LLVM Exceptions
- [Wild](https://github.com/davidlattimore/wild), under MIT or Apache-2.0
- [musl libc](https://musl.libc.org/) 1.2.5, under the MIT license (`vendor/musl-1.2.5.tar.gz`, file `COPYRIGHT`)
- [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) 3.6.8, under Apache-2.0 or GPL-2.0-or-later (`vendor/mbedtls-3.6.8.tar.bz2`, file `LICENSE`)
- [SQLite](https://sqlite.org/) 3.54.1, in the public domain (`vendor/sqlite-autoconf-3540100.tar.gz`, the notice at the top of `sqlite3.c`)
- [PCRE2](https://github.com/PCRE2Project/pcre2) 10.49, under BSD-3-Clause with the PCRE2 exception, and its JIT compiler under BSD-2-Clause (`vendor/pcre2-10.49.tar.bz2`, file `LICENCE.md`)
- [zlib](https://zlib.net/) 1.3.2, under the zlib license (`vendor/zlib-1.3.2.tar.gz`, file `LICENSE`)
- [mlkem-native](https://github.com/pq-code-package/mlkem-native) 2.1.0, under Apache-2.0, ISC, or MIT (`vendor/mlkem-native-2.1.0.tar.gz`, file `LICENSE`)
- the Rust crates listed in `Cargo.lock`, each under its own license

Programs built with qiq are statically linked against musl. Programs that use sockets or `std/crypto` also include Mbed TLS, programs that use `std/sql` include SQLite, programs that use `std/regex` include PCRE2, programs that compress data (`std/compress`, and HTTP's and WebSockets' compression) include zlib, and programs that seal data with `SealingPublicKey` include mlkem-native. All of these licenses are permissive, and SQLite has none at all. If you distribute such a program, their notices apply to it, just as glibc's do to an ordinary C program.
