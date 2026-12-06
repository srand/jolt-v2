// Running a program on Linux outside any sandbox while recording the paths
// it and the processes it starts use (DIST-005 rule 2): the program starts
// as this executable (RecordExecMain), which installs the seccomp filter of
// the sandbox, with the calls that list a directory (seccomp::RecordProgram),
// and a listener, hands the listener to
// this process and becomes the program; a seccomp::Recorder here records
// each path call and lets it go ahead unchanged.
#pragma once

#include "sandbox/seccomp.hpp"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace jolt::sandbox {

struct RecordedRun {
    // Its stdout if it exited with 0, as ident::Output gives it.
    std::optional<std::string> out;
    std::string err;     // what it printed to stderr
    std::string failed;  // its stdout if it didn't exit with 0
    int status = -1;     // its wait status; -1 if it couldn't be started
    // Whether every path call of it and its processes was recorded; if
    // not, why not (it still ran, unrecorded).
    bool recorded = false;
    std::string why;
};

// Runs prog (an absolute path) with args in dir, with env as its whole
// environment and stdin /dev/null; record is called for each path argument
// of each path call while the call waits, on another fiber than the
// caller's, never after RunRecording returns.
RecordedRun RunRecording(const std::string& prog, const std::vector<std::string>& args, const std::string& dir,
                         const std::vector<std::pair<std::string, std::string>>& env,
                         std::function<void(const seccomp::PathUse&)> record);

// The program's first process, started as this executable with the
// argument RecordExecArg (InitMain): its exit code, or nothing if argv
// isn't that.
std::optional<int> RecordExecMain(int argc, char** argv);

}  // namespace jolt::sandbox
