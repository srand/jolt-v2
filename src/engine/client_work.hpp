// The client's own work that isn't a job's command, reported as jobs of its
// own kinds (ENGINE-006 rules 23 and 24): nix.prepare, index,
// toolchain.discover, image.unpack, stage, download and upload. Each prints a
// line in the format of a job's when it ends, "<state> <kind> <name>
// (<time>)", at the default level when it did more than check what it
// kept, and at the verbose level otherwise; nix.prepare, index,
// toolchain.discover and image.unpack count as jobs in the status line and
// the build's summary.
//
//     auto w = work.Start("index", ".");
//     ... if a file was hashed: w->Did();
//     w.reset();  // "succeeded index . (0.3 s)"
#pragma once

#include "util/clock.hpp"

#include <gopp/sync.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace jolt::engine {

// A duration as job lines write it: 0.4 s, 42 s, 1 min 9 s, as
// TotalTimeText (ENGINE-006 rule 12).
std::string JobTime(util::SteadyClock::duration d);

class ClientWork;

// One piece of the client's work. It ends when the last copy of its
// handle goes: as succeeded, unless Fail was called. A Work made without a
// ClientWork reports nothing (a worker's executor, jolt inspect).
class Work {
public:
    Work() = default;
    Work(ClientWork* owner, std::uint64_t id) : owner_(owner), id_(id) {}
    ~Work();
    Work(const Work&) = delete;
    Work& operator=(const Work&) = delete;

    // It did more than check what it kept: it ran nix-instantiate or
    // nix-shell, ran a toolchain's drivers, hashed a file, unpacked an
    // image, downloaded or uploaded an artifact. Its line is printed at the
    // default level; without it, nix.prepare and toolchain.discover end
    // their name with ": kept".
    void Did();
    // It failed: its line says failed and is printed at every level,
    // followed by error if it isn't empty. An error that fails a job or
    // the build is reported with the build's errors instead (ENGINE-003),
    // and isn't given here.
    void Fail(std::string error = {});
    // It was cancelled when the build stopped (ENGINE-003 rule 14): its
    // line says cancelled and is printed at the default level.
    void Cancel();
    // It waits for something that isn't its work, such as a job being
    // staged for its CPUs (ENGINE-005): that time isn't its time, and the
    // status line doesn't name it meanwhile.
    void Pause();
    void Resume();

private:
    ClientWork* owner_ = nullptr;
    std::uint64_t id_ = 0;
};

// Starts work of a kind under a name: what the client's modules are given,
// so that they needn't know ClientWork.
using StartWork = std::function<std::shared_ptr<Work>(std::string kind, std::string name)>;

class ClientWork {
public:
    // print gets each line when its work ends, ending with "\n" and followed
    // by the work's error, if it has one, with the level it is printed at: 0
    // the default level, 1 verbose. stage_after is how long a stage takes
    // before its line is printed at the default level (1 s; tests change
    // it).
    explicit ClientWork(std::function<void(const std::string& kind, int level, const std::string& text)> print,
                        std::chrono::milliseconds stage_after = std::chrono::seconds(1));
    ClientWork(const ClientWork&) = delete;
    ClientWork& operator=(const ClientWork&) = delete;

    std::shared_ptr<Work> Start(std::string kind, std::string name);
    StartWork Starter() {
        return [this](std::string kind, std::string name) { return Start(std::move(kind), std::move(name)); };
    }

    // What the status line and the build's summary count (rule 24): the
    // work of the kinds that count as jobs, running, succeeded or failed;
    // and the work of any kind that has been running longest, as "<kind>
    // <name>", and for how long.
    struct Counts {
        std::size_t running = 0;
        std::size_t succeeded = 0;
        std::size_t failed = 0;
        std::size_t cancelled = 0;
        std::string longest;
        double longest_seconds = 0;
    };
    Counts Count() const;

    // Whether work of a kind counts as a job: nix.prepare, index,
    // toolchain.discover and image.unpack do; stage, download and upload are
    // part of the job they serve.
    static bool CountsAsJob(const std::string& kind);

private:
    friend class Work;
    struct Running {
        std::string kind;
        std::string name;
        util::SteadyClock::duration took{};  // before it was last paused
        std::optional<util::SteadyClock::time_point> since;  // running since, unless paused
        bool did = false;
        bool failed = false;
        bool cancelled = false;
        std::string error;
    };
    void end(std::uint64_t id);

    std::function<void(const std::string&, int, const std::string&)> print_;
    std::chrono::milliseconds stage_after_;
    mutable gopp::sync::Mutex mu_;
    std::map<std::uint64_t, Running> running_;
    std::uint64_t next_ = 0;
    std::size_t succeeded_ = 0;
    std::size_t failed_ = 0;
    std::size_t cancelled_ = 0;
};

}  // namespace jolt::engine
