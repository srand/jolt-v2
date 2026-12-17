// The client's terminal: what Linux's terminals do by themselves and a
// Windows console does only when asked (docs/windows-port.md, milestone 3).
//
// - Escape codes (ENGINE-006 rules 14, 26, 28): a Windows console
//   interprets them only with virtual terminal processing, a mode of its
//   output handle that the console keeps after the process ends. Terminal
//   turns it on for jolt's stdout and stderr where they are consoles, and
//   puts each handle's mode back when it ends (Restore), also when SIGINT
//   or SIGTERM end jolt once jolt build has taken them (engine's
//   AtSignalExit). A console that refuses the mode
//   (before Windows 10) counts as no terminal: jolt then prints as it does
//   to a file, without escape codes. On Linux and macOS, nothing changes.
// - Reading without echo (SEC-001 rule 13, S09: jolt login, and jolt token
//   import): NoEcho turns off the terminal's echo, on Windows the console
//   input handle's ENABLE_ECHO_INPUT alone, so that line input stays on
//   (x/term's ReadPassword and MakeRaw change both).
#pragma once

#include <gopp/os.hpp>
#include <gopp/sync.hpp>
#if !defined(_WIN32)
#include <gopp/sys/unix.hpp>
#endif

#include <cstdint>
#include <mutex>
#include <optional>

namespace jolt::cli {

class Terminal {
public:
    // out and err are jolt's stdout and stderr. out_terminal and
    // err_terminal: whether each is a terminal (x/term's IsTerminal).
    Terminal(gopp::os::File& out, bool out_terminal, gopp::os::File& err, bool err_terminal);
    ~Terminal();
    Terminal(const Terminal&) = delete;
    Terminal& operator=(const Terminal&) = delete;

    // Whether escape codes can be written to stdout and stderr: each is a
    // terminal that interprets them, on Windows a console whose virtual
    // terminal processing is on.
    bool Out() const { return out_; }
    bool Err() const { return err_; }

    // Puts the consoles' modes back as they were, once.
    void Restore();

private:
    struct Saved {
        std::uintptr_t handle = 0;
        std::uint32_t mode = 0;
    };
    gopp::sync::Mutex mu_;  // Restore runs at a signal's exit too
    std::optional<Saved> saved_[2];
    bool out_ = false;
    bool err_ = false;
    std::optional<std::uint64_t> at_exit_;
};

// Turns on virtual terminal processing on f, a Windows console's output
// handle, and returns its mode before, for RestoreConsoleMode; nothing if
// f isn't a console or refuses the mode. On Linux and macOS: nothing.
std::optional<std::uint32_t> EnableVirtualTerminal(gopp::os::File& f);
void RestoreConsoleMode(gopp::os::File& f, std::uint32_t mode);

// Turns off echo on the terminal f while it lives, if on (f is a terminal):
// on Linux and macOS its termios ECHO flag, on Windows its console input
// mode's ENABLE_ECHO_INPUT, with line input kept.
class NoEcho {
public:
    NoEcho(gopp::os::File& f, bool on);
    ~NoEcho();
    NoEcho(const NoEcho&) = delete;
    NoEcho& operator=(const NoEcho&) = delete;

    // Whether echo was turned off.
    bool Active() const { return active_; }

private:
    gopp::os::File* f_ = nullptr;
    bool active_ = false;
#if defined(_WIN32)
    std::uint32_t saved_ = 0;
#else
    gopp::unix::Termios saved_{};
#endif
};

}  // namespace jolt::cli
