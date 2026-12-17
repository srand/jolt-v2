// What of a command's output may leave the executor while the command runs:
// its secrets masked (SANDBOX-007) and an msvc compile's /showIncludes lines
// dropped (CXX-004 rule 12), text emitted as soon as it can't change
// (ENGINE-006 rule 29).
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
    using Emit = std::function<void(std::string_view text, bool stderr)>;

    // secrets: values masked as "****" (as Redact does); msvc_compile: drop
    // /showIncludes lines and keep their headers.
    OutputFilter(std::vector<std::string> secrets, bool msvc_compile, Emit emit);

    // Thread-safe.
    void Write(std::string_view data, bool stderr);
    // Emits everything held back.
    void Close();
    // All emitted text, each part on its stream, in order.
    std::vector<sandbox::OutputPart> Emitted() const;
    // The headers of the dropped /showIncludes lines, as cxx::TakeShowIncludes returns them.
    std::vector<std::string> ShownIncludes() const;

private:
    void drain(std::string& pending, bool stderr, bool final);

    std::vector<std::string> secrets_;
    bool msvc_;
    Emit emit_;
    mutable gopp::sync::Mutex mu_;
    std::string pending_[2];  // per stream: stdout, stderr
    std::vector<sandbox::OutputPart> emitted_;
    std::vector<std::string> includes_;
    bool closed_ = false;
};

}  // namespace jolt::engine
