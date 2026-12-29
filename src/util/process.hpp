// What the helpers of jolt that run in a job share: how this executable
// tells which of them it was started as, and the exit code of a program one
// ran for the job.
#pragma once

#include "files/paths.hpp"

#include <gopp/syscall.hpp>

#include <cctype>
#include <string>
#include <string_view>

namespace jolt::util {

// Whether argv0, what this program was started as, is the program name: its
// file name, without .exe and whatever its case on Windows.
inline bool StartedAs(const char* argv0, std::string_view name) {
    std::string base = paths::Base(argv0).str();
#if defined(_WIN32)
    for (char& c : base) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (base.ends_with(".exe")) base.resize(base.size() - 4);
#endif
    return base == name;
}

// The file name of the program name on this machine: name.exe on Windows.
inline std::string ProgramFile(std::string_view name) {
#if defined(_WIN32)
    return std::string(name) + ".exe";
#else
    return std::string(name);
#endif
}

// The exit code a shell gives for a wait status: the program's own, 128 and
// the signal's number for one a signal ended, and 127 (status is -1) for one
// that couldn't be started.
inline int ExitCode(int status) {
    if (status == -1) return 127;
    const gopp::syscall::WaitStatus ws(static_cast<gopp::uint32>(status));
    if (ws.Exited()) return ws.ExitStatus();
    return 128 + (ws.Signaled() ? static_cast<int>(ws.Signal().value) : 0);
}

}  // namespace jolt::util
