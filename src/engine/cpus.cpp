#include "engine/cpus.hpp"

#include <gopp/errors.hpp>
#include <gopp/os/signal.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sys/unix.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <format>
#include <map>
#include <mutex>
#include <string>

namespace jolt::engine {

namespace os = gopp::os;
namespace filepath = gopp::filepath;
namespace syscall = gopp::syscall;
namespace unix = gopp::unix;

namespace {

// The whitespace-separated words of text, as >> reads them.
std::vector<std::string_view> words(std::string_view text) {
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
}

CpuGrant& CpuGrant::operator=(CpuGrant&& o) noexcept {
    if (this != &o) {
        for (auto& f : locks_) f->Close();
        cpus_ = std::move(o.cpus_);
        locks_ = std::move(o.locks_);
        o.locks_.clear();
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
    for (auto& f : locks_) f->Close();  // closing releases the lock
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

// The lock file p, created if it doesn't exist; null if it can't be opened.
Lock openLock(const std::string& p) {
    auto [f, err] = os::OpenFile(p, os::O_RDWR_ | os::O_CREATE_, 0666);
    if (err) return nullptr;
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
bool lockNow(const Lock& f, int how) { return !syscall::Flock(static_cast<int>(f->Fd()), how | syscall::LOCK_NB_); }
void unlock(const Lock& f) { syscall::Flock(static_cast<int>(f->Fd()), syscall::LOCK_UN_ | syscall::LOCK_NB_); }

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

CpuSlots::CpuSlots(std::string dir, std::optional<int> limit) : dir_(std::move(dir)), configured_(limit ? std::max(1, *limit) : LogicalCpus()) {
    os::MkdirAll(dir_, 0777);
    // Shared by every user's builds on the machine.
    os::Chmod(dir_, os::ModeSticky | 0777);
    // Jobs are pinned to CPUs this process may run on (SANDBOX-002), which
    // its affinity may make fewer than the limit counts.
    unix::CPUSet set;
    if (!unix::SchedGetaffinity(0, &set)) {
        for (int c = 0; c < static_cast<int>(set.size() * 64); ++c) {
            if (set.IsSet(c)) allowed_.push_back(c);
        }
    }
    // The first process records its limit, and so does a process that
    // starts while no job holds a CPU, so that a changed setting takes
    // effect once the machine is idle; every other uses the recorded one.
    // The gate, taken exclusively, keeps others from taking CPUs while
    // this one looks.
    std::optional<int> recorded = readLimit(dir_);
    Lock gate = openLock(under(dir_, "gate"));
    if (gate && lockNow(gate, syscall::LOCK_EX_)) {
        bool idle = true;
        int upto = std::max(recorded.value_or(0), configured_);
        for (int cpu = 0; idle && cpu < upto; ++cpu) {
            Lock f = openExisting(under(dir_, std::format("cpu{}", cpu)));
            if (!f) continue;  // never taken
            if (!lockNow(f, syscall::LOCK_EX_)) idle = false;
            f->Close();
        }
        if (idle || !recorded) {
            writeLimit(dir_, configured_);
            recorded = configured_;
        }
        unlock(gate);
    }
    if (gate) gate->Close();
    if (recorded && *recorded != configured_) {
        warning_ = std::format(
            "warning: the machine's CPU limit is {}, which another Jolt process recorded in {}, not this process's {}; "
            "{} applies until a Jolt process starts while no job on the machine holds a CPU",
            *recorded, dir_, configured_, *recorded);
    }
}

int CpuSlots::Limit() const { return readLimit(dir_).value_or(configured_); }

bool EnoughMemory() {
    auto [data, err] = os::ReadFile("/proc/meminfo");
    auto w = words(err ? std::string_view() : gopp::asStringView(data));
    long long total = -1, avail = -1;
    // A key, a number and a unit at a time, while they are.
    for (std::size_t k = 0; k + 2 < w.size(); k += 3) {
        long long value = 0;
        const char* end = w[k + 1].data() + w[k + 1].size();
        if (auto [p, ec] = std::from_chars(w[k + 1].data(), end, value); ec != std::errc{} || p != end) break;
        if (w[k] == "MemTotal:") total = value;
        if (w[k] == "MemAvailable:") avail = value;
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
    Lock gate = openLock(under(dir_, "gate"));
    if (gate && !lockNow(gate, syscall::LOCK_SH_)) {
        gate->Close();
        return std::nullopt;
    }
    std::optional<CpuGrant> out;
    int limit = Limit();
    for (int cpu = 0; cpu < limit; ++cpu) {
        Lock f = openLock(under(dir_, std::format("cpu{}", cpu)));
        if (!f) continue;
        if (lockNow(f, syscall::LOCK_EX_)) {
            out.emplace(std::vector<int>{allowed_.empty() ? cpu : allowed_[static_cast<std::size_t>(cpu) % allowed_.size()]}, std::vector<Lock>{f});
            break;
        }
        f->Close();
    }
    if (gate) {
        unlock(gate);
        gate->Close();
    }
    return out;
}

CpuGrant CpuSlots::Acquire(int want, std::chrono::seconds starvation) {
    auto start = std::chrono::steady_clock::now();
    Lock gate = openLock(under(dir_, "gate"));
    bool starving = false;
    for (;;) {
        if (!starving && std::chrono::steady_clock::now() - start > starvation) {
            // Held back no longer: no other job starts until this one has its CPUs.
            while (gate && !lockNow(gate, syscall::LOCK_EX_)) pause();
            starving = true;
        }
        bool admitted = starving || !gate || lockNow(gate, syscall::LOCK_SH_);
        if (admitted && EnoughMemory()) {
            // The recorded limit, which another process may have replaced
            // while none held a CPU; asking for more gets the whole limit.
            int limit = Limit();
            int n = std::clamp(want, 1, limit);
            std::vector<int> cpus;
            std::vector<Lock> locks;
            for (int cpu = 0; cpu < limit && static_cast<int>(cpus.size()) < n; ++cpu) {
                Lock f = openLock(under(dir_, std::format("cpu{}", cpu)));
                if (!f) continue;
                if (lockNow(f, syscall::LOCK_EX_)) {
                    cpus.push_back(allowed_.empty() ? cpu : allowed_[static_cast<std::size_t>(cpu) % allowed_.size()]);
                    locks.push_back(f);
                } else {
                    f->Close();
                }
            }
            if (gate && !starving) unlock(gate);
            if (static_cast<int>(cpus.size()) == n) {
                if (gate) gate->Close();
                return CpuGrant(std::move(cpus), std::move(locks));
            }
            for (auto& f : locks) f->Close();  // not enough free: give them back and wait
        }
        pause();
    }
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

// The C library's text for the error's errno, as strerror writes it.
std::string errnoText(const gopp::error& err) {
    if (const auto* e = gopp::errors::As<syscall::Errno>(err)) return std::strerror(e->Code);
    return err ? std::string(err.Error().view()) : std::string();
}

}  // namespace

std::optional<std::string> NotAJobserver(const std::string& path) {
    auto [fi, err] = os::Stat(path);
    if (err) return std::format("\"{}\" doesn't exist", path);
    if (!(fi->Mode() & os::ModeNamedPipe) && !(fi->Mode() & os::ModeCharDevice)) {
        return std::format("\"{}\" isn't a FIFO or character device", path);
    }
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
        out.path = last->substr(5);
    } else {
        out.warning = std::format("warning: ignoring MAKEFLAGS's jobserver --jobserver-auth={}: only --jobserver-auth=fifo:<path> is supported", *last);
    }
    return out;
}

std::variant<std::unique_ptr<Jobserver>, std::string> Jobserver::Open(const std::string& path) {
    if (auto why = NotAJobserver(path)) return *why;
    // Non-blocking, on the poller: reads and writes park the fiber.
    auto [f, err] = os::OpenFile(path, os::O_RDWR_ | syscall::O_NONBLOCK_, 0);
    if (err) return std::format("can't open \"{}\": {}", path, errnoText(err));
    int fd = -1;
    if (auto [rc, rerr] = f->SyscallConn(); !rerr) rc->Control([&](gopp::uintptr d) { fd = static_cast<int>(d); });
    return std::unique_ptr<Jobserver>(new Jobserver(path, f, fd));
}

Jobserver::Jobserver(std::string path, gopp::ptr<os::File> f, int fd) : path_(std::move(path)), f_(std::move(f)), fd_(fd) {
    std::lock_guard lock(jobserversMu);
    jobservers[fd_] = this;
}

Jobserver::~Jobserver() {
    {
        std::lock_guard lock(jobserversMu);
        jobservers.erase(fd_);
    }
    f_->Close();
}

void Jobserver::GiveBackOnSignals() {
    giveBackOnSignals.Do([] {
        // A fiber gives the bytes back, then the signal ends the process as
        // it would have.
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
            giveBackAll();
            os::signal::Reset(sig);
            syscall::Kill(os::Getpid(), sig.asSyscall().first);
        });
    });
}

void Jobserver::writeToken(unsigned char byte) {
    // Waits while the jobserver is full, for 10 s at most.
    std::lock_guard one(writing_);
    f_->SetWriteDeadline(gopp::time::Now().Add(gopp::time::Second * 10));
    gopp::byte b = byte;
    f_->Write(std::span<const gopp::byte>(&b, 1));
    f_->SetWriteDeadline(gopp::time::Time{});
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
}

JobserverGrant Jobserver::Acquire(int n) {
    n = std::max(1, n);
    std::lock_guard one(acquiring_);
    JobserverGrant g(this);
    for (;;) {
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
            if (auto [rc, err] = f_->SyscallConn(); !err) rc->Control([&](gopp::uintptr fd) { r = readToken(static_cast<int>(fd), g); });
            if (r == Read::byte) continue;
            if (r == Read::idle) idle = true;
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
