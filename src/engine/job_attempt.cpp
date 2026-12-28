#include "engine/job_attempt.hpp"

#include "engine/client_work.hpp"
#include "engine/machine.hpp"

#include <format>
#include <random>

namespace jolt::engine {

std::string Slash(const std::string& a, const std::string& b) {
    if (!b.empty() && (b.front() == '/' || jolt::paths::IsAbs(b))) return b;
    if (a.empty()) return b;
    return a.back() == '/' ? a + b : a + "/" + b;
}

std::string RandomSuffix() {
    static thread_local std::mt19937_64 rng(std::random_device{}());
    return std::format("{:016x}", rng());
}

std::string JobLine(const char* state, const std::string& name, const std::string& took, const std::string& output) {
    std::string s = std::format("{} {} ({})\n", state, name, took);
    if (!output.empty()) s += output.ends_with('\n') ? output : output + "\n";
    return s;
}

TransferStop::TransferStop(std::shared_ptr<sandbox::Cancel> cancel) : cancel_(std::move(cancel)) {
    auto [ctx, stop] = gopp::context::WithCancel(gopp::context::Background());
    ctx_ = ctx;
    stop_ = stop;
    if (cancel_) cancel_->Attach([stop] { stop(); });
}

TransferStop::~TransferStop() {
    if (cancel_) cancel_->Detach();
    stop_();
}

bool TransferStop::Stopped() const { return cancel_ && cancel_->Stopped(); }

JobAttempt::JobAttempt(cache::LocalCache& cache, const std::function<void(const std::string&)>& print, const RunRequest& req, RunResult& res)
    : JobAttempt(cache, print, req, res, Options{}) {}

JobAttempt::JobAttempt(cache::LocalCache& cache, const std::function<void(const std::string&)>& print, const RunRequest& req, RunResult& res, Options o)
    : cache_(cache), print_(print), req_(req), res_(res), o_(std::move(o)) {}

void JobAttempt::Begin() {
    if (begun_) return;
    begun_ = true;
    if (req_.started) req_.started();
    start_ = std::chrono::steady_clock::now();
}

bool JobAttempt::Stage(const std::string& fp, std::initializer_list<const char*> dirs) {
    fp_ = fp;
    dir_ = Slash(Slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), RandomSuffix()));
    auto made = cache_.NewStage(dir_, dirs);
    if (auto* e = std::get_if<std::string>(&made)) {
        res_.error = std::format("{}: can't stage the job: {}", dir_, *e);
        return false;
    }
    held_ = std::move(std::get<0>(made));
    Begin();
    return true;
}

std::string JobAttempt::Took() const { return TotalTimeText(std::chrono::steady_clock::now() - start_); }

RunResult JobAttempt::Failed(const std::string& why) {
    if (o_.stop && o_.stop->Stopped()) {
        res_.cancelled = true;
        res_.error = std::format("{}: cancelled", req_.name);
        print_(JobLine("cancelled", req_.name, Took()));
        return res_;
    }
    res_.error = Redact(std::format("{}: {}", req_.name, why), o_.secrets);
    print_(JobLine("failed", req_.name, Took() + o_.failed_note));
    return res_;
}

RunResult JobAttempt::Succeeded(const std::string& output) {
    print_(JobLine("succeeded", req_.name, Took(), output));
    return res_;
}

RunResult JobAttempt::Store(const std::vector<std::string>& files, const std::string& output) {
    if (o_.stop && o_.stop->Stopped()) return Failed("cancelled");
    if (auto e = cache_.Store(fp_, Slash(dir_, "out"), files, output)) return Failed(*e);
    return Succeeded(output);
}

}  // namespace jolt::engine
