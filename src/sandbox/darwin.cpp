// The macOS sandbox (ADR-0008, "macOS (partial)"; docs/macos-port.md,
// milestone 2). A job's command is started as this executable again, in a
// session and process group of its own, which confines itself with the
// job's Seatbelt profile (darwin_plan.hpp) and then becomes the command. A
// path the job may not use is denied with a permission error (SANDBOX-001
// rule 14). When the command ends, its process group is killed, and what
// those processes started; a process that left the session may survive.
//
// In a build that audits, macOS logs each denial with the job's tag, and
// they are read from the unified log, which an administrator's account can
// read (SANDBOX-011 rule 9): one `log stream` runs while audited jobs do.
// After a job's command, a process of Jolt's own makes one more denial, and
// once that one is read, so are all of the job's.
//
// A job never runs without a sandbox (SANDBOX-001 rule 1). Linux's builds
// compile this file to nothing.
#if defined(__APPLE__)

#include "sandbox/sandbox.hpp"

#include "files/sys.hpp"
#include "sandbox/darwin_plan.hpp"
#include "util/text.hpp"

#include <gopp/bufio.hpp>
#include <gopp/chan.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/sys/unix.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string_view>
#include <variant>
#include <string>
#include <vector>

namespace jolt::sandbox {

using namespace gopp;
namespace unix = gopp::unix;

namespace {

// "<jolt> __jolt-sandbox-init <profile's file> <program> <argv>..." and
// "<jolt> __jolt-sandbox-marker <tag>".
constexpr std::string_view initArg = "__jolt-sandbox-init", markerArg = "__jolt-sandbox-marker";
// The pipe on which the init says why it couldn't confine itself; closed
// when it becomes the command.
constexpr int errorPipe = 3;
// What a marker is denied to create: a path of its own, as macOS may log
// equal denials as one.
std::string markerFile(std::string_view tag) { return std::format("/private/tmp/{}", tag.empty() ? "jolt-probe" : tag); }

std::string errText(const gopp::error& err) { return err ? err.Error().str() : std::string("unknown error"); }

const mac::Files& osFiles() {
    static const mac::Files files = [] {
        mac::Files f;
        f.readlink = [](const std::string& p) -> std::optional<std::string> {
            auto [target, err] = os::Readlink(p);
            return err ? std::nullopt : std::optional(target.str());
        };
        f.exists = [](const std::string& p) { return !os::Stat(p).second; };
        f.is_dir = [](const std::string& p) {
            auto [fi, err] = os::Stat(p);
            return !err && fi->IsDir();
        };
        return f;
    }();
    return files;
}

// ---- the job's processes

// Kills the processes of the group pgid and those they started, also in
// groups of their own, until none is left. One whose parent has ended and
// that left the group isn't found (SANDBOX-001 rule 14).
void killAll(int pgid) {
    for (int tries = 0; tries < 100; ++tries) {
        auto [procs, err] = unix::SysctlKinfoProcSlice("kern.proc.all");
        if (err) {
            (void)syscall::Kill(-pgid, syscall::SIGKILL_);
            return;
        }
        constexpr int zombie = 5;  // SZOMB
        std::set<int> found;
        for (const auto& p : procs) {
            if (p.Eproc.Pgid == pgid) found.insert(p.Proc.P_pid);
        }
        for (bool more = true; more;) {
            more = false;
            for (const auto& p : procs) more = (found.contains(p.Eproc.Ppid) && found.insert(p.Proc.P_pid).second) || more;
        }
        bool any = false;
        for (const auto& p : procs) {
            if (!found.contains(p.Proc.P_pid) || p.Proc.P_stat == zombie) continue;
            any = !syscall::Kill(p.Proc.P_pid, syscall::SIGKILL_) || any;
        }
        if (!any) return;
        time::Sleep(std::chrono::milliseconds(1));
    }
}

// The command's output: what its two streams gave, in the order read.
struct Parts {
    gopp::sync::Mutex mu;
    std::vector<OutputPart> parts;
    std::function<void(std::string_view, bool)> on_output;

    void Add(std::string_view data, bool to_stderr) {
        std::lock_guard lock(mu);
        AppendOutput(parts, data, to_stderr);
        if (on_output && !data.empty()) on_output(data, to_stderr);
    }
};

void readAll(const ptr<os::File>& r, Parts& parts, bool to_stderr) {
    std::vector<byte> buf(32 * 1024);
    for (;;) {
        auto [n, err] = r->Read(std::span<byte>(buf.data(), buf.size()));
        if (n > 0) parts.Add(std::string_view(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n)), to_stderr);
        if (err) break;
    }
    (void)r->Close();
}

// This executable, started again with args, whose standard streams are
// /dev/null.
ptr<os::exec::Cmd> self(const std::vector<std::string>& args) {
    auto cmd = make_ptr<os::exec::Cmd>();
    cmd->Path = files::SelfExecutable().first;
    cmd->Args = append(cmd->Args, cmd->Path);
    for (const auto& a : args) cmd->Args = append(cmd->Args, string(a));
    return cmd;
}

// ---- the denials of a build that audits

class AuditLog {
public:
    // Gives a job its tag, for its denials. The log is read from the first
    // job's Begin to the last one's End; why, if it can't be.
    std::optional<std::string> Begin(std::string& tag) {
        std::lock_guard lock(startMu_);
        if (jobs_ == 0) {
            if (auto why = start()) {
                stop();
                return why;
            }
        }
        ++jobs_;
        tag = std::format("{}-{}", prefix_, next_++);
        return std::nullopt;
    }

    // Every denial with tag, once they have all been read; why not, if they
    // haven't in time.
    std::optional<std::string> Collect(const std::string& tag, std::vector<mac::Denial>& out) {
        const std::string end = tag + "-end";
        std::string ran;
        const bool arrived = mark(end, std::chrono::seconds(20), &ran);
        std::lock_guard lock(mu_);
        if (auto it = denials_.find(tag); it != denials_.end()) {
            out = std::move(it->second);
            denials_.erase(it);
        }
        denials_.erase(end);
        if (arrived) return std::nullopt;
        return std::format("the audit can't tell what the job tried: macOS' log didn't show what the sandbox denied within 20 s (log stream{}: {} denials read{}{}{})",
                           ended_ ? " ended" : "", read_, ran.empty() ? "" : "; the last marker: ", ran, said_.empty() ? "" : "; it said: " + said_);
    }

    void End() {
        std::lock_guard lock(startMu_);
        if (--jobs_ == 0) stop();
    }

private:
    // Makes the denial tag, and waits until it is read. ran gets what went
    // wrong with making it.
    bool mark(const std::string& tag, std::chrono::milliseconds limit, std::string* ran = nullptr) {
        auto [out, err] = self({std::string(markerArg), tag})->CombinedOutput();
        if (ran && err) *ran = errText(err) + " " + std::string(asStringView(out));
        const auto until = std::chrono::steady_clock::now() + limit;
        for (;;) {
            {
                std::lock_guard lock(mu_);
                if (denials_.contains(tag)) return true;
            }
            if (std::chrono::steady_clock::now() >= until) return false;
            time::Sleep(std::chrono::milliseconds(5));
        }
    }

    std::optional<std::string> start() {
        if (auto why = AuditUnavailable()) return why;
        {
            std::lock_guard lock(mu_);
            read_ = 0;
            ended_ = false;
            said_.clear();
        }
        std::random_device rd;
        prefix_ = std::format("jolt-{}-{:08x}{:08x}", os::Getpid(), rd(), rd());
        auto [r, w, perr] = os::Pipe();
        if (perr) return std::format("can't read macOS' log for the audit: {}", errText(perr));
        stream_ = os::exec::Command("/usr/bin/log", "stream", "--style", "ndjson", "--predicate",
                                    std::format("sender == \"Sandbox\" AND eventMessage CONTAINS \"{}\"", prefix_));
        stream_->Stdout = w;
        gopp::error err = stream_->Start();
        (void)w->Close();
        if (err) {
            (void)r->Close();
            stream_ = nullptr;
            return std::format("can't read macOS' log for the audit: /usr/bin/log: {}", errText(err));
        }
        reader_.Go([this, r] { read(r); });
        // It shows what is logged from some moment on: until it shows one.
        for (int k = 0; k < 100; ++k) {
            if (mark(std::format("{}-ready-{}", prefix_, k), std::chrono::milliseconds(100 + 10 * k))) return std::nullopt;
        }
        return "can't read macOS' log for the audit: log stream shows nothing of what the sandbox denies";
    }

    void stop() {
        if (stream_) {
            (void)stream_->Process->Kill();
            reader_.Wait();
            (void)stream_->Wait();
            stream_ = nullptr;
        }
        std::lock_guard lock(mu_);
        denials_.clear();
    }

    void read(const ptr<os::File>& r) {
        auto in = make_ptr<bufio::Reader>(r);
        for (;;) {
            auto [line, err] = in->ReadString('\n');
            if (!line.view().empty() && !line.view().starts_with('{')) {
                std::lock_guard lock(mu_);
                said_ = util::Trim(line.str());
            }
            if (line.view().starts_with('{')) {
                struct Event {
                    std::string eventMessage;
                } e;
                if (!json::Unmarshal(line.view(), &e)) {
                    if (auto d = mac::ParseDenial(e.eventMessage); d && d->tag.starts_with(prefix_)) {
                        std::lock_guard lock(mu_);
                        ++read_;
                        denials_[d->tag].push_back(std::move(*d));
                    }
                }
            }
            if (err) break;
        }
        (void)r->Close();
        std::lock_guard lock(mu_);
        ended_ = true;
    }

    gopp::sync::Mutex startMu_;
    int jobs_ = 0;
    std::string prefix_;
    long next_ = 0;
    ptr<os::exec::Cmd> stream_;
    gopp::sync::WaitGroup reader_;
    gopp::sync::Mutex mu_;
    std::map<std::string, std::vector<mac::Denial>> denials_;  // by tag
    long read_ = 0;       // denials since the log was first read
    bool ended_ = false;  // log stream has
    std::string said_;    // its last line that is no message
};

AuditLog& auditLog() {
    static AuditLog log;
    return log;
}

// What the probe found missing, or nothing: a process that confines itself,
// which one that is confined already can't.
std::optional<std::string> probe() {
    auto cmd = self({std::string(markerArg), ""});
    auto [out, err] = cmd->CombinedOutput();
    if (!err) return std::nullopt;
    const std::string said(asStringView(out));
    return std::format("the macOS sandbox can't be set up: {}; a job never runs without one (ADR-0008)", said.empty() ? errText(err) : said);
}

}  // namespace

std::vector<std::string> NetworkFiles() {
    std::vector<std::string> out;
    for (const char* f : {"/etc/resolv.conf", "/etc/hosts", "/etc/ssl"}) {
        if (osFiles().exists(f)) out.push_back(mac::Resolve(f, osFiles()));
    }
    return out;
}

std::optional<int> InitMain(int argc, char** argv) {
    if (argc >= 3 && argv[1] == markerArg) {
        if (auto err = unix::SandboxInit(mac::MarkerProfile(markerFile(argv[2]), argv[2]))) {
            (void)os::Stderr.WriteString(errText(err));
            return 125;
        }
        auto [f, err] = os::OpenFile(markerFile(argv[2]), os::O_WRONLY_ | os::O_CREATE_, 0600);
        if (!err) (void)f->Close();
        return 0;
    }
    if (argc < 5 || argv[1] != initArg) return std::nullopt;
    unix::CloseOnExec(errorPipe);
    auto fail = [](const std::string& why) {
        (void)syscall::Write(errorPipe, as_bytes(why));
        return 125;
    };
    auto [profile, rerr] = os::ReadFile(argv[2]);
    if (rerr) return fail("can't read the sandbox's profile: " + errText(rerr));
    if (auto err = unix::SandboxInit(asStringView(profile))) return fail(errText(err));
    std::vector<string> args;
    for (int i = 4; i < argc; ++i) args.push_back(string(argv[i]));
    std::vector<string> env;
    for (const auto& e : os::Environ()) env.push_back(e);
    gopp::error err = syscall::Exec(argv[3], args, env);
    (void)os::Stderr.WriteString(std::format("can't run {}, which isn't in the sandbox or isn't a program: {}\n", argv[3], errText(err)));
    return 127;
}

// Image ids are Linux's user namespaces' (ADR-0022).
std::variant<ImageIds, std::string> MachineImageIds() { return std::string("subordinate ids are Linux's"); }
std::optional<std::string> RunWithImageIds(const std::vector<std::string>&, const ImageIds&) { return "subordinate ids are Linux's"; }
std::optional<std::string> RemoveWithImageIds(const std::string&, const ImageIds&) { return "subordinate ids are Linux's"; }

// The probe's steps are Linux's namespaces; macOS's is Unavailable's.
ProbeResult Probe() { return ProbeResult{ProbeResult::Step::None, 0}; }
HostFacts ReadHostFacts() { return HostFacts{}; }
std::optional<std::string> Diagnose(const ProbeResult&, const HostFacts&) { return Unavailable(); }

std::optional<std::string> Unavailable() {
    // Once per process, under sync::Once: the probe parks.
    static gopp::sync::Once once;
    static std::optional<std::string> why;
    once.Do([] { why = probe(); });
    return why;
}

std::optional<std::string> AuditUnavailable() {
    constexpr int admin = 80;  // the group of macOS' administrators
    auto [groups, err] = os::Getgroups();
    if (os::Geteuid() == 0 || os::Getegid() == admin || (!err && std::find(groups.begin(), groups.end(), admin) != groups.end())) return std::nullopt;
    return "an audit on macOS needs an administrator's account, which can read what the sandbox denied; --no-audit builds without one (SANDBOX-011)";
}

Result Run(const Spec& spec) {
    Result res;
    if (auto why = Unavailable()) {
        res.error = *why;
        return res;
    }
    if (spec.argv.empty()) {
        res.error = "no command";
        return res;
    }
    if (spec.root.size() || spec.step) {
        res.error = "an image's root file system is Linux's (SANDBOX-008)";
        return res;
    }
    // Its own directories exist when it starts (SANDBOX-001 rule 10).
    for (const auto* d : {&spec.tmp, &spec.home, &spec.scratch}) {
        if (!d->empty()) (void)os::MkdirAll(*d, 0777);
    }
    auto isFile = [](const std::string& p) {
        auto [fi, err] = os::Stat(p);
        return !err && fi->Mode().IsRegular();
    };
    auto prog = mac::FindProgram(spec.argv[0], spec.env, isFile);
    if (!prog) {
        res.error = std::format("{}: not found on the job's PATH", spec.argv[0]);
        // A program of the machine that the job may not run (SANDBOX-001 S06).
        if (spec.detect) {
            if (auto found = mac::FindProgram(spec.argv[0], {{"PATH", os::Getenv("PATH").str()}}, isFile)) {
                res.violations.push_back({"execute", filepath::Clean(*found).str()});
            }
        }
        return res;
    }
    auto planned = mac::AccessOf(spec, osFiles());
    if (auto* e = std::get_if<std::string>(&planned)) {
        res.error = *e;
        return res;
    }
    const mac::Access& access = std::get<mac::Access>(planned);

    // Its tag in macOS' log, if the build audits.
    std::string tag;
    struct Audited {
        bool on = false;
        ~Audited() {
            if (on) auditLog().End();
        }
    } audited;
    if (spec.detect) {
        if (auto why = auditLog().Begin(tag)) {
            res.error = *why;
            return res;
        }
        audited.on = true;
    }

    const std::string profile = filepath::Join(spec.scratch, "profile.sb").str();
    if (auto err = os::WriteFile(profile, std::string_view(mac::Profile(spec, access, tag)), 0600)) {
        res.error = std::format("can't write the sandbox's profile: {}", errText(err));
        return res;
    }

    // stdout and stderr, each read on its own fiber and kept in the order
    // read (ENGINE-006 rules 8 and 28), and the init's errors.
    std::vector<ptr<os::File>> pipes;
    for (int k = 0; k < 3; ++k) {
        auto [r, w, err] = os::Pipe();
        if (err) {
            for (auto& f : pipes) (void)f->Close();
            res.error = std::format("can't start the command: {}", errText(err));
            return res;
        }
        pipes.push_back(r);
        pipes.push_back(w);
    }
    const auto outR = pipes[0], outW = pipes[1], errR = pipes[2], errW = pipes[3], initR = pipes[4], initW = pipes[5];
    std::vector<std::string> args = {std::string(initArg), profile, *prog};
    args.insert(args.end(), spec.argv.begin(), spec.argv.end());
    auto cmd = self(args);
    std::vector<string> env;
    for (const auto& [k, v] : spec.env) env.push_back(string(k + "=" + v));
    // Go's nil Env is this process's environment: never that.
    if (env.empty()) env.push_back(string("PATH="));
    cmd->Env = slice<string>::of(std::span<const string>(env));
    cmd->Dir = string(spec.cwd);
    cmd->Stdout = outW;
    cmd->Stderr = errW;
    cmd->ExtraFiles = {initW};
    // A session and a process group of its own, without a terminal
    // (SANDBOX-002 rule 2): Ctrl-C on the client's doesn't reach it
    // (ENGINE-003).
    syscall::SysProcAttr attr;
    attr.Setsid = true;
    cmd->SysProcAttr = attr;

    auto parts = std::make_shared<Parts>();
    parts->on_output = spec.on_output;
    gopp::error err = cmd->Start();
    for (const auto& w : {outW, errW, initW}) (void)w->Close();
    auto readers = std::make_shared<gopp::sync::WaitGroup>();
    readers->Go([parts, r = outR] { readAll(r, *parts, false); });
    readers->Go([parts, r = errR] { readAll(r, *parts, true); });
    auto initSaid = std::make_shared<Parts>();
    readers->Go([initSaid, r = initR] { readAll(r, *initSaid, true); });

    // Its time limit: SIGTERM to its process group, then SIGKILL grace
    // later (SANDBOX-003 rule 3). The timers act only while the command
    // runs (done unset).
    struct Limit {
        gopp::sync::Mutex mu;
        bool done = false;
        bool timed_out = false;
        ptr<time::Timer> first, kill;
    };
    auto lim = std::make_shared<Limit>();
    if (!err) {
        const int pid = cmd->Process->Pid;
        if (spec.cancel) spec.cancel->Attach([pid] { killAll(pid); });
        if (spec.timeout) {
            const auto grace = spec.grace;
            std::lock_guard lock(lim->mu);
            lim->first = time::AfterFunc(time::Duration(*spec.timeout), [lim, pid, grace] {
                std::lock_guard lock(lim->mu);
                if (lim->done) return;
                lim->timed_out = true;
                (void)syscall::Kill(-pid, syscall::SIGTERM_);
                lim->kill = time::AfterFunc(time::Duration(grace), [lim, pid] {
                    std::lock_guard lock(lim->mu);
                    if (!lim->done) killAll(pid);
                });
            });
        }
        err = cmd->Wait();
        if (spec.cancel) spec.cancel->Detach();
        // Every process it started that still runs is killed when its
        // command ends (SANDBOX-001 rule 11).
        killAll(pid);
    }
    bool timedOut = false;
    {
        std::lock_guard lock(lim->mu);
        lim->done = true;
        timedOut = lim->timed_out;
        if (lim->first) lim->first->Stop();
        if (lim->kill) lim->kill->Stop();
    }
    // What is left in the pipes is there already: a process that left the
    // session and holds them isn't waited for.
    const auto last = time::Now().Add(time::Duration(std::chrono::seconds(2)));
    for (const auto& r : {outR, errR, initR}) (void)r->SetReadDeadline(last);
    readers->Wait();
    {
        std::lock_guard lock(parts->mu);
        res.parts = std::move(parts->parts);
    }
    res.output = JoinOutput(res.parts);
    if (spec.cancel && spec.cancel->Stopped()) {
        res.cancelled = true;
        res.error = "stopped: the job was cancelled";
        return res;
    }
    if (!cmd->ProcessState) {
        res.error = std::format("can't start the command {}: {}", *prog, errText(err));
        return res;
    }
    if (const std::string why = JoinOutput(initSaid->parts); !why.empty()) {
        res.error = "can't set up the job's sandbox: " + why;
        return res;
    }
    const auto status = cmd->ProcessState->Sys();
    res.exit_code = status.Signaled() ? 128 + static_cast<int>(status.Signal()) : status.ExitStatus();
    res.timed_out = timedOut;
    if (spec.detect) {
        std::vector<mac::Denial> denials;
        if (auto why = auditLog().Collect(tag, denials)) {
            res.error = *why;
            return res;
        }
        res.violations = mac::Violations(denials, spec, access, osFiles());
    }
    return res;
}

}  // namespace jolt::sandbox

#endif  // __APPLE__
