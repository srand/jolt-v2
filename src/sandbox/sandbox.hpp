// Running a job's command in a sandbox (SANDBOX-001, ADR-0008). On Linux,
// the job gets new user, mount, PID, network, UTS and IPC namespaces; its
// file system is an empty tmpfs with only the allowed paths mounted, at
// their real paths (CXX-001), so every other path really doesn't exist.
#pragma once

#include <gopp/sync.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::sandbox {

struct Mount {
    std::string path;  // on the host and in the sandbox: jobs see real paths
    bool writable = false;
    // Where it appears in the sandbox instead of at path, if set: a fixed
    // path that is the same on every machine, such as a CMake project's
    // source and build directories (CMAKE-002).
    std::string at = {};
    // On macOS, which can show a file at another path only by placing it
    // there (private_view.hpp): by a symbolic link, not a copy.
    bool link = false;
};

// Stops a job's command at once, such as a worker stopped a second time
// (DIST-002): every process of its sandbox is killed. A command started
// after Stop is killed as it starts.
class Cancel {
public:
    void Stop();
    bool Stopped() const;

    // For Run: kill stops the running sandbox while it is attached; it is
    // called at once if Stop came first.
    void Attach(std::function<void()> kill);
    void Detach();

private:
    mutable gopp::sync::Mutex mu_;
    bool stopped_ = false;
    std::function<void()> kill_;
};

// A mount of a Dockerfile RUN step (DOCKER-004 rule 7), over the image's
// file system and never part of the step's layer.
struct StepMount {
    std::string kind;    // bind, tmpfs, secret or cache
    std::string target;  // absolute, in the image
    // bind, secret and cache: the file or directory of the machine shown at
    // target; for a bind of a stage's or an image's files, "" and layers.
    std::string source;
    std::vector<std::string> layers;  // bind: layers unpacked as its source
    bool rw = false;     // bind: writable, its writes discarded; cache: always
    std::string size;    // tmpfs
    // secret: the owner and mode of the file; cache: of its directory when
    // it is new (-1 for the default 0755).
    int uid = 0, gid = 0, mode = -1;
};

// A Dockerfile RUN step (DOCKER-004, ADR-0022): the command runs as the
// image's user in a user namespace whose ids 0 to 65535 map to the user's
// subordinate ids, on an overlay of the image's layers, and what it changes
// becomes the step's layer.
struct ImageStep {
    std::vector<std::string> layers;  // the image's layers before the step, in order (tar files)
    // An empty directory of the machine, where the layers are unpacked and
    // the overlay's directories are; removed by the sandbox when it ends.
    std::string dir;
    std::string layer;     // where the step's layer is written, if the command exits with 0
    std::string user;      // as USER gives it: <user>[:<group>], by name or id; "" for root
    long subuid = 0, subgid = 0;  // the first of the 65536 subordinate ids of each
    std::string newuidmap, newgidmap;  // the programs that write the maps
    std::vector<StepMount> mounts;
};

// A registration of binfmt_misc (SANDBOX-010): the kernel runs a program
// whose first bytes match its magic, or whose name has its extension,
// with its interpreter, such as qemu-user for another architecture's
// programs. With the F flag the kernel opened the interpreter when it was
// registered, and it runs in any sandbox; without it the interpreter is
// looked up by its path when a program is executed, in the job's
// sandbox.
struct Emulator {
    std::string name;         // the registration's
    std::string interpreter;  // the path it names
    bool fixed = false;       // the F flag
    // What it matches: magic, under mask (every bit if empty), at offset;
    // or, if set, the extension of the file's name (without the dot).
    long offset = 0;
    std::string magic, mask;
    std::string extension;
    friend bool operator==(const Emulator&, const Emulator&) = default;
};

// The enabled registrations of the binfmt_misc directory dir; none if it
// isn't mounted there, or binfmt_misc is disabled (its status file says
// so).
std::vector<Emulator> Emulators(const std::string& dir = "/proc/sys/fs/binfmt_misc");

// Whether the kernel runs a file named name (its last element) whose
// first bytes are head with e's interpreter: its magic matches, or its
// name has e's extension.
bool Runs(const Emulator& e, std::string_view name, std::string_view head);

struct Spec {
    std::vector<std::string> argv;  // argv[0] is found on the sandbox's PATH if it has no directory
    // On Windows, the whole command line, given to the program as it is, in
    // place of one made of argv, which holds its program alone: as Ninja runs
    // an edge's command there (NINJA-001 rule 7).
    std::string command_line = {};
    std::vector<std::pair<std::string, std::string>> env;  // the whole environment (SANDBOX-001)
    std::string cwd;
    std::vector<Mount> mounts;      // files and directories the job may read (or write)
    std::string tmp;                // the private temp directory (also /tmp and /var/tmp)
    std::string home;               // the private home directory
    // Where the job sees them, if set: fixed paths, the same on every
    // machine (SANDBOX-001 rule 18); at tmp and home if not.
    std::string tmp_at = {};
    std::string home_at = {};
    // Below these directories of the machine, a path the job can't read
    // that exists is a violation to read, list or check (SANDBOX-001 rules
    // 6 and 7): the workspace root, the local cache's directory and the
    // user's home directory. Elsewhere only executing it is one.
    std::vector<std::string> watched = {};
    // Windows only: below these directories, the workspace root and the
    // job's staging directory, a job may list a directory that holds
    // something it may read. Windows can't show it one that holds only
    // that, as Linux does, and programs that find their files by listing
    // directories (go, cargo, python) fail on one they can't list.
    std::vector<std::string> listed = {};
    // Windows only: the job runs more than a compiler, whose tools ask
    // where a path leads: it may see that each directory above what it may
    // read exists, up to the drive's root (node looks at each), where the
    // user may grant that.
    bool resolves_paths = false;
    // Windows only: an empty directory (made if missing) that the job sees
    // as the drive J:, the same name for every job, and the directories of
    // this machine that are shown there: each its path on the drive
    // ("J:/jolt/src") and its own. The job may do there what the mounts say
    // of the directory's own path, and a Mount's at, tmp_at, home_at, cwd
    // and argv[0] may be below one.
    std::string drive = {};
    std::vector<std::pair<std::string, std::string>> drive_links = {};
    // Fixed paths (Mount's at) that stand for directories of the machine
    // when the job reads below them: a path below one that the job can't
    // read is a violation if the same path below its directory exists,
    // named by the fixed path, such as a CMake project's source directory
    // whose files a test may not read (CMAKE-003 rule 7).
    std::vector<std::pair<std::string, std::string>> watched_at = {};
    // Where the sandbox keeps its own files while it runs (an empty
    // directory the caller removes afterwards).
    std::string scratch;
    // The CPUs the command may run on (ENGINE-005); it sees only these
    // (SANDBOX-002). All of the machine's if empty.
    std::vector<int> cpus;
    // Its time limit, from when the command starts (SANDBOX-003); none if
    // unset. Past it, every process of the job is asked to terminate, and
    // those still running grace later are killed.
    std::optional<std::chrono::milliseconds> timeout;
    std::chrono::milliseconds grace{10000};
    // Stops the command at once when stopped; it then fails with an error
    // saying so.
    std::shared_ptr<Cancel> cancel = {};
    // Called with each piece of the command's output as it is read, and
    // whether it is from stderr: one call at a time, in the order read
    // (ENGINE-006 rule 29). The parts and the output of the result are the
    // same with or without it.
    std::function<void(std::string_view data, bool to_stderr)> on_output = {};
    // The machine's network instead of the private loopback, and the files
    // name resolution and TLS trust need, read-only: a job whose rule
    // grants it caps.network (SANDBOX-004). Everything else stays as it is.
    bool network = false;
    // Whether violations are detected (SANDBOX-001 rules 6 and 8): for a
    // job of a build that audits (SANDBOX-011), and never for a job whose
    // rule grants it caps.sandbox, so that the Jolt sandboxes it starts
    // install their own (SANDBOX-009, ADR-0008). Without it the job runs
    // without the seccomp listener and the DNS trap: its attempts still
    // fail; they just aren't reported.
    bool detect = true;
    // An image's root file system (SANDBOX-008): a directory of the machine
    // that the job sees as /, read-only, instead of an empty root, with the
    // mounts on top at their paths. argv[0] is then found on PATH inside
    // it, and nothing of the machine's root is shown but the mounts (no
    // system files of the machine, such as /etc/ld.so.cache).
    std::string root = {};
    // A Dockerfile RUN step (DOCKER-004): the image's layers are the root,
    // writable through an overlay, instead of an empty root or root; mounts,
    // tmp and home aren't shown, and with network only /etc/resolv.conf and
    // /etc/hosts of the machine are, over the image's. argv[0] is found on
    // the PATH of env inside the image.
    std::optional<ImageStep> step = {};
    // The machine's binfmt_misc registrations (SANDBOX-010): the command
    // executing a program that one without the F flag runs, whose
    // interpreter isn't in the sandbox, fails the job (Result's
    // missing_emulators). A job with caps.emulation has their interpreters
    // in its mounts.
    std::vector<Emulator> emulators = {};
};

// The files a job with network access may read besides its mounts, for
// name resolution and TLS trust (SANDBOX-004): on Linux /etc/resolv.conf,
// /etc/hosts, /etc/nsswitch.conf and /etc/ssl/certs, those of them that
// exist on this machine, and the files their symbolic links name.
std::vector<std::string> NetworkFiles();

// Something a job tried that breaks a sandbox rule (SANDBOX-001 rules 6
// and 8): the access "read", "list" or "execute" of a path that exists
// outside what the job may read, below a watched directory of its Spec
// ("execute" anywhere), or "write" anywhere outside what it may write; "connect" to an address other than its loopback, ip:port; or
// "lookup" of a host name.
struct Violation {
    std::string access;
    std::string target;
    friend bool operator==(const Violation&, const Violation&) = default;
};

// A part of a command's output, as read from one of its streams
// (ENGINE-006 rules 7, 8 and 28).
struct OutputPart {
    std::string data;
    bool to_stderr = false;  // written to stderr; to stdout if not
    friend bool operator==(const OutputPart&, const OutputPart&) = default;
};

// Appends data read from one stream to parts, to the last part if that
// came from the same stream.
void AppendOutput(std::vector<OutputPart>& parts, std::string_view data, bool to_stderr);
// The parts' data, one after the other.
std::string JoinOutput(const std::vector<OutputPart>& parts);

struct Result {
    int exit_code = 0;       // the command's, or 128 + signal
    // stdout and stderr in the order they were read: parts, joined.
    std::string output;
    // The same, each part on the stream it was written to; stdout and
    // stderr are read separately, so parts written to the two within a
    // short time may be read in another order (ENGINE-006 rule 8).
    std::vector<OutputPart> parts;
    std::optional<std::string> error;  // the sandbox couldn't be set up; the command didn't run
    bool timed_out = false;  // stopped for its time limit (SANDBOX-003)
    bool cancelled = false;  // stopped through Spec::cancel
    // What the command tried that breaks a sandbox rule, in the order it
    // tried it, each once: the job fails even if the command exited with 0
    // (SANDBOX-001). On Linux, outside an image's root, also a command that
    // isn't on the job's PATH but is on the machine's: "execute" its path.
    std::vector<Violation> violations;
    // The programs the command executed whose emulator, registered with
    // binfmt_misc without the F flag, isn't in its sandbox (SANDBOX-010
    // rule 5): each program's path and its emulator's, once.
    struct MissingEmulator {
        std::string program, emulator;
        friend bool operator==(const MissingEmulator&, const MissingEmulator&) = default;
    };
    std::vector<MissingEmulator> missing_emulators;
};

// The error that names a job's violations (SANDBOX-001 rules 6 and 8):
// "the sandbox forbids what it tried: read <path>, write <path>, connect
// to <address>, look up <name>".
std::string ViolationsText(const std::vector<Violation>& violations);

// The variables SANDBOX-001 rule 9 gives every job, before those its
// recipe declares and its dependencies export: PATH; its home directory,
// as HOME, or USERPROFILE on Windows; its temp directory as TMPDIR, TEMP
// and TMP; LANG=C.UTF-8, TZ=UTC and PYTHONDONTWRITEBYTECODE=1; USER and
// LOGNAME (jolt, SANDBOX-002) on Linux and macOS, SystemRoot (the
// machine's) on Windows. Windows's Run adds NUMBER_OF_PROCESSORS, the
// number of CPUs the job was given (SANDBOX-002 rule 14), and
// LOCALAPPDATA, its temp directory.
std::vector<std::pair<std::string, std::string>> JobEnvironment(const std::string& path, const std::string& home, const std::string& tmp);
// The same for Windows (windows) or Linux and macOS, with system_root as
// Windows's SystemRoot: what JobEnvironment gives on each, testable on any.
std::vector<std::pair<std::string, std::string>> JobEnvironmentOf(bool windows, const std::string& path, const std::string& home,
                                                                  const std::string& tmp, const std::string& system_root);

// Whether this machine can set up the sandbox; the reason if not (ADR-0008:
// jobs never run without one). Runs Probe once per process and keeps the
// answer; Diagnose turns it into the reason.
std::optional<std::string> Unavailable();

// Why this account can't start a build that audits on this machine, if it
// can't: on macOS only an administrator's can read what the sandbox denied
// (SANDBOX-011 rule 9).
std::optional<std::string> AuditUnavailable();
// How many of this process's audited jobs failed only because macOS didn't
// log every denial made while they ran; always 0 on the other OSes.
int UnreadAudits();

// What the sandbox needs of the kernel, tried in a child of this process
// that runs this executable again, started as Run starts the sandbox's PID 1:
// a user namespace with this user mapped to root, the mount, PID, UTS, IPC,
// cgroup and network namespaces, a private mount tree with a tmpfs mounted
// on it, and the command's nested user namespace. Reading sysctls
// isn't enough: under Ubuntu's AppArmor restriction creating a user
// namespace succeeds and what is done in it is denied, unless a profile
// allows user namespaces for this executable.
struct ProbeResult {
    enum class Step {
        None,  // everything worked
        Fork,
        UserNamespace,
        IdMaps,
        Namespaces,
        PrivateMounts,
        Tmpfs,
        NestedUserNamespace,
        NestedIdMaps,
    };
    Step failed = Step::None;
    int error = 0;  // errno of the step that failed
};
ProbeResult Probe();

// What the machine says about user namespaces, to explain a failed probe.
struct HostFacts {
    std::optional<int> apparmor_restrict_unprivileged_userns;  // kernel.apparmor_restrict_unprivileged_userns
    std::optional<int> unprivileged_userns_clone;              // kernel.unprivileged_userns_clone (Debian)
    std::optional<long> max_user_namespaces;                   // user.max_user_namespaces
    std::string exe;                                           // this executable, which a profile must name
};
HostFacts ReadHostFacts();

// The reason the sandbox can't be set up, from a probe and the host's facts;
// none if the probe succeeded.
std::optional<std::string> Diagnose(const ProbeResult& probe, const HostFacts& host);

Result Run(const Spec& spec);

// The ids of a Dockerfile RUN step's init (ADR-0022): the user as 0 and its
// 65536 subordinate ids as 1 to 65536, which newuidmap and newgidmap map.
struct ImageIds {
    long subuid = 0, subgid = 0;       // the first of the 65536 subordinate ids of each
    std::string newuidmap, newgidmap;  // the programs that write the maps
};
// This machine's, for the user who runs jolt: newuidmap and newgidmap on
// PATH and the user's ranges in /etc/subuid and /etc/subgid; why not, if
// it can't map them (oci::CheckRunSupport).
std::variant<ImageIds, std::string> MachineImageIds();
// Runs this executable with args as root of a user namespace with ids, as a
// step's init is, and waits for it; why not, with what it printed, if it
// can't or doesn't exit with 0.
std::optional<std::string> RunWithImageIds(const std::vector<std::string>& args, const ImageIds& ids);
// Removes the tree at path from such a namespace, where the files that a
// step left with the image's ids can be removed (CACHE-001 rule 16); why
// not, if it can't.
std::optional<std::string> RemoveWithImageIds(const std::string& path, const ImageIds& ids);

// The sandbox's PID 1: Run starts the running executable again with the
// arguments "__jolt-sandbox-init <spec>", and Probe with
// "__jolt-sandbox-probe ...". Every main() that may run sandboxed jobs calls
// this first, and returns its exit code if it gives one.
std::optional<int> InitMain(int argc, char** argv);

}  // namespace jolt::sandbox
