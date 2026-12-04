// The jolt client.
#include "cli/main.hpp"
#include "golang/primitives.hpp"
#include "rust/primitives.hpp"
#include "pkgconfig/pkgconfig.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <filesystem>
#include <string>
#include <vector>

#include <sys/ioctl.h>
#include <unistd.h>

namespace {

int run(int argc, char** argv) {
    // Started as pkg-config, in a job's sandbox (PKGCONFIG-001).
    if (auto code = jolt::pkgconfig::ProgramMain(argc, argv)) return *code;
    // Started as jolt-go, Jolt's Go helper, in a Go job's sandbox (GO-001).
    if (auto code = jolt::golang::ProgramMain(argc, argv)) return *code;
    // Started as jolt-rust, Jolt's Rust helper, in a Rust job's sandbox (RUST-001).
    if (auto code = jolt::rust::ProgramMain(argc, argv)) return *code;
    // The same executable is the sandbox's PID 1 (ADR-0008).
    if (auto code = jolt::sandbox::InitMain(argc, argv)) return *code;
    std::vector<std::string> args(argv + 1, argv + argc);
    // The status line needs stdout to be a terminal, and its width (ENGINE-006).
    std::size_t columns = 0;
    struct winsize ws{};
    if (::isatty(1) && ::ioctl(1, TIOCGWINSZ, &ws) == 0) columns = ws.ws_col > 0 ? ws.ws_col : 80;
    return jolt::cli::Main(std::move(args), std::filesystem::current_path(), gopp::os::Stdout, gopp::os::Stderr, columns);
}

}  // namespace

// Ends the process as a Go program's return from main does: with os::Exit,
// which flushes C stdio and doesn't destroy static objects under fibers
// that still run, such as connection fibers after a build (ENGINE-003).
int main(int argc, char** argv) { gopp::os::Exit(run(argc, argv)); }
