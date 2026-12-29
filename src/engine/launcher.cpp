#include "engine/launcher.hpp"

#if defined(_WIN32)
#include "sandbox/windows_plan.hpp"
#include "util/errors.hpp"
#include "util/process.hpp"

#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/sys/windows.hpp>
#include <gopp/syscall.hpp>

#include <cctype>
#include <format>
#include <span>
#include <string_view>
#include <vector>
#endif

namespace jolt::engine {

#if defined(_WIN32)

namespace {

namespace os = gopp::os;

int launch(const std::string& name, const std::string& program, int argc, char** argv) {
    auto fail = [&](const std::string& why) {
        (void)os::Stderr.WriteString(std::format("jolt: can't start {}: {}\n", program, why));
        return 127;
    };
    if (const std::string lib = os::Getenv(LaunchLibVariable).str(); name == "link" && !lib.empty()) (void)os::Setenv("LIB", lib);
    std::vector<gopp::string> args(argv + 1, argv + argc);
    auto cmd = os::exec::Command(program, std::span<const gopp::string>(args));
    if (name == "cmd") {
        cmd->SysProcAttr.emplace();
        cmd->SysProcAttr->CmdLine = gopp::string(sandbox::win::CmdLine(gopp::windows::GetCommandLine().str(), [](const std::string& p) { return !os::Stat(p).second; }));
    }
    cmd->Stdin = gopp::ptr<os::File>(&os::Stdin);
    cmd->Stdout = gopp::ptr<os::File>(&os::Stdout);
    cmd->Stderr = gopp::ptr<os::File>(&os::Stderr);
    if (auto err = cmd->Start()) return fail(util::ErrnoText(err));
    (void)cmd->Wait();
    return cmd->ProcessState ? cmd->ProcessState->ExitCode() : 1;
}

}  // namespace

std::optional<int> LauncherMain(int argc, char** argv) {
    if (argc < 1) return std::nullopt;
    for (std::string_view name : {"link", "cmd"}) {
        if (!util::StartedAs(argv[0], name)) continue;
        std::string variable = LaunchVariable;
        for (char c : name) variable += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (const std::string program = os::Getenv(variable).str(); !program.empty()) return launch(std::string(name), program, argc, argv);
    }
    return std::nullopt;
}

#else

std::optional<int> LauncherMain(int, char**) { return std::nullopt; }

#endif

}  // namespace jolt::engine
