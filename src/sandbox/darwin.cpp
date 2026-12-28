// The macOS sandbox (ADR-0008, "macOS (partial)"; docs/macos-port.md,
// milestone 2): not implemented yet. A job never runs without a sandbox
// (SANDBOX-001 rule 1), so Unavailable says so and Run fails every job with
// it, before its command starts. Linux's builds compile this file to
// nothing.
#if defined(__APPLE__)

#include "sandbox/sandbox.hpp"

namespace jolt::sandbox {

std::vector<std::string> NetworkFiles() { return {}; }

std::optional<int> InitMain(int, char**) { return std::nullopt; }

// Image ids are Linux's user namespaces' (ADR-0022).
std::variant<ImageIds, std::string> MachineImageIds() { return std::string("subordinate ids are Linux's"); }
std::optional<std::string> RunWithImageIds(const std::vector<std::string>&, const ImageIds&) { return "subordinate ids are Linux's"; }
std::optional<std::string> RemoveWithImageIds(const std::string&, const ImageIds&) { return "subordinate ids are Linux's"; }

// The probe's steps are Linux's namespaces; macOS's is Unavailable's.
ProbeResult Probe() { return ProbeResult{ProbeResult::Step::None, 0}; }
HostFacts ReadHostFacts() { return HostFacts{}; }
std::optional<std::string> Diagnose(const ProbeResult&, const HostFacts&) { return Unavailable(); }

std::optional<std::string> Unavailable() {
    return "the macOS sandbox isn't implemented yet (Seatbelt, ADR-0008; docs/macos-port.md), and a job never runs without one";
}

Result Run(const Spec&) {
    Result res;
    res.error = Unavailable();
    return res;
}

}  // namespace jolt::sandbox

#endif  // __APPLE__
