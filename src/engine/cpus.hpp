// The machine's CPU limit and memory threshold (ENGINE-005), shared by every
// Jolt build and worker on the machine.
#pragma once

#include <gopp/os.hpp>
#include <gopp/sync.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::engine {

// The machine's logical CPUs, whatever this process's CPU affinity
// (ENGINE-005).
int LogicalCpus();

class BuildCpus;
class Jobserver;

// CPUs of one build's -j limit held by one job (ENGINE-005): given back when
// it goes out of scope.
class BuildCpuGrant {
public:
    BuildCpuGrant() = default;
    BuildCpuGrant(BuildCpus* owner, int n) : owner_(owner), n_(n) {}
    BuildCpuGrant(BuildCpuGrant&& o) noexcept : owner_(o.owner_), n_(o.n_) { o.owner_ = nullptr; }
    BuildCpuGrant& operator=(BuildCpuGrant&& o) noexcept;
    BuildCpuGrant(const BuildCpuGrant&) = delete;
    BuildCpuGrant& operator=(const BuildCpuGrant&) = delete;
    ~BuildCpuGrant() { Release(); }

    int Count() const { return owner_ ? n_ : 0; }
    void Release();

private:
    BuildCpus* owner_ = nullptr;
    int n_ = 0;
};

// Slots of an external jobserver held by one job (ENGINE-005): the jolt
// process's implicit slot, or not, and the bytes read from the jobserver,
// written back when it goes out of scope.
class JobserverGrant {
public:
    JobserverGrant() = default;
    explicit JobserverGrant(Jobserver* owner) : owner_(owner) {}
    JobserverGrant(JobserverGrant&& o) noexcept
        : owner_(o.owner_), implicit_(o.implicit_), counted_(o.counted_), tokens_(std::move(o.tokens_)) {
        o.owner_ = nullptr;
        o.tokens_.clear();
    }
    JobserverGrant& operator=(JobserverGrant&& o) noexcept;
    JobserverGrant(const JobserverGrant&) = delete;
    JobserverGrant& operator=(const JobserverGrant&) = delete;
    ~JobserverGrant() { Release(); }

    // Slots held: the implicit one and one per byte.
    int Count() const { return owner_ ? (implicit_ ? 1 : 0) + static_cast<int>(tokens_.size()) : 0; }
    void Release();

private:
    friend class Jobserver;
    struct Token {
        unsigned char byte;
        int slot;  // where the signal handler finds it; -1 if it isn't there
    };
    Jobserver* owner_ = nullptr;
    bool implicit_ = false;
    bool counted_ = false;  // counted as a job of the build that holds slots
    std::vector<Token> tokens_;
};

namespace detail {
struct CpuSlotsState;
}

// CPUs held by one job: released when it goes out of scope. Each is a CPU
// number, which the sandbox pins the job's command to (SANDBOX-002). It
// also holds the job's CPUs of its build's -j limit, or its slots of the
// jobserver, if the build has one.
class CpuGrant {
public:
    CpuGrant() = default;
    // The CPUs of the machine's slots held, which go back to owner.
    CpuGrant(std::vector<int> cpus, std::shared_ptr<detail::CpuSlotsState> owner, std::vector<int> slots)
        : cpus_(std::move(cpus)), owner_(std::move(owner)), slots_(std::move(slots)) {}
    CpuGrant(CpuGrant&& o) noexcept
        : cpus_(std::move(o.cpus_)), owner_(std::move(o.owner_)), slots_(std::move(o.slots_)), build_(std::move(o.build_)),
          jobserver_(std::move(o.jobserver_)) {
        o.owner_.reset();
        o.slots_.clear();
    }
    CpuGrant& operator=(CpuGrant&& o) noexcept;
    CpuGrant(const CpuGrant&) = delete;
    CpuGrant& operator=(const CpuGrant&) = delete;
    ~CpuGrant();

    const std::vector<int>& Cpus() const { return cpus_; }
    // Keeps the build's CPUs until this grant's are released.
    void Hold(BuildCpuGrant build) { build_ = std::move(build); }
    // Keeps the jobserver's slots until this grant's CPUs are released.
    void Hold(JobserverGrant slots) { jobserver_ = std::move(slots); }

private:
    void release();

    std::vector<int> cpus_;
    std::shared_ptr<detail::CpuSlotsState> owner_;  // where the slots go back
    std::vector<int> slots_;                         // the machine's slots held, locked
    BuildCpuGrant build_;
    JobserverGrant jobserver_;
};

// One build's limit, jolt build -j <n> (ENGINE-005): its jobs that execute
// commands on the client's machine together take at most n CPUs, on top of
// the machine's CPU limit. Counted in this process only.
class BuildCpus {
public:
    explicit BuildCpus(int limit) : limit_(limit < 1 ? 1 : limit) {}
    int Limit() const { return limit_; }
    // CPUs held now, by every job of the build.
    int Held();

    // Waits until n CPUs (at most the limit) of the build's limit are free
    // and takes them. A job that has waited longer than starvation holds
    // back the build's others until it has its CPUs; several such jobs get
    // them in the order they started to wait, as the machine's limit does.
    // Gives up, with no CPUs, once abandoned says so (ENGINE-003 rule 14).
    BuildCpuGrant Acquire(int n, std::chrono::seconds starvation = std::chrono::seconds(60), const std::function<bool()>& abandoned = {},
                          std::optional<std::chrono::steady_clock::time_point> since = std::nullopt);
    // Takes one CPU of the build's limit if one is free and no job is held
    // back waiting for its CPUs, without waiting (ENGINE-005 rule 14).
    std::optional<BuildCpuGrant> TryAcquire();

private:
    friend class BuildCpuGrant;
    void release(int n);

    gopp::sync::Mutex mu_;
    int limit_;
    int held_ = 0;
    std::uint64_t next_ = 0;               // the next waiter's number
    std::vector<std::uint64_t> starving_;  // waiters held back too long, oldest first
};

// An external jobserver, as GNU make and ninja use (ENGINE-005): a FIFO, or
// a character device that behaves like one, holding one byte per free slot.
// On Windows a named semaphore, as GNU make's is there, holding one count
// per free slot (rule 23). The jolt process owns one implicit slot besides.
class Jobserver {
public:
    // Opens path, which must be a FIFO or a character device (on Windows,
    // the name of a semaphore); the reason if it can't be used.
    static std::variant<std::unique_ptr<Jobserver>, std::string> Open(const std::string& path);
    ~Jobserver();
    Jobserver(const Jobserver&) = delete;
    Jobserver& operator=(const Jobserver&) = delete;

    const std::string& Path() const { return path_; }

    // Takes n slots (at least 1) for a job: the implicit slot if it is free,
    // and a byte from the jobserver for each other (a count of the
    // semaphore on Windows). A job that can't get n
    // runs once no other job holds slots, on those it holds then. Jobs take
    // their slots one at a time, so that none waits holding part of them
    // while another does too. Gives up, with no slots, once abandoned says
    // so (ENGINE-003 rule 14).
    JobserverGrant Acquire(int n, const std::function<bool()>& abandoned = {});

    // From now on, SIGINT and SIGTERM first give back every slot that a
    // Jobserver of this process holds, then end the process as they would
    // have. Only for a signal that the process doesn't ignore.
    static void GiveBackOnSignals();

private:
    friend class JobserverGrant;
#if defined(_WIN32)
    Jobserver(std::string path, std::uintptr_t semaphore, int id);
#else
    Jobserver(std::string path, gopp::ptr<gopp::os::File> f, int fd);
#endif
    void release(JobserverGrant& g);
    // A byte read from fd, f_'s descriptor, into g without waiting; none for
    // now, or none at all (the end of the file or an error).
    enum class Read { byte, none, idle };
    Read readToken(int fd, JobserverGrant& g);

public:
    // Writes byte back, waiting while the jobserver is full.
    void writeToken(unsigned char byte);

private:

    std::string path_;
#if defined(_WIN32)
    std::uintptr_t semaphore_;  // the semaphore's handle
    int fd_;                    // a number that names it to the signal handling
#else
    gopp::ptr<gopp::os::File> f_;  // non-blocking, on the poller
    int fd_;                       // f_'s descriptor, which names it to the signal handling
#endif
    gopp::sync::Mutex acquiring_;  // one job takes slots at a time
    gopp::sync::Mutex writing_;    // one token is written back at a time
    gopp::sync::Mutex mu_;
    bool implicit_free_ = true;
    int holders_ = 0;  // jobs that hold slots
};

// MAKEFLAGS's jobserver (ENGINE-005): the path of the last
// --jobserver-auth=fifo:<path>, if any. Another form, such as <r>,<w>
// (inherited file descriptors), isn't supported: a warning instead. On
// Windows (windows), the semaphore's name of the last
// --jobserver-auth=<name>, a value without the fifo: prefix, which is
// warned about there instead (rule 23).
struct MakeflagsJobserver {
    std::optional<std::string> path;
    std::optional<std::string> warning;
};
MakeflagsJobserver ParseMakeflags(const std::string& makeflags, bool windows);
inline MakeflagsJobserver ParseMakeflags(const std::string& makeflags) {
#if defined(_WIN32)
    return ParseMakeflags(makeflags, true);
#else
    return ParseMakeflags(makeflags, false);
#endif
}

// Why path can't be a jobserver: it doesn't exist or isn't a FIFO or a
// character device (ENGINE-005); on Windows, no semaphore has that name
// (rule 23). Nothing if it can.
std::optional<std::string> NotAJobserver(const std::string& path);

// The CPU limit: by default one slot per logical CPU, counted across every
// process on the machine through lock files in dir, which the kernel
// releases if a process dies. The first process to use dir records its
// limit there, and every process uses the recorded limit; a process
// replaces it with its own if no job holds a CPU when it starts
// (ENGINE-005).
//
// The slot files stay open, one descriptor per slot for the process, and
// the jobs of a process that wait for CPUs don't each poll them: one of
// them at a time takes free slots for all of them, in the order they began
// to wait, whenever a slot of the process is given back or a job begins to
// wait, and every 20 ms for the slots of other processes.
class CpuSlots {
public:
    explicit CpuSlots(std::string dir = DefaultDir(), std::optional<int> limit = std::nullopt);

    // The one place of the machine, whatever TMPDIR: /tmp/jolt-cpu-slots
    // (%ProgramData%\jolt\cpu-slots on Windows).
    static std::string DefaultDir();
    // The limit in use: the recorded one, or this process's if none is.
    int Limit() const;
    // This process's own limit: configured, or the logical CPUs.
    int Configured() const { return configured_; }
    // A warning naming both limits, if this process's isn't the recorded
    // one, which it uses instead.
    const std::optional<std::string>& Warning() const { return warning_; }
    // Why no CPU can be taken, if the lock files can't be opened: Acquire
    // would wait forever. A job of a macOS sandbox, which hides /tmp, that
    // starts jolt is one case.
    const std::optional<std::string>& Unusable() const { return unusable_; }

    // Waits until n CPUs (at most the limit) are free and takes them. A job
    // that has waited longer than starvation holds back the others until it
    // has its CPUs (ENGINE-005). Also waits while available memory is below
    // the threshold. Gives up, with no CPUs, once abandoned says so: a job
    // cancelled while it waits, as an interrupt cancels it, ends at once
    // (ENGINE-003 rule 14), checked every 20 ms.
    // since, if set, is when the job became ready, where that was before
    // it asked: its wait counts from then.
    CpuGrant Acquire(int n, std::chrono::seconds starvation = std::chrono::seconds(60), const std::function<bool()>& abandoned = {},
                     std::optional<std::chrono::steady_clock::time_point> since = std::nullopt);
    // Takes one CPU if one is free and no job is held back waiting for its
    // CPUs, without waiting, whatever the available memory: for a thread
    // that hashes files for the workspace index (ENGINE-005 rule 14).
    std::optional<CpuGrant> TryAcquire();

private:
    std::string dir_;
    int configured_;
    std::optional<std::string> warning_, unusable_;
    std::shared_ptr<detail::CpuSlotsState> state_;  // the open slots and the waiting jobs
};

// The CPUs of a job that executes commands and declares cpus (DSL-014):
// first of its build's -j limit, if build isn't null, or else of the
// jobserver, if jobserver isn't null, then of the machine's CPU limit
// (ENGINE-005). It gets at most the smallest of the limits. Once abandoned
// says so, it stops waiting and gets none (ENGINE-003 rule 14).
// since, if set, is when the job became ready, where that was before it
// asked (JobTurns): the 60 s after which it holds back the others (rule
// 18) count from then, for the build's CPUs with -j and otherwise for the
// machine's; not with a jobserver, whose slots it waits for first.
CpuGrant AcquireCpus(CpuSlots& machine, BuildCpus* build, std::int64_t cpus,
                     std::chrono::seconds starvation = std::chrono::seconds(60), Jobserver* jobserver = nullptr,
                     const std::function<bool()>& abandoned = {},
                     std::optional<std::chrono::steady_clock::time_point> since = std::nullopt);

// The turns of the jobs that execute commands on this machine, in one
// process (ENGINE-005): a job takes one when it starts, before it works
// out its fingerprint and its sandbox, and has it until it has its CPUs.
// At most width jobs have one at a time, in the order they asked, so that
// of thousands of ready jobs only those that may get CPUs soon are
// prepared and wait for them, and the others wait holding next to
// nothing. The order CPUs are given in is the one the jobs became ready
// in, as rule 18 gives them once they have waited 60 s.
class JobTurns {
public:
    // width is asked for when the first turn is taken, and is at least 1.
    explicit JobTurns(std::function<int()> width);
    explicit JobTurns(int width);

    struct State;
    class Turn {
    public:
        Turn() = default;
        Turn(std::shared_ptr<State> st, std::chrono::steady_clock::time_point asked) : st_(std::move(st)), asked_(asked) {}
        Turn(Turn&& o) noexcept : st_(std::move(o.st_)), asked_(o.asked_) { o.st_ = nullptr; }
        Turn& operator=(Turn&& o) noexcept {
            if (this != &o) {
                Leave();
                st_ = std::move(o.st_);
                o.st_ = nullptr;
                asked_ = o.asked_;
            }
            return *this;
        }
        ~Turn() { Leave(); }
        // Whether it is had still.
        explicit operator bool() const { return st_ != nullptr; }
        // Gives it up: the job that has waited longest for one has it.
        void Leave();
        // When its job asked for it.
        std::chrono::steady_clock::time_point Asked() const { return asked_; }

    private:
        std::shared_ptr<State> st_;
        std::chrono::steady_clock::time_point asked_{};
    };
    // Waits for a turn. Nothing once abandoned says so, as a job cancelled
    // while it waits for its CPUs gets none (ENGINE-003 rule 14).
    std::optional<Turn> Take(const std::function<bool()>& abandoned = {});
    // The jobs that have a turn and those that wait for one, for tests.
    int Held() const;
    int Waiting() const;

private:
    std::shared_ptr<State> st_;
};

// Whether available memory is at least the threshold: 10% of total RAM
// (ENGINE-005).
bool EnoughMemory();

// This machine's memory and what of it is available, in bytes; 0 for one
// that can't be read.
struct MachineMemory {
    std::uint64_t total = 0;
    std::uint64_t available = 0;
};
MachineMemory ReadMachineMemory();

}  // namespace jolt::engine
