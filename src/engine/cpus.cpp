#include "engine/cpus.hpp"
#include "files/paths.hpp"

#include "engine/sigexit.hpp"

#include "files/sys.hpp"
#include "util/errors.hpp"

#include <gopp/chan.hpp>
#include <gopp/errors.hpp>
#include <gopp/os/signal.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#if defined(_WIN32)
#include <gopp/sys/windows.hpp>
#else
#include <gopp/sys/unix.hpp>
#endif
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <deque>
#include <format>
#include <map>
#include <mutex>
#include <string>

namespace jolt::engine {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace syscall = gopp::syscall;
#if !defined(_WIN32)
namespace unix = gopp::unix;
#endif

namespace {

// The whitespace-separated words of text, as >> reads them.
[[maybe_unused]] std::vector<std::string_view> words(std::string_view text) {
    constexpr std::string_view blanks = " \t\n\r\f\v";
    std::vector<std::string_view> out;
    std::size_t at = 0;
    for (;;) {
        at = text.find_first_not_of(blanks, at);
        if (at == std::string_view::npos) break;
        std::size_t end = text.find_first_of(blanks, at);
        if (end == std::string_view::npos) end = text.size();
        out.push_back(text.substr(at, end - at));
        at = end;
    }
    return out;
}

}  // namespace

int LogicalCpus() {
#if defined(_WIN32)
    // The machine's, of every processor group (ENGINE-005).
    const auto n = static_cast<int>(gopp::windows::GetActiveProcessorCount(gopp::windows::ALL_PROCESSOR_GROUPS_));
    return n > 0 ? n : 1;
#else
    // The machine's, not the process's CPU affinity's (ENGINE-005): the
    // online CPUs, as 0-3,8-11, since musl's sysconf counts the affinity.
    auto [data, err] = os::ReadFile("/sys/devices/system/cpu/online");
    auto first = words(err ? std::string_view() : gopp::asStringView(data));
    if (!first.empty()) {
        std::string list(first[0]);
        int n = 0;
        std::size_t at = 0;
        while (at < list.size()) {
            std::size_t comma = list.find(',', at);
            std::string range = list.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
            at = comma == std::string::npos ? list.size() : comma + 1;
            int lo = 0, hi = 0;
            auto dash = range.find('-');
            auto [p, ec] = std::from_chars(range.data(), range.data() + (dash == std::string::npos ? range.size() : dash), lo);
            hi = lo;
            if (ec == std::errc{} && dash != std::string::npos) std::from_chars(range.data() + dash + 1, range.data() + range.size(), hi);
            if (ec == std::errc{} && hi >= lo) n += hi - lo + 1;
        }
        if (n > 0) return n;
    }
    // Without the list: the CPUs this process may run on, which musl's
    // sysconf counts too.
    int n = gopp::runtime::NumCPU();
    return n > 0 ? n : 1;
#endif
}

CpuGrant& CpuGrant::operator=(CpuGrant&& o) noexcept {
    if (this != &o) {
        release();
        cpus_ = std::move(o.cpus_);
        owner_ = std::move(o.owner_);
        slots_ = std::move(o.slots_);
        o.owner_.reset();
        o.slots_.clear();
        build_ = std::move(o.build_);
        jobserver_ = std::move(o.jobserver_);
    }
    return *this;
}

BuildCpuGrant& BuildCpuGrant::operator=(BuildCpuGrant&& o) noexcept {
    if (this != &o) {
        Release();
        owner_ = o.owner_;
        n_ = o.n_;
        o.owner_ = nullptr;
    }
    return *this;
}

void BuildCpuGrant::Release() {
    if (owner_) owner_->release(n_);
    owner_ = nullptr;
}

CpuGrant::~CpuGrant() { release(); }

int BuildCpus::Held() {
    std::lock_guard lock(mu_);
    return held_;
}

void BuildCpus::release(int n) {
    std::lock_guard lock(mu_);
    held_ -= n;
}

std::string CpuSlots::DefaultDir() {
    // One place for every process of the machine, which no variable such
    // as TMPDIR changes (ENGINE-005).
#ifdef _WIN32
    auto [pd, ok] = os::LookupEnv("ProgramData");
    return filepath::Join(ok ? pd.view() : "C:\\ProgramData", "jolt", "cpu-slots").str();
#else
    return "/tmp/jolt-cpu-slots";
#endif
}

namespace {

using Lock = gopp::ptr<os::File>;

// dir/name, as the lock files are named.
std::string under(const std::string& dir, std::string_view name) { return filepath::Join(dir, name).str(); }

// The lock file p, created if it doesn't exist; null if it can't be opened,
// and then why in *why. Without O_CREATE first: Linux refuses that for
// another user's file in a sticky directory (fs.protected_regular).
Lock openLock(const std::string& p, std::string* why = nullptr) {
    if (auto [f, err] = os::OpenFile(p, os::O_RDWR_, 0); !err) return f;
    auto [f, err] = os::OpenFile(p, os::O_RDWR_ | os::O_CREATE_, 0666);
    if (err) {
        if (why) *why = util::ErrnoText(err);
        return nullptr;
    }
    f->Chmod(0666);
    return f;
}

// The lock file p if it exists; null if it can't be opened.
Lock openExisting(const std::string& p) {
    auto [f, err] = os::OpenFile(p, os::O_RDWR_, 0);
    if (err) return nullptr;
    return f;
}

// flock(2) without waiting: whether f is now locked so (LOCK_SH_ or
// LOCK_EX_).
bool lockNow(const Lock& f, int how) { return !files::Flock(*f, how | files::LOCK_NB); }
void unlock(const Lock& f) { files::Flock(*f, files::LOCK_UN | files::LOCK_NB); }

void pause() { gopp::time::Sleep(gopp::time::Millisecond * 20); }

// The limit recorded in dir, if one is.
std::optional<int> readLimit(const std::string& dir) {
    auto [f, err] = os::Open(under(dir, "limit"));
    if (err) return std::nullopt;
    gopp::byte buf[32];
    auto [n, rerr] = f->ReadAt(buf, 0);
    f->Close();
    if (n <= 0) return std::nullopt;
    std::string_view s(reinterpret_cast<const char*>(buf), static_cast<std::size_t>(n));
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    int v = 0;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || v < 1 || v > (1 << 20)) return std::nullopt;
    return v;
}

// Records limit in dir: always the same number of bytes, written at once,
// so that a reader sees the old number or the new one.
void writeLimit(const std::string& dir, int limit) {
    Lock f = openLock(under(dir, "limit"));
    if (!f) return;
    std::string s = std::format("{:>10}\n", limit);
    auto size = static_cast<gopp::int64>(s.size());
    if (auto [n, err] = f->WriteAt(gopp::as_bytes(s), 0); n == static_cast<gopp::isize>(size)) {
        if (auto [fi, serr] = f->Stat(); !serr && fi->Size() != size) {
            if (f->Truncate(size)) {
                // The number is still first; readers stop at the newline.
            }
        }
    }
    f->Close();
}

}  // namespace

namespace detail {

// The machine's slots as this process uses them (ENGINE-005): each slot's
// lock file, opened once and kept open, the slots its grants hold, and the
// jobs waiting for CPUs. One waiting job at a time, the poller, takes free
// slots for every waiting job, in the order they began to wait: when a
// grant of the process gives slots back, when a job begins to wait, and
// every 20 ms for the slots other processes give back. The others sleep
// until they have their CPUs or become the poller.
struct CpuSlotsState {
    struct Waiter {
        int want = 1;
        std::chrono::steady_clock::time_point start;
        std::chrono::seconds starvation{60};
        bool starving = false;          // waited too long: holds back the others
        bool granted = false;           // slots holds its slots
        bool poll = false;              // it is the poller
        std::vector<int> slots;
        gopp::chan<int> wake = gopp::make_chan<int>(1);
    };

    std::string dir;
    std::vector<int> allowed;  // the CPUs this process may run on, which jobs are pinned to
    Lock gate;                 // this process's descriptor of the gate

    gopp::sync::Mutex mu;
    std::vector<Lock> files;        // slot k's lock file; null until it could be opened
    std::vector<char> mine;         // slot k is held by a grant of this process
    bool gateExclusive = false;     // the gate is held exclusively for a job held back too long
    std::vector<Waiter*> waiters;   // in the order they began to wait
    bool polling = false;           // a waiter is the poller
    gopp::chan<int> kick = gopp::make_chan<int>(1);  // something changed: the poller looks again

    // The CPU a job given slot k is pinned to.
    int cpuOf(int k) const { return allowed.empty() ? k : allowed[static_cast<std::size_t>(k) % allowed.size()]; }
    std::vector<int> cpusOf(const std::vector<int>& slots) const {
        std::vector<int> out;
        for (int k : slots) out.push_back(cpuOf(k));
        return out;
    }

    // The next slot from *cursor on, below limit, that no grant of this
    // process holds and that no other process holds either, now locked and
    // marked as this process's; -1 if none is free. With mu held.
    int nextFree(int limit, int* cursor) {
        if (static_cast<int>(files.size()) < limit) {
            files.resize(static_cast<std::size_t>(limit));
            mine.resize(static_cast<std::size_t>(limit), 0);
        }
        for (; *cursor < limit; ++*cursor) {
            int k = *cursor;
            if (mine[k]) continue;
            // Created, and made writable by every user, once per process.
            if (!files[k]) files[k] = openLock(under(dir, std::format("cpu{}", k)));
            if (!files[k] || !lockNow(files[k], files::LOCK_EX)) continue;
            mine[k] = 1;
            ++*cursor;
            return k;
        }
        return -1;
    }

    // Gives slots back, to every process. With mu held.
    void giveBack(const std::vector<int>& slots) {
        for (int k : slots) {
            if (k < 0 || k >= static_cast<int>(files.size()) || !mine[k]) continue;
            unlock(files[k]);
            mine[k] = 0;
        }
    }

    void grant(Waiter* w, std::vector<int> slots) {
        w->slots = std::move(slots);
        w->granted = true;
        std::erase(waiters, w);
        w->wake.trySend(1);
    }

    // Takes free slots for the waiting jobs, under the limit recorded now,
    // as the machine's rules say (ENGINE-005): a job held back too long
    // first, holding the gate exclusively until it has its CPUs, and no
    // other job of any process meanwhile; otherwise, while no process holds
    // a job back and memory is available, each job that its CPUs are free
    // for, oldest first. With mu held.
    void pass(int limit, bool memory) {
        auto now = std::chrono::steady_clock::now();
        for (Waiter* w : waiters) {
            if (!w->starving && now - w->start > w->starvation) w->starving = true;
        }
        std::vector<int> pool;  // free slots taken, not yet given to a job
        int cursor = 0;
        // Slots for w, from pool and then the free ones; whether it got
        // as many as it needs (at most the limit).
        auto fill = [&](Waiter* w) {
            const auto n = static_cast<std::size_t>(std::clamp(w->want, 1, limit));
            while (pool.size() < n) {
                int k = nextFree(limit, &cursor);
                if (k < 0) break;
                pool.push_back(k);
            }
            if (pool.size() < n) return false;
            std::vector<int> mineNow(pool.begin(), pool.begin() + static_cast<std::ptrdiff_t>(n));
            pool.erase(pool.begin(), pool.begin() + static_cast<std::ptrdiff_t>(n));
            grant(w, std::move(mineNow));
            return true;
        };
        for (;;) {
            auto held = std::find_if(waiters.begin(), waiters.end(), [](Waiter* w) { return w->starving; });
            if (held == waiters.end()) break;
            // Held back no longer: no other job starts until this one has
            // its CPUs, on the machine (the gate) or in this process.
            if (!gateExclusive) {
                if (gate && !lockNow(gate, files::LOCK_EX)) return;  // another process's job first
                gateExclusive = true;
            }
            if (!memory || !fill(*held)) {
                giveBack(pool);
                return;
            }
            if (gate) unlock(gate);
            gateExclusive = false;
        }
        if (!memory || waiters.empty()) return;
        // While a job of another process is held back, it holds the gate.
        if (gate && !lockNow(gate, files::LOCK_SH)) return;
        for (std::size_t k = 0; k < waiters.size();) {
            if (!fill(waiters[k])) ++k;  // granted ones leave waiters
            if (cursor >= limit && pool.empty()) break;  // nothing free for anyone after it
        }
        if (gate) unlock(gate);
        giveBack(pool);
    }
};

}  // namespace detail

void CpuGrant::release() {
    if (owner_) {
        std::lock_guard lock(owner_->mu);
        owner_->giveBack(slots_);
        // The poller looks again: a job of this process may start now.
        owner_->kick.trySend(1);
    }
    owner_.reset();
    slots_.clear();
}

CpuSlots::CpuSlots(std::string dir, std::optional<int> limit)
    : dir_(std::move(dir)), configured_(limit ? std::max(1, *limit) : LogicalCpus()), state_(std::make_shared<detail::CpuSlotsState>()) {
    os::MkdirAll(dir_, 0777);
    // Shared by every user's builds on the machine.
    os::Chmod(dir_, os::ModeSticky | 0777);
    state_->dir = dir_;
    // Jobs are pinned to CPUs this process may run on (SANDBOX-002), which
    // its affinity may make fewer than the limit counts.
#if defined(__linux__)  // macOS has no affinity
    unix::CPUSet set;
    if (!unix::SchedGetaffinity(0, &set)) {
        for (int c = 0; c < static_cast<int>(set.size() * 64); ++c) {
            if (set.IsSet(c)) state_->allowed.push_back(c);
        }
    }
#endif
    // The first process records its limit, and so does a process that
    // starts while no job holds a CPU, so that a changed setting takes
    // effect once the machine is idle; every other uses the recorded one.
    // The gate, taken exclusively, keeps others from taking CPUs while
    // this one looks.
    std::optional<int> recorded = readLimit(dir_);
    Lock gate = openLock(under(dir_, "gate"));
    if (gate && lockNow(gate, files::LOCK_EX)) {
        bool idle = true;
        int upto = std::max(recorded.value_or(0), configured_);
        for (int cpu = 0; idle && cpu < upto; ++cpu) {
            Lock f = openExisting(under(dir_, std::format("cpu{}", cpu)));
            if (!f) continue;  // never taken
            if (!lockNow(f, files::LOCK_EX)) idle = false;
            f->Close();
        }
        if (idle || !recorded) {
            writeLimit(dir_, configured_);
            recorded = configured_;
        }
        unlock(gate);
    }
    // Kept open, for the process's waiting jobs (CpuSlotsState).
    state_->gate = gate;
    if (!gate) {
        std::string why;
        if (Lock f = openLock(under(dir_, "cpu0"), &why)) {
            f->Close();
        } else {
            unusable_ = std::format("the machine's CPU limit can't be kept in {}: {} (ENGINE-005)", dir_, why);
        }
    }
    if (recorded && *recorded != configured_) {
        warning_ = std::format(
            "warning: the machine's CPU limit is {}, which another Jolt process recorded in {}, not this process's {}; "
            "{} applies until a Jolt process starts while no job on the machine holds a CPU",
            *recorded, dir_, configured_, *recorded);
    }
}

int CpuSlots::Limit() const { return readLimit(dir_).value_or(configured_); }

MachineMemory ReadMachineMemory() {
    MachineMemory m;
#if defined(_WIN32)
    gopp::windows::MemoryStatusEx st;
    if (!gopp::windows::GlobalMemoryStatusEx(&st)) m = {st.TotalPhys, st.AvailPhys};
#elif defined(__APPLE__)
    if (auto mem = files::MachineMemory()) m = {mem->total, mem->avail};
#else
    auto [data, err] = os::ReadFile("/proc/meminfo");
    auto w = words(err ? std::string_view() : gopp::asStringView(data));
    // A key, a number and a unit at a time, while they are.
    for (std::size_t k = 0; k + 2 < w.size(); k += 3) {
        std::uint64_t value = 0;
        const char* end = w[k + 1].data() + w[k + 1].size();
        if (auto [p, ec] = std::from_chars(w[k + 1].data(), end, value); ec != std::errc{} || p != end) break;
        if (w[k] == "MemTotal:") m.total = value * 1024;
        if (w[k] == "MemAvailable:") m.available = value * 1024;
    }
#endif
    return m;
}

bool EnoughMemory() {
    const MachineMemory m = ReadMachineMemory();
    return m.total == 0 || m.available == 0 || m.available * 10 >= m.total;
}

BuildCpuGrant BuildCpus::Acquire(int n, std::chrono::seconds starvation, const std::function<bool()>& abandoned,
                                 std::optional<std::chrono::steady_clock::time_point> since) {
    n = std::clamp(n, 1, limit_);  // asking for more than -j gets -j
    auto start = since ? *since : std::chrono::steady_clock::now();
    std::uint64_t me;
    {
        std::lock_guard lock(mu_);
        me = next_++;
    }
    bool starving = false;
    for (;;) {
        {
            std::lock_guard lock(mu_);
            if (!starving && std::chrono::steady_clock::now() - start > starvation) {
                // Waiting too long: the build's other jobs wait for this one.
                starving_.push_back(me);
                starving = true;
            }
            // While jobs are held back, only the oldest of them may start.
            bool turn = starving_.empty() || (starving && starving_.front() == me);
            if (turn && held_ + n <= limit_) {
                held_ += n;
                if (starving) starving_.erase(starving_.begin());
                return BuildCpuGrant(this, n);
            }
        }
        if (abandoned && abandoned()) {
            std::lock_guard lock(mu_);
            std::erase(starving_, me);
            return BuildCpuGrant();
        }
        pause();
    }
}

std::optional<BuildCpuGrant> BuildCpus::TryAcquire() {
    std::lock_guard lock(mu_);
    if (!starving_.empty() || held_ + 1 > limit_) return std::nullopt;
    held_ += 1;
    return BuildCpuGrant(this, 1);
}

std::optional<CpuGrant> CpuSlots::TryAcquire() {
    int limit = Limit();
    auto& st = *state_;
    std::lock_guard lock(st.mu);
    // A job held back too long, of this process or another (which holds
    // the gate exclusively): no CPU for anything else until it has its own.
    if (st.gateExclusive || std::any_of(st.waiters.begin(), st.waiters.end(), [](auto* w) { return w->starving; })) return std::nullopt;
    if (st.gate && !lockNow(st.gate, files::LOCK_SH)) return std::nullopt;
    int cursor = 0;
    int k = st.nextFree(limit, &cursor);
    if (st.gate) unlock(st.gate);
    if (k < 0) return std::nullopt;
    return CpuGrant({st.cpuOf(k)}, state_, {k});
}

CpuGrant CpuSlots::Acquire(int want, std::chrono::seconds starvation, const std::function<bool()>& abandoned,
                           std::optional<std::chrono::steady_clock::time_point> since) {
    auto st = state_;
    detail::CpuSlotsState::Waiter w;
    w.want = want;
    w.start = since ? *since : std::chrono::steady_clock::now();
    w.starvation = starvation;
    {
        std::lock_guard lock(st->mu);
        st->waiters.push_back(&w);
        if (!st->polling) st->polling = w.poll = true;
    }
    // A new job to look at: the poller looks at once.
    if (!w.poll) st->kick.trySend(1);
    for (;;) {
        // Cancelled while it waits (ENGINE-003 rule 14): it waits no
        // longer, and another waiting job polls if it did. Asked outside
        // mu, which the build's own locks mustn't be taken under.
        const bool gaveUp = abandoned && abandoned();
        bool poll;
        std::size_t waiting;
        {
            std::lock_guard lock(st->mu);
            waiting = st->waiters.size();
            if (w.granted) break;
            if (gaveUp) {
                std::erase(st->waiters, &w);
                // Held back no longer, if it was the job held back: the
                // other processes' jobs may start.
                if (st->gateExclusive && std::none_of(st->waiters.begin(), st->waiters.end(), [](auto* x) { return x->starving; })) {
                    if (st->gate) unlock(st->gate);
                    st->gateExclusive = false;
                }
                if (w.poll) {
                    if (st->waiters.empty()) {
                        st->polling = false;
                    } else {
                        st->waiters.front()->poll = true;
                        st->waiters.front()->wake.trySend(1);
                    }
                }
                return CpuGrant();
            }
            poll = w.poll;
        }
        if (!poll) {
            // Granted, or the poller now; with abandoned, it looks again
            // every 20 ms, less often the more jobs wait, half a second
            // apart at most: thousands of waiting jobs that each wake 50
            // times a second take a CPU from those that run.
            if (!abandoned) {
                w.wake.recv();
            } else {
                const auto every = gopp::time::Millisecond * static_cast<std::int64_t>(20 * std::clamp<std::size_t>(waiting / 16, 1, 25));
                gopp::select(gopp::recv(w.wake, [](int) {}), gopp::recv(gopp::time::After(every), [](gopp::time::Time) {}));
            }
            continue;
        }
        // The recorded limit, which another process may have replaced
        // while none held a CPU; asking for more gets the whole limit.
        int limit = Limit();
        bool memory = EnoughMemory();
        {
            std::lock_guard lock(st->mu);
            st->pass(limit, memory);
            if (w.granted) {
                // Another waiting job polls from now on.
                w.poll = false;
                if (st->waiters.empty()) {
                    st->polling = false;
                } else {
                    st->waiters.front()->poll = true;
                    st->waiters.front()->wake.trySend(1);
                }
                break;
            }
        }
        // Until a slot of this process is given back or a job begins to
        // wait; other processes' slots are looked at every 20 ms.
        gopp::select(gopp::recv(st->kick, [](int) {}), gopp::recv(gopp::time::After(gopp::time::Millisecond * 20), [](gopp::time::Time) {}));
    }
    return CpuGrant(st->cpusOf(w.slots), st, w.slots);
}

// ---- the jobserver

namespace {

// The bytes that jobservers' grants hold, where the signals' fiber finds
// them: fd << 9 | (byte + 1), or 0 for a free entry.
constexpr int trackedTokens = 4096;
std::atomic<std::int64_t> heldTokens[trackedTokens];

int track(int fd, unsigned char byte) {
    std::int64_t v = (static_cast<std::int64_t>(fd) << 9) | (byte + 1);
    for (int k = 0; k < trackedTokens; ++k) {
        std::int64_t free = 0;
        if (heldTokens[k].compare_exchange_strong(free, v)) return k;
    }
    return -1;
}

// The jobservers of this process by descriptor, where the signals' fiber
// finds them.
gopp::sync::Mutex jobserversMu;
std::map<int, Jobserver*> jobservers;

// Gives back every byte that a grant holds, to its jobserver (SIGINT or
// SIGTERM, ENGINE-005).
void giveBackAll() {
    std::lock_guard lock(jobserversMu);
    for (auto& t : heldTokens) {
        std::int64_t v = t.exchange(0);
        if (!v) continue;
        auto it = jobservers.find(static_cast<int>(v >> 9));
        if (it != jobservers.end()) it->second->writeToken(static_cast<unsigned char>((v & 511) - 1));
    }
}

gopp::sync::Once giveBackOnSignals;

}  // namespace

#if defined(_WIN32)
namespace {

namespace windows = gopp::windows;

// The semaphore of that name, opened to wait on it and release it.
std::pair<windows::Handle, gopp::error> openSemaphore(const std::string& name) {
    if (name.empty()) return {0, windows::ERROR_FILE_NOT_FOUND_};
    return windows::OpenSemaphore(windows::SYNCHRONIZE_ | windows::SEMAPHORE_MODIFY_STATE_, false, name);
}

// The numbers that name the semaphores to the signal handling.
std::atomic<int> nextJobserverId{1};

}  // namespace
#endif

std::optional<std::string> NotAJobserver(const std::string& path) {
#if defined(_WIN32)
    // A named semaphore, as GNU make's jobserver on Windows (rule 23).
    auto [h, err] = openSemaphore(path);
    if (err) return std::format("no semaphore is named \"{}\"", path);
    windows::CloseHandle(h);
    return std::nullopt;
#else
    auto [fi, err] = os::Stat(path);
    if (err) return std::format("\"{}\" doesn't exist", path);
    if (!(fi->Mode() & os::ModeNamedPipe) && !(fi->Mode() & os::ModeCharDevice)) {
        return std::format("\"{}\" isn't a FIFO or character device", path);
    }
    return std::nullopt;
#endif
}

MakeflagsJobserver ParseMakeflags(const std::string& makeflags, bool windows) {
    // Words separated by blanks; a backslash keeps the next character in
    // the word, as make writes a blank in a value.
    std::vector<std::string> words;
    std::string word;
    bool in = false;
    for (std::size_t k = 0; k < makeflags.size(); ++k) {
        char c = makeflags[k];
        if (c == '\\' && k + 1 < makeflags.size()) {
            word += makeflags[++k];
            in = true;
        } else if (c == ' ' || c == '\t' || c == '\n') {
            if (in) words.push_back(std::move(word));
            word.clear();
            in = false;
        } else {
            word += c;
            in = true;
        }
    }
    if (in) words.push_back(std::move(word));
    MakeflagsJobserver out;
    constexpr std::string_view flag = "--jobserver-auth=";
    std::optional<std::string> last;
    for (const auto& w : words) {
        if (w.starts_with(flag)) last = w.substr(flag.size());
    }
    if (!last) return out;
    if (windows) {
        // A semaphore's name, as GNU make writes it on Windows (rule 23).
        if (last->empty() || last->starts_with("fifo:") || last->find(',') != std::string::npos) {
            out.warning = std::format("warning: ignoring MAKEFLAGS's jobserver --jobserver-auth={}: only a semaphore's name is supported on Windows", *last);
        } else {
            out.path = *last;
        }
        return out;
    }
    if (last->starts_with("fifo:") && last->size() > 5) {
        out.path = last->substr(5);
    } else {
        out.warning = std::format("warning: ignoring MAKEFLAGS's jobserver --jobserver-auth={}: only --jobserver-auth=fifo:<path> is supported", *last);
    }
    return out;
}

std::variant<std::unique_ptr<Jobserver>, std::string> Jobserver::Open(const std::string& path) {
#if defined(_WIN32)
    // make's jobserver on Windows: a named semaphore (rule 23).
    auto [h, err] = openSemaphore(path);
    if (err) return std::format("no semaphore is named \"{}\"", path);
    return std::unique_ptr<Jobserver>(new Jobserver(path, static_cast<std::uintptr_t>(h), nextJobserverId++));
#else
    if (auto why = NotAJobserver(path)) return *why;
    // Non-blocking, on the poller: reads and writes park the fiber.
    auto [f, err] = os::OpenFile(path, os::O_RDWR_ | syscall::O_NONBLOCK_, 0);
    if (err) return std::format("can't open \"{}\": {}", path, util::ErrnoText(err));
    int fd = -1;
    if (auto [rc, rerr] = f->SyscallConn(); !rerr) rc->Control([&](gopp::uintptr d) { fd = static_cast<int>(d); });
    return std::unique_ptr<Jobserver>(new Jobserver(path, f, fd));
#endif
}

#if defined(_WIN32)
Jobserver::Jobserver(std::string path, std::uintptr_t semaphore, int id) : path_(std::move(path)), semaphore_(semaphore), fd_(id) {
#else
Jobserver::Jobserver(std::string path, gopp::ptr<os::File> f, int fd) : path_(std::move(path)), f_(std::move(f)), fd_(fd) {
#endif
    std::lock_guard lock(jobserversMu);
    jobservers[fd_] = this;
}

Jobserver::~Jobserver() {
    {
        std::lock_guard lock(jobserversMu);
        jobservers.erase(fd_);
    }
#if defined(_WIN32)
    windows::CloseHandle(static_cast<windows::Handle>(semaphore_));
#else
    f_->Close();
#endif
}

void Jobserver::GiveBackOnSignals() {
    // The bytes are given back, then the signal ends the process as it
    // would have.
    giveBackOnSignals.Do([] { AtSignalExit(giveBackAll); });
}

void Jobserver::writeToken(unsigned char byte) {
#if defined(_WIN32)
    // A count given back (rule 23).
    (void)byte;
    std::lock_guard one(writing_);
    windows::ReleaseSemaphore(static_cast<windows::Handle>(semaphore_), 1, nullptr);
    return;
#else
    // Waits while the jobserver is full, for 10 s at most.
    std::lock_guard one(writing_);
    f_->SetWriteDeadline(gopp::time::Now().Add(gopp::time::Second * 10));
    gopp::byte b = byte;
    f_->Write(std::span<const gopp::byte>(&b, 1));
    f_->SetWriteDeadline(gopp::time::Time{});
#endif
}

JobserverGrant& JobserverGrant::operator=(JobserverGrant&& o) noexcept {
    if (this != &o) {
        Release();
        owner_ = o.owner_;
        implicit_ = o.implicit_;
        counted_ = o.counted_;
        tokens_ = std::move(o.tokens_);
        o.owner_ = nullptr;
        o.tokens_.clear();
    }
    return *this;
}

void JobserverGrant::Release() {
    if (owner_) owner_->release(*this);
    owner_ = nullptr;
}

Jobserver::Read Jobserver::readToken(int fd, JobserverGrant& g) {
#if defined(_WIN32)
    // A count taken without waiting; fd is the semaphore's number.
    (void)fd;
    auto [r, err] = windows::WaitForSingleObject(static_cast<windows::Handle>(semaphore_), 0);
    if (!err && r == windows::WAIT_OBJECT_0_) {
        g.tokens_.push_back({0, track(fd_, 0)});
        return Read::byte;
    }
    return err ? Read::idle : Read::none;
#else
    for (;;) {
        gopp::byte b = 0;
        auto [n, err] = syscall::Read(fd, std::span<gopp::byte>(&b, 1));
        if (!err && n == 1) {
            g.tokens_.push_back({b, track(fd_, b)});
            return Read::byte;
        }
        if (gopp::errors::Is(err, syscall::EINTR_)) continue;
        return gopp::errors::Is(err, syscall::EAGAIN_) ? Read::none : Read::idle;
    }
#endif
}

JobserverGrant Jobserver::Acquire(int n, const std::function<bool()>& abandoned) {
    n = std::max(1, n);
    std::lock_guard one(acquiring_);
    JobserverGrant g(this);
    bool alone = false;  // it looked for slots while no other job held any
    for (;;) {
        if (abandoned && abandoned()) return JobserverGrant();  // g gives back what it took
        {
            std::lock_guard lock(mu_);
            if (!g.implicit_ && implicit_free_ && g.Count() < n) {
                implicit_free_ = false;
                g.implicit_ = true;
            }
        }
        bool idle = false;  // nothing to wait for on the poller
        while (g.Count() < n) {
            Read r = Read::idle;
#if defined(_WIN32)
            r = readToken(fd_, g);
#else
            if (auto [rc, err] = f_->SyscallConn(); !err) rc->Control([&](gopp::uintptr fd) { r = readToken(static_cast<int>(fd), g); });
#endif
            if (r == Read::byte) continue;
            if (r == Read::idle) idle = true;
            break;
        }
        if (g.Count() >= n) break;
        {
            // No other job of the build holds slots: it runs on those it
            // has, once it has looked again for those the last one gave
            // back after it looked. None takes any meanwhile (acquiring_).
            std::lock_guard lock(mu_);
            if (holders_ == 0 && g.Count() > 0) {
                if (alone) break;
                alone = true;
                continue;
            }
        }
        if (idle) {
            pause();
        } else {
#if defined(_WIN32)
            // Waits up to 20 ms for a count, and takes it if one comes.
            auto [r, err] = windows::WaitForSingleObject(static_cast<windows::Handle>(semaphore_), 20);
            if (!err && r == windows::WAIT_OBJECT_0_) g.tokens_.push_back({0, track(fd_, 0)});
            if (err) pause();
#else
            // Waits up to 20 ms for a byte, and takes it if one comes.
            Read r = Read::idle;
            f_->SetReadDeadline(gopp::time::Now().Add(gopp::time::Millisecond * 20));
            auto [rc, err] = f_->SyscallConn();
            if (!err) {
                err = rc->Read([&](gopp::uintptr fd) {
                    r = readToken(static_cast<int>(fd), g);
                    return r != Read::none;
                });
            }
            f_->SetReadDeadline(gopp::time::Time{});
            if (err && !gopp::errors::Is(err, os::ErrDeadlineExceeded)) pause();  // the descriptor isn't on the poller
#endif
        }
    }
    std::lock_guard lock(mu_);
    ++holders_;
    g.counted_ = true;
    return g;
}

void Jobserver::release(JobserverGrant& g) {
    // The same bytes go back, and never more than were read.
    for (const auto& t : g.tokens_) {
        if (t.slot >= 0 && heldTokens[t.slot].exchange(0) == 0) continue;  // the signals' fiber gave it back
        writeToken(t.byte);
    }
    g.tokens_.clear();
    std::lock_guard lock(mu_);
    if (g.implicit_) implicit_free_ = true;
    if (g.counted_) --holders_;
    g.implicit_ = false;
    g.counted_ = false;
}

CpuGrant AcquireCpus(CpuSlots& machine, BuildCpus* build, std::int64_t cpus, std::chrono::seconds starvation, Jobserver* jobserver,
                     const std::function<bool()>& abandoned, std::optional<std::chrono::steady_clock::time_point> since) {
    int n = static_cast<int>(std::clamp<std::int64_t>(cpus, 1, machine.Limit()));
    if (!build && jobserver) {
        // The jobserver's slots first, then as many of the machine's CPUs:
        // a job that got fewer slots than it needs runs on those, and
        // ${cpus} gives their number.
        JobserverGrant slots = jobserver->Acquire(n, abandoned);
        if (slots.Count() == 0) return CpuGrant();  // abandoned
        CpuGrant grant = machine.Acquire(slots.Count(), starvation, abandoned);
        grant.Hold(std::move(slots));
        return grant;
    }
    if (!build) return machine.Acquire(n, starvation, abandoned, since);
    // A job that needs more than -j gets -j, and ${cpus} gives it. The
    // build's CPUs are taken first, so that a job waiting for them holds
    // none of the machine's. The machine's 60 s hold-back counts from when
    // it has them: only the machine's CPUs are shared with other builds,
    // and a build's own -j mustn't hold back the others.
    n = std::min(n, build->Limit());
    BuildCpuGrant mine = build->Acquire(n, starvation, abandoned, since);
    if (abandoned && abandoned()) return CpuGrant();  // mine gives its CPUs back
    CpuGrant grant = machine.Acquire(n, starvation, abandoned);
    grant.Hold(std::move(mine));
    return grant;
}

// ---- the turns of the jobs that execute commands

struct JobTurns::State {
    struct Waiter {
        bool has = false;  // the turn was passed to it
        gopp::chan<int> wake = gopp::make_chan<int>(1);
    };
    mutable gopp::sync::Mutex mu;
    std::function<int()> widthOf;
    int width = 0;  // 0 until the first turn is taken
    int held = 0;
    std::deque<Waiter*> waiters;  // in the order they asked
};

JobTurns::JobTurns(std::function<int()> width) : st_(std::make_shared<State>()) { st_->widthOf = std::move(width); }
JobTurns::JobTurns(int width) : JobTurns([width] { return width; }) {}

void JobTurns::Turn::Leave() {
    if (!st_) return;
    auto st = std::move(st_);
    st_ = nullptr;
    std::lock_guard lock(st->mu);
    if (st->waiters.empty()) {
        --st->held;
        return;
    }
    // It passes to the one that has waited longest.
    State::Waiter* next = st->waiters.front();
    st->waiters.pop_front();
    next->has = true;
    next->wake.trySend(1);
}

std::optional<JobTurns::Turn> JobTurns::Take(const std::function<bool()>& abandoned) {
    auto st = st_;
    const auto asked = std::chrono::steady_clock::now();
    State::Waiter w;
    {
        std::lock_guard lock(st->mu);
        if (st->width == 0) st->width = std::max(1, st->widthOf());
        if (st->held < st->width && st->waiters.empty()) {
            ++st->held;
            return Turn(st, asked);
        }
        st->waiters.push_back(&w);
    }
    // It waits, with thousands like it perhaps: without the memory that
    // deeper calls touched on its stack, those of the fiber that had the
    // stack before it, as a job's lookup had.
    gopp::runtime::ShrinkStack();
    for (;;) {
        std::size_t waiting;
        {
            std::lock_guard lock(st->mu);
            if (w.has) return Turn(st, asked);
            waiting = st->waiters.size();
        }
        // Asked outside mu, which the build's own locks mustn't be taken
        // under; as often as a job that waits for its CPUs asks.
        if (abandoned && abandoned()) {
            bool has;
            {
                std::lock_guard lock(st->mu);
                has = w.has;
                if (!has) std::erase(st->waiters, &w);
            }
            if (has) Turn(st, asked).Leave();  // passed to it meanwhile: on to the next
            return std::nullopt;
        }
        if (!abandoned) {
            w.wake.recv();
        } else {
            const auto every = gopp::time::Millisecond * static_cast<std::int64_t>(20 * std::clamp<std::size_t>(waiting / 16, 1, 25));
            gopp::select(gopp::recv(w.wake, [](int) {}), gopp::recv(gopp::time::After(every), [](gopp::time::Time) {}));
        }
    }
}

int JobTurns::Held() const {
    std::lock_guard lock(st_->mu);
    return st_->held;
}

int JobTurns::Waiting() const {
    std::lock_guard lock(st_->mu);
    return static_cast<int>(st_->waiters.size());
}

}  // namespace jolt::engine
