// The machine's CPU limit and memory threshold (ENGINE-005), shared by every
// Jolt build and worker on the machine.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <vector>

namespace jolt::engine {

// The machine's logical CPUs that this process may use.
int LogicalCpus();

class BuildCpus;

// CPUs of one build's -j limit held by one job (ENGINE-005): given back when
// it goes out of scope.
class BuildCpuGrant {
public:
    BuildCpuGrant() = default;
    BuildCpuGrant(BuildCpus* owner, int n) : owner_(owner), n_(n) {}
    BuildCpuGrant(BuildCpuGrant&& o) noexcept : owner_(o.owner_), n_(o.n_) { o.owner_ = nullptr; }
    BuildCpuGrant& operator=(BuildCpuGrant&& o) noexcept;
    BuildCpuGrant(const BuildCpuGrant&) = delete;
    BuildCpuGrant& operator=(const BuildCpuGrant&) = delete;
    ~BuildCpuGrant() { Release(); }

    int Count() const { return owner_ ? n_ : 0; }
    void Release();

private:
    BuildCpus* owner_ = nullptr;
    int n_ = 0;
};

// CPUs held by one job: released when it goes out of scope. Each is a CPU
// number, which the sandbox pins the job's command to (SANDBOX-002). It
// also holds the job's CPUs of its build's -j limit, if the build has one.
class CpuGrant {
public:
    CpuGrant() = default;
    CpuGrant(std::vector<int> cpus, std::vector<int> fds) : cpus_(std::move(cpus)), fds_(std::move(fds)) {}
    CpuGrant(CpuGrant&& o) noexcept : cpus_(std::move(o.cpus_)), fds_(std::move(o.fds_)), build_(std::move(o.build_)) { o.fds_.clear(); }
    CpuGrant& operator=(CpuGrant&& o) noexcept;
    CpuGrant(const CpuGrant&) = delete;
    CpuGrant& operator=(const CpuGrant&) = delete;
    ~CpuGrant();

    const std::vector<int>& Cpus() const { return cpus_; }
    // Keeps the build's CPUs until this grant's are released.
    void Hold(BuildCpuGrant build) { build_ = std::move(build); }

private:
    std::vector<int> cpus_;
    std::vector<int> fds_;
    BuildCpuGrant build_;
};

// One build's limit, jolt build -j <n> (ENGINE-005): its jobs that execute
// commands on the client's machine together take at most n CPUs, on top of
// the machine's CPU limit. Counted in this process only.
class BuildCpus {
public:
    explicit BuildCpus(int limit) : limit_(limit < 1 ? 1 : limit) {}
    int Limit() const { return limit_; }
    // CPUs held now, by every job of the build.
    int Held();

    // Waits until n CPUs (at most the limit) of the build's limit are free
    // and takes them. A job that has waited longer than starvation holds
    // back the build's others until it has its CPUs; several such jobs get
    // them in the order they started to wait, as the machine's limit does.
    BuildCpuGrant Acquire(int n, std::chrono::seconds starvation = std::chrono::seconds(60));

private:
    friend class BuildCpuGrant;
    void release(int n);

    std::mutex mu_;
    int limit_;
    int held_ = 0;
    std::uint64_t next_ = 0;               // the next waiter's number
    std::vector<std::uint64_t> starving_;  // waiters held back too long, oldest first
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

// The CPUs of a job that executes commands and declares cpus (DSL-014):
// first of its build's -j limit, if build isn't null, then of the machine's
// CPU limit (ENGINE-005). It gets at most the smaller of the two limits.
CpuGrant AcquireCpus(CpuSlots& machine, BuildCpus* build, std::int64_t cpus,
                     std::chrono::seconds starvation = std::chrono::seconds(60));

// Whether available memory is at least the threshold: 10% of total RAM
// (ENGINE-005).
bool EnoughMemory();

}  // namespace jolt::engine
