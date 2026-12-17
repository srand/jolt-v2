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
std::map<std::uint64_t, std::function<void()>> lastCleanups;  // AtSignalExit's last ones, after cleanups
std::uint64_t nextId = 1;
std::function<void()> interrupted;  // the interrupt handler, if set
gopp::sync::Once notified;

// Starts relaying SIGINT and SIGTERM, those not ignored, to one fiber, once.
void relaySignals() {
    notified.Do([] {
        auto c = gopp::make_chan<os::Signal>(4);
        bool any = false;
        for (const os::Signal& sig : {os::Interrupt, os::Signal(syscall::SIGTERM_)}) {
            if (os::signal::Ignored(sig)) continue;
            os::signal::Notify(c, sig);
            any = true;
        }
        if (!any) return;
        gopp::go([c] {
            for (;;) {
                os::Signal sig = c.recv();
                std::function<void()> handler;
                std::vector<std::function<void()>> run;
                {
                    std::lock_guard lock(mu);
                    handler = interrupted;
                    if (!handler) {
                        for (const auto& [id, f] : cleanups) run.push_back(f);
                        for (const auto& [id, f] : lastCleanups) run.push_back(f);
                    }
                }
                if (handler) {
                    handler();  // the build takes it (ENGINE-003)
                    continue;
                }
                for (const auto& f : run) f();
                os::signal::Reset(sig);
#if defined(_WIN32)
                // Windows has no signal to raise again: the process ends as
                // the console's default handler ends it.
                os::Exit(static_cast<int>(0xC000013AU));  // STATUS_CONTROL_C_EXIT
#else
                syscall::Kill(os::Getpid(), sig.asSyscall().first);
#endif
                return;
            }
        });
    });
}

}  // namespace

std::uint64_t AtSignalExit(std::function<void()> f, bool last) {
    std::uint64_t id;
    {
        std::lock_guard lock(mu);
        id = nextId++;
        (last ? lastCleanups : cleanups).emplace(id, std::move(f));
    }
    if (!last) relaySignals();
    return id;
}

void RemoveAtSignalExit(std::uint64_t id) {
    std::lock_guard lock(mu);
    cleanups.erase(id);
    lastCleanups.erase(id);
}

void SetInterruptHandler(std::function<void()> f) {
    {
        std::lock_guard lock(mu);
        interrupted = std::move(f);
    }
    relaySignals();
}

void ClearInterruptHandler() {
    std::lock_guard lock(mu);
    interrupted = nullptr;
}

}  // namespace jolt::engine
