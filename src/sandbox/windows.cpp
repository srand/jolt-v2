// The Windows sandbox (ADR-0008, "Windows (partial)"): not implemented yet
// (docs/windows-port.md, milestone 2). A job never runs without a sandbox
// (SANDBOX-001 rule 1): until AppContainer tokens and job objects are
// implemented, Unavailable names what is missing and Run fails every job
// with that error, without starting its command. Linux's builds compile
// this file to nothing.
#if defined(_WIN32)

#include "sandbox/sandbox.hpp"

#include <optional>
#include <string>
#include <vector>

namespace jolt::sandbox {

std::vector<std::string> NetworkFiles() {
    // Windows resolves names and trusts certificates through system
    // services, not files a job reads (SANDBOX-004).
    return {};
}

std::optional<int> InitMain(int, char**) { return std::nullopt; }

ProbeResult Probe() {
    // Nothing to probe yet: the sandbox's facilities aren't implemented.
    return ProbeResult{ProbeResult::Step::None, 0};
}

HostFacts ReadHostFacts() { return HostFacts{}; }

std::optional<std::string> Diagnose(const ProbeResult&, const HostFacts&) { return Unavailable(); }

std::optional<std::string> Unavailable() {
    return std::string(
        "the Windows sandbox isn't implemented yet: this Jolt has no AppContainer token and job object to run a job in "
        "(ADR-0008), and a job never runs without a sandbox");
}

Result Run(const Spec&) {
    Result res;
    res.error = *Unavailable();
    return res;
}

}  // namespace jolt::sandbox

#endif  // _WIN32
