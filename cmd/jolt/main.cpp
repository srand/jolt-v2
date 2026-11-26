// The jolt client.
#include "cli/build.hpp"
#include "cli/fmt.hpp"

#include <gopp/fmt.hpp>
#include <gopp/os.hpp>

#include <filesystem>
#include <string>
#include <vector>

using namespace gopp;

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    if (args.empty()) {
        fmt::Println(os::Stderr, "usage: jolt build [--keep-going] [<task>...]\n       jolt fmt [--check] [<file>...]");
        return 2;
    }
    std::string cmd = args.front();
    std::span<const std::string> rest(args.data() + 1, args.size() - 1);
    if (cmd == "fmt") return jolt::cli::Fmt(rest, std::filesystem::current_path(), os::Stdout, os::Stderr);
    if (cmd == "build") return jolt::cli::Build(rest, std::filesystem::current_path(), os::Stdout, os::Stderr);
    fmt::Println(os::Stderr, "jolt: unknown command {}", cmd);
    return 2;
}
