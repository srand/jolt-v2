#include "cli/live.hpp"

#include "engine/terminal.hpp"

#include <format>
#include <mutex>

namespace jolt::cli {

namespace {

constexpr std::string_view syncBegin = "\x1b[?2026h";  // synchronized output (DEC mode 2026)
constexpr std::string_view syncEnd = "\x1b[?2026l";
constexpr std::string_view hideCursor = "\x1b[?25l";
constexpr std::string_view showCursor = "\x1b[?25h";
constexpr std::string_view clearToEnd = "\x1b[J";   // from the cursor to the end of the screen
constexpr std::string_view clearLine = "\x1b[K";    // from the cursor to the end of its row

}  // namespace

Live::Live(gopp::io::Writer& out, bool terminal, std::function<std::size_t()> width, gopp::io::Writer& err, bool red,
           bool grey)
    : out_(out), terminal_(terminal), width_(std::move(width)), err_(err), red_(red), grey_(grey) {}

namespace {

std::string colour(std::string_view code, std::string_view text) {
    std::string s;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t nl = text.find('\n', at);
        const std::size_t end = nl == std::string_view::npos ? text.size() : nl;
        s += code;
        s += text.substr(at, end - at);
        s += "\x1b[0m";
        if (nl == std::string_view::npos) break;
        s += '\n';
        at = nl + 1;
    }
    return s;
}

}  // namespace

std::string Red(std::string_view text) { return colour("\x1b[31m", text); }

std::string Grey(std::string_view text) { return colour("\x1b[90m", text); }

Live::~Live() { Close(); }

void Live::Print(std::string_view text) {
    if (text.empty()) return;
    std::lock_guard lock(mu_);
    if (!terminal_ || closed_) return write(std::string(text));
    write(frame(text));
}

void Live::PrintJob(std::string_view line, const std::vector<sandbox::OutputPart>& output) {
    // What goes on each stream, in order: on stderr false or true.
    std::vector<std::pair<bool, std::string>> writes;
    auto add = [&](bool to_stderr, std::string bytes) {
        if (bytes.empty()) return;
        if (!writes.empty() && writes.back().first == to_stderr) {
            writes.back().second += bytes;
        } else {
            writes.emplace_back(to_stderr, std::move(bytes));
        }
    };
    add(false, std::string(line));
    for (std::size_t k = 0; k < output.size(); ++k) {
        std::string data = output[k].data;
        if (k + 1 == output.size() && !data.empty() && !data.ends_with('\n')) data += '\n';
        if (output[k].to_stderr && red_) data = Red(data);
        else if (!output[k].to_stderr && grey_) data = Grey(data);
        add(output[k].to_stderr, std::move(data));
    }
    if (writes.empty()) return;
    std::lock_guard lock(mu_);
    auto put = [&](bool to_stderr, const std::string& bytes) {
        if (bytes.empty()) return;
        (void)(to_stderr ? err_ : out_).Write(gopp::as_bytes(std::string_view(bytes)));
    };
    if (!terminal_ || closed_) {
        for (const auto& [to_stderr, bytes] : writes) put(to_stderr, bytes);
        return;
    }
    // The region erased, the line and output written, and the region drawn
    // again, within one synchronized update.
    std::string b(syncBegin);
    if (!shown_.empty()) {
        b += '\r';
        if (shown_.size() > 1) b += std::format("\x1b[{}A", shown_.size() - 1);
        b += clearToEnd;
        shown_.clear();
    }
    for (auto& [to_stderr, bytes] : writes) {
        if (!to_stderr) {
            b += bytes;
            continue;
        }
        put(false, b);
        b.clear();
        put(true, bytes);
    }
    // Drawn again from the row after the output, which ends with a
    // newline.
    std::string redraw = frame({});
    b += redraw.empty() ? std::string(syncEnd) : redraw;
    put(false, b);
}

void Live::Update(std::vector<std::string> lines) {
    if (!terminal_) return;
    std::lock_guard lock(mu_);
    if (closed_) return;
    lines_ = std::move(lines);
    write(frame({}));
}

void Live::Close() {
    if (!terminal_) return;
    std::lock_guard lock(mu_);
    if (closed_) return;
    closed_ = true;
    lines_.clear();
    write(frame({}));
}

std::string Live::frame(std::string_view text) {
    std::size_t cols = width_ ? width_() : 0;
    if (cols == 0) cols = 80;
    // One column to spare: a line that fills the last column leaves some
    // terminals' cursor on the next row.
    const std::size_t max = cols > 1 ? cols - 1 : 1;
    std::vector<std::string> cut;
    for (const auto& l : lines_) cut.push_back(engine::CutToWidth(l, max));
    const bool restore = closed_ && hidden_;
    if (text.empty() && cut == shown_ && !restore) return {};
    std::string b(syncBegin);
    if (!cut.empty() && !hidden_) {
        b += hideCursor;
        hidden_ = true;
    }
    // To the first row of the region shown, which no line wraps.
    if (!shown_.empty()) {
        b += '\r';
        if (shown_.size() > 1) b += std::format("\x1b[{}A", shown_.size() - 1);
    }
    if (!text.empty()) {
        if (!shown_.empty()) b += clearToEnd;
        b += text;
        if (!text.ends_with('\n')) b += '\n';
    }
    // Each line over the row it goes on, the rest of the row cleared; what
    // is below the last cleared.
    for (std::size_t k = 0; k < cut.size(); ++k) {
        b += cut[k];
        if (k + 1 < cut.size()) {
            b += clearLine;
            b += '\n';
        }
    }
    if (!cut.empty() || (text.empty() && !shown_.empty())) b += clearToEnd;
    if (restore) {
        b += showCursor;
        hidden_ = false;
    }
    b += syncEnd;
    shown_ = std::move(cut);
    return b;
}

void Live::write(const std::string& bytes) {
    if (bytes.empty()) return;
    (void)out_.Write(gopp::as_bytes(std::string_view(bytes)));
}

}  // namespace jolt::cli
