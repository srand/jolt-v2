// The parts of the sandbox that are the same on every platform (ADR-0008):
// the text of a job's violations and the cancellation of a running command.
#include "sandbox/sandbox.hpp"

#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace jolt::sandbox {

std::string ViolationsText(const std::vector<Violation>& violations) {
    std::string out;
    for (const auto& v : violations) {
        out += out.empty() ? "the sandbox forbids what it tried: " : ", ";
        if (v.access == "connect") out += "connect to " + v.target;
        else if (v.access == "lookup") out += "look up " + v.target;
        else out += v.access + " " + v.target;
    }
    return out;
}

void Cancel::Stop() {
    std::function<void()> kill;
    {
        std::lock_guard lock(mu_);
        stopped_ = true;
        kill = kill_;
    }
    if (kill) kill();
}

bool Cancel::Stopped() const {
    std::lock_guard lock(mu_);
    return stopped_;
}

void Cancel::Attach(std::function<void()> kill) {
    bool now = false;
    {
        std::lock_guard lock(mu_);
        kill_ = kill;
        now = stopped_;
    }
    if (now) kill();
}

void Cancel::Detach() {
    std::lock_guard lock(mu_);
    kill_ = nullptr;
}

}  // namespace jolt::sandbox
