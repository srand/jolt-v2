# Live job output, --mute and running lines Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Show running jobs' output live in a scrolling window on a terminal, print a "running <job> (<time>)" line for a silent job when stdout isn't a terminal, and add `-m`/`--mute`, for local and remote jobs (ENGINE-006 rules 7, 29, 30, 31; DSL-026 rules 2, 6).

**Architecture:** A command's stdout and stderr are handed over as they are written (sandbox → executor), through a filter that masks secrets and drops msvc `/showIncludes` lines before anything leaves the executor; the job's stored and printed output is exactly what the filter emitted, as one string, as today. Workers forward the filter's chunks live as `AttemptOutput` (batched), the scheduler forwards them as `JobOutput`, and the client hands them to the session through a callback. The session feeds an `OutputWindow` (lines for the terminal region) and a `SilentJobs` tracker (rule 30 lines); the CLI draws the window above the transfer and status lines unless `--mute`.

**Tech Stack:** C++26 on go++ (`gopp::os::exec`, `gopp::sync`, `gopp::go`, channels), googletest, the test helper program (`tests/sandbox/helper.hpp`).

**Builds on:** ENGINE-006 rule 28 (master f2023f1), see Global Constraints.

**Spec:** `requirements/features/engine/ENGINE-006.json` (+ `.feature`, S41–S49), `requirements/features/dsl/DSL-026.json` (+ `.feature`, S06–S08), design note `docs/superpowers/specs/2026-12-12-live-job-output-design.md`.

## Global Constraints

- ADR-0021: no `<thread>`, `<fstream>`, `std::mutex`, libc/POSIX calls in `src/`, `tests/`, `cmd/`; use go++ (`gopp::sync::Mutex`, fibers). `python3 scripts/check_gopp_only.py` must pass; never add a file to its allowlist.
- Warnings are errors: `-Wall -Wextra -pedantic -Werror`.
- Window: at most 10 lines, or half the terminal's height if less; each line `<job name>: <text>`; text after the line's last `\r`, escape codes and other control characters removed, tabs → one space, cut to the terminal's width (Live already cuts to width − 1). Lines without a visible character aren't shown. Never written to jolt.log or job logs. Removed when the build ends.
- Running line: `running <job> (<time>)`, `<time>` = `TotalTimeText` (rule 12), on stdout, only when stdout isn't a terminal, not in jolt.log, for a job silent for the interval since it became running / last wrote / last such line. Interval: `running_interval` in client.conf, default 60 s, `0 s` off.
- `--mute`/`-m`: no window, a succeeded job's line has no output after it (local and remote); failed jobs' output, jolt.log, job log files, stored output, running lines unchanged.
- Remote output: the concatenation of an attempt's `AttemptOutput` data stays byte-identical to what the client prints and logs today for that job (`RemoteResult::output`). No change to `contracts/scheduler.proto` (fields `JobOutput.stderr = 4`, `AttemptOutput.stderr = 3` already exist).
- ENGINE-006 rule 28 (stderr on the client's stderr, red) is merged (master f2023f1, merged into this branch as eae968b). Build on it rather than beside it: Task 1 (the sandbox's separate streams: keep its interface if it has one, and add only the live callback), Task 4 (the stderr flag in the worker, scheduler and client: likely done; keep only the live streaming and batching), Task 6 (the printing of a finished job's output by stream: `JobLine` must carry the output as rule 28's parts, and --mute drops those parts for a succeeded job). The window shows both streams alike, without color (rule 29).
- Tests are named after the scenario: `TEST(ENGINE006, S44_...)`, `TEST_F(Fixture, ENGINE006_S41_...)`, `TEST(DSL026, S06_...)`.
- Build and test with the main checkout's new Jolt, inside a memory-capped scope under the shared lock, at most `-j 6`:
  `flock /home/rbrt/git/jopp/.git/jolt-build.lock systemd-run --user --scope -q -p MemoryMax=10G -p MemorySwapMax=0 nix-shell --run "/home/rbrt/git/jopp/artifacts/jolt/bin/jolt build -j 6 \"jolt.verify:filter='<filter>'\""`
  (written below as `VERIFY '<filter>'`). The JUnit report is in `.jolt/out/linux-amd64-gcc/jolt.verify+filter=.../report/jolt.tests.xml`.

## Review Focus

1. **A secret split across two writes.** A job prints `tok` then, later, `en123` where `token123` is a secret: the window, the worker's stream and the final output must show `****`, never `tok`. → Task 2 test `ENGINE006_ASecretSplitAcrossWritesIsNeverEmitted`.
2. **A job that writes a huge line without a newline** (a progress bar redrawn with `\r` for minutes): the window must keep showing the latest state without unbounded memory in the window. → Task 5 test `ENGINE006_AnOpenLineKeepsOnlyWhatFollowsItsLastCarriageReturn`.
3. **A remote attempt that is retried** (worker lost, job returned to ready): window lines of the dead attempt may stay, but the final output printed under the job's line is only the finishing attempt's. → Task 4 test `ENGINE006_ARetriedAttemptsOutputIsntInTheFinalOutput`.
4. **Output arriving after the job's line was printed** (a late `JobOutput` event, or a filter flush after finish) must not reopen the job's window line or produce a running line. → Task 6 test `ENGINE006_OutputAfterAJobFinishedIsIgnored`.
5. **A very chatty build on a cluster** (thousands of lines per second): the worker batches, so the scheduler gets at most ~10 output events per second per attempt. → Task 4 test `ENGINE006_AWorkerBatchesOutputEvents`.

---

### Task 1: The sandbox hands a command's output over as it is written

**Files:**
- Modify: `src/sandbox/sandbox.hpp` (struct `Spec`), `src/sandbox/linux.cpp:~1640-1690`
- Modify: `tests/sandbox/helper.hpp`, `tests/sandbox/helper.cpp` (new helper command)
- Test: `tests/sandbox/sandbox_test.cpp`

**Interfaces:**
- Consumes (rule 28, on master): `sandbox::OutputPart{data, to_stderr}`, `AppendOutput`, `JoinOutput`, `Result::parts`, and `PartsWriter` in `linux.cpp`, which already reads stdout and stderr apart but hands them over only when the command ends.
- Produces: `sandbox::Spec::on_output` — `std::function<void(std::string_view data, bool to_stderr)>`; called from `PartsWriter::Write` under its mutex (so in the order read, one call at a time), as well as appending to the parts; `Result::parts`/`output` unchanged.
- Produces: helper command `drip <ms> <text>...`: writes each text and a newline, flushing, waiting `<ms>` before each next one; a text that starts with `err:` goes, without that prefix, to stderr; a text that starts with `nonl:` is written without a newline.

- [ ] **Step 1: Add `drip` to the helper and document it in `helper.hpp`'s command list.**

- [ ] **Step 2: Write the failing test**

```cpp
TEST(Sandbox, ENGINE006_ACommandsOutputIsHandedOverAsItIsWritten) {
    // drip 300 one err:two three: three parts, 300 ms apart.
    std::vector<std::tuple<std::string, bool, std::chrono::steady_clock::time_point>> parts;
    gopp::sync::Mutex mu;
    sandbox::Spec spec = /* the file's usual spec */;
    spec.argv = jolt::testing::Helper({"drip", "300", "one", "err:two", "three"});
    spec.on_output = [&](std::string_view d, bool err) { std::lock_guard g(mu); parts.emplace_back(std::string(d), err, std::chrono::steady_clock::now()); };
    auto start = std::chrono::steady_clock::now();
    sandbox::Result r = sandbox::Run(spec);
    ASSERT_EQ(r.exit_code, 0);
    std::string joined; for (auto& [d, e, t] : parts) joined += d;
    EXPECT_EQ(joined, "one\ntwo\nthree\n");
    EXPECT_EQ(r.output, "one\ntwo\nthree\n");
    // "one" arrived before the command ended, on stdout; "two" on stderr.
    EXPECT_LT(std::get<2>(parts.front()) - start, std::chrono::milliseconds(500));
    EXPECT_FALSE(std::get<1>(parts.front()));
    EXPECT_TRUE(std::ranges::any_of(parts, [](auto& p) { return std::get<0>(p) == "two\n" && std::get<1>(p); }));
}
```

- [ ] **Step 3: Run it: `VERIFY 'Sandbox.ENGINE006*'`** — expected FAIL (`on_output` isn't a member).

- [ ] **Step 4: Implement.** Pass `spec.on_output` into `PartsWriter::Shared` and call it from `Write`.

- [ ] **Step 5: Run `VERIFY 'Sandbox.*:SANDBOX*'`** — expected PASS.

- [ ] **Step 6: Commit** — `git commit -m "sandbox: a command's stdout and stderr are handed over as written (ENGINE-006 rule 29)"`

---

### Task 2: OutputFilter — what of a command's output may leave the executor

**Files:**
- Create: `src/engine/output_filter.hpp`, `src/engine/output_filter.cpp`
- Modify: build lists that name the engine sources (`build.jolt`, `jolt.build`) if they list files explicitly
- Test: `tests/engine/output_filter_test.cpp` (add to the test program's sources the same way)

**Interfaces:**
- Produces:
  ```cpp
  namespace jolt::engine {
  class OutputFilter {
  public:
      using Emit = std::function<void(std::string_view text, bool stderr)>;
      // secrets: values masked as "****" (SANDBOX-007, as Redact does);
      // msvc_compile: drop /showIncludes lines (CXX-004 rule 12) and keep their headers.
      OutputFilter(std::vector<std::string> secrets, bool msvc_compile, Emit emit);
      void Write(std::string_view data, bool stderr);  // thread-safe
      void Close();                                    // emits everything held back
      std::vector<sandbox::OutputPart> Emitted() const; // all emitted text, each part on its stream, in order
      std::vector<std::string> ShownIncludes() const;  // as cxx::TakeShowIncludes returns them
  };
  }
  ```
- Consumes: `Redact` and `cxx::TakeShowIncludes` semantics from `src/engine/execute.cpp` / `src/cxx/`.

Per stream, text is emitted as soon as it can't change: complete lines at once (masked; for msvc, `/showIncludes` lines dropped); of an unterminated line, the part up to where a suffix could still be the start of a secret (or, for msvc, of a `/showIncludes` prefix), and the rest once more text or `Close` decides it. Guarantee: `JoinOutput(Emitted())` after `Close()` == `Redact(all output)` with the msvc lines removed, and `Emitted()`'s parts are what `Executor::Run` passes to its job-lines callback today (rule 28), i.e. nothing it stores or prints changes.

- [ ] **Step 1: Write the failing tests**

```cpp
TEST(OutputFilter, ENGINE006_CompleteLinesAreEmittedAtOnce) // Write("a\nb") → emits "a\n" before Close, "b" after or as the partial
TEST(OutputFilter, ENGINE006_ASecretSplitAcrossWritesIsNeverEmitted) {
    std::string seen;
    OutputFilter f({"token123"}, false, [&](std::string_view t, bool) { seen += t; });
    f.Write("x tok", false);
    EXPECT_EQ(seen.find("tok"), std::string::npos);   // held back: could start the secret
    f.Write("en123 y\n", false);
    f.Close();
    EXPECT_EQ(seen, "x **** y\n");
    EXPECT_EQ(sandbox::JoinOutput(f.Emitted()), "x **** y\n");
}
TEST(OutputFilter, ENGINE006_AnUnfinishedLineThatCantStartASecretIsEmitted) // Write("55%") with secret "zz" → "55%" emitted before Close
TEST(OutputFilter, ENGINE006_EachPartKeepsItsStream) // stdout "o\n", stderr "e\n" → emits ("o\n",false), ("e\n",true)
TEST(OutputFilter, CXX004_ShowIncludesLinesAreDroppedAndTheirHeadersKept) // msvc: "Note: including file: C:\\a.h\nmain.c\n" → JoinOutput(Emitted()) "main.c\n", ShownIncludes {"C:\\a.h"}
```

- [ ] **Step 2: Run `VERIFY 'OutputFilter.*'`** — expected FAIL (no such header).
- [ ] **Step 3: Implement `OutputFilter`** (per-stream pending buffer; a `gopp::sync::Mutex`).
- [ ] **Step 4: Run `VERIFY 'OutputFilter.*'`** — expected PASS.
- [ ] **Step 5: Commit** — `"engine: OutputFilter masks secrets and msvc /showIncludes in output as it is written (ENGINE-006 rule 29, SANDBOX-007, CXX-004)"`

---

### Task 3: The executor hands a job's filtered output over while it runs

**Files:**
- Modify: `src/engine/execute.hpp` (`RunRequest`), `src/engine/execute.cpp:~3860-3875` and `~6460-6520` (the two places a job's command runs through `sandbox::Run` and its output is redacted)
- Test: `tests/acceptance/execute_test.cpp`

**Interfaces:**
- Consumes: `sandbox::Spec::on_output` (Task 1), `OutputFilter` (Task 2).
- Produces: `RunRequest::output` — `std::function<void(std::string_view text, bool stderr)>`: called with what the job's command wrote, as `OutputFilter` emits it, while it runs; never with `/jolt/ws` replaced (the client does that). The job's output parts (stored as `JoinOutput`, printed and logged through the job-lines callback as rule 28 does) are `OutputFilter::Emitted()` instead of the redacted sandbox parts; `cxx::TakeShowIncludes` is replaced by `ShownIncludes()`. Text the executor adds after the command (autotools' config.log tail on a failed configure, AUTOTOOLS-001 rule 18) is not passed to `output`.

- [ ] **Step 1: Write the failing test**

```cpp
TEST_F(ExecuteTest, ENGINE006_S41_AJobsOutputIsHandedOverWhileItRuns) {
    // A job: run = ["${host.jolttest}", "__jolt-test", "drip", "1000", "one", "two"]
    std::string live; bool beforeEnd = false; gopp::sync::Mutex mu;
    req.output = [&](std::string_view t, bool) { std::lock_guard g(mu); live += t; };
    // after ~500 ms, from another fiber: beforeEnd = (live == "one\n")
    RunResult r = exec.Run(req);
    EXPECT_TRUE(beforeEnd);
    EXPECT_EQ(live, "one\ntwo\n");
}
TEST_F(ExecuteTest, ENGINE006_TheLiveOutputIsTheStoredOutput) // a job printing a secret value: live == stored output == "****"-masked
```

- [ ] **Step 2: Run `VERIFY 'ExecuteTest.ENGINE006*'`** — expected FAIL.
- [ ] **Step 3: Implement** (one `OutputFilter` per job, across its steps; `Close()` after the last step).
- [ ] **Step 4: Run `VERIFY 'ExecuteTest.*:*SANDBOX007*:*CXX004*:*AUTOTOOLS001*:*CMAKE001*'`** — expected PASS (redaction, showIncludes and steps unchanged).
- [ ] **Step 5: Commit** — `"engine: RunRequest::output hands a job's filtered output over while it runs (ENGINE-006 rule 29)"`

---

### Task 4: Workers stream output live; the scheduler and client forward it

**Files:**
- Modify: `src/dist/worker.cpp:~995-1170`, `src/dist/scheduler.cpp:~674-684`, `src/dist/client.hpp` (`RemoteBuild::Submit`), `src/dist/client.cpp:~475-478`
- Test: `tests/acceptance/remote_test.cpp`

**Interfaces:**
- Consumes: `RunRequest::output` (Task 3).
- Consumes (rule 28, on master): workers set `AttemptOutput.stderr`, the scheduler forwards it as `JobOutput.stderr`, `RemoteResult::output` is `std::vector<sandbox::OutputPart>`; the worker's `output(parts)` sends parts in 1 MiB chunks once the job ends (`commandOutput`).
- Produces: `RemoteBuild::Submit(..., bool client_only = false, std::function<void(std::string_view data, bool to_stderr, const std::string& workspace_dir)> output = {})` — called for each `JobOutput` of the job's current attempt, in order, outside the client's lock; `workspace_dir` is the attempt's `CommandDetail.workspace_dir` (empty before RUNNING). `RemoteResult::output` unchanged.

Worker: the attempt's `req.output` appends to a pending buffer (per stream, in order); a fiber flushes it as `AttemptOutput{attempt, data, stderr}` every 100 ms, or at once when 64 KiB are pending, and the attempt flushes before `CommandSucceeded` or the failure. Text the executor adds after the command (config.log tail) and, for a hit, `artifact.output` are sent at the end as today. For a job whose command ran, the end-of-job `output(*commandOutput)` goes (it was streamed); a hit still sends its stored output at the end. The scheduler already forwards the flag.

- [ ] **Step 1: Write the failing tests**

```cpp
TEST_F(RemoteTest, ENGINE006_S42_AWorkersOutputReachesTheClientWhileTheJobRuns) // drip 2000 "step 1 of 3" "done": the Submit callback has "step 1 of 3\n" before the job finishes; the printed block after "succeeded ..." is "step 1 of 3\ndone\n" as before
TEST_F(RemoteTest, ENGINE006_StderrIsMarkedOnTheWayToTheClient) // drip 0 err:warn: the callback gets ("warn\n", true)
TEST_F(RemoteTest, ENGINE006_ARetriedAttemptsOutputIsntInTheFinalOutput) // use the fixture's way of losing a worker mid-job (as in the DIST-002 tests): final printed output is only the second attempt's
TEST(Worker, ENGINE006_AWorkerBatchesOutputEvents) // 2000 lines in 1 s through the worker's output batcher: at most 12 AttemptOutput events, data concatenated unchanged
```

For the batching test, factor the batcher into a small class in `worker.cpp`'s namespace exposed through `src/dist/worker.hpp` (`class OutputBatcher { OutputBatcher(std::function<void(std::string, bool)> send, std::chrono::milliseconds every = 100ms, std::size_t max = 64 * 1024); void Write(std::string_view, bool stderr); void Flush(); };`).

- [ ] **Step 2: Run `VERIFY 'RemoteTest.ENGINE006*:Worker.ENGINE006*'`** — expected FAIL.
- [ ] **Step 3: Implement** worker batching, scheduler flag forwarding, client callback.
- [ ] **Step 4: Run `VERIFY 'RemoteTest.*:Worker.*:*DIST001*:*DIST002*'`** — expected PASS.
- [ ] **Step 5: Commit** — `"dist: workers stream a job's output as it is written, with its stream (ENGINE-006 rules 16, 29)"`

---

### Task 5: OutputWindow — the lines the terminal's window shows

**Files:**
- Modify: `src/engine/terminal.hpp`, `src/engine/terminal.cpp`
- Test: `tests/engine/terminal_test.cpp`

**Interfaces:**
- Produces:
  ```cpp
  // The most recent lines running jobs wrote, all jobs together, in the
  // order received (ENGINE-006 rule 29). Thread-safe.
  class OutputWindow {
  public:
      static constexpr std::size_t MaxLines = 10;
      void Write(const std::string& job, std::string_view data);
      void End(const std::string& job);  // its open line stays, but later writes are ignored
      // The last `max` lines that hold a visible character, as "<job>: <text>", text cleaned.
      std::vector<std::string> Lines(std::size_t max = MaxLines) const;
  };
  // The window's height on a terminal of rows rows: min(10, rows / 2).
  std::size_t WindowHeight(std::size_t rows);
  ```

Keeps at most 64 entries; an open line (no newline yet) of a job is updated in place by that job's next writes; of an open line only the text after its last `\r` is kept.

- [ ] **Step 1: Write the failing tests** (values from ENGINE-006 S41, S43, S44)

```cpp
TEST(Terminal, ENGINE006_S41_LinesAreNamedByTheirJob) // Write("boost@linux-amd64-gcc cmake.configure build", "-- Looking for pthread.h\n") → {"boost@linux-amd64-gcc cmake.configure build: -- Looking for pthread.h"}
TEST(Terminal, ENGINE006_S43_AnOpenLineShowsWhatFollowsItsLastCarriageReturnWithoutControlCharacters) {
    OutputWindow w;
    w.Write("app@linux-amd64-gcc job out", "\x1b[1m10%\x1b[0m\r\x1b[1m55%\x1b[0m");
    EXPECT_EQ(w.Lines(), std::vector<std::string>{"app@linux-amd64-gcc job out: 55%"});
}
TEST(Terminal, ENGINE006_S44_TheWindowHoldsTheLast10LinesOfAllJobsInTheOrderTheyArrived) // a1,b1,...,a8,b8 → the last 10, "b: b8" last
TEST(Terminal, ENGINE006_TabsBecomeSpacesAndBlankLinesArentShown)
TEST(Terminal, ENGINE006_AnOpenLineKeepsOnlyWhatFollowsItsLastCarriageReturn) // 100 000 writes of "\rNN%" → one line, memory bounded (stored text < 100 bytes)
TEST(Terminal, ENGINE006_AnEndedJobsLaterWritesAreIgnored)
TEST(Terminal, ENGINE006_TheWindowIsAtMost10LinesOrHalfTheTerminal) // WindowHeight(40)==10, (12)==6, (1)==0
```

- [ ] **Step 2: Run `VERIFY 'Terminal.ENGINE006*'`** — expected FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run `VERIFY 'Terminal.*'`** — expected PASS.
- [ ] **Step 5: Commit** — `"engine: OutputWindow, the lines of ENGINE-006 rule 29's window"`

---

### Task 6: The session feeds the window and applies --mute

**Files:**
- Modify: `src/engine/session.hpp` (`BuildStatus`, `SessionOptions`), `src/engine/session.cpp` (`status()`, the job setup at `~5021`, `runRemote` at `~2453` and its `line(...)` at `~2500`, `emitJobLine`), `src/engine/execute.hpp`/`.cpp` (`SetJobLines` callback type, `jobLine` lambda, `report` call at `~2717`)
- Test: `tests/acceptance/build_test.cpp` (or a new `tests/acceptance/output_test.cpp`, fixture modelled on `InterruptTest`: real jobs, `o.print`, `o.status`, `o.log_dir` as the existing ENGINE006 tests set it), `tests/acceptance/remote_test.cpp`

**Interfaces:**
- Consumes: `RunRequest::output` (3), `Submit(..., output)` (4), `OutputWindow` (5).
- Produces:
  - `BuildStatus::window` — `std::vector<std::string>`: `OutputWindow::Lines()` (up to 10); empty when `SessionOptions::window` is false.
  - `SessionOptions::window` (bool, default false): keep the window (the CLI sets it on a terminal without --mute).
  - `SessionOptions::mute` (bool): rule 31.
  - `Executor::JobLines` (rule 28: `(line, verbose, const std::vector<sandbox::OutputPart>& output)`) gains a 4th parameter `bool succeeded`. `emitJobLine` writes the verbose line and the output to jolt.log as now (always), and passes `print_job` the line with no parts when `opts_.mute && succeeded`. The remote path's `line("succeeded")` does the same with `res.output`.
  - The session's per-job output handler (`jobWrote(name, text, stderr)`): replaces `/jolt/ws` and the worker's workspace dir with the workspace root (rule 17) and writes to the window; ignored once the job's line was printed (`OutputWindow::End` when it finishes).

- [ ] **Step 1: Write the failing tests**

```cpp
TEST_F(OutputTest, ENGINE006_S41_ALongJobsOutputIsInTheWindowWhileItRuns) // o.window = true; job drip 1500 "-- Looking for pthread.h" "-- Looking for pthread.h - found" then sleeps 2 s: some status has window == {"<job>: -- Looking for pthread.h", "<job>: -- Looking for pthread.h - found"} while printed has no line naming the job
TEST_F(OutputTest, ENGINE006_S45_AFinishedJobsOutputIsPrintedInOnePieceAndNotInJoltLog) // printed has "succeeded app@linux-amd64-gcc job out (" followed by "one\ntwo\n"; jolt.log has no line starting "app@linux-amd64-gcc job out: "
TEST_F(OutputTest, ENGINE006_S47_WithMuteOnlyAFailedJobsOutputIsPrinted) // o.mute = true; values of S47; job log file and jolt.log hold "a.c:1:1: warning: unused"
TEST_F(OutputTest, ENGINE006_WithoutTheWindowStatusHasNoWindowLines) // o.window = false → every status.window empty
TEST_F(OutputTest, ENGINE006_OutputAfterAJobFinishedIsIgnored) // call the handler after the job's line: window unchanged
TEST_F(RemoteTest, ENGINE006_S42_AWorkersJobIsInTheWindowWhileItRuns) // window line "app@linux-amd64-gcc job out: step 1 of 3"
TEST_F(RemoteTest, ENGINE006_S48_MuteHidesASucceededRemoteJobsOutput) // o.mute: "succeeded app@linux-amd64-gcc job out (" not followed by "step 1 of 3"
```

- [ ] **Step 2: Run `VERIFY '*ENGINE006_S4*:*ENGINE006_Output*:*ENGINE006_Without*'`** — expected FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run `VERIFY '*ENGINE006*:*ENGINE003*:RemoteTest.*'`** — expected PASS.
- [ ] **Step 5: Commit** — `"engine: running jobs' output in the status's window; --mute hides succeeded jobs' output (ENGINE-006 rules 7, 29, 31)"`

---

### Task 7: Running lines for silent jobs, and running_interval in client.conf

**Files:**
- Modify: `src/engine/client_config.hpp`/`.cpp` (setting, `Settings` text), `src/engine/terminal.hpp`/`.cpp` (tracker), `src/engine/session.hpp`/`.cpp` (ticker at `~731`, `applyClientConfig` at `~1767`)
- Test: `tests/engine/client_config_test.cpp`, `tests/engine/terminal_test.cpp`, the Task 6 acceptance fixture

**Interfaces:**
- Produces:
  - `ClientConfig::running_interval` — `std::optional<std::chrono::seconds>`; `running_interval = <duration>` (DSL-014 literal: evaluate with `dsl::ValueType::Of(Kind::duration)`). Any other value: error `<client.conf>:<line>:<col>: running_interval <value as written> isn't a duration: write it as 60 s or 2 min, or 0 s to turn the lines off` (value as written = the literal's `Expr::text` plus `unit`). `Settings` lists it.
  - ```cpp
    // Jobs that have written nothing for an interval (ENGINE-006 rule 30). Thread-safe.
    class SilentJobs {
    public:
        using Clock = std::chrono::steady_clock;
        void Started(const std::string& job, Clock::time_point at);
        void Wrote(const std::string& job, Clock::time_point at);
        void Ended(const std::string& job);
        // "running <job> (<TotalTimeText(now - started)>)\n" for each job silent for
        // interval since it started, last wrote or last got a line, in the order they
        // started; each such job's mark moves to now.
        std::vector<std::string> Due(Clock::time_point now, Clock::duration interval);
    };
    ```
    (`TotalTimeText` moves to `terminal.hpp` or is declared where `SilentJobs` can use it.)
  - `SessionOptions::running_lines` (bool): print rule 30's lines (the CLI sets it when stdout isn't a terminal). `SessionOptions::running_interval` (`std::optional<std::chrono::milliseconds>`): for tests; otherwise client.conf's, else 60 s; 0 → off. The ticker runs when `status` is set or `running_lines` is; due lines go through `print` only (not jolt.log).

- [ ] **Step 1: Write the failing tests**

```cpp
TEST_F(ClientConfigTest, DSL026_S06_RunningIntervalIsADuration) // "running_interval = 2 min\n" → running_interval == 120 s
TEST_F(ClientConfigTest, DSL026_S07_RunningIntervalCanBeZero) // "running_interval = 0 s\n" → 0 s
TEST_F(ClientConfigTest, DSL026_S08_ARunningIntervalThatIsntADurationIsAnError) // "\n\nrunning_interval = 60\n" → error contains "client.conf", ":3:", "60"
TEST(Terminal, ENGINE006_S46_ASilentJobIsDueEachInterval) // started t0; Due(t0+59s,60s) empty; Due(t0+60s) {"running boost@linux-amd64-gcc cmake.configure build (1 min 0 s)\n"}; Due(t0+120s) {"... (2 min 0 s)\n"}
TEST(Terminal, ENGINE006_S49_AJobThatWritesIsNeverDue) // Wrote every 10 s for 100 s → Due always empty
TEST(Terminal, ENGINE006_AnEndedJobIsNeverDue)
TEST_F(OutputTest, ENGINE006_S46_WithoutATerminalASilentJobGetsRunningLines) // o.running_lines = true, o.running_interval = 1 s; job drip 2500 "-- Configuring done": printed has "running <job> (1.0 s)" and "(2.0 s)" lines before "succeeded <job> (", which is directly followed by "-- Configuring done"; jolt.log has no line starting "running "
TEST_F(OutputTest, ENGINE006_S49_OnlyTheSilentJobGetsRunningLines) // interval 1 s: a job writing every 200 ms for 3 s gets none; a silent 2.5 s job gets them
TEST_F(OutputTest, DSL026_S07_RunningIntervalZeroTurnsTheLinesOff) // client.conf running_interval = 0 s, o.running_lines: no "running " lines
```

- [ ] **Step 2: Run `VERIFY '*DSL026*:Terminal.ENGINE006_S4*:Terminal.ENGINE006_AnEnded*:*ENGINE006_S46*:*ENGINE006_S49*'`** — expected FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Same command** — expected PASS.
- [ ] **Step 5: Commit** — `"engine: running lines for jobs silent for running_interval, set in client.conf (ENGINE-006 rule 30, DSL-026 rules 2 and 6)"`

---

### Task 8: jolt build -m/--mute and the window on the terminal

**Files:**
- Modify: `src/cli/build.hpp` (`BuildOptions`), `src/cli/main.cpp:~262` (flag, terminal rows), `src/cli/build.cpp` (region lines, session options)
- Test: `tests/cli/main_test.cpp`, `tests/cli/live_test.cpp`

**Interfaces:**
- Consumes: `BuildStatus::window`, `SessionOptions::{window, mute, running_lines}`, `WindowHeight` (Tasks 5–7).
- Produces: `BuildOptions::mute` (`-m`, `--mute`, "show no output window, and no output of jobs that succeed"); `BuildOptions::rows` and `std::function<std::size_t()> height` (as `columns`/`width`). `cli::Build` sets `opts.window = bo.terminal && !bo.mute`, `opts.mute = bo.mute`, `opts.running_lines = !bo.terminal`, and draws `last WindowHeight(height()) of s.window` + `TransferLines` + status line.

- [ ] **Step 1: Write the failing tests**

```cpp
TEST(CLI, ENGINE006_S47_MuteIsAnOptionOfBuild) // "build -m lib" and "build --mute lib" parse to bo.mute == true
TEST(CLI, ENGINE006_TheWindowIsAboveTheTransferLinesAndTheStatusLine) // the region lines cli::Build makes from a BuildStatus with window {"a: 1","a: 2"}, one transfer, 40 rows: {"a: 1","a: 2","↓ ...","<status>"}; with 4 rows: {"a: 2","↓ ...","<status>"}
TEST(CLI, ENGINE006_S47_WithMuteTheRegionHasNoWindow)
```

To test the region lines without a terminal, factor `std::vector<std::string> RegionLines(const engine::BuildStatus&, std::size_t rows)` out of `cli::Build` into `src/cli/build.hpp`.

- [ ] **Step 2: Run `VERIFY 'CLI.ENGINE006*:Live.*'`** — expected FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Same command** — expected PASS.
- [ ] **Step 5: Manual check** in a real terminal: `jolt build` of a workspace with a cmake task (or a `drip` job): the window scrolls above the status line and is gone when the build ends; `| cat` shows no window and, for a job silent > 60 s, running lines; `-m` shows no window and no succeeded output.
- [ ] **Step 6: Commit** — `"cli: jolt build -m/--mute; the output window above the transfer and status lines (ENGINE-006 rules 29, 31)"`

---

### Task 9: Traceability, docs and the gates

**Files:**
- Modify: `requirements/verification/traceability.yaml` (ENGINE-006: add `src/engine/output_filter.cpp`, `src/sandbox/linux.cpp`, `src/dist/worker.cpp`, `src/dist/scheduler.cpp`, `src/engine/terminal.cpp`, `src/cli/main.cpp` with a comment for rules 29–31, and the new tests; DSL-026: `src/engine/client_config.cpp` and its S06–S08 tests); `docs/` pages on jolt build's options and client.conf (add `--mute` and `running_interval`); this repo's `AGENTS.md` needs no change.

- [ ] **Step 1: Update traceability and docs.**
- [ ] **Step 2: `aint check`** — expected `0 error(s)`.
- [ ] **Step 3: `python3 scripts/check_gopp_only.py`** — expected exit 0.
- [ ] **Step 4: `VERIFY '*ENGINE006*:*DSL026*:*SANDBOX*:*DIST00*:*CXX004*:*AUTOTOOLS001*:OutputFilter.*:Terminal.*:Live.*:CLI.*'`** — expected all PASS; report the counts from the JUnit report.
- [ ] **Step 5: Commit** — `"traceability: ENGINE-006 rules 29-31, DSL-026 running_interval"`

The legacy build and full suite (gates BUILD, UNIT-TESTS) run on the integration branch after merge, as AGENTS.md says.
