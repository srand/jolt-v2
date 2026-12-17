// What of a command's output may leave the executor while the command runs:
// its secrets masked (SANDBOX-007) and an msvc compile's /showIncludes lines
// dropped (CXX-004 rule 12) and a cxx.tidy job's clang-tidy summary
// lines dropped (CXX-010 rule 6), text emitted as soon as it can't change
// (ENGINE-006 rule 29).
//
// Both streams go through one buffer, in the order they are written, so that
// what is held back on one stream never moves the other's text ahead of it:
// JoinOutput(Emitted()) after Close() is Redact of all the text written,
// interleaved as written, with the /showIncludes lines removed. Each emitted
// byte keeps its stream; a "****" that replaces an occurrence spanning a
// stream switch is on the stream of the occurrence's first byte.
#pragma once

#include "sandbox/sandbox.hpp"

#include <gopp/sync.hpp>

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace jolt::engine {

class OutputFilter {
public:
    // Called with text that is final, in order, under the filter's lock: it
    // must not block or call back into the filter.
    using Emit = std::function<void(std::string_view text, bool to_stderr)>;

    // secrets: values masked as "****" (as Redact does); msvc_compile: drop
    // /showIncludes lines and keep their headers.
    // tidy_job: drop clang-tidy's summary lines, and emit everything as
    // stderr (CXX-010 rule 6).
    // include_note: the prefix of those lines, as Ninja's msvc_deps_prefix
    // sets it (NINJA-001 rule 9).
    OutputFilter(std::vector<std::string> secrets, bool msvc_compile, Emit emit, bool tidy_job = false,
                 std::string include_note = "Note: including file:");

    // Thread-safe.
    void Write(std::string_view data, bool to_stderr);
    // Emits everything held back.
    void Close();
    // All emitted text, each part on its stream, in order.
    std::vector<sandbox::OutputPart> Emitted() const;
    // The headers of the dropped /showIncludes lines, as cxx::TakeShowIncludes returns them.
    std::vector<std::string> ShownIncludes() const;

private:
    void drain(bool final);

    std::vector<std::string> secrets_;
    bool msvc_;
    bool tidy_ = false;
    std::string note_;
    Emit emit_;
    mutable gopp::sync::Mutex mu_;
    std::string pending_;  // written, not yet emitted
    std::string tags_;     // per byte of pending_: '1' written to stderr, '0' to stdout
    std::vector<sandbox::OutputPart> emitted_;
    std::vector<std::string> includes_;
    bool closed_ = false;
};

}  // namespace jolt::engine
