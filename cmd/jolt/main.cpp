// The jolt client.
#include "cli/main.hpp"

#include <gopp/os.hpp>

#include <filesystem>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    return jolt::cli::Main(std::move(args), std::filesystem::current_path(), gopp::os::Stdout, gopp::os::Stderr);
}
