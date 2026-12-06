// Running a program while recording the paths it uses (DIST-005 rule 2),
// on go++ only (ADR-0021).
#include "sandbox/record.hpp"

#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/runtime.hpp>
#include <gopp/strings.hpp>
#include <gopp/sync.hpp>
#include <gopp/sys/unix.hpp>
#include <gopp/syscall.hpp>

#include <array>
#include <atomic>
#include <charconv>
#include <cerrno>
#include <format>
#include <span>

namespace jolt::sandbox {

using namespace gopp;
namespace unix = gopp::unix;

namespace {

// The argument RecordExecMain is started with, and the descriptor of the
// pipe on which it hands the listener over: "ok <descriptor>", or "no
// <why>" when it runs the program unrecorded.
constexpr const char* recordExecArg = "__jolt-record-exec";
constexpr int listenerPipe = 3;

std::string errText(const error& err) { return err ? err.Error().str() : std::string(); }

}  // namespace

std::optional<int> RecordExecMain(int argc, char** argv) {
    if (argc < 2 || std::string_view(argv[1]) != recordExecArg) return std::nullopt;
    if (argc < 4) return 125;
    auto say = [](std::string_view msg) {
        syscall::Write(listenerPipe, as_bytes(msg));
        syscall::Close(listenerPipe);
    };
    // The sandbox's filter: every path call goes to the listener, and the
    // calls that would get past it (io_uring_setup, open_by_handle_at)
    // fail with ENOSYS, so that a program falls back to the calls it sees;
    // and so do the calls that list a directory.
    if (error err = unix::Prctl(unix::PR_SET_NO_NEW_PRIVS_, 1, 0, 0, 0)) {
        say("no can't set no_new_privs for the seccomp filter: " + errText(err) + "\n");
    } else {
        std::vector<unix::SockFilter> program = seccomp::RecordProgram();
        unix::SockFprog prog{.Len = static_cast<uint16>(program.size()), .Filter = program.data()};
        auto [listener, ferr] = unix::SeccompSetModeFilter(unix::SECCOMP_FILTER_FLAG_NEW_LISTENER_, &prog);
        if (ferr && errors::Is(ferr, syscall::EBUSY_)) {
            // One listener per chain of filters: Jolt runs in a sandbox's
            // job, whose supervisor has it.
            say("no a seccomp filter with a listener is installed already (Jolt runs in a sandboxed job)\n");
        } else if (ferr) {
            say("no can't install a seccomp filter with a listener, which needs Linux 5.5 or newer: " + errText(ferr) + "\n");
        } else {
            say(std::format("ok {}\n", listener));
        }
    }
    std::vector<string> args;
    for (int i = 3; i < argc; ++i) args.push_back(string(argv[i]));
    std::vector<string> env;
    for (const auto& e : os::Environ()) env.push_back(e);
    error xerr = syscall::Exec(argv[2], args, env);
    os::Stderr.Write(as_bytes(std::format("can't run {}: {}\n", argv[2], errText(xerr))));
    return 127;
}

RecordedRun RunRecording(const std::string& prog, const std::vector<std::string>& args, const std::string& dir,
                         const std::vector<std::pair<std::string, std::string>>& env,
                         std::function<void(const seccomp::PathUse&)> record) {
    RecordedRun r;
    std::vector<string> argv = {string(recordExecArg), string(prog), string(prog)};
    for (const auto& a : args) argv.push_back(string(a));
    auto cmd = os::exec::Command("/proc/self/exe", std::span<const string>(argv));
    auto [stdinFile, ierr] = os::Open("/dev/null");
    if (ierr) {
        r.why = "can't open /dev/null: " + errText(ierr);
        return r;
    }
    auto [pr, pw, perr] = os::Pipe();
    if (perr) {
        (void)stdinFile->Close();
        r.why = "can't make the pipe the seccomp filter's listener comes through: " + errText(perr);
        return r;
    }
    auto out = make_ptr<strings::Builder>();
    auto errOut = make_ptr<strings::Builder>();
    cmd->Stdin = stdinFile;
    cmd->Stdout = out;
    cmd->Stderr = errOut;
    cmd->Dir = dir;
    cmd->ExtraFiles = {pw};
    std::vector<string> envv;
    for (const auto& [k, v] : env) envv.push_back(string(k + "=" + v));
    cmd->Env = slice<string>::of(std::span<const string>(envv));
    error serr = cmd->Start();
    (void)pw->Close();
    (void)stdinFile->Close();
    if (serr) {
        (void)pr->Close();
        r.why = "can't start it: " + errText(serr);
        return r;
    }
    // What the first process says, before it becomes the program, whose
    // execve waits for the listener taken below.
    std::string said;
    for (;;) {
        std::array<byte, 256> buf;
        auto [n, rerr] = pr->Read(buf);
        if (n > 0) said.append(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n));
        if (rerr || n <= 0 || said.find('\n') != std::string::npos) break;
    }
    (void)pr->Close();
    if (auto nl = said.find('\n'); nl != std::string::npos) said.resize(nl);
    int listener = -1;
    if (said.starts_with("ok ")) {
        int remote = -1;
        std::from_chars(said.data() + 3, said.data() + said.size(), remote);
        error gerr = cmd->Process->WithHandle([&](uintptr pidfd) {
            auto [fd, err] = unix::PidfdGetfd(static_cast<int>(pidfd), remote, 0);
            if (err) {
                r.why = "can't take the seccomp filter's listener from it: " + errText(err);
                return;
            }
            listener = fd;
        });
        if (gerr && r.why.empty()) r.why = "can't take the seccomp filter's listener from it: " + errText(gerr);
        if (listener < 0) {
            // Its execve waits for a listener that nobody holds: it is
            // ended, unrecorded, and the caller runs it again.
            (void)cmd->Process->Kill();
            (void)cmd->Wait();
            return r;
        }
    } else {
        r.why = said.starts_with("no ") ? said.substr(3) : said.empty() ? "it ended before it installed the seccomp filter" : said;
    }

    // The recorder, on a fiber of its own, until no process of the program
    // is left that the filter applies to (POLLHUP); or, once the program
    // has exited and nothing more comes, a process it left running is no
    // longer heard.
    // The listener is closed as soon as the recorder stops, so that no
    // call waits for an answer that won't come (it then fails with ENOSYS).
    std::atomic<bool> exited{false};
    bool lost = false;  // the listener failed while the program ran
    gopp::sync::WaitGroup recording;
    if (listener >= 0) {
        recording.Add(1);
        gopp::go([&] {
            seccomp::Recorder recorder(listener, record);
            for (;;) {
                std::array<unix::PollFd, 1> fds = {unix::PollFd{.Fd = listener, .Events = unix::POLLIN_}};
                unix::Poll(fds, 100);
                if (fds[0].Revents & unix::POLLIN_) {
                    if (recorder.Handle()) continue;
                    lost = !exited.load();
                    break;
                }
                if (fds[0].Revents) break;  // POLLHUP
                if (exited.load()) break;
            }
            syscall::Close(listener);
            recording.Done();
        });
    }
    error werr = cmd->Wait();
    exited.store(true);
    recording.Wait();
    if (lost) r.why = "the seccomp filter's listener failed while it ran";
    if (!cmd->ProcessState) {
        r.status = -1;
        r.recorded = false;
        if (r.why.empty()) r.why = "it couldn't be waited for: " + errText(werr);
        return r;
    }
    r.status = static_cast<int>(cmd->ProcessState->Sys().value);
    r.err = errOut->String().str();
    std::string text = out->String().str();
    if (werr || !cmd->ProcessState->Success()) r.failed = text;
    else r.out = text;
    r.recorded = listener >= 0 && !lost;
    return r;
}

}  // namespace jolt::sandbox
