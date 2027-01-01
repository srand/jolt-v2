// The parts of the sandbox that are the same on every platform (ADR-0008):
// the text of a job's violations and the cancellation of a running command.
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <functional>
#include <optional>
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

std::vector<std::pair<std::string, std::string>> JobEnvironmentOf(bool windows, const std::string& path, const std::string& home,
                                                                  const std::string& tmp, const std::string& system_root) {
    std::vector<std::pair<std::string, std::string>> env = {{"PATH", path},
                                                            {windows ? "USERPROFILE" : "HOME", home},
                                                            {"TMPDIR", tmp},
                                                            {"TEMP", tmp},
                                                            {"TMP", tmp},
                                                            {"LANG", "C.UTF-8"},
                                                            {"TZ", "UTC"},
                                                            // Python can't write bytecode next to its read-only modules,
                                                            // and trying is a violation (SANDBOX-001 rules 6, 9).
                                                            {"PYTHONDONTWRITEBYTECODE", "1"}};
    if (windows) {
        env.emplace_back("SystemRoot", system_root);
    } else {
        env.emplace_back("USER", "jolt");
        env.emplace_back("LOGNAME", "jolt");
    }
    return env;
}

std::vector<std::pair<std::string, std::string>> JobEnvironment(const std::string& path, const std::string& home, const std::string& tmp) {
#if defined(_WIN32)
    // Windows's own directory, which its DLLs and programs need.
    auto [root, set] = gopp::os::LookupEnv("SystemRoot");
    return JobEnvironmentOf(true, path, home, tmp, set ? root.str() : std::string("C:\\Windows"));
#else
    return JobEnvironmentOf(false, path, home, tmp, "");
#endif
}

#if !defined(__APPLE__)
std::optional<std::string> AuditUnavailable() { return std::nullopt; }

int UnreadAudits() { return 0; }
#endif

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
