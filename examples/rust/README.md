# rust: a Rust program and its tests

The configuration names two toolchains, `["gcc", "rust-musl"]` (DSL-005).
`rules/toolchains.rules` defines `rust-musl`, the builtin `rust` (the
`rustc` and `cargo` on `PATH`) building for the target
`x86_64-unknown-linux-musl` (DSL-023). The configuration's C/C++ toolchain,
`gcc`, links the programs; in the repository's `shell.nix` it is a gcc for
musl. The Cargo package is in
`wordcount/`, with its `Cargo.lock`, which locks one crate, `itoa`: a
library, `src/lib.rs`, with unit tests and a doc test, and the program,
`src/main.rs`.

`shell.nix`'s `rustc` runs on glibc: its host triple is
`x86_64-unknown-linux-gnu`, so building for musl cross-compiles, and build
scripts and procedural macros, which run on the machine, link with the
C/C++ toolchain of the builtin configuration `host` for that triple
(RUST-001 rule 8). `jolt.workspace` names it with `host_toolchain =
"gcc-gnu"` (DSL-011), the glibc gcc `shell.nix` has as
`x86_64-unknown-linux-gnu-gcc` and `-g++`. With the gcc for musl, whose
target isn't rustc's host triple, the build would fail before the job
runs. `itoa` has no build script, but the crates of `protobuf-rules` and
`flatbuffers` have.

- `wordcount` builds the package's binary with `rule.rust.executable`
  (RUST-001). `rust.workspace = "wordcount"` names the directory of
  `Cargo.toml`. Its `rust.crates` job fetches the crates `Cargo.lock` locks
  from crates.io and checks their checksums (RUST-003); its `rust.build`
  job runs `cargo build --offline --locked --release` in the sandbox,
  without network.
- `wordcount.test` runs `cargo test` with `rule.rust.test` (RUST-002) and
  converts libtest's output into a JUnit report. Its param `filter`,
  libtest's test name filter, is bound in the request. The doc test runs
  with the `rustdoc` beside `rustc` (`RUSTDOC`), which has the musl
  standard library.

```sh
cd examples/rust
jolt build                                                       # builds default: wordcount and wordcount.test
.jolt/out/linux-amd64/wordcount/bin/wordcount built with Jolt    # 3 words
jolt build wordcount.test:filter=counts                          # only the tests whose name has "counts"
```

```text
$ jolt build
succeeded wordcount@linux-amd64 rust.build wordcount (0.7 s)
   Compiling itoa v1.0.19
   Compiling wordcount v0.1.0 (.../examples/rust/wordcount)
    Finished `release` profile [optimized] target(s) in 0.65s
succeeded wordcount.test:filter=@linux-amd64 rust.test wordcount (1.0 s)
    Finished `test` profile [unoptimized + debuginfo] target(s) in 0.00s
     Running unittests src/lib.rs (...)

running 3 tests
test tests::counts_nothing ... ok
test tests::counts_words ... ok
test tests::describes_one_word ... ok

test result: ok. 3 passed; 0 failed; 0 ignored; 0 measured; 0 filtered out; finished in 0.00s

     Running unittests src/main.rs (...)

running 0 tests

test result: ok. 0 passed; 0 failed; 0 ignored; 0 measured; 0 filtered out; finished in 0.00s

   Doc-tests wordcount

running 1 test
test src/lib.rs - count (line 5) ... ok

test result: ok. 1 passed; 0 failed; 0 ignored; 0 measured; 0 filtered out; finished in 0.15s

succeeded wordcount.test:filter=@linux-amd64 rust.report wordcount.test.xml (0.3 s)
the builtin configuration host uses gcc-gnu for linux/amd64
build succeeded in 2.3 s
```

(The `rust.crates` jobs were found in the local cache here; a first build
also shows them.)

The report, `.jolt/out/linux-amd64/wordcount.test/report/wordcount.test.xml`,
names each test after its crate, and the doc test by its source:

```xml
<testsuite name="wordcount" tests="4" failures="0" disabled="0" skipped="0" errors="0" time="0.000">
  <testcase name="wordcount::tests::counts_nothing" classname="wordcount" time="0.000"/>
  <testcase name="wordcount::tests::counts_words" classname="wordcount" time="0.000"/>
  <testcase name="wordcount::tests::describes_one_word" classname="wordcount" time="0.000"/>
  <testcase name="src/lib.rs - count (line 5)" classname="wordcount" time="0.000"/>
</testsuite>
```

It needs `rustc` with the standard library of `x86_64-unknown-linux-musl`
and its `rustdoc`, `cargo`, a gcc for musl,
`x86_64-unknown-linux-gnu-gcc` and `x86_64-unknown-linux-gnu-g++` (a glibc
gcc), and access to `https://static.crates.io` for the `rust.crates` jobs.
