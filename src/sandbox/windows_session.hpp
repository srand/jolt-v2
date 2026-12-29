// The logon session a job on Windows runs in (ADR-0008, "Windows
// (partial)"; SANDBOX-002 rule 15). Windows keeps the names of devices, a
// drive's letter, NUL and the named pipes, in a directory of each logon
// session's own, which it looks in before the machine's. Any user may start
// a process in a new session (CreateProcessWithLogonW with credentials for
// the network only), and may add names to that session's directory, which
// every process started from it sees, those a job starts included. So a job
// gets, without administrator rights and without a change to the machine:
//
//   NUL    a named pipe that Jolt serves, always at its end and taking all
//          that is written, where Windows lets no AppContainer open the
//          device, as Windows Server does;
//   pipe   the part of the named pipes that is the AppContainer's own, the
//          only one where it may create one (ninja makes one per command);
//   J:     the directory Spec::drive, if set.
//
// The session's first process is this executable, the helper (HelperMain),
// which adds the names and starts the job's command. Jolt asks it through
// its standard input and reads its answers from its standard output, each
// a frame (Frame). It ends with Jolt, when its standard input does. A
// helper serves one job at a time, and the next when that has ended.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <gopp/sync.hpp>
#include <gopp/sys/windows.hpp>

#include <memory>
#include <variant>
#endif

namespace jolt::sandbox::win {

// The drive where a job sees Spec::drive.
inline constexpr const char* JobDrive = "J:";

// The argument that starts this executable as a session's helper.
inline constexpr const char* SessionArg = "--jolt-session-helper";

// A frame: its length in four bytes, the least significant first, and its
// fields, each ended by a NUL, which none may hold.
std::string Frame(const std::vector<std::string>& fields);
// The fields of a frame's bytes after its length.
std::vector<std::string> Fields(std::string_view body);

// What the helper starts.
struct StartRequest {
    std::string program;       // its path
    std::string command_line;  // as it is; made from args if empty
    std::string cwd;
    std::string drive;            // the directory shown as J:, if any
    std::string sid;              // the AppContainer's
    bool network = false;         // with the network's capabilities (SANDBOX-004)
    std::uint64_t job = 0;        // its job object, a handle of the helper's
    std::uint64_t out = 0, err = 0;  // its stdout and stderr, handles of the helper's
    std::vector<std::string> args;   // its command line's words, its name first
    std::vector<std::string> env;    // NAME=value
    friend bool operator==(const StartRequest&, const StartRequest&) = default;
};
std::vector<std::string> StartFields(const StartRequest& r);
std::optional<StartRequest> ParseStart(const std::vector<std::string>& fields);

#if defined(_WIN32)

// The network capabilities of an AppContainer, or why they can't be made.
std::variant<std::vector<gopp::windows::SIDAndAttributes>, std::string> NetworkCapabilities();

// A logon session and its helper, for one job at a time.
class Session {
public:
    // One that no job uses, or a new one; why none can be started.
    static std::variant<std::shared_ptr<Session>, std::string> Take();
    // Gives it back for a later job, once its job has ended.
    static void Release(const std::shared_ptr<Session>& s);
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Starts the job's command. job, out and err are this process's
    // handles. The process's handle, which the caller closes, or why it
    // can't start.
    std::variant<gopp::windows::Handle, std::string> Start(StartRequest r, gopp::windows::Handle job, gopp::windows::Handle out,
                                                           gopp::windows::Handle err);
    // Sends CTRL_BREAK_EVENT to the command's process group, whose console
    // is the helper's.
    void Break();

private:
    Session() = default;
    static std::variant<std::shared_ptr<Session>, std::string> create();
    // Sends fields and reads the answer; nothing if the helper is gone.
    std::optional<std::vector<std::string>> ask(const std::vector<std::string>& fields);

    gopp::sync::Mutex mu_;
    gopp::windows::Handle process_ = 0, in_ = 0, out_ = 0;
    bool broken_ = false;
};

// The helper's exit code, if this process was started as one.
std::optional<int> HelperMain(int argc, char** argv);

#endif

}  // namespace jolt::sandbox::win
