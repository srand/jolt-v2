#include "engine/activity.hpp"

#include <gopp/time.hpp>

#include <format>
#include <mutex>

namespace jolt::engine {

std::string ActivityTime(std::chrono::steady_clock::duration d) {
    double s = std::chrono::duration<double>(d).count();
    return s < 10 ? std::format("{:.1f} s", s) : std::format("{:.0f} s", s);
}

Activities::Activities(std::function<void(const std::string&)> print, std::chrono::milliseconds after)
    : print_(std::move(print)), after_(after) {
    loop_.Go([this] { loop(); });
}

Activities::~Activities() {
    {
        std::lock_guard lock(mu_);
        stop_ = true;
    }
    wake_.trySend(true);
    loop_.Wait();
}

std::shared_ptr<void> Activities::Start(std::string what) {
    std::uint64_t id;
    {
        std::lock_guard lock(mu_);
        id = next_++;
        Work w{std::move(what), std::chrono::steady_clock::now()};
        // Named at once if it is to be named without waiting (tests).
        if (after_ <= std::chrono::milliseconds(0)) {
            w.named = true;
            if (print_) print_(w.what + "...\n");
        }
        work_.emplace(id, std::move(w));
    }
    wake_.trySend(true);
    // The token ends the work when the last copy of it goes.
    return std::shared_ptr<void>(reinterpret_cast<void*>(id + 1), [this, id](void*) { end(id); });
}

void Activities::end(std::uint64_t id) {
    std::lock_guard lock(mu_);
    auto it = work_.find(id);
    if (it == work_.end()) return;
    // Named under the same lock, so that "done" never comes before "...".
    if (it->second.named && print_) {
        print_(std::format("{}: done in {}\n", it->second.what, ActivityTime(std::chrono::steady_clock::now() - it->second.started)));
    }
    work_.erase(it);
}

void Activities::loop() {
    std::unique_lock lock(mu_);
    while (!stop_) {
        auto now = std::chrono::steady_clock::now();
        auto wake = std::chrono::steady_clock::time_point::max();
        for (auto& [id, w] : work_) {
            if (w.named) continue;
            if (now - w.started >= after_) {
                w.named = true;
                if (print_) print_(w.what + "...\n");
            } else {
                wake = std::min(wake, w.started + after_);
            }
        }
        // Waits unlocked for a wake-up, or for the first work to name.
        lock.unlock();
        if (wake == std::chrono::steady_clock::time_point::max()) {
            wake_.recv();
        } else {
            auto timer = gopp::time::NewTimer(wake - std::chrono::steady_clock::now());
            gopp::select(gopp::recv(wake_, [] {}), gopp::recv(timer->C, [] {}));
            timer->Stop();
        }
        lock.lock();
    }
}

}  // namespace jolt::engine
