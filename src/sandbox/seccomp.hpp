// Detecting a job's sandbox violations on Linux (SANDBOX-001 rules 6 to 8,
// ADR-0008): a seccomp filter that sends the job's path and network calls
// to the sandbox's PID 1, which checks them and lets each go ahead, so that
// the kernel's mount and network namespaces still decide what the job
// gets; and a DNS server on the job's loopback that answers every query
// REFUSED. What they find is written to a report the client reads.
#pragma once

#include "sandbox/sandbox.hpp"

#include <gopp/sys/unix.hpp>

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jolt::sandbox::seccomp {

// The filter for a job's command: the path calls (the open, stat, access,
// exec, readlink, xattr, link, rename, unlink and mkdir families, and the
// other calls that change a file by its path) and, unless it has the
// machine's network, connect, sendto, sendmsg and sendmmsg go to the
// listener; io_uring_setup and open_by_handle_at, which would get past the
// filter, fail with ENOSYS; the rest are allowed. It does so in the
// machine's ABI and in the 32-bit one its CPU runs, i386 on x86-64 and
// AArch32 on AArch64, each with its own numbers (where i386's socketcall
// connects or sends, it goes to the listener too); every call of another
// ABI, x32's among them, fails with ENOSYS (SANDBOX-010, ADR-0008).
// Without detect, for a job with caps.sandbox (SANDBOX-009), no call goes
// to a listener.
std::vector<gopp::unix::SockFilter> Program(bool network, bool detect = true);

// The filter of a program the client runs while recording the paths it
// uses (DIST-005 rule 2): Program's path calls, in the same ABIs, with the
// machine's network, and the calls that list a directory (getdents,
// getdents64, i386's readdir), which a Recorder records as listing it.
std::vector<gopp::unix::SockFilter> RecordProgram();

// One line of the report per violation, and back.
std::string Encode(const Violation& v);
std::vector<Violation> Decode(std::string_view report);

// The paths a job may write (SANDBOX-001 rule 4, SANDBOX-002): those below
// one of these, cleaned and absolute; /proc, the job's own, among them.
std::vector<std::string> WritablePaths(const Spec& s);

// The directories below which reading, listing or checking a path the job
// can't see that exists is a violation (SANDBOX-001 rules 6 and 7): the
// spec's watched ones, cleaned, each also as it resolves on the machine.
std::vector<std::string> WatchedPaths(const Spec& s);

// The supervisor, in the sandbox's PID 1, whose root is the job's: it
// answers each notification of the listener, recording the violations it
// shows (record is called once per distinct violation).
class Supervisor {
public:
    // hostRoot: a descriptor of the root of the machine's file system as
    // the client sees it (an image's root, for a job in one), which is
    // where a path the job can't see is looked up to tell whether it
    // exists outside the sandbox.
    // watched: where reading, listing or checking a path that exists
    // outside the sandbox is a violation; elsewhere only executing it is.
    // emulators: the binfmt_misc registrations of the machine (Spec's):
    // executing a program that one registered without the F flag runs,
    // whose interpreter isn't in the sandbox, is recorded as the access
    // "emulate" of "<program>\t<interpreter>" (SANDBOX-010 rule 5).
    Supervisor(int listener, int hostRoot, std::vector<std::string> writable, std::vector<std::string> watched,
               std::function<void(const Violation&)> record, std::vector<Emulator> emulators = {});
    // Reports the executes still held (Flush).
    ~Supervisor();
    Supervisor(const Supervisor&) = delete;
    Supervisor& operator=(const Supervisor&) = delete;

    // Spec's watched_at: fixed paths and the directories of the machine
    // they stand for.
    void WatchAt(std::vector<std::pair<std::string, std::string>> at) { watchedAt_ = std::move(at); }

    int Listener() const { return listener_; }
    // Receives one notification and answers it; false once the listener
    // has no more processes to hear from.
    bool Handle();
    // The number of notifications answered.
    long Count() const { return count_; }
    // Reports each execute still held: a try to run a path that exists
    // outside the sandbox that its process didn't follow by running a
    // program of the same name that the job may run, as a search of PATH
    // does (SANDBOX-001 rule 6). Called when the command has ended.
    void Flush();

private:
    struct Use;
    void check(int pid, const Use& u);
    void report(std::string access, std::string target);
    bool writable(const std::string& path) const;
    bool watched(const std::string& path) const;
    void checkAddress(int pid, gopp::uint64 addr, gopp::uint64 len);
    // wide: the call's ABI is 64-bit; a 32-bit one's structures have
    // pointers and sizes of 32 bits.
    void checkMsghdr(int pid, gopp::uint64 msg, bool wide);
    void checkNetwork(int pid, int call, const gopp::uint64* args, bool wide);
    // Records the access "emulate" if path is a program, or a script whose
    // interpreter is one, that an emulator registered without the F flag
    // runs and whose interpreter isn't in the sandbox.
    void emulated(const std::string& path, bool follow, int depth = 0);

    int listener_;
    int hostRoot_;
    std::vector<std::string> writable_;
    std::vector<std::string> watched_;
    std::vector<std::pair<std::string, std::string>> watchedAt_;
    std::function<void(const Violation&)> record_;
    std::vector<Emulator> emulators_;
    std::set<std::pair<std::string, std::string>> seen_;
    // The executes held: the process and the path, in the order tried.
    std::vector<std::pair<int, std::string>> held_;
    long count_ = 0;
};

// A path that a process the recorder hears from used (DIST-005 rule 2):
// absolute, as it resolves from the process's working directory or the
// call's directory descriptor, and clean unless it has a ".." element;
// whether the call follows a final symbolic link; and whether it changes
// the path (opens it for writing, creates, removes, renames it or changes
// its attributes) rather than reading, examining, opening or running it;
// and whether it lists the directory's entries (getdents64 on a
// descriptor of it, whose path is then the directory's as the kernel
// names the descriptor, with its symbolic links resolved).
struct PathUse {
    std::string path;
    bool follow = true;
    bool changes = false;
    bool lists = false;
};

// The recorder, in the client, of a process it runs outside any sandbox
// with RecordProgram's filter: it records the path of each path call the
// listener sends (record is called once per path argument, while the call
// waits), and the directory of each call that lists one, and lets every
// call go ahead unchanged.
class Recorder {
public:
    Recorder(int listener, std::function<void(const PathUse&)> record);
    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    // Receives one notification and answers it; false once the listener
    // has no more processes to hear from.
    bool Handle();
    // The number of notifications answered.
    long Count() const { return count_; }

private:
    int listener_;
    std::function<void(const PathUse&)> record_;
    long count_ = 0;
};

// The DNS server of a job without the machine's network: UDP on
// 127.0.0.1:53 and [::1]:53 of its private loopback, where the C library
// sends its queries when there is no /etc/resolv.conf. Each queried name
// is recorded, and every query is answered REFUSED.
class DnsTrap {
public:
    explicit DnsTrap(std::function<void(const Violation&)> record);
    ~DnsTrap();
    // Binds its sockets; an error if neither could be bound.
    std::optional<std::string> Open();
    const std::vector<int>& Fds() const { return fds_; }
    // Reads one query from fd, which poll said is readable, and answers it.
    void Handle(int fd);

private:
    std::function<void(const Violation&)> record_;
    std::set<std::string> seen_;
    std::vector<int> fds_;
};

}  // namespace jolt::sandbox::seccomp
