# rust: a Rust program and its tests

The configuration names two toolchains, `["gcc", "rust-musl"]` (DSL-005).
`rules/toolchains.rules` defines `rust-musl`, the builtin `rust` (the
`rustc` and `cargo` on `PATH`) building for the target
`x86_64-unknown-linux-musl` (DSL-023). The configuration's C/C++ toolchain,
`gcc`, links the programs; in the repository's `shell.nix` it is a gcc for
musl. The Cargo package is in
`wordcount/`, with its `Cargo.lock`, which locks one crate, `itoa`.

- `wordcount` builds the package's binary with `rule.rust.executable`
  (RUST-001). `rust.workspace = "wordcount"` names the directory of
  `Cargo.toml`. Its `rust.crates` job fetches the crates `Cargo.lock` locks
  from crates.io and checks their checksums (RUST-003); its `rust.build`
  job runs `cargo build --offline --locked --release` in the sandbox,
  without network.
- `wordcount.test` runs `cargo test` with `rule.rust.test` (RUST-002) and
  converts libtest's output into a JUnit report. Its param `filter`,
  libtest's test name filter, is bound in the request.

```sh
cd examples/rust
jolt build                                                       # builds default: wordcount and wordcount.test
.jolt/out/linux-amd64/wordcount/bin/wordcount built with Jolt    # 3 words
jolt build wordcount.test:filter=counts                          # only the tests whose name has "counts"
```

```text
$ jolt build
succeeded wordcount.test:filter=@linux-amd64 rust.crates wordcount (0.4 s)
succeeded wordcount@linux-amd64 rust.crates wordcount (0.5 s)
succeeded wordcount.test:filter=@linux-amd64 rust.test wordcount (0.4 s)
    Finished `test` profile [unoptimized + debuginfo] target(s) in 0.00s
     Running unittests src/main.rs (...)

running 3 tests
test tests::counts_nothing ... ok
test tests::counts_words ... ok
test tests::describes_one_word ... ok

test result: ok. 3 passed; 0 failed; 0 ignored; 0 measured; 0 filtered out; finished in 0.00s

succeeded wordcount@linux-amd64 rust.build wordcount (0.5 s)
   Compiling itoa v1.0.19
   Compiling wordcount v0.1.0 (.../examples/rust/wordcount)
    Finished `release` profile [optimized] target(s) in 0.48s
succeeded wordcount.test:filter=@linux-amd64 rust.report wordcount.test.xml (0.3 s)
the builtin configuration host uses gcc for linux/amd64
build succeeded in 1.5 s
```

The report, `.jolt/out/linux-amd64/wordcount.test/report/wordcount.test.xml`,
names each test after its crate:

```xml
<testsuite name="wordcount" tests="3" failures="0" disabled="0" skipped="0" errors="0" time="0.000">
  <testcase name="wordcount::tests::counts_nothing" classname="wordcount" time="0.000"/>
  <testcase name="wordcount::tests::counts_words" classname="wordcount" time="0.000"/>
  <testcase name="wordcount::tests::describes_one_word" classname="wordcount" time="0.000"/>
</testsuite>
```

It needs `rustc` with the standard library of `x86_64-unknown-linux-musl`,
`cargo`, a gcc for musl and access to `https://static.crates.io` for the
`rust.crates` jobs.

The package is a binary only, with its tests in `src/main.rs`. A library
target would also run its documentation tests, and in the repository's
`shell.nix` cargo then runs the machine's `rustdoc`, not one beside the
shell's `rustc`, which fails with `can't find crate for 'std'` for the musl
target.
