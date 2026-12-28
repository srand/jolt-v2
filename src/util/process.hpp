// The exit code of a program that a helper of jolt ran for a job.
#pragma once

#include <gopp/syscall.hpp>

namespace jolt::util {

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
