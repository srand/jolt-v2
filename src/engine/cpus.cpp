#include "engine/cpus.hpp"

#include <gopp/time.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>

#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace jolt::engine {

namespace fs = std::filesystem;

int LogicalCpus() {
    // The machine's, not the process's CPU affinity's (ENGINE-005): the
    // online CPUs, as 0-3,8-11, since musl's sysconf counts the affinity.
    std::ifstream f("/sys/devices/system/cpu/online");
    std::string list;
    if (f >> list) {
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
    long n = ::sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? static_cast<int>(n) : 1;
}

CpuGrant& CpuGrant::operator=(CpuGrant&& o) noexcept {
    if (this != &o) {
        for (int fd : fds_) ::close(fd);
        cpus_ = std::move(o.cpus_);
        fds_ = std::move(o.fds_);
        o.fds_.clear();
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

CpuGrant::~CpuGrant() {
    for (int fd : fds_) ::close(fd);  // closing releases the lock
}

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
    const char* pd = std::getenv("ProgramData");
    return fs::path(pd ? pd : "C:\\ProgramData") / "jolt" / "cpu-slots";
#else
    return "/tmp/jolt-cpu-slots";
#endif
}

namespace {

int openLock(const fs::path& p) {
    int fd = ::open(p.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (fd >= 0) ::fchmod(fd, 0666);
    return fd;
}

void pause() { gopp::time::Sleep(gopp::time::Millisecond * 20); }

// The limit recorded in dir, if one is.
std::optional<int> readLimit(const fs::path& dir) {
    int fd = ::open((dir / "limit").c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::nullopt;
    char buf[32];
    ssize_t n = ::pread(fd, buf, sizeof(buf), 0);
    ::close(fd);
    if (n <= 0) return std::nullopt;
    std::string_view s(buf, static_cast<std::size_t>(n));
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    int v = 0;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || v < 1 || v > (1 << 20)) return std::nullopt;
    return v;
}

// Records limit in dir: always the same number of bytes, written at once,
// so that a reader sees the old number or the new one.
void writeLimit(const fs::path& dir, int limit) {
    int fd = openLock(dir / "limit");
    if (fd < 0) return;
    std::string s = std::format("{:>10}\n", limit);
    if (::pwrite(fd, s.data(), s.size(), 0) == static_cast<ssize_t>(s.size())) {
        struct stat st;
        if (::fstat(fd, &st) == 0 && st.st_size != static_cast<off_t>(s.size())) {
            if (::ftruncate(fd, static_cast<off_t>(s.size())) != 0) {
                // The number is still first; readers stop at the newline.
            }
        }
    }
    ::close(fd);
}

}  // namespace

CpuSlots::CpuSlots(std::string dir, std::optional<int> limit) : dir_(std::move(dir)), configured_(limit ? std::max(1, *limit) : LogicalCpus()) {
    std::error_code ec;
    fs::create_directories(dir_, ec);
    // Shared by every user's builds on the machine.
    ::chmod(dir_.c_str(), 01777);
    // Jobs are pinned to CPUs this process may run on (SANDBOX-002), which
    // its affinity may make fewer than the limit counts.
    cpu_set_t set;
    if (::sched_getaffinity(0, sizeof(set), &set) == 0) {
        for (int c = 0; c < CPU_SETSIZE; ++c) {
            if (CPU_ISSET(c, &set)) allowed_.push_back(c);
        }
    }
    // The first process records its limit, and so does a process that
    // starts while no job holds a CPU, so that a changed setting takes
    // effect once the machine is idle; every other uses the recorded one.
    // The gate, taken exclusively, keeps others from taking CPUs while
    // this one looks.
    std::optional<int> recorded = readLimit(dir_);
    int gate = openLock(fs::path(dir_) / "gate");
    if (gate >= 0 && ::flock(gate, LOCK_EX | LOCK_NB) == 0) {
        bool idle = true;
        int upto = std::max(recorded.value_or(0), configured_);
        for (int cpu = 0; idle && cpu < upto; ++cpu) {
            int fd = ::open((fs::path(dir_) / std::format("cpu{}", cpu)).c_str(), O_RDWR | O_CLOEXEC);
            if (fd < 0) continue;  // never taken
            if (::flock(fd, LOCK_EX | LOCK_NB) != 0) idle = false;
            ::close(fd);
        }
        if (idle || !recorded) {
            writeLimit(dir_, configured_);
            recorded = configured_;
        }
        ::flock(gate, LOCK_UN);
    }
    if (gate >= 0) ::close(gate);
    if (recorded && *recorded != configured_) {
        warning_ = std::format(
            "warning: the machine's CPU limit is {}, which another Jolt process recorded in {}, not this process's {}; "
            "{} applies until a Jolt process starts while no job on the machine holds a CPU",
            *recorded, dir_, configured_, *recorded);
    }
}

int CpuSlots::Limit() const { return readLimit(dir_).value_or(configured_); }

bool EnoughMemory() {
    std::ifstream f("/proc/meminfo");
    std::string key;
    long long value = 0, total = -1, avail = -1;
    std::string unit;
    while (f >> key >> value >> unit) {
        if (key == "MemTotal:") total = value;
        if (key == "MemAvailable:") avail = value;
    }
    if (total <= 0 || avail < 0) return true;
    return avail * 10 >= total;
}

BuildCpuGrant BuildCpus::Acquire(int n, std::chrono::seconds starvation) {
    n = std::clamp(n, 1, limit_);  // asking for more than -j gets -j
    auto start = std::chrono::steady_clock::now();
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
    // A job held back too long holds the gate exclusively: no CPU for
    // anything else until it has its own.
    int gate = openLock(fs::path(dir_) / "gate");
    if (gate >= 0 && ::flock(gate, LOCK_SH | LOCK_NB) != 0) {
        ::close(gate);
        return std::nullopt;
    }
    std::optional<CpuGrant> out;
    int limit = Limit();
    for (int cpu = 0; cpu < limit; ++cpu) {
        int fd = openLock(fs::path(dir_) / std::format("cpu{}", cpu));
        if (fd < 0) continue;
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
            out.emplace(std::vector<int>{allowed_.empty() ? cpu : allowed_[static_cast<std::size_t>(cpu) % allowed_.size()]}, std::vector<int>{fd});
            break;
        }
        ::close(fd);
    }
    if (gate >= 0) {
        ::flock(gate, LOCK_UN);
        ::close(gate);
    }
    return out;
}

CpuGrant CpuSlots::Acquire(int want, std::chrono::seconds starvation) {
    auto start = std::chrono::steady_clock::now();
    int gate = openLock(fs::path(dir_) / "gate");
    bool starving = false;
    for (;;) {
        if (!starving && std::chrono::steady_clock::now() - start > starvation) {
            // Held back no longer: no other job starts until this one has its CPUs.
            while (gate >= 0 && ::flock(gate, LOCK_EX | LOCK_NB) != 0) pause();
            starving = true;
        }
        bool admitted = starving || gate < 0 || ::flock(gate, LOCK_SH | LOCK_NB) == 0;
        if (admitted && EnoughMemory()) {
            // The recorded limit, which another process may have replaced
            // while none held a CPU; asking for more gets the whole limit.
            int limit = Limit();
            int n = std::clamp(want, 1, limit);
            std::vector<int> cpus, fds;
            for (int cpu = 0; cpu < limit && static_cast<int>(cpus.size()) < n; ++cpu) {
                int fd = openLock(fs::path(dir_) / std::format("cpu{}", cpu));
                if (fd < 0) continue;
                if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
                    cpus.push_back(allowed_.empty() ? cpu : allowed_[static_cast<std::size_t>(cpu) % allowed_.size()]);
                    fds.push_back(fd);
                } else {
                    ::close(fd);
                }
            }
            if (gate >= 0 && !starving) ::flock(gate, LOCK_UN);
            if (static_cast<int>(cpus.size()) == n) {
                if (gate >= 0) ::close(gate);
                return CpuGrant(std::move(cpus), std::move(fds));
            }
            for (int fd : fds) ::close(fd);  // not enough free: give them back and wait
        }
        pause();
    }
}

// ---- the jobserver

namespace {

// The bytes that jobservers' grants hold, where a signal handler can find
// them without a lock: fd << 9 | (byte + 1), or 0 for a free entry.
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

// Writes byte to fd, waiting while the jobserver is full.
void writeToken(int fd, unsigned char byte) {
    for (int tries = 0; tries < 500; ++tries) {
        ssize_t w = ::write(fd, &byte, 1);
        if (w == 1) return;
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && errno != EAGAIN) return;
        pollfd p{fd, POLLOUT, 0};
        ::poll(&p, 1, 20);
    }
}

extern "C" void giveBackAndDie(int sig) {
    for (auto& t : heldTokens) {
        std::int64_t v = t.exchange(0);
        if (!v) continue;
        int fd = static_cast<int>(v >> 9);
        unsigned char byte = static_cast<unsigned char>((v & 511) - 1);
        while (::write(fd, &byte, 1) < 0 && errno == EINTR) {
        }
    }
    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    ::sigemptyset(&dfl.sa_mask);
    ::sigaction(sig, &dfl, nullptr);
    ::raise(sig);  // delivered as the handler returns
}

}  // namespace

std::optional<std::string> NotAJobserver(const std::string& path) {
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) return std::format("\"{}\" doesn't exist", path);
    if (!S_ISFIFO(st.st_mode) && !S_ISCHR(st.st_mode)) return std::format("\"{}\" isn't a FIFO or character device", path);
    return std::nullopt;
}

MakeflagsJobserver ParseMakeflags(const std::string& makeflags) {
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
    if (last->starts_with("fifo:") && last->size() > 5) {
        out.path = fs::path(last->substr(5));
    } else {
        out.warning = std::format("warning: ignoring MAKEFLAGS's jobserver --jobserver-auth={}: only --jobserver-auth=fifo:<path> is supported", *last);
    }
    return out;
}

std::variant<std::unique_ptr<Jobserver>, std::string> Jobserver::Open(const std::string& path) {
    if (auto why = NotAJobserver(path)) return *why;
    int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return std::format("can't open \"{}\": {}", path, std::strerror(errno));
    return std::unique_ptr<Jobserver>(new Jobserver(path, fd));
}

Jobserver::~Jobserver() { ::close(fd_); }

void Jobserver::GiveBackOnSignals() {
    static std::once_flag once;
    std::call_once(once, [] {
        for (int sig : {SIGINT, SIGTERM}) {
            struct sigaction old{};
            if (::sigaction(sig, nullptr, &old) != 0) continue;
            if ((old.sa_flags & SA_SIGINFO) || old.sa_handler != SIG_DFL) continue;
            struct sigaction sa{};
            sa.sa_handler = giveBackAndDie;
            ::sigemptyset(&sa.sa_mask);
            ::sigaction(sig, &sa, nullptr);
        }
    });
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

JobserverGrant Jobserver::Acquire(int n) {
    n = std::max(1, n);
    std::lock_guard one(acquiring_);
    JobserverGrant g(this);
    for (;;) {
        {
            std::lock_guard lock(mu_);
            if (!g.implicit_ && implicit_free_) {
                implicit_free_ = false;
                g.implicit_ = true;
            }
        }
        bool idle = false;  // nothing to wait for with poll
        while (g.Count() < n) {
            unsigned char byte;
            ssize_t r = ::read(fd_, &byte, 1);
            if (r == 1) {
                g.tokens_.push_back({byte, track(fd_, byte)});
                continue;
            }
            if (r < 0 && errno == EINTR) continue;
            if (r == 0 || errno != EAGAIN) idle = true;
            break;
        }
        if (g.Count() >= n) break;
        {
            // No other job of the build holds slots: it runs on those it has.
            std::lock_guard lock(mu_);
            if (holders_ == 0 && g.Count() > 0) break;
        }
        if (idle) {
            pause();
        } else {
            pollfd p{fd_, POLLIN, 0};
            ::poll(&p, 1, 20);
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
        if (t.slot >= 0 && heldTokens[t.slot].exchange(0) == 0) continue;  // a signal handler gave it back
        writeToken(fd_, t.byte);
    }
    g.tokens_.clear();
    std::lock_guard lock(mu_);
    if (g.implicit_) implicit_free_ = true;
    if (g.counted_) --holders_;
    g.implicit_ = false;
    g.counted_ = false;
}

CpuGrant AcquireCpus(CpuSlots& machine, BuildCpus* build, std::int64_t cpus, std::chrono::seconds starvation, Jobserver* jobserver) {
    int n = static_cast<int>(std::clamp<std::int64_t>(cpus, 1, machine.Limit()));
    if (!build && jobserver) {
        // The jobserver's slots first, then as many of the machine's CPUs:
        // a job that got fewer slots than it needs runs on those, and
        // ${cpus} gives their number.
        JobserverGrant slots = jobserver->Acquire(n);
        CpuGrant grant = machine.Acquire(slots.Count(), starvation);
        grant.Hold(std::move(slots));
        return grant;
    }
    if (!build) return machine.Acquire(n, starvation);
    // A job that needs more than -j gets -j, and ${cpus} gives it. The
    // build's CPUs are taken first, so that a job waiting for them holds
    // none of the machine's. The machine's 60 s hold-back counts from when
    // it has them: only the machine's CPUs are shared with other builds,
    // and a build's own -j mustn't hold back the others.
    n = std::min(n, build->Limit());
    BuildCpuGrant mine = build->Acquire(n, starvation);
    CpuGrant grant = machine.Acquire(n, starvation);
    grant.Hold(std::move(mine));
    return grant;
}

}  // namespace jolt::engine
