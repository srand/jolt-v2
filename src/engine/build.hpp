// A build: a stream of jobs that grows as jobs run (ADR-0004), with the job
// lifecycle and the build's end of ENGINE-003.
#pragma once

#include "util/clock.hpp"

#include <gopp/sync.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace jolt::engine {

enum class State { pending, ready, staging, running, succeeded, failed, cancelled };

std::string_view Name(State s);
inline bool IsFinal(State s) { return s == State::succeeded || s == State::failed || s == State::cancelled; }

using JobId = std::size_t;

class Build;

// What a running job can do: add jobs to its build (ADR-0004).
class JobContext {
public:
    JobContext(Build& b, JobId self) : build_(b), self_(self) {}
    Build& build() { return build_; }
    JobId self() const { return self_; }
    // When this job succeeds, the jobs that depend on it, now or later,
    // wait for job instead: as a lookup that misses hands its dependents to
    // the job that executes (ENGINE-004).
    void HandOver(JobId job);
    // Ends this job as cancelled instead of succeeded, once it returns
    // without an error: as a cluster job that the scheduler cancelled
    // (DIST-001, ENGINE-003). Its dependents are cancelled too.
    void Cancel();
    // From now on this running job may finish when the build stops
    // (ENGINE-003 rule 14): its task's command starts, or the work Jolt
    // performs itself for it without a command. False if the build already
    // stopped and cancelled it: it must not start.
    bool Commit();
    // When this job succeeds, its dependents are cancelled instead of
    // made ready: as an after_failure job that ran after a failure, whose
    // outputs no other job reads (ENGINE-018 rule 5, CACHE-INV-002).
    void CancelDependents();
    // Called once, outside the build's lock, if the build stops while this
    // job runs and hasn't committed, and cancels it at once (ENGINE-003
    // rule 14): it stops what it is doing. At once if that already
    // happened. Replaces an earlier one.
    void OnStop(std::function<void()> stop);
    // Ends this running job as failed with error now, before it returns:
    // for a job that lets other jobs see its failure before it returns, as
    // an instantiate job does its task instance's, so that a failure of
    // theirs, and the stop it causes, can't cancel it first and lose the
    // error that failed the build (ENGINE-003 rules 12 and 14). Stops the
    // build as returning error would. What the job returns afterwards is
    // ignored. False if it had already ended: the build stopped and
    // cancelled it.
    bool Fail(std::string error);

private:
    Build& build_;
    JobId self_;
};

// A job's result: nothing when it succeeded, or the error that failed it.
using JobError = std::optional<std::string>;

struct JobSpec {
    std::string kind;              // parse, discover, cxx.compile, ...
    std::string name;              // as shown in output and errors: a recipe, a directory, a task instance
    std::vector<JobId> deps;       // jobs that must succeed first
    std::function<JobError(JobContext&)> run;
    // Keeps being scheduled after another job has failed, so that, for
    // example, every recipe is parsed and all syntax errors are reported
    // together (DSL-001). Jobs that depend on a failed job are still
    // cancelled, and so is such a job added after the stop: only those
    // running or ready at a failure go on (ENGINE-003 rule 14); an
    // interrupt cancels them too.
    bool runs_after_stop = false;
    // Called once, outside the build's lock, if the job ends without ever
    // having run: added as cancelled, or cancelled before it started; so
    // that its owner, which may wait for the jobs it added to finish, can
    // count it as finished.
    std::function<void()> skipped = nullptr;
    // The task instance the job belongs to, "" for none, and its
    // keep_going and after_failure (ENGINE-018). When a job fails, the stop
    // (ENGINE-003 rule 8) spares the jobs of the failed job's group with
    // after_failure, and, if every failure so far was of a job with
    // keep_going, those with keep_going, for as long as every failure is of
    // that group and the build isn't interrupted (rules 2 and 3). A job with
    // after_failure waits for its deps to end, whatever their end: a dep
    // that fails or is cancelled doesn't cancel it (rule 3).
    std::string group = {};
    bool keep_going = false;
    bool after_failure = false;
};

struct JobInfo {
    JobId id = 0;
    std::string kind;
    std::string name;
    State state = State::pending;
    std::string error;  // for a failed job
    // When it started running and when it finished, as positions in one
    // sequence of events of the build (0 if it hasn't).
    std::size_t started = 0;
    std::size_t finished = 0;
    util::SteadyClock::time_point start_time{};  // when it started running
};

struct Options {
    bool keep_going = false;  // --keep-going (ENGINE-003)
    // Called once when the build stops scheduling jobs, outside the build's
    // lock, so that jobs waiting for work that will now never run can stop
    // waiting.
    std::function<void()> on_stop;
    // Called when a job finishes, outside the build's lock, with how long it
    // ran (ENGINE-006).
    std::function<void(const JobInfo&, util::SteadyClock::duration)> on_finish;
};

// The result of a build (ENGINE-003).
struct Report {
    bool succeeded = false;
    std::vector<JobInfo> failed;  // every failed job, in the order they were added
    std::size_t succeeded_jobs = 0;
    std::size_t failed_jobs = 0;
    std::size_t cancelled_jobs = 0;
};

class Build {
public:
    explicit Build(Options opts = {}) : opts_(opts) {}
    Build(const Build&) = delete;
    Build& operator=(const Build&) = delete;

    // Adds a job; from outside the build before Run, or from a running job.
    // A job added after the build has stopped scheduling is added as
    // cancelled and never runs (ENGINE-003 rules 8 and 14), one that
    // runs_after_stop too, and its skipped callback is called before Add
    // returns. Add calls no other job's skipped callback: it may be called
    // while the caller holds a lock that such a callback takes.
    JobId Add(JobSpec spec);

    // Runs jobs until no job is running and none can become ready, and
    // returns the result. Each job runs on a fiber of its own.
    Report Run();

    // The user interrupted the build (ENGINE-003): it stops scheduling as on
    // a failure, also with keep_going. Running jobs that committed finish;
    // every other job that isn't final is cancelled, running ones at once
    // (rule 14), those that keep being scheduled after a failure
    // (runs_after_stop) included. Calls on_stop if this stopped the build.
    // Whether this was the build's first interrupt.
    //
    // At a stop, a failure without keep_going or an interrupt, a running
    // job that hasn't committed (JobContext::Commit) ends as cancelled at
    // once, with on_finish called, and its OnStop; what its fiber returns
    // later is ignored. After a failure, one that runs_after_stop and is
    // running or ready keeps going (DSL-001).
    bool Interrupt();
    // Whether the build has stopped scheduling: a job failed without
    // keep_going, or the build was interrupted.
    bool Stopped() const;
    // Whether the build has stopped for a job of group with keep_going and
    // after_failure: it stopped, and the stop doesn't spare such a job
    // (ENGINE-018 rules 2 and 3).
    bool StoppedFor(const std::string& group, bool keep_going, bool after_failure) const;
    // Whether the build stopped after failures of one group's jobs only,
    // without an interrupt: the stop may spare jobs of that group
    // (ENGINE-018 rules 2 and 3).
    bool StopSparesAGroup() const;
    // A job's state, that of the job it handed over to once it succeeded
    // (JobContext::HandOver), followed to the end.
    State StateOf(JobId id) const;

    // Every job and its state, in the order they were added.
    std::vector<JobInfo> Jobs() const;
    // Calls f with every job, in the order they were added, under the
    // build's lock, without copying them: f must not call the build or
    // block.
    void Visit(const std::function<void(const JobInfo&)>& f) const;

private:
    struct Job {
        JobInfo info;
        JobSpec spec;
        std::vector<JobId> dependents;
        std::size_t waiting = 0;  // dependencies not yet succeeded
        std::optional<JobId> handover;  // set by JobContext::HandOver
        bool cancel = false;            // set by JobContext::Cancel
        bool interrupted = false;       // started after the build was interrupted: ends as cancelled
        bool committed = false;         // set by JobContext::Commit
        bool cancel_dependents = false; // set by JobContext::CancelDependents
        std::function<void()> on_stop;  // set by JobContext::OnStop
    };
    friend class JobContext;

    Options opts_;
    mutable gopp::sync::Mutex mu_;
    gopp::sync::Cond changed_{&mu_};
    std::vector<std::unique_ptr<Job>> jobs_;
    std::size_t active_ = 0;  // staging or running, or finishing: their callbacks still to run
    std::size_t seq_ = 0;     // the build's event sequence
    // A job failed, without keep_going, or the build was interrupted.
    // Written under mu_; StoppedFor reads it first without, as every job
    // that waits for a CPU asks every few milliseconds.
    std::atomic<bool> stopped_{false};
    bool interrupted_ = false;  // Interrupt was called
    // The failures so far (ENGINE-018): the group of every failed job, when
    // they are all of one group; whether they were of several, or of a job
    // of none; whether one was of a job without keep_going.
    std::optional<std::string> failGroup_;
    bool failMixed_ = false;
    bool failPlain_ = false;
    // The jobs made ready since jobs were last started, so that starting
    // them looks only at them, not at every job of the build: a large
    // build adds and finishes tens of thousands of jobs.
    std::vector<JobId> ready_;
    // The running jobs the stop cancelled, whose on_finish and OnStop are
    // still to be called outside the lock (stopped).
    std::vector<JobId> stoppedRunning_;
    // The skipped callbacks of the jobs cancelled before they ran, still to
    // be called outside the lock (runSkipped).
    std::vector<std::function<void()>> skipped_;

    JobId addJob(JobSpec spec, std::function<void()>& skipped);  // Add; skipped: its own callback, if added as cancelled
    Report runJobs();             // Run, but for its skipped callbacks
    void readyLocked(Job& job);
    void startReadyLocked();
    void handOver(JobId from, JobId to);
    JobId targetLocked(JobId id) const;  // a succeeded job's hand-over target, followed to the end
    void finish(JobId id, JobError err);
    bool settle(JobId id, JobError err);
    bool finishLocked(JobId id, JobError err);
    void cancelLocked(JobId id);
    void depEndedLocked(JobId id);   // a dependency of job id ended without succeeding
    bool sparedLocked(const std::string& group, bool keep_going, bool after_failure) const;  // ENGINE-018
    bool sparedLocked(const JobSpec& s) const { return sparedLocked(s.group, s.keep_going, s.after_failure); }
    void failedLocked(const JobSpec& s);  // notes a failure for sparedLocked
    void stopLocked();
    void stopped();  // calls what stopLocked left for after the lock
    void skipLocked(Job& job);  // ends a job that never ran as cancelled
    void runSkipped();          // calls the skipped callbacks, outside the lock
};

}  // namespace jolt::engine
