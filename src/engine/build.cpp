#include "engine/build.hpp"

#include <gopp/runtime.hpp>

#include <exception>

namespace jolt::engine {

std::string_view Name(State s) {
    switch (s) {
    case State::pending: return "pending";
    case State::ready: return "ready";
    case State::staging: return "staging";
    case State::running: return "running";
    case State::succeeded: return "succeeded";
    case State::failed: return "failed";
    case State::cancelled: return "cancelled";
    }
    return "?";
}

JobId Build::Add(JobSpec spec) {
    std::lock_guard lock(mu_);
    auto job = std::make_unique<Job>();
    JobId id = jobs_.size();
    job->info = JobInfo{id, spec.kind, spec.name, State::pending, {}};
    bool doomed = stopped_ && !spec.runs_after_stop;
    for (JobId d : spec.deps) {
        Job& dep = *jobs_.at(d);
        if (dep.info.state == State::failed || dep.info.state == State::cancelled) {
            doomed = true;
        } else if (dep.info.state != State::succeeded) {
            ++job->waiting;
            dep.dependents.push_back(id);
        }
    }
    job->spec = std::move(spec);
    jobs_.push_back(std::move(job));
    if (doomed) {
        cancelLocked(id);
    } else if (jobs_[id]->waiting == 0) {
        jobs_[id]->info.state = State::ready;
        startReadyLocked();
    }
    changed_.Broadcast();
    return id;
}

void Build::startReadyLocked() {
    for (auto& job : jobs_) {
        if (job->info.state != State::ready) continue;
        if (stopped_ && !job->spec.runs_after_stop) continue;
        job->info.state = State::running;
        job->info.started = ++seq_;
        ++active_;
        JobId id = job->info.id;
        auto run = job->spec.run;
        gopp::go([this, id, run] {
            JobError err;
            try {
                JobContext ctx(*this, id);
                err = run ? run(ctx) : JobError{};
            } catch (const std::exception& e) {
                err = std::string("internal error: ") + e.what();
            }
            finish(id, std::move(err));
        });
    }
}

void Build::cancelLocked(JobId id) {
    Job& job = *jobs_[id];
    if (IsFinal(job.info.state)) return;
    job.info.state = State::cancelled;
    for (JobId d : job.dependents) cancelLocked(d);
}

void Build::stopLocked() {
    stopped_ = true;
    for (auto& job : jobs_) {
        State s = job->info.state;
        if (job->spec.runs_after_stop) continue;
        if (s == State::pending || s == State::ready || s == State::staging) job->info.state = State::cancelled;
    }
}

void Build::finish(JobId id, JobError err) {
    if (finishLocked(id, std::move(err)) && opts_.on_stop) opts_.on_stop();
}

// Whether this made the build stop.
bool Build::finishLocked(JobId id, JobError err) {
    std::lock_guard lock(mu_);
    bool wasStopped = stopped_;
    Job& job = *jobs_[id];
    --active_;
    job.info.finished = ++seq_;
    if (err) {
        job.info.state = State::failed;
        job.info.error = *err;
        for (JobId d : job.dependents) cancelLocked(d);
        if (!opts_.keep_going) stopLocked();
        startReadyLocked();
    } else {
        job.info.state = State::succeeded;
        for (JobId d : job.dependents) {
            Job& dep = *jobs_[d];
            if (dep.info.state == State::pending && --dep.waiting == 0) dep.info.state = State::ready;
        }
        startReadyLocked();
    }
    changed_.Broadcast();
    return !wasStopped && stopped_;
}

Report Build::Run() {
    std::lock_guard lock(mu_);
    startReadyLocked();
    // The build ends when nothing is running and nothing can become ready.
    while (active_ > 0) changed_.Wait();
    Report r;
    // A job that never got to run after the build stopped is cancelled.
    for (auto& job : jobs_) {
        if (!IsFinal(job->info.state)) job->info.state = State::cancelled;
    }
    for (const auto& job : jobs_) {
        switch (job->info.state) {
        case State::succeeded: ++r.succeeded_jobs; break;
        case State::failed:
            ++r.failed_jobs;
            r.failed.push_back(job->info);
            break;
        default: ++r.cancelled_jobs; break;
        }
    }
    r.succeeded = r.failed_jobs == 0 && r.cancelled_jobs == 0;
    return r;
}

std::vector<JobInfo> Build::Jobs() const {
    std::lock_guard lock(mu_);
    std::vector<JobInfo> out;
    for (const auto& job : jobs_) out.push_back(job->info);
    return out;
}

}  // namespace jolt::engine
