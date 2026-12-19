// The files and directories a build reads (ENGINE-017 rule 2), recorded
// while jolt monitor's build runs, so that it can watch them afterwards:
// every file whose content goes into a fingerprint (IDENT-001, IDENT-002),
// with the headers of a C or C++ compile's include record, every recipe,
// rules file and jolt.workspace the evaluation parses, every file it reads,
// every directory it lists for a glob or a directory input, and every rules
// directory it reads rules and classes files from; and the directories the
// workspaces' exclude lists exclude, which are never watched.
//
// One log per process at a time, set by jolt monitor around each build;
// recording does nothing while none is set, as in jolt build. Paths are
// recorded as read, absolute or relative to the current directory; jolt
// monitor keeps those of the workspace.
#pragma once

#include <gopp/sync.hpp>

#include <set>
#include <string>
#include <string_view>

namespace jolt::files {

class InputLog {
public:
    void File(std::string_view p);
    void Dir(std::string_view p);
    void Excluded(std::string_view p);
    // What was recorded: absolute, cleaned, /-separated paths.
    std::set<std::string> Files() const;
    std::set<std::string> Dirs() const;
    std::set<std::string> Excluded() const;

private:
    mutable gopp::sync::Mutex mu_;
    std::set<std::string> files_, dirs_, excluded_;
};

// Makes log the process's log until it is set to null.
void SetInputLog(InputLog* log);
// Records a file read, or a directory listed, in the process's log, if one
// is set.
void RecordFile(std::string_view p);
void RecordDir(std::string_view p);
// Records a directory a workspace's exclude list excludes (DSL-011,
// DSL-022), whose files jolt monitor never watches (ENGINE-017 rule 2).
void RecordExcluded(std::string_view p);

}  // namespace jolt::files
