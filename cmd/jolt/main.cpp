// The jolt client.
#include "cli/console.hpp"
#include "cli/main.hpp"
#include "coverage/helper.hpp"
#include "lint/lint.hpp"
#include "cxx/splitdebug.hpp"
#include "golang/primitives.hpp"
#include "rust/primitives.hpp"
#include "zig/primitives.hpp"
#include "dotnet/primitives.hpp"
#include "java/primitives.hpp"
#include "node/primitives.hpp"
#include "engine/launcher.hpp"
#include "pkgconfig/pkgconfig.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/fmt.hpp>
#include <gopp/os.hpp>
#include <gopp/syscall.hpp>
#include <gopp/term.hpp>

#if defined(__linux__)
#include <mimalloc.h>
#endif

#include <cstdint>
#include <string>
#include <vector>

namespace {

// mimalloc (ADR-0016) asks for transparent huge pages for the memory it
// maps (madvise): on a machine whose memory is fragmented, the kernel then
// compacts memory on the page fault of each 2 MiB page, which took a third
// of the CPU of a cached build of a large workspace. Small pages instead,
// from before the first allocation maps memory: after mimalloc's own
// initialization, whose constructor's priority is 101, which would
// otherwise tell the process to refuse huge pages, and so the programs it
// starts too, and before the static initializers of the default priority.
// (Windows's and macOS's programs keep the system's malloc: ADR-0016 is
// musl's.)
#if defined(__linux__)
[[gnu::constructor(102)]] void smallPages() { mi_option_set(mi_option_allow_thp, 0); }
#endif

// The soft limit of open files raised to the hard limit, as a Go program's
// runtime does at start: a build stages many files at once, its jobs' at
// full parallelism, past the 1024 a terminal's shell often sets (a jolt
// generate compdb at 16 CPUs failed with "No file descriptors available").
// macOS refuses more than OPEN_MAX (10240) for an unlimited hard limit.
// Only the client, worker and other commands: not the helpers and the
// sandbox's init above.
void raiseOpenFiles() {
#if !defined(_WIN32)
    gopp::syscall::Rlimit lim;
    if (gopp::syscall::Getrlimit(gopp::syscall::RLIMIT_NOFILE_, &lim) || lim.Cur >= lim.Max) return;
    const std::uint64_t cur = lim.Cur;
    lim.Cur = lim.Max;
    if (!gopp::syscall::Setrlimit(gopp::syscall::RLIMIT_NOFILE_, &lim)) return;
#if defined(__APPLE__)
    if (cur < 10240) {
        lim.Cur = 10240;
        (void)gopp::syscall::Setrlimit(gopp::syscall::RLIMIT_NOFILE_, &lim);
    }
#else
    (void)cur;
#endif
#endif
}

int run(int argc, char** argv) {
    // Started as pkg-config, in a job's sandbox (PKGCONFIG-001).
    if (auto code = jolt::pkgconfig::ProgramMain(argc, argv)) return *code;
    if (auto code = jolt::engine::LauncherMain(argc, argv)) return *code;
    // Started as jolt-go, Jolt's Go helper, in a Go job's sandbox (GO-001).
    if (auto code = jolt::golang::ProgramMain(argc, argv)) return *code;
    // Started as jolt-rust, Jolt's Rust helper, in a Rust job's sandbox (RUST-001).
    if (auto code = jolt::rust::ProgramMain(argc, argv)) return *code;
    // Started as jolt-zig, Jolt's Zig helper, in a Zig job's sandbox (ZIG-001).
    if (auto code = jolt::zig::ProgramMain(argc, argv)) return *code;
    // Started as jolt-dotnet, Jolt's .NET helper, in a .NET job's sandbox
    // (DOTNET-003).
    if (auto code = jolt::dotnet::ProgramMain(argc, argv)) return *code;
    // Started as jolt-java, Jolt's Java helper, in a Java job's sandbox (JAVA-003).
    if (auto code = jolt::java::ProgramMain(argc, argv)) return *code;
    if (auto code = jolt::node::ProgramMain(argc, argv)) return *code;
    // Started as jolt-coverage, Jolt's coverage helper, in a test job's sandbox (COVERAGE-001).
    if (auto code = jolt::coverage::ProgramMain(argc, argv)) return *code;
    // Started as jolt-lint, Jolt's lint helper, in a lint.run job's sandbox (LINT-001).
    if (auto code = jolt::lint::ProgramMain(argc, argv)) return *code;
    // Started as jolt-split-debug, Jolt's helper that splits debug information, in a link job's sandbox (CXX-015).
    if (auto code = jolt::cxx::SplitDebugMain(argc, argv)) return *code;
    // The same executable is the sandbox's PID 1 (ADR-0008).
    if (auto code = jolt::sandbox::InitMain(argc, argv)) return *code;
    raiseOpenFiles();
    std::vector<std::string> args(argv + 1, argv + argc);
    // x/term's descriptors: 1 and 2 on Linux, the console's handles on
    // Windows.
    const int stdoutFd = static_cast<int>(gopp::os::Stdout.Fd());
    const int stderrFd = static_cast<int>(gopp::os::Stderr.Fd());
    // Escape codes need a terminal; on Windows a console with virtual
    // terminal processing, which this turns on until jolt ends
    // (ENGINE-006 rules 14 and 28, docs/windows-port.md).
    jolt::cli::Terminal terminal(gopp::os::Stdout, gopp::term::IsTerminal(stdoutFd), gopp::os::Stderr, gopp::term::IsTerminal(stderrFd));
    // The status line needs stdout to be a terminal, and its width (ENGINE-006).
    std::size_t columns = 0, rows = 0;
    if (terminal.Out()) {
        auto [width, height, err] = gopp::term::GetSize(stdoutFd);
        if (!err) {
            columns = width > 0 ? static_cast<std::size_t>(width) : 80;
            rows = height > 0 ? static_cast<std::size_t>(height) : 0;
        }
    }
    auto [cwd, err] = gopp::os::Getwd();
    if (err) {
        gopp::fmt::Println(gopp::os::Stderr, "jolt: the working directory: {}", err.Error().str());
        return 2;
    }
    // Asked again before each frame of the status line, as the terminal may
    // be resized.
    auto width = [stdoutFd]() -> std::size_t {
        auto [w, h, e] = gopp::term::GetSize(stdoutFd);
        return e || w <= 0 ? 0 : static_cast<std::size_t>(w);
    };
    auto height = [stdoutFd]() -> std::size_t {
        auto [w, h, e] = gopp::term::GetSize(stdoutFd);
        return e || h <= 0 ? 0 : static_cast<std::size_t>(h);
    };
    // A job's stderr is red on a terminal (ENGINE-006 rule 28).
    const bool errTerminal = terminal.Err();
    return jolt::cli::Main(std::move(args), cwd.str(), gopp::os::Stdout, gopp::os::Stderr, columns, /*exits_after=*/true, width, errTerminal, rows, height);
}

}  // namespace

// Ends the process as a Go program's return from main does: with os::Exit,
// which flushes C stdio and doesn't destroy static objects under fibers
// that still run, such as connection fibers after a build (ENGINE-003).
int main(int argc, char** argv) { gopp::os::Exit(run(argc, argv)); }
