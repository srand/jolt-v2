// Work of the client that isn't a job, named once it has run for a second
// (ENGINE-006): indexing the workspace, preparing the Nix environment,
// discovering a toolchain, staging a job and the shared cache's lookups,
// fetches and uploads.
#pragma once

#include <gopp/chan.hpp>
#include <gopp/sync.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>

namespace jolt::engine {

// Starts a piece of work under a name, such as "indexing the workspace"; it
// ends when the returned token is destroyed. What the client's modules are
// given, so that they needn't know Activities.
using StartActivity = std::function<std::shared_ptr<void>(std::string)>;

class Activities {
public:
    // print gets each line, ending with "\n"; it may be called from a
    // fiber of Activities' own. after is how long work runs before it is
    // named (1 s; shorter in tests).
    explicit Activities(std::function<void(const std::string&)> print, std::chrono::milliseconds after = std::chrono::seconds(1));
    ~Activities();
    Activities(const Activities&) = delete;
    Activities& operator=(const Activities&) = delete;

    // "<what>..." once it has run for after; when it ends after that,
    // "<what>: done in <time>".
    std::shared_ptr<void> Start(std::string what);
    StartActivity Starter() {
        return [this](std::string what) { return Start(std::move(what)); };
    }

private:
    struct Work {
        std::string what;
        std::chrono::steady_clock::time_point started;
        bool named = false;
    };
    void end(std::uint64_t id);
    void loop();

    std::function<void(const std::string&)> print_;
    std::chrono::milliseconds after_;
    gopp::sync::Mutex mu_;
    // Wakes loop when work starts or Activities stop (one pending wake-up).
    gopp::chan<bool> wake_ = gopp::make_chan<bool>(1);
    std::map<std::uint64_t, Work> work_;
    std::uint64_t next_ = 0;
    bool stop_ = false;
    gopp::sync::WaitGroup loop_;
};

// A duration as job lines write it: 0.4 s, 42 s (ENGINE-006).
std::string ActivityTime(std::chrono::steady_clock::duration d);

}  // namespace jolt::engine
