#include "engine/cpus.hpp"

#include <gopp/time.hpp>

#include <algorithm>
#include <format>
#include <fstream>
#include <string>

#include <fcntl.h>
#include <sched.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace jolt::engine {

namespace fs = std::filesystem;

int LogicalCpus() {
    cpu_set_t set;
    if (::sched_getaffinity(0, sizeof(set), &set) == 0) return std::max(1, CPU_COUNT(&set));
    long n = ::sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? static_cast<int>(n) : 1;
}

CpuGrant& CpuGrant::operator=(CpuGrant&& o) noexcept {
    if (this != &o) {
        for (int fd : fds_) ::close(fd);
        cpus_ = std::move(o.cpus_);
        fds_ = std::move(o.fds_);
        o.fds_.clear();
    }
    return *this;
}

CpuGrant::~CpuGrant() {
    for (int fd : fds_) ::close(fd);  // closing releases the lock
}

fs::path CpuSlots::DefaultDir() { return fs::temp_directory_path() / "jolt-cpu-slots"; }

CpuSlots::CpuSlots(fs::path dir, std::optional<int> limit) : dir_(std::move(dir)), limit_(limit ? std::max(1, *limit) : LogicalCpus()) {
    std::error_code ec;
    fs::create_directories(dir_, ec);
    // Shared by every user's builds on the machine.
    ::chmod(dir_.c_str(), 01777);
}

namespace {

int openLock(const fs::path& p) {
    int fd = ::open(p.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (fd >= 0) ::fchmod(fd, 0666);
    return fd;
}

void pause() { gopp::time::Sleep(gopp::time::Millisecond * 20); }

}  // namespace

bool EnoughMemory() {
    std::ifstream f("/proc/meminfo");
    std::string key;
    long long value = 0, total = -1, avail = -1;
    std::string unit;
    while (f >> key >> value >> unit) {
        if (key == "MemTotal:") total = value;
        if (key == "MemAvailable:") avail = value;
    }
    if (total <= 0 || avail < 0) return true;
    return avail * 10 >= total;
}

CpuGrant CpuSlots::Acquire(int n, std::chrono::seconds starvation) {
    n = std::clamp(n, 1, limit_);  // asking for more than the limit gets the whole limit
    auto start = std::chrono::steady_clock::now();
    int gate = openLock(dir_ / "gate");
    bool starving = false;
    for (;;) {
        if (!starving && std::chrono::steady_clock::now() - start > starvation) {
            // Held back no longer: no other job starts until this one has its CPUs.
            while (gate >= 0 && ::flock(gate, LOCK_EX | LOCK_NB) != 0) pause();
            starving = true;
        }
        bool admitted = starving || gate < 0 || ::flock(gate, LOCK_SH | LOCK_NB) == 0;
        if (admitted && EnoughMemory()) {
            std::vector<int> cpus, fds;
            for (int cpu = 0; cpu < limit_ && static_cast<int>(cpus.size()) < n; ++cpu) {
                int fd = openLock(dir_ / std::format("cpu{}", cpu));
                if (fd < 0) continue;
                if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
                    cpus.push_back(cpu);
                    fds.push_back(fd);
                } else {
                    ::close(fd);
                }
            }
            if (gate >= 0 && !starving) ::flock(gate, LOCK_UN);
            if (static_cast<int>(cpus.size()) == n) {
                if (gate >= 0) ::close(gate);
                return CpuGrant(std::move(cpus), std::move(fds));
            }
            for (int fd : fds) ::close(fd);  // not enough free: give them back and wait
        }
        pause();
    }
}

}  // namespace jolt::engine
