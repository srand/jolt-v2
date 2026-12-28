// The part every kind of job that Jolt runs itself has in common, a
// download, a copy, a generated file and so on (Executor's run* functions):
// its staging directory, its line and its end. For those functions only.
#pragma once

#include "cache/local.hpp"
#include "engine/execute.hpp"
#include "files/paths.hpp"

#include <gopp/context.hpp>

#include <chrono>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

namespace jolt::engine {

// a / b as std::filesystem's operator/ writes it: b itself if it is
// absolute (on Windows also C:/...), otherwise b after a and a separator,
// without cleaning.
std::string Slash(const std::string& a, const std::string& b);
// 16 hexadecimal digits, for a name that no other job uses.
std::string RandomSuffix();
// ENGINE-006: the job's line, then its output if there is any.
std::string JobLine(const char* state, const std::string& name, const std::string& took, const std::string& output = {});

// What stops the work a job does itself, without a command: its downloads,
// fetches and pushes (ENGINE-003 rule 10). Its context is done once
// cancel, if set, stops the job, as a second interrupt does; then the job
// is cancelled and publishes nothing (CACHE-INV-002).
class TransferStop {
public:
    explicit TransferStop(std::shared_ptr<sandbox::Cancel> cancel);
    ~TransferStop();
    TransferStop(const TransferStop&) = delete;
    TransferStop& operator=(const TransferStop&) = delete;

    const gopp::ptr<gopp::context::Context>& Ctx() const { return ctx_; }
    bool Stopped() const;

private:
    std::shared_ptr<sandbox::Cancel> cancel_;
    gopp::ptr<gopp::context::Context> ctx_;
    gopp::context::CancelFunc stop_;
};

// One run of a job after its lookup missed: staged below the local cache,
// timed, and ended by what Failed, Succeeded or Store return, which is
// res with its line printed.
class JobAttempt {
public:
    struct Options {
        // Stopped by it, the job is cancelled whatever failed (ENGINE-003
        // rule 10).
        const TransferStop* stop = nullptr;
        std::vector<std::string> secrets = {};  // replaced by **** in its error
        std::string failed_note = {};           // after the time in the line of a failure
    };
    JobAttempt(cache::LocalCache& cache, const std::function<void(const std::string&)>& print, const RunRequest& req, RunResult& res);
    JobAttempt(cache::LocalCache& cache, const std::function<void(const std::string&)>& print, const RunRequest& req, RunResult& res, Options o);

    // Says that the job started, from when its time counts; Stage does it
    // for a job that hasn't.
    void Begin();
    // Makes its staging directory, named by its fingerprint, with dirs in
    // it, and holds it while this lives (CACHE-001). False: res has the
    // error.
    bool Stage(const std::string& fp, std::initializer_list<const char*> dirs);
    const std::string& Dir() const { return dir_; }
    std::string Took() const;  // since Begin, as its line says it

    RunResult Failed(const std::string& why);
    RunResult Succeeded(const std::string& output = {});
    // Publishes files, of its out directory, and output, and succeeds;
    // fails if it can't or if the job was stopped.
    RunResult Store(const std::vector<std::string>& files, const std::string& output = {});

private:
    cache::LocalCache& cache_;
    const std::function<void(const std::string&)>& print_;
    const RunRequest& req_;
    RunResult& res_;
    Options o_;
    std::string fp_, dir_;
    std::unique_ptr<cache::Stage> held_;
    bool begun_ = false;
    std::chrono::steady_clock::time_point start_;
};

}  // namespace jolt::engine
