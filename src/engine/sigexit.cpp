#include "engine/sigexit.hpp"

#include <gopp/chan.hpp>
#include <gopp/os.hpp>
#include <gopp/os/signal.hpp>
#include <gopp/sync.hpp>
#include <gopp/syscall.hpp>

#include <map>
#include <mutex>
#include <vector>

namespace jolt::engine {

namespace os = gopp::os;
namespace syscall = gopp::syscall;

namespace {

gopp::sync::Mutex mu;
std::map<std::uint64_t, std::function<void()>> cleanups;  // by id, in the order added
std::uint64_t nextId = 1;
gopp::sync::Once notified;

}  // namespace

std::uint64_t AtSignalExit(std::function<void()> f) {
    std::uint64_t id;
    {
        std::lock_guard lock(mu);
        id = nextId++;
        cleanups.emplace(id, std::move(f));
    }
    notified.Do([] {
        auto c = gopp::make_chan<os::Signal>(1);
        bool any = false;
        for (const os::Signal& sig : {os::Interrupt, os::Signal(syscall::SIGTERM_)}) {
            if (os::signal::Ignored(sig)) continue;
            os::signal::Notify(c, sig);
            any = true;
        }
        if (!any) return;
        gopp::go([c] {
            os::Signal sig = c.recv();
            std::vector<std::function<void()>> run;
            {
                std::lock_guard lock(mu);
                for (const auto& [id, f] : cleanups) run.push_back(f);
            }
            for (const auto& f : run) f();
            os::signal::Reset(sig);
            syscall::Kill(os::Getpid(), sig.asSyscall().first);
        });
    });
    return id;
}

void RemoveAtSignalExit(std::uint64_t id) {
    std::lock_guard lock(mu);
    cleanups.erase(id);
}

}  // namespace jolt::engine
