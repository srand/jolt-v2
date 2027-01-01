// What a terminal shows of a build below its lines (ENGINE-006 rules 14
// and 26): the transfer lines of the jobs that download or upload, and the
// text helpers that fit them, and the status line, to its width.
#pragma once

#include "download/progress.hpp"
#include "util/clock.hpp"

#include <gopp/sync.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace jolt::engine {

// The columns s takes on a terminal: a UTF-8 code point takes 1, an East
// Asian wide or fullwidth one 2, and a combining mark, a control character
// or an escape sequence (CSI, OSC) none. A byte that isn't valid UTF-8
// takes 1.
std::size_t DisplayWidth(std::string_view s);

// s cut to at most columns columns (DisplayWidth), never inside a UTF-8
// sequence or an escape sequence.
std::string CutToWidth(std::string_view s, std::size_t columns);

// The window's height on a terminal of rows rows: min(10, rows / 2)
// (ENGINE-006 rule 29).
std::size_t WindowHeight(std::size_t rows);

// The most recent lines running jobs wrote, all jobs together, in the
// order received (ENGINE-006 rule 29). Thread-safe.
class OutputWindow {
public:
    static constexpr std::size_t MaxLines = 10;

    // data is what job wrote; a line it doesn't finish stays open and is
    // continued by the job's next write.
    void Write(const std::string& job, std::string_view data);
    // The job's open line stays as it is, but its later writes are ignored.
    void End(const std::string& job);
    // The last max lines that hold a visible character (one that isn't a
    // space), as "<job>: <text>": the text after the line's last carriage
    // return (before it, while nothing has followed it), without escape codes and other control characters, a tab as a
    // space. Not cut to a width.
    std::vector<std::string> Lines(std::size_t max = MaxLines) const;

private:
    struct Entry {
        std::string job;
        std::string text;  // raw, after the last '\r' that something followed
        bool open = true;
    };
    struct JobState {
        bool ended = false;
        bool cr = false;  // the last byte written was a '\r': the open line's next text replaces it
    };

    static constexpr std::size_t MaxEntries = 64;
    static constexpr std::size_t MaxOpenBytes = 64 * 1024;

    mutable gopp::sync::Mutex mu_;
    std::deque<Entry> entries_;
    std::map<std::string, JobState> jobs_;
};

// A build's total time, or how long a job ran: 4.2 s, 42 s, 1 min 20 s or
// 1 h 2 min, rounded down (ENGINE-006 rule 12).
std::string TotalTimeText(std::chrono::duration<double> d);

// Jobs that have written nothing for an interval (ENGINE-006 rule 30).
// Thread-safe.
class SilentJobs {
public:
    using Clock = util::SteadyClock;

    // job's command starts at at.
    void Started(const std::string& job, Clock::time_point at);
    // job wrote something at at; one that isn't running is ignored.
    void Wrote(const std::string& job, Clock::time_point at);
    // job's command has ended, and its line comes.
    void Ended(const std::string& job);
    // "running <job> (<TotalTimeText(now - started)>)\n" for each job silent
    // for interval since it started, last wrote or last got a line, in the
    // order they started; each such job's mark moves forward by whole
    // intervals, to at most now.
    std::vector<std::string> Due(Clock::time_point now, Clock::duration interval);

private:
    struct Entry {
        std::string job;
        Clock::time_point started;
        Clock::time_point mark;  // started, or the last write or line
    };
    gopp::sync::Mutex mu_;
    std::vector<Entry> jobs_;  // in the order they started
};

// A job's transfer as its line shows it (ENGINE-006 rule 26).
struct TransferStatus {
    std::string name;  // the job's, as its line names it
    bool upload = false;
    std::int64_t done = 0;              // bytes
    std::optional<std::int64_t> total;  // bytes, if known
    double rate = 0;                    // bytes per second over the last 2 s
};

// A size in kB, MB or GB (powers of 1000) with three significant digits:
// "141 MB", "31.0 MB", "1.50 kB".
std::string SizeText(std::int64_t bytes);

// A transfer's line: "↓ <name> <bar> <percent>% <done>/<total> <rate>", or
// without a known total "↓ <name> <done> <rate>".
std::string TransferLine(const TransferStatus& t);

// The transfer lines of transfers in the order they started: at most 4,
// those that started first, followed by "and <n> more transfers" when
// there are more ("and 1 more transfer" for one).
std::vector<std::string> TransferLines(const std::vector<TransferStatus>& ts);

// The transfers of a build's jobs in progress, in the order they started
// (ENGINE-006 rule 26). Thread-safe.
class Transfers {
public:
    using Clock = util::SteadyClock;

    // ended is called when a transfer that was shown ends, so that its
    // line goes at once.
    explicit Transfers(std::function<void()> ended = {});

    // A job's transfer, from when it starts to when End is called with it.
    // It is shown once it has moved a byte or knows its total.
    std::shared_ptr<download::Progress> Start(const std::string& name, bool upload);
    void End(const std::shared_ptr<download::Progress>& t);

    // The transfers shown, in the order they started, as of now.
    std::vector<TransferStatus> Snapshot(Clock::time_point now = Clock::now());

    // For tests: Add and SetTotal of t at a given time.
    void AddAt(const std::shared_ptr<download::Progress>& t, std::int64_t n, Clock::time_point at);

private:
    class Transfer;
    struct Sample {
        Clock::time_point at;
        std::int64_t done;
    };

    gopp::sync::Mutex mu_;
    std::vector<std::shared_ptr<Transfer>> live_;  // in the order they started
    std::function<void()> ended_;
};

// Ends a job's transfer when it goes out of scope, if it was started.
class TransferScope {
public:
    TransferScope() = default;
    // A transfer on board, if board isn't null.
    TransferScope(Transfers* board, const std::string& name, bool upload);
    ~TransferScope() { End(); }
    TransferScope(const TransferScope&) = delete;
    TransferScope& operator=(const TransferScope&) = delete;

    // Where the transfer tells its progress; null without a board.
    const std::shared_ptr<download::Progress>& Progress() const { return progress_; }
    void End();

private:
    Transfers* board_ = nullptr;
    std::shared_ptr<download::Progress> progress_;
};

}  // namespace jolt::engine
