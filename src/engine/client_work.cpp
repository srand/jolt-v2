#include "engine/client_work.hpp"

#include <format>
#include <mutex>

namespace jolt::engine {

std::string JobTime(std::chrono::steady_clock::duration d) {
    double s = std::chrono::duration<double>(d).count();
    return s < 10 ? std::format("{:.1f} s", s) : std::format("{:.0f} s", s);
}

Work::~Work() {
    if (owner_) owner_->end(id_);
}

void Work::Did() {
    if (!owner_) return;
    std::lock_guard lock(owner_->mu_);
    if (auto it = owner_->running_.find(id_); it != owner_->running_.end()) it->second.did = true;
}

void Work::Fail(std::string error) {
    if (!owner_) return;
    std::lock_guard lock(owner_->mu_);
    if (auto it = owner_->running_.find(id_); it != owner_->running_.end()) {
        it->second.failed = true;
        it->second.error = std::move(error);
    }
}

void Work::Cancel() {
    if (!owner_) return;
    std::lock_guard lock(owner_->mu_);
    if (auto it = owner_->running_.find(id_); it != owner_->running_.end()) it->second.cancelled = true;
}

void Work::Pause() {
    if (!owner_) return;
    std::lock_guard lock(owner_->mu_);
    auto it = owner_->running_.find(id_);
    if (it == owner_->running_.end() || !it->second.since) return;
    it->second.took += std::chrono::steady_clock::now() - *it->second.since;
    it->second.since.reset();
}

void Work::Resume() {
    if (!owner_) return;
    std::lock_guard lock(owner_->mu_);
    auto it = owner_->running_.find(id_);
    if (it == owner_->running_.end() || it->second.since) return;
    it->second.since = std::chrono::steady_clock::now();
}

ClientWork::ClientWork(std::function<void(const std::string&, int, const std::string&)> print, std::chrono::milliseconds stage_after)
    : print_(std::move(print)), stage_after_(stage_after) {}

bool ClientWork::CountsAsJob(const std::string& kind) {
    return kind == "nix.prepare" || kind == "index" || kind == "toolchain.discover" || kind == "image.unpack";
}

std::shared_ptr<Work> ClientWork::Start(std::string kind, std::string name) {
    std::lock_guard lock(mu_);
    const std::uint64_t id = next_++;
    Running r;
    r.kind = std::move(kind);
    r.name = std::move(name);
    r.since = std::chrono::steady_clock::now();
    running_.emplace(id, std::move(r));
    return std::make_shared<Work>(this, id);
}

void ClientWork::end(std::uint64_t id) {
    Running r;
    {
        std::lock_guard lock(mu_);
        auto it = running_.find(id);
        if (it == running_.end()) return;
        r = std::move(it->second);
        running_.erase(it);
        if (r.since) r.took += std::chrono::steady_clock::now() - *r.since;
        if (CountsAsJob(r.kind)) ++(r.cancelled ? cancelled_ : r.failed ? failed_ : succeeded_);
    }
    if (r.cancelled) {
        // Its error, if any, is only how it was stopped. A stage that
        // didn't take a while, as one cancelled while its job waited for
        // its CPUs, only at the verbose level, as its line would be.
        const int level = r.kind == "stage" && r.took < stage_after_ ? 1 : 0;
        if (print_) print_(r.kind, level, std::format("cancelled {} {} ({})\n", r.kind, r.name, JobTime(r.took)));
        return;
    }
    // A stage is work worth a line at the default level once it takes a
    // while; the others when they did more than check what they kept.
    const bool did = r.kind == "stage" ? r.took >= stage_after_ : r.did;
    const bool kept = !r.failed && !did && (r.kind == "nix.prepare" || r.kind == "toolchain.discover");
    std::string text = std::format("{} {} {}{} ({})\n", r.failed ? "failed" : "succeeded", r.kind, r.name, kept ? ": kept" : "", JobTime(r.took));
    if (!r.error.empty()) text += r.error.ends_with('\n') ? r.error : r.error + "\n";
    if (print_) print_(r.kind, r.failed || did ? 0 : 1, text);
}

ClientWork::Counts ClientWork::Count() const {
    Counts c;
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(mu_);
    c.succeeded = succeeded_;
    c.failed = failed_;
    c.cancelled = cancelled_;
    for (const auto& [id, r] : running_) {
        if (CountsAsJob(r.kind)) ++c.running;
        if (!r.since) continue;  // paused: not running now
        const double secs = std::chrono::duration<double>(r.took + (now - *r.since)).count();
        if (c.longest.empty() || secs > c.longest_seconds) {
            c.longest = r.kind + " " + r.name;
            c.longest_seconds = secs;
        }
    }
    return c;
}

}  // namespace jolt::engine
