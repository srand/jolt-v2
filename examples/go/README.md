# go: a Go program and its tests

The configuration names two toolchains, `["gcc", "go"]` (DSL-005): the
builtin `go` is the `go` on `PATH`. The Go module is in `greeter/`, with
its `go.mod` and its `go.sum`, which pins one module,
`github.com/google/go-cmp`, that the tests use.

- `greeter` builds the main package `./cmd/greeter` with
  `rule.go.executable` (GO-001). `go.module = "greeter"` names the module's
  directory; `ldflags` passes `-X main.version=1.0`. Its `go.modules` job
  fetches the modules `go.sum` lists from the module proxy and checks
  their hashes (GO-003); its `go.build` job runs `go build` in the sandbox,
  without network.
- `greeter.test` runs `go test ./...` with `rule.go.test` (GO-002) and
  converts the output into a JUnit report. Its params `run` (`go test
  -run`) and `parallel` (one job per package) are bound in the request.

```sh
cd examples/go
jolt build                                              # builds default: greeter and greeter.test
.jolt/out/linux-amd64/greeter/bin/greeter ada bob       # Hello, Ada! / Hello, Bob! / greeter 1.0
jolt build greeter.test:run=TestAll                     # only the test TestAll
```

```text
$ jolt build
succeeded greeter.test:run=,parallel=false@linux-amd64 go.modules greeter (0.4 s)
succeeded greeter@linux-amd64 go.modules greeter (0.4 s)
succeeded greeter@linux-amd64 go.build greeter (12 s)
succeeded greeter.test:run=,parallel=false@linux-amd64 go.test ./... (22 s)
?   	example.com/greeter/cmd/greeter	[no test files]
=== RUN   TestHello
--- PASS: TestHello (0.00s)
=== RUN   TestHelloEmpty
--- PASS: TestHelloEmpty (0.00s)
=== RUN   TestAll
--- PASS: TestAll (0.00s)
PASS
ok  	example.com/greeter/greet	0.003s
succeeded greeter.test:run=,parallel=false@linux-amd64 go.report greeter.test.xml (0.3 s)
build succeeded in 23 s
$ .jolt/out/linux-amd64/greeter/bin/greeter ada bob
Hello, Ada!
Hello, Bob!
greeter 1.0
```

`.jolt/out/linux-amd64/` holds `greeter/bin/greeter`, the module cache of
each task in its `modules` artifact (`modules/modcache/`; the rules also
provide it as the result `cache`), and the report
`greeter.test/report/greeter.test.xml`:

```xml
<testsuite name="example.com/greeter/greet" tests="3" failures="0" disabled="0" skipped="0" errors="0" time="0.003">
  <testcase name="TestHello" classname="example.com/greeter/greet" time="0.000"/>
  <testcase name="TestHelloEmpty" classname="example.com/greeter/greet" time="0.000"/>
  <testcase name="TestAll" classname="example.com/greeter/greet" time="0.000"/>
</testsuite>
```

`go build` and `go test` start with an empty `GOCACHE` in each job, so the
first build of each takes a while; their results are cached by Jolt, by
the files that `go list -deps` says the packages read.

It needs `go` on `PATH` (the repository's `shell.nix` provides it) and
access to `https://proxy.golang.org` (or the first `https://` entry of
`GOPROXY`) for the `go.modules` jobs.
