#include "cli/console.hpp"

#include "engine/sigexit.hpp"

#if defined(_WIN32)
#include <gopp/sys/windows.hpp>
#endif

namespace jolt::cli {

using namespace gopp;

#if defined(_WIN32)

std::optional<std::uint32_t> EnableVirtualTerminal(os::File& f) {
    const auto h = windows::Handle(f.Fd());
    uint32 mode = 0;
    if (windows::GetConsoleMode(h, &mode)) return std::nullopt;  // not a console
    if (mode & windows::ENABLE_VIRTUAL_TERMINAL_PROCESSING_) return mode;
    if (windows::SetConsoleMode(h, mode | windows::ENABLE_VIRTUAL_TERMINAL_PROCESSING_)) return std::nullopt;
    return mode;
}

void RestoreConsoleMode(os::File& f, std::uint32_t mode) { (void)windows::SetConsoleMode(windows::Handle(f.Fd()), mode); }

NoEcho::NoEcho(os::File& f, bool on) {
    if (!on) return;
    const auto h = windows::Handle(f.Fd());
    uint32 mode = 0;
    if (windows::GetConsoleMode(h, &mode)) return;
    if (!(mode & windows::ENABLE_ECHO_INPUT_)) return;
    if (windows::SetConsoleMode(h, mode & ~windows::ENABLE_ECHO_INPUT_)) return;
    f_ = &f;
    saved_ = mode;
    active_ = true;
}

NoEcho::~NoEcho() {
    if (active_) (void)windows::SetConsoleMode(windows::Handle(f_->Fd()), saved_);
}

#else

namespace {
#if defined(__APPLE__)
constexpr auto GetTermios = unix::TIOCGETA_, SetTermios = unix::TIOCSETA_;
#else
constexpr auto GetTermios = unix::TCGETS_, SetTermios = unix::TCSETS_;
#endif
}  // namespace

std::optional<std::uint32_t> EnableVirtualTerminal(os::File&) { return std::nullopt; }

void RestoreConsoleMode(os::File&, std::uint32_t) {}

NoEcho::NoEcho(os::File& f, bool on) {
    if (!on) return;
    const int fd = static_cast<int>(f.Fd());
    auto [saved, gerr] = unix::IoctlGetTermios(fd, GetTermios);
    if (gerr) return;
    saved_ = saved;
    unix::Termios t = saved_;
    t.Lflag &= ~unix::ECHO_;
    f_ = &f;
    active_ = !unix::IoctlSetTermios(fd, SetTermios, &t);
}

NoEcho::~NoEcho() {
    if (active_) (void)unix::IoctlSetTermios(static_cast<int>(f_->Fd()), SetTermios, &saved_);
}

#endif

Terminal::Terminal(os::File& out, bool out_terminal, os::File& err, bool err_terminal) {
#if defined(_WIN32)
    // A console's escape codes need its virtual terminal processing. stdout
    // and stderr may be the same console: each handle's mode is kept, and
    // put back in the reverse order.
    if (out_terminal) {
        if (auto m = EnableVirtualTerminal(out)) {
            saved_[0] = Saved{static_cast<std::uintptr_t>(out.Fd()), *m};
            out_ = true;
        }
    }
    if (err_terminal) {
        if (auto m = EnableVirtualTerminal(err)) {
            saved_[1] = Saved{static_cast<std::uintptr_t>(err.Fd()), *m};
            err_ = true;
        }
    }
    if (saved_[0] || saved_[1]) at_exit_ = engine::AtSignalExit([this] { Restore(); }, /*last=*/true);
#else
    (void)out;
    (void)err;
    out_ = out_terminal;
    err_ = err_terminal;
#endif
}

Terminal::~Terminal() {
    Restore();
    if (at_exit_) engine::RemoveAtSignalExit(*at_exit_);
}

void Terminal::Restore() {
#if defined(_WIN32)
    std::lock_guard lock(mu_);
    for (int k : {1, 0}) {
        if (!saved_[k]) continue;
        (void)windows::SetConsoleMode(windows::Handle(saved_[k]->handle), saved_[k]->mode);
        saved_[k].reset();
    }
#endif
}

}  // namespace jolt::cli
