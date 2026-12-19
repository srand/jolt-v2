#include "files/inputs.hpp"
#include "files/paths.hpp"

#include <atomic>
#include <mutex>

namespace jolt::files {

namespace {

std::atomic<InputLog*> current{nullptr};

// p absolute, cleaned and /-separated.
std::string normal(std::string_view p) {
    if (!jolt::paths::IsAbs(p)) {
        if (auto [abs, err] = jolt::paths::Abs(p); !err) return jolt::paths::FromOS(abs.view()).str();
    }
    return jolt::paths::FromOS(jolt::paths::Clean(p).view()).str();
}

}  // namespace

void InputLog::File(std::string_view p) {
    std::string n = normal(p);
    std::lock_guard lock(mu_);
    files_.insert(std::move(n));
}

void InputLog::Dir(std::string_view p) {
    std::string n = normal(p);
    std::lock_guard lock(mu_);
    dirs_.insert(std::move(n));
}

void InputLog::Excluded(std::string_view p) {
    std::string n = normal(p);
    std::lock_guard lock(mu_);
    excluded_.insert(std::move(n));
}

std::set<std::string> InputLog::Files() const {
    std::lock_guard lock(mu_);
    return files_;
}

std::set<std::string> InputLog::Dirs() const {
    std::lock_guard lock(mu_);
    return dirs_;
}

std::set<std::string> InputLog::Excluded() const {
    std::lock_guard lock(mu_);
    return excluded_;
}

void SetInputLog(InputLog* log) { current.store(log, std::memory_order_release); }

void RecordFile(std::string_view p) {
    if (InputLog* log = current.load(std::memory_order_acquire)) log->File(p);
}

void RecordDir(std::string_view p) {
    if (InputLog* log = current.load(std::memory_order_acquire)) log->Dir(p);
}

void RecordExcluded(std::string_view p) {
    if (InputLog* log = current.load(std::memory_order_acquire)) log->Excluded(p);
}

}  // namespace jolt::files
