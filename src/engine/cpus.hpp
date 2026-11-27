// The machine's CPU limit and memory threshold (ENGINE-005), shared by every
// Jolt build and worker on the machine.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <vector>

namespace jolt::engine {

// The machine's logical CPUs that this process may use.
int LogicalCpus();

// CPUs held by one job: released when it goes out of scope. Each is a CPU
// number, which the sandbox pins the job's command to (SANDBOX-002).
class CpuGrant {
public:
    CpuGrant() = default;
    CpuGrant(std::vector<int> cpus, std::vector<int> fds) : cpus_(std::move(cpus)), fds_(std::move(fds)) {}
    CpuGrant(CpuGrant&& o) noexcept : cpus_(std::move(o.cpus_)), fds_(std::move(o.fds_)) { o.fds_.clear(); }
    CpuGrant& operator=(CpuGrant&& o) noexcept;
    CpuGrant(const CpuGrant&) = delete;
    CpuGrant& operator=(const CpuGrant&) = delete;
    ~CpuGrant();

    const std::vector<int>& Cpus() const { return cpus_; }

private:
    std::vector<int> cpus_;
    std::vector<int> fds_;
};

// The CPU limit: by default one slot per logical CPU, counted across every
// process on the machine through lock files in dir, which the kernel
// releases if a process dies.
class CpuSlots {
public:
    explicit CpuSlots(std::filesystem::path dir = DefaultDir(), std::optional<int> limit = std::nullopt);

    static std::filesystem::path DefaultDir();
    int Limit() const { return limit_; }

    // Waits until n CPUs (at most the limit) are free and takes them. A job
    // that has waited longer than starvation holds back the others until it
    // has its CPUs (ENGINE-005). Also waits while available memory is below
    // the threshold.
    CpuGrant Acquire(int n, std::chrono::seconds starvation = std::chrono::seconds(60));

private:
    std::filesystem::path dir_;
    int limit_;
};

// Whether available memory is at least the threshold: 10% of total RAM
// (ENGINE-005).
bool EnoughMemory();

}  // namespace jolt::engine
