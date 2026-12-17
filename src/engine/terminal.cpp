#include "engine/terminal.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <format>
#include <mutex>

namespace jolt::engine {

namespace {

// A code point's columns: 0, 1 or 2.
int columnsOf(char32_t c) {
    if (c < 0x20 || (c >= 0x7f && c < 0xa0)) return 0;  // control characters
    struct Range {
        char32_t from, to;
    };
    // Combining marks and zero-width characters.
    static constexpr Range zero[] = {{0x0300, 0x036f}, {0x0483, 0x0489}, {0x0591, 0x05bd}, {0x0610, 0x061a}, {0x064b, 0x065f},
                                     {0x200b, 0x200f}, {0x2028, 0x202e}, {0x2060, 0x2064}, {0x20d0, 0x20ff}, {0xfe00, 0xfe0f},
                                     {0xfe20, 0xfe2f}, {0xfeff, 0xfeff}, {0xe0100, 0xe01ef}};
    for (const auto& r : zero) {
        if (c >= r.from && c <= r.to) return 0;
    }
    // East Asian wide and fullwidth characters, and emoji.
    static constexpr Range wide[] = {{0x1100, 0x115f}, {0x231a, 0x231b}, {0x2329, 0x232a}, {0x23e9, 0x23ec}, {0x2e80, 0x303e},
                                     {0x3041, 0x33ff}, {0x3400, 0x4dbf}, {0x4e00, 0x9fff}, {0xa000, 0xa4cf}, {0xa960, 0xa97f},
                                     {0xac00, 0xd7a3}, {0xf900, 0xfaff}, {0xfe10, 0xfe19}, {0xfe30, 0xfe6f}, {0xff00, 0xff60},
                                     {0xffe0, 0xffe6}, {0x1f300, 0x1f64f}, {0x1f900, 0x1f9ff}, {0x20000, 0x2fffd}, {0x30000, 0x3fffd}};
    for (const auto& r : wide) {
        if (c >= r.from && c <= r.to) return 2;
    }
    return 1;
}

// The length of the escape sequence that starts s (with ESC), or of as
// much of it as s holds.
std::size_t escapeLength(std::string_view s) {
    if (s.size() < 2) return s.size();
    if (s[1] == '[') {
        // CSI: parameters and intermediates, then a final byte 0x40 to 0x7e.
        for (std::size_t k = 2; k < s.size(); ++k) {
            if (s[k] >= 0x40 && s[k] <= 0x7e) return k + 1;
        }
        return s.size();
    }
    if (s[1] == ']') {
        // OSC: up to BEL or ESC \.
        for (std::size_t k = 2; k < s.size(); ++k) {
            if (s[k] == '\a') return k + 1;
            if (s[k] == '\x1b' && k + 1 < s.size() && s[k + 1] == '\\') return k + 2;
        }
        return s.size();
    }
    return 2;
}

// The UTF-8 sequence that starts s: its length and code point, or 1 and
// nothing for a byte that doesn't start a valid one.
std::pair<std::size_t, std::optional<char32_t>> decode(std::string_view s) {
    auto b = static_cast<unsigned char>(s[0]);
    std::size_t n;
    char32_t c;
    if (b < 0x80) return {1, b};
    if ((b & 0xe0) == 0xc0) {
        n = 2;
        c = b & 0x1f;
    } else if ((b & 0xf0) == 0xe0) {
        n = 3;
        c = b & 0x0f;
    } else if ((b & 0xf8) == 0xf0) {
        n = 4;
        c = b & 0x07;
    } else {
        return {1, std::nullopt};
    }
    if (s.size() < n) return {1, std::nullopt};
    for (std::size_t k = 1; k < n; ++k) {
        auto x = static_cast<unsigned char>(s[k]);
        if ((x & 0xc0) != 0x80) return {1, std::nullopt};
        c = (c << 6) | (x & 0x3f);
    }
    return {n, c};
}

// Walks s, calling f with each piece (a code point, an escape sequence or
// an invalid byte) and its columns; stops when f returns false.
template <typename F>
void pieces(std::string_view s, F&& f) {
    for (std::size_t k = 0; k < s.size();) {
        std::size_t n;
        int cols;
        if (s[k] == '\x1b') {
            n = escapeLength(s.substr(k));
            cols = 0;
        } else {
            auto [len, c] = decode(s.substr(k));
            n = len;
            cols = c ? columnsOf(*c) : 1;
        }
        if (!f(s.substr(k, n), cols)) return;
        k += n;
    }
}

// s without escape sequences and control characters; a tab becomes a space.
std::string stripControl(std::string_view s) {
    std::string out;
    for (std::size_t k = 0; k < s.size();) {
        if (s[k] == '\x1b') {
            k += escapeLength(s.substr(k));
            continue;
        }
        auto [n, c] = decode(s.substr(k));
        if (!c) {
            out += s[k];  // not UTF-8: kept, as DisplayWidth counts it
        } else if (*c == '\t') {
            out += ' ';
        } else if (*c >= 0x20 && !(*c >= 0x7f && *c < 0xa0)) {
            out += s.substr(k, n);
        }
        k += n;
    }
    return out;
}

// v with three significant digits; v >= 0, and under 999.5.
std::string threeDigits(double v) {
    if (v == 0) return "0";
    if (v >= 99.95) return std::format("{:.0f}", v);
    if (v >= 9.995) return std::format("{:.1f}", v);
    if (v >= 0.9995) return std::format("{:.2f}", v);
    return std::format("{:.3f}", v);
}

struct Unit {
    double divisor;
    const char* name;
};

// The unit bytes are written in: the largest whose number, with three
// significant digits, is under 1000; kB for anything under 1 kB.
Unit unitOf(double bytes) {
    if (bytes < 999.5e3) return {1e3, "kB"};
    if (bytes < 999.5e6) return {1e6, "MB"};
    return {1e9, "GB"};
}

// A rate: three significant digits, as sizes are, as "12.0 MB/s"
// (ENGINE-006 rule 26).
std::string rateText(double rate) {
    rate = std::max(0.0, rate);
    Unit u = unitOf(rate);
    return std::format("{} {}/s", threeDigits(rate / u.divisor), u.name);
}

// A bar 15 characters wide, frac of it done: "━━━╸───────────".
std::string bar(double frac) {
    constexpr int width = 15;
    frac = std::clamp(frac, 0.0, 1.0);
    double cells = frac * width;
    int full = static_cast<int>(std::floor(cells));
    std::string s;
    for (int k = 0; k < full; ++k) s += "━";
    if (full < width) {
        s += cells > full ? "╸" : "─";
        for (int k = full + 1; k < width; ++k) s += "─";
    }
    return s;
}

}  // namespace

std::size_t DisplayWidth(std::string_view s) {
    std::size_t w = 0;
    pieces(s, [&](std::string_view, int cols) {
        w += static_cast<std::size_t>(cols);
        return true;
    });
    return w;
}

std::string CutToWidth(std::string_view s, std::size_t columns) {
    std::string out;
    std::size_t w = 0;
    pieces(s, [&](std::string_view piece, int cols) {
        if (w + static_cast<std::size_t>(cols) > columns) return false;
        w += static_cast<std::size_t>(cols);
        out += piece;
        return true;
    });
    return out;
}

std::size_t WindowHeight(std::size_t rows) { return std::min(OutputWindow::MaxLines, rows / 2); }

void OutputWindow::Write(const std::string& job, std::string_view data) {
    if (data.empty()) return;
    std::lock_guard lock(mu_);
    JobState& st = jobs_[job];
    if (st.ended) return;
    auto open = [&]() -> Entry* {
        for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
            if (it->open && it->job == job) return &*it;
        }
        return nullptr;
    };
    auto openOrNew = [&]() -> Entry& {
        if (Entry* e = open()) return *e;
        entries_.push_back({job, {}, true});
        if (entries_.size() > MaxEntries) entries_.pop_front();
        return entries_.back();
    };
    for (std::size_t k = 0; k < data.size();) {
        char c = data[k];
        if (c == '\n' || (c == '\r' && k + 1 < data.size() && data[k + 1] == '\n')) {
            // A line end ("\r\n" too).
            k += (c == '\r') ? 2 : 1;
            if (Entry* e = open()) {
                if (st.cr) e->text = st.before;  // "\r" ended the previous write, "\n" starts this one
                if (stripControl(e->text).find_first_not_of(' ') == std::string::npos) {
                    // A line without a visible character is never shown: it doesn't take a place.
                    std::erase_if(entries_, [e](const Entry& x) { return &x == e; });
                } else {
                    e->open = false;
                }
            }
            st.cr = false;
            st.before.clear();
        } else if (c == '\r') {
            ++k;
            if (Entry* e = open()) {
                if (!st.cr) st.before = std::move(e->text);
                e->text.clear();
                st.cr = true;
            }
        } else {
            std::size_t n = 1;
            while (k + n < data.size() && data[k + n] != '\n' && data[k + n] != '\r') ++n;
            Entry& e = openOrNew();
            if (e.text.size() < MaxOpenBytes) e.text.append(data.substr(k, std::min(n, MaxOpenBytes - e.text.size())));
            st.cr = false;
            st.before.clear();
            k += n;
        }
    }
}

std::string TotalTimeText(std::chrono::duration<double> d) {
    double s = std::max(0.0, d.count());
    if (s < 10) return std::format("{:.1f} s", std::floor(s * 10) / 10);
    auto whole = static_cast<long long>(s);
    if (whole < 60) return std::format("{} s", whole);
    if (whole < 3600) return std::format("{} min {} s", whole / 60, whole % 60);
    return std::format("{} h {} min", whole / 3600, whole % 3600 / 60);
}

void SilentJobs::Started(const std::string& job, Clock::time_point at) {
    std::lock_guard lock(mu_);
    for (auto& e : jobs_) {
        if (e.job == job) {
            e.started = e.mark = at;
            return;
        }
    }
    jobs_.push_back({job, at, at});
}

void SilentJobs::Wrote(const std::string& job, Clock::time_point at) {
    std::lock_guard lock(mu_);
    for (auto& e : jobs_) {
        if (e.job == job) {
            e.mark = at;
            return;
        }
    }
}

void SilentJobs::Ended(const std::string& job) {
    std::lock_guard lock(mu_);
    std::erase_if(jobs_, [&](const Entry& e) { return e.job == job; });
}

std::vector<std::string> SilentJobs::Due(Clock::time_point now, Clock::duration interval) {
    std::lock_guard lock(mu_);
    std::vector<std::string> out;
    for (auto& e : jobs_) {
        if (now - e.mark < interval) continue;
        out.push_back(std::format("running {} ({})\n", e.job, TotalTimeText(std::chrono::duration<double>(now - e.started))));
        // At a whole multiple of the interval from the mark, so the lines
        // don't drift; one line per call, however late.
        e.mark += interval * ((now - e.mark) / interval);
    }
    return out;
}

void OutputWindow::End(const std::string& job) {
    std::lock_guard lock(mu_);
    jobs_[job].ended = true;
}

std::vector<std::string> OutputWindow::Lines(std::size_t max) const {
    std::lock_guard lock(mu_);
    std::vector<std::string> out;
    for (auto it = entries_.rbegin(); it != entries_.rend() && out.size() < max; ++it) {
        std::string text = stripControl(it->text);
        if (text.find_first_not_of(' ') == std::string::npos) continue;
        out.push_back(it->job + ": " + text);
    }
    std::ranges::reverse(out);
    return out;
}

std::string SizeText(std::int64_t bytes) {
    double b = static_cast<double>(std::max<std::int64_t>(0, bytes));
    Unit u = unitOf(b);
    return std::format("{} {}", threeDigits(b / u.divisor), u.name);
}

std::string TransferLine(const TransferStatus& t) {
    const char* arrow = t.upload ? "↑" : "↓";
    if (!t.total) return std::format("{} {} {} {}", arrow, t.name, SizeText(t.done), rateText(t.rate));
    const std::int64_t total = std::max<std::int64_t>(0, *t.total);
    const std::int64_t done = std::clamp<std::int64_t>(t.done, 0, total);
    double frac = total > 0 ? static_cast<double>(done) / static_cast<double>(total) : 1.0;
    std::int64_t percent = total > 0 ? done * 100 / total : 100;
    Unit u = unitOf(static_cast<double>(total));
    return std::format("{} {} {} {}% {}/{} {}", arrow, t.name, bar(frac), percent, threeDigits(static_cast<double>(done) / u.divisor),
                       SizeText(total), rateText(t.rate));
}

std::vector<std::string> TransferLines(const std::vector<TransferStatus>& ts) {
    constexpr std::size_t shown = 4;
    std::vector<std::string> out;
    for (std::size_t k = 0; k < ts.size() && k < shown; ++k) out.push_back(TransferLine(ts[k]));
    if (ts.size() == shown + 1) out.push_back("and 1 more transfer");
    else if (ts.size() > shown) out.push_back(std::format("and {} more transfers", ts.size() - shown));
    return out;
}

// ---- Transfers

class Transfers::Transfer final : public download::Progress {
public:
    Transfer(std::string name, bool upload, Clock::time_point at) : name_(std::move(name)), upload_(upload) { samples_.push_back({at, 0}); }

    void Add(std::int64_t n) override { addAt(n, Clock::now()); }
    void SetTotal(std::int64_t n) override {
        std::lock_guard lock(mu_);
        total_ = n;
        shown_ = true;
    }

    void addAt(std::int64_t n, Clock::time_point at) {
        std::lock_guard lock(mu_);
        done_ = std::max<std::int64_t>(0, done_ + n);
        if (n > 0) shown_ = true;
        // A sample every 100 ms at most, for the rate.
        if (at - samples_.back().at >= std::chrono::milliseconds(100)) samples_.push_back({at, done_});
    }

    bool shown() {
        std::lock_guard lock(mu_);
        return shown_;
    }

    std::optional<TransferStatus> status(Clock::time_point now) {
        std::lock_guard lock(mu_);
        if (!shown_) return std::nullopt;
        // The rate since the newest sample at least 2 s old, or since the
        // transfer started if it is younger.
        const auto window = std::chrono::seconds(2);
        while (samples_.size() >= 2 && samples_[1].at <= now - window) samples_.pop_front();
        TransferStatus s;
        s.name = name_;
        s.upload = upload_;
        s.done = done_;
        s.total = total_;
        const Sample& base = samples_.front();
        double dt = std::chrono::duration<double>(now - base.at).count();
        if (dt >= 0.05) s.rate = std::max(0.0, static_cast<double>(done_ - base.done) / dt);
        return s;
    }

private:
    gopp::sync::Mutex mu_;
    std::string name_;
    bool upload_;
    std::int64_t done_ = 0;
    std::optional<std::int64_t> total_;
    bool shown_ = false;
    std::deque<Sample> samples_;
};

Transfers::Transfers(std::function<void()> ended) : ended_(std::move(ended)) {}

std::shared_ptr<download::Progress> Transfers::Start(const std::string& name, bool upload) {
    auto t = std::make_shared<Transfer>(name, upload, Clock::now());
    std::lock_guard lock(mu_);
    live_.push_back(t);
    return t;
}

void Transfers::End(const std::shared_ptr<download::Progress>& p) {
    bool shown = false;
    {
        std::lock_guard lock(mu_);
        auto it = std::find_if(live_.begin(), live_.end(), [&](const auto& t) { return t.get() == p.get(); });
        if (it == live_.end()) return;
        shown = (*it)->shown();
        live_.erase(it);
    }
    if (shown && ended_) ended_();
}

std::vector<TransferStatus> Transfers::Snapshot(Clock::time_point now) {
    std::vector<std::shared_ptr<Transfer>> live;
    {
        std::lock_guard lock(mu_);
        live = live_;
    }
    std::vector<TransferStatus> out;
    for (const auto& t : live) {
        if (auto s = t->status(now)) out.push_back(std::move(*s));
    }
    return out;
}

void Transfers::AddAt(const std::shared_ptr<download::Progress>& t, std::int64_t n, Clock::time_point at) {
    static_cast<Transfer&>(*t).addAt(n, at);
}

TransferScope::TransferScope(Transfers* board, const std::string& name, bool upload) : board_(board) {
    if (board_) progress_ = board_->Start(name, upload);
}

void TransferScope::End() {
    if (board_ && progress_) board_->End(progress_);
    board_ = nullptr;
}

}  // namespace jolt::engine
