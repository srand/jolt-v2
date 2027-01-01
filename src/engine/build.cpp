#include "engine/build.hpp"

#include "util/clock.hpp"

#include <gopp/runtime.hpp>

#include <algorithm>
#include <exception>
#include <utility>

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

void JobContext::HandOver(JobId job) { build_.handOver(self_, job); }

void JobContext::Cancel() {
    std::lock_guard lock(build_.mu_);
    build_.jobs_.at(self_)->cancel = true;
}

void JobContext::CancelDependents() {
    std::lock_guard lock(build_.mu_);
    build_.jobs_.at(self_)->cancel_dependents = true;
}

bool JobContext::Commit() {
    std::lock_guard lock(build_.mu_);
    Build::Job& job = *build_.jobs_.at(self_);
    if (IsFinal(job.info.state)) return false;
    job.committed = true;
    job.on_stop = nullptr;
    return true;
}

void JobContext::OnStop(std::function<void()> stop) {
    {
        std::lock_guard lock(build_.mu_);
        Build::Job& job = *build_.jobs_.at(self_);
        if (!IsFinal(job.info.state)) {
            job.on_stop = std::move(stop);
            return;
        }
    }
    if (stop) stop();
}

bool JobContext::Fail(std::string error) { return build_.settle(self_, std::move(error)); }

void Build::handOver(JobId from, JobId to) {
    std::lock_guard lock(mu_);
    jobs_.at(from)->handover = to;
}

JobId Build::targetLocked(JobId id) const {
    while (jobs_[id]->info.state == State::succeeded && jobs_[id]->handover) id = *jobs_[id]->handover;
    return id;
}

// Calls only the added job's own skipped callback, if it was added as
// cancelled: never another job's, which the caller may hold a lock of
// (the session adds an instantiate job under its own lock, and a parse
// job's skipped callback takes that lock). The other jobs' callbacks are
// called by the call that cancelled them (settle, stopped, Run).
JobId Build::Add(JobSpec spec) {
    std::function<void()> skipped;
    JobId id = addJob(std::move(spec), skipped);
    if (skipped) skipped();
    return id;
}

JobId Build::addJob(JobSpec spec, std::function<void()>& skipped) {
    std::lock_guard lock(mu_);
    auto job = std::make_unique<Job>();
    JobId id = jobs_.size();
    job->info = JobInfo{id, spec.kind, spec.name, State::pending, {}};
    // After the stop, every job added is cancelled, one that runs after a
    // stop too: only the discover and parse jobs running or ready at a
    // failure go on, and the jobs they add are cancelled (ENGINE-003 rules
    // 8 and 14), except one the stop spares (ENGINE-018 rules 2 and 3). A
    // job with after_failure isn't doomed by a dependency that failed or
    // was cancelled: it waits only for those that haven't ended.
    bool doomed = stopped_ && !sparedLocked(spec);
    for (JobId d0 : spec.deps) {
        Job& dep = *jobs_.at(targetLocked(d0));
        if (dep.info.state == State::failed || dep.info.state == State::cancelled) {
            if (!spec.after_failure) doomed = true;
        } else if (dep.info.state != State::succeeded) {
            ++job->waiting;
            dep.dependents.push_back(id);
        }
    }
    job->spec = std::move(spec);
    jobs_.push_back(std::move(job));
    if (doomed) {
        // It has no dependents yet: only it is cancelled.
        jobs_[id]->info.state = State::cancelled;
        skipped = std::exchange(jobs_[id]->spec.skipped, nullptr);
    } else if (jobs_[id]->waiting == 0) {
        readyLocked(*jobs_[id]);
        startReadyLocked();
    }
    changed_.Broadcast();
    return id;
}

void Build::readyLocked(Job& job) {
    job.info.state = State::ready;
    ready_.push_back(job.info.id);
}

// Starts the jobs made ready, in the order they were added. A job that
// isn't ready any more (cancelled) is passed over; so is one that may not
// run after the build stopped, which stays ready, as stopping never ends.
void Build::startReadyLocked() {
    if (ready_.empty()) return;
    std::vector<JobId> ready;
    ready.swap(ready_);
    std::sort(ready.begin(), ready.end());
    for (JobId r : ready) {
        auto& job = jobs_[r];
        if (job->info.state != State::ready) continue;
        if (stopped_ && !job->spec.runs_after_stop && !sparedLocked(job->spec)) continue;
        job->info.state = State::running;
        job->interrupted = interrupted_;
        job->info.started = ++seq_;
        job->info.start_time = util::SteadyClock::now();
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
    if (job.info.state == State::running) {
        job.info.state = State::cancelled;
    } else {
        skipLocked(job);
    }
    for (JobId d : job.dependents) depEndedLocked(d);
}

// A job with after_failure counts a dependency that failed or was cancelled
// as ended, and runs once none is left (ENGINE-018 rule 3); any other job
// is cancelled.
void Build::depEndedLocked(JobId id) {
    Job& job = *jobs_[id];
    if (!job.spec.after_failure) return cancelLocked(id);
    if (job.info.state == State::pending && --job.waiting == 0) readyLocked(job);
}

bool Build::sparedLocked(const std::string& group, bool keep_going, bool after_failure) const {
    if (interrupted_ || failMixed_ || !failGroup_ || group.empty() || group != *failGroup_) return false;
    return after_failure || (keep_going && !failPlain_);
}

void Build::failedLocked(const JobSpec& s) {
    if (s.group.empty() || (failGroup_ && *failGroup_ != s.group)) failMixed_ = true;
    if (!failGroup_) failGroup_ = s.group;
    if (!s.keep_going) failPlain_ = true;
}

void Build::skipLocked(Job& job) {
    job.info.state = State::cancelled;
    if (job.spec.skipped) skipped_.push_back(std::move(job.spec.skipped));
    job.spec.skipped = nullptr;
}

void Build::runSkipped() {
    std::vector<std::function<void()>> skipped;
    {
        std::lock_guard lock(mu_);
        skipped.swap(skipped_);
    }
    for (auto& f : skipped) f();
}

void Build::stopLocked() {
    stopped_ = true;
    for (auto& job : jobs_) {
        State s = job->info.state;
        // After a failure, a job that runs after a stop keeps going if it
        // is running or ready (DSL-001); an interrupt cancels it too
        // (ENGINE-003 rule 14).
        if (job->spec.runs_after_stop && !interrupted_) continue;
        // A job the failures so far spare (ENGINE-018 rules 2 and 3); a
        // later failure that doesn't stops it then.
        if (sparedLocked(job->spec)) continue;
        if (s == State::pending || s == State::ready || s == State::staging) {
            skipLocked(*job);
            // A job with after_failure that waits for it, which the stop
            // spares, stops waiting for it (ENGINE-018 rule 3).
            for (JobId d : job->dependents) depEndedLocked(d);
        } else if (s == State::running && !job->committed && !job->interrupted) {
            // Only a running command, Jolt's own transfers and uploads
            // finish (ENGINE-003 rule 14): any other running job ends now.
            job->info.state = State::cancelled;
            job->info.finished = ++seq_;
            for (JobId d : job->dependents) depEndedLocked(d);
            stoppedRunning_.push_back(job->info.id);
        }
    }
}

void Build::stopped() {
    std::vector<std::pair<JobInfo, std::function<void()>>> ended;
    {
        std::lock_guard lock(mu_);
        for (JobId id : stoppedRunning_) {
            Job& job = *jobs_[id];
            ended.emplace_back(job.info, std::move(job.on_stop));
            job.on_stop = nullptr;
        }
        stoppedRunning_.clear();
    }
    for (auto& [info, stop] : ended) {
        if (stop) stop();
        if (opts_.on_finish) opts_.on_finish(info, util::SteadyClock::now() - info.start_time);
    }
    runSkipped();
}

void Build::finish(JobId id, JobError err) {
    settle(id, std::move(err));
    // Only now may Run return: the build's owner goes away then, and its
    // callbacks have run.
    std::lock_guard lock(mu_);
    --active_;
    changed_.Broadcast();
}

// Ends a running job with its result, unless it has ended already: the
// stop cancelled it (stopLocked), or it failed early (JobContext::Fail),
// and the result is ignored. Whether this ended it.
bool Build::settle(JobId id, JobError err) {
    bool stopping = false, ended = false;
    JobInfo info;
    {
        std::lock_guard lock(mu_);
        Job& job = *jobs_[id];
        if (IsFinal(job.info.state)) {
            job.on_stop = nullptr;
            startReadyLocked();
        } else {
            stopping = finishLocked(id, std::move(err));
            job.on_stop = nullptr;
            info = job.info;
            ended = true;
        }
    }
    if (!ended) {
        runSkipped();
        return false;
    }
    if (opts_.on_finish) opts_.on_finish(info, util::SteadyClock::now() - info.start_time);
    // Also after a later failure, which may stop the jobs an earlier one
    // spared (ENGINE-018).
    stopped();
    if (stopping && opts_.on_stop) opts_.on_stop();
    return true;
}

// Whether this made the build stop. Called with mu_ held.
bool Build::finishLocked(JobId id, JobError err) {
    bool wasStopped = stopped_;
    Job& job = *jobs_[id];
    job.info.finished = ++seq_;
    if (job.interrupted) {
        // A job that started after the interrupt ends as cancelled
        // whatever it returns; none should, as the interrupt cancels every
        // job that hasn't started and every job added afterwards.
        job.info.state = State::cancelled;
        for (JobId d : job.dependents) depEndedLocked(d);
        startReadyLocked();
    } else if (err) {
        job.info.state = State::failed;
        job.info.error = *err;
        failedLocked(job.spec);
        for (JobId d : job.dependents) depEndedLocked(d);
        if (!opts_.keep_going) stopLocked();
        startReadyLocked();
    } else if (job.cancel) {
        job.info.state = State::cancelled;
        for (JobId d : job.dependents) depEndedLocked(d);
        startReadyLocked();
    } else if (job.cancel_dependents) {
        // An after_failure job that ran after a failure: no job reads its
        // outputs (ENGINE-018 rule 5).
        job.info.state = State::succeeded;
        for (JobId d : job.dependents) depEndedLocked(d);
        startReadyLocked();
    } else {
        job.info.state = State::succeeded;
        // Its dependents wait for the job it handed over to, if any.
        JobId to = targetLocked(id);
        Job& target = *jobs_[to];
        for (JobId d : job.dependents) {
            Job& dep = *jobs_[d];
            if (to != id && target.info.state == State::failed) {
                depEndedLocked(d);
            } else if (to != id && target.info.state != State::succeeded && !IsFinal(target.info.state)) {
                target.dependents.push_back(d);
            } else if (to != id && (target.info.state == State::cancelled || target.cancel_dependents)) {
                depEndedLocked(d);
            } else if (dep.info.state == State::pending && --dep.waiting == 0) {
                readyLocked(dep);
            }
        }
        startReadyLocked();
    }
    changed_.Broadcast();
    return !wasStopped && stopped_;
}

bool Build::Interrupt() {
    bool stopping;
    {
        std::lock_guard lock(mu_);
        if (interrupted_) return false;
        interrupted_ = true;
        stopping = !stopped_;
        stopLocked();
        changed_.Broadcast();
    }
    stopped();
    if (stopping && opts_.on_stop) opts_.on_stop();
    return true;
}

bool Build::Stopped() const { return stopped_.load(std::memory_order_acquire); }

bool Build::StoppedFor(const std::string& group, bool keep_going, bool after_failure) const {
    if (!stopped_.load(std::memory_order_acquire)) return false;
    std::lock_guard lock(mu_);
    return stopped_ && !sparedLocked(group, keep_going, after_failure);
}

bool Build::StopSparesAGroup() const {
    std::lock_guard lock(mu_);
    return stopped_ && !interrupted_ && !failMixed_ && failGroup_ && !failGroup_->empty();
}

State Build::StateOf(JobId id) const {
    std::lock_guard lock(mu_);
    return jobs_.at(targetLocked(id))->info.state;
}

Report Build::Run() {
    Report r = runJobs();
    runSkipped();
    return r;
}

Report Build::runJobs() {
    std::lock_guard lock(mu_);
    startReadyLocked();
    // The build ends when nothing is running and nothing can become ready.
    while (active_ > 0) changed_.Wait();
    Report r;
    // A job that never got to run after the build stopped is cancelled.
    for (auto& job : jobs_) {
        if (!IsFinal(job->info.state)) skipLocked(*job);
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

void Build::Visit(const std::function<void(const JobInfo&)>& f) const {
    std::lock_guard lock(mu_);
    for (const auto& job : jobs_) f(job->info);
}

}  // namespace jolt::engine
