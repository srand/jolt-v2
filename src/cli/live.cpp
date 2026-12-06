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

Live::Live(gopp::io::Writer& out, bool terminal, std::function<std::size_t()> width)
    : out_(out), terminal_(terminal), width_(std::move(width)) {}

Live::~Live() { Close(); }

void Live::Print(std::string_view text) {
    if (text.empty()) return;
    std::lock_guard lock(mu_);
    if (!terminal_ || closed_) return write(std::string(text));
    write(frame(text));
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
