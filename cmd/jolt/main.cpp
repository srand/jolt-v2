// The jolt client.
#include "cli/main.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <filesystem>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    // The same executable is the sandbox's PID 1 (ADR-0008).
    if (auto code = jolt::sandbox::InitMain(argc, argv)) return *code;
    std::vector<std::string> args(argv + 1, argv + argc);
    return jolt::cli::Main(std::move(args), std::filesystem::current_path(), gopp::os::Stdout, gopp::os::Stderr);
}
