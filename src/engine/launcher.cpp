#include "engine/launcher.hpp"

#if defined(_WIN32)
#include "files/paths.hpp"
#include "util/errors.hpp"
#include "util/process.hpp"

#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/sys/windows.hpp>
#include <gopp/time.hpp>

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
namespace windows = gopp::windows;

// Waits until Jolt has given the process its device map, and lets it run.
// What kept it from that, or nothing.
std::optional<std::string> resume(int pid, const std::string& started) {
    const std::string file = paths::Join(started, std::to_string(pid)).str();
    const auto begin = gopp::time::Now();
    while (os::Stat(file).second) {
        if (gopp::time::Since(begin) > 60 * gopp::time::Second) return "the sandbox didn't prepare it";
        gopp::time::Sleep(gopp::time::Millisecond);
    }
    constexpr gopp::uint32 suspendResume = 0x0800;  // PROCESS_SUSPEND_RESUME
    auto [p, err] = windows::OpenProcess(suspendResume, false, static_cast<gopp::uint32>(pid));
    if (err) return util::ErrnoText(err);
    err = windows::NtResumeProcess(p);
    (void)windows::CloseHandle(p);
    if (err) return util::ErrnoText(err);
    return std::nullopt;
}

int launch(const std::string& program, int argc, char** argv) {
    auto fail = [&](const std::string& why) {
        (void)os::Stderr.WriteString(std::format("jolt: can't start {}: {}\n", program, why));
        return 127;
    };
    if (const std::string lib = os::Getenv(LaunchLibVariable).str(); !lib.empty()) (void)os::Setenv("LIB", lib);
    std::vector<gopp::string> args(argv + 1, argv + argc);
    auto cmd = os::exec::Command(program, std::span<const gopp::string>(args));
    cmd->Stdin = gopp::ptr<os::File>(&os::Stdin);
    cmd->Stdout = gopp::ptr<os::File>(&os::Stdout);
    cmd->Stderr = gopp::ptr<os::File>(&os::Stderr);
    const std::string started = os::Getenv(LaunchStartedVariable).str();
    if (!started.empty()) {
        gopp::syscall::SysProcAttr attr;
        attr.CreationFlags = windows::CREATE_SUSPENDED_;
        cmd->SysProcAttr = attr;
    }
    if (auto err = cmd->Start()) return fail(util::ErrnoText(err));
    if (!started.empty()) {
        if (auto why = resume(static_cast<int>(cmd->Process->Pid), started)) {
            (void)cmd->Process->Kill();
            (void)cmd->Wait();
            return fail(*why);
        }
    }
    (void)cmd->Wait();
    return cmd->ProcessState ? cmd->ProcessState->ExitCode() : 1;
}

}  // namespace

std::optional<int> LauncherMain(int argc, char** argv) {
    if (argc < 1) return std::nullopt;
    for (std::string_view name : {"ninja", "link"}) {
        if (!util::StartedAs(argv[0], name)) continue;
        std::string variable = LaunchVariable;
        for (char c : name) variable += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (const std::string program = os::Getenv(variable).str(); !program.empty()) return launch(program, argc, argv);
    }
    return std::nullopt;
}

#else

std::optional<int> LauncherMain(int, char**) { return std::nullopt; }

#endif

}  // namespace jolt::engine
