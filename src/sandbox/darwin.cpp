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
// Beside it runs a process of Jolt's, the pump, whose denials tell when all
// of a job's have been read, and stand in for those that macOS doesn't log
// (darwin_plan.hpp, LogGaps).
//
// A job never runs without a sandbox (SANDBOX-001 rule 1). Linux's builds
// compile this file to nothing.
#if defined(__APPLE__)

#include "sandbox/sandbox.hpp"

#include "files/sys.hpp"
#include "sandbox/darwin_plan.hpp"
#include "sandbox/private_view.hpp"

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
#include <charconv>
#include <chrono>
#include <cstdint>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string_view>
#include <utility>
#include <variant>
#include <string>
#include <vector>

namespace jolt::sandbox {

using namespace gopp;
namespace unix = gopp::unix;

namespace {

// "<jolt> __jolt-sandbox-init <profile's file> <program> <argv>...",
// "<jolt> __jolt-sandbox-probe" and "<jolt> __jolt-sandbox-pump <id>".
constexpr std::string_view initArg = "__jolt-sandbox-init", probeArg = "__jolt-sandbox-probe", pumpArg = "__jolt-sandbox-pump";
// The pipe on which the init says why it couldn't confine itself; closed
// when it becomes the command.
constexpr int errorPipe = 3;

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
    // The job's private directory shown as /jolt, in stdout and in stderr.
    std::optional<PrivateOutput> shown[2];

    void Add(std::string_view data, bool to_stderr) {
        std::lock_guard lock(mu);
        auto& p = shown[to_stderr];
        const std::string text = p ? p->Write(data) : std::string();
        add(p ? std::string_view(text) : data, to_stderr);
    }
    void Close(bool to_stderr) {
        std::lock_guard lock(mu);
        if (auto& p = shown[to_stderr]) add(p->Close(), to_stderr);
    }

private:
    void add(std::string_view data, bool to_stderr) {
        if (data.empty()) return;
        AppendOutput(parts, data, to_stderr);
        if (on_output) on_output(data, to_stderr);
    }
};

void readAll(const ptr<os::File>& r, Parts& parts, bool to_stderr) {
    std::vector<byte> buf(32 * 1024);
    for (;;) {
        auto [n, err] = r->Read(std::span<byte>(buf.data(), buf.size()));
        if (n > 0) parts.Add(std::string_view(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n)), to_stderr);
        if (err) break;
    }
    parts.Close(to_stderr);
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

// A steady clock's time, the same for every process of the machine.
std::int64_t steadyNow() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// The pump (darwin_plan.hpp), a process of its own: "<jolt>
// __jolt-sandbox-pump <id>", which makes denials around each minute's
// start until that shows in the log. Its standard input tells it: "w <time>"
// when a minute started, "b" for a burst now, "q" that it needn't look for
// minutes. It ends with its input.
int pumpMain(const std::string& id) {
    if (auto err = unix::SandboxInit(mac::PumpProfile())) {
        (void)os::Stderr.WriteString(errText(err));
        return 125;
    }
    auto lines = make_chan<std::string>(64);
    go([lines]() mutable {
        auto in = make_ptr<bufio::Reader>(os::NewFile(0, "the audit"));
        for (;;) {
            auto [line, err] = in->ReadString('\n');
            if (err) break;
            lines.send(line.str());
        }
        lines.close();
    });
    mac::PumpEntry e;
    e.id = id;
    auto denied = [&](int n) {
        for (int k = 0; k < n; ++k, ++e.seq) {
            e.time = steadyNow();
            auto [f, err] = os::OpenFile(mac::PumpPath(e), os::O_WRONLY_ | os::O_CREATE_, 0600);
            if (!err) (void)f->Close();
        }
    };
    constexpr std::int64_t ms = 1'000'000;
    std::int64_t minute = 0;  // when the last one started; 0: to be found
    bool looks = true, ended = false;
    int made = 0;  // since it looks for the next minute
    denied(2 * mac::LogGaps::Unlogged);
    while (!ended) {
        const std::int64_t wait = looks ? minute + mac::LogGaps::Minute - 5 * ms - steadyNow() : 60'000 * ms;
        // Close together when a known minute ends, and eight at once while
        // its end is to be found, so that nothing else gets between them.
        const bool near = minute != 0 && made < 100;
        if (wait <= 0) {
            denied(near ? 1 : mac::LogGaps::Unlogged);
            ++made;
        } else {
            made = 0;
        }
        const auto pause = std::chrono::nanoseconds(wait > 0 ? wait : near ? ms / 2 : 20 * ms);
        select(recv(lines,
                     [&](std::string line, bool ok) {
                         if (!ok) ended = true;
                         else if (line == "b\n") denied(mac::LogGaps::Unlogged + 2);
                         else if (line == "q\n") looks = false;
                         else if (line.starts_with("w ")) (void)std::from_chars(line.data() + 2, line.data() + line.size(), minute);
                     }),
               recv(time::After(time::Duration(pause)), [](time::Time) {}));
    }
    return 0;
}

class AuditLog {
public:
    // A job of a build that audits: its tag, for its denials, and when it
    // started.
    struct Job {
        std::string tag;
        std::int64_t start = 0;
    };
    // The log is read from the first job's Begin to the last one's End;
    // why, if it can't be.
    std::optional<std::string> Begin(Job& job) {
        std::lock_guard lock(startMu_);
        if (jobs_ == 0) {
            if (auto why = start()) {
                stop();
                return why;
            }
        }
        ++jobs_;
        job.tag = std::format("{}-{}", prefix_, next_++);
        job.start = steadyNow();
        return std::nullopt;
    }

    // Every denial with the job's tag, once they have all been read; why
    // not, if they haven't been, or if one may be missing.
    std::optional<std::string> Collect(const Job& job, std::vector<mac::Denial>& out) {
        const std::int64_t end = steadyNow();
        const bool arrived = reached(end, std::chrono::seconds(20));
        // A minute that started while the job ran shows a moment later.
        auto answer = mac::LogGaps::Answer::Pending;
        for (int k = 1; arrived && steadyNow() < end + 25 * mac::LogGaps::Second; ++k, time::Sleep(std::chrono::milliseconds(5))) {
            // That another pump's entry accounts for a gap shows only until a
            // later entry, which this pump makes none of before the next minute.
            if (k % 50 == 0) tell("b\n");
            {
                std::lock_guard lock(mu_);
                answer = gaps_->Between(job.start, end);
            }
            if (answer != mac::LogGaps::Answer::Pending) break;
        }
        std::lock_guard lock(mu_);
        if (auto it = denials_.find(job.tag); it != denials_.end()) {
            out = std::move(it->second);
            denials_.erase(it);
        }
        if (arrived && answer == mac::LogGaps::Answer::Complete) return std::nullopt;
        if (arrived && !out.empty()) return std::nullopt;  // it fails for what is known
        if (arrived) ++unread_;
        if (arrived) return "the audit can't tell what the job tried: macOS didn't log every denial made while it ran; build it again";
        return std::format("the audit can't tell what the job tried: macOS' log didn't show what the sandbox denied within 20 s (log stream{})", ended_ ? " ended" : "");
    }

    int Unread() {
        std::lock_guard lock(mu_);
        return unread_;
    }

    void End() {
        std::lock_guard lock(startMu_);
        if (--jobs_ == 0) stop();
    }

private:
    // Whether the log shows a denial that the pump made at time or later,
    // and with it all that were made before.
    bool reached(std::int64_t time, std::chrono::milliseconds limit) {
        const auto until = std::chrono::steady_clock::now() + limit;
        // Again now and then: the first of them may not be logged, nor any
        // before the log is read.
        for (int k = 0; std::chrono::steady_clock::now() < until; ++k) {
            if (k % 50 == 0) tell("b\n");
            {
                std::lock_guard lock(mu_);
                if (pumped_ >= time) return true;
                if (ended_) return false;
            }
            time::Sleep(std::chrono::milliseconds(4));
        }
        return false;
    }

    void tell(std::string_view line) {
        std::lock_guard lock(tellMu_);
        if (toPump_) (void)toPump_->WriteString(line);
    }

    // Where the last known start of a minute is kept for the next process.
    static std::string minuteFile() { return filepath::Join(os::TempDir(), "jolt-audit-minute").str(); }

    std::optional<std::string> start() {
        if (auto why = AuditUnavailable()) return why;
        std::random_device rd;
        const std::string id = std::format("{}x{:08x}{:08x}", os::Getpid(), rd(), rd());
        prefix_ = "jolt-" + id;
        {
            std::lock_guard lock(mu_);
            ended_ = false;
            pumped_ = 0;
            gaps_.emplace(id);
            told_ = 0;
        }
        auto [r, w, perr] = os::Pipe();
        if (perr) return std::format("can't read macOS' log for the audit: {}", errText(perr));
        stream_ = os::exec::Command("/usr/bin/log", "stream", "--style", "ndjson", "--predicate",
                                    std::format("processID == 0 AND sender == \"Sandbox\" AND (eventMessage CONTAINS \"{}\" OR eventMessage CONTAINS \"{}-\")", prefix_, mac::PumpTag));
        stream_->Stdout = w;
        gopp::error err = stream_->Start();
        (void)w->Close();
        if (err) {
            (void)r->Close();
            stream_ = nullptr;
            return std::format("can't read macOS' log for the audit: /usr/bin/log: {}", errText(err));
        }
        reader_.Go([this, r, id] { read(r, id); });
        pump_ = self({std::string(pumpArg), id});
        auto [in, ierr] = pump_->StdinPipe();
        if (ierr) return std::format("can't start the audit's process: {}", errText(ierr));
        if (auto e = pump_->Start()) {
            pump_ = nullptr;
            return std::format("can't start the audit's process: {}", errText(e));
        }
        {
            std::lock_guard lock(tellMu_);
            toPump_ = in;
        }
        // The log shows what is made from some moment on: until it does.
        if (!reached(steadyNow(), std::chrono::seconds(30))) return "can't read macOS' log for the audit: log stream shows nothing of what the sandbox denies";
        auto [kept, kerr] = os::ReadFile(minuteFile());
        const std::string text(asStringView(kept));
        std::int64_t minute = 0;
        const std::int64_t now = steadyNow();
        if (!kerr && std::from_chars(text.data(), text.data() + text.size(), minute).ec == std::errc{} && minute < now && minute > now - mac::LogGaps::Minute) {
            {
                std::lock_guard lock(mu_);
                if (!gaps_->Started()) gaps_->Known(minute);
            }
            tellMinute();
        }
        return std::nullopt;
    }

    void stop() {
        {
            std::lock_guard lock(tellMu_);
            if (toPump_) (void)toPump_->Close();
            toPump_ = nullptr;
        }
        if (pump_ && pump_->Process) {
            (void)pump_->Process->Kill();
            (void)pump_->Wait();
        }
        pump_ = nullptr;
        if (stream_) {
            (void)stream_->Process->Kill();
            reader_.Wait();
            (void)stream_->Wait();
            stream_ = nullptr;
        }
        std::lock_guard lock(mu_);
        denials_.clear();
    }

    // Tells the pump what the log said of minutes, if it is new.
    void tellMinute() {
        std::string line;
        {
            std::lock_guard lock(mu_);
            if (gaps_->LogsAll()) {
                if (std::exchange(told_, -1) != -1) line = "q\n";
            } else if (auto at = gaps_->Started().value_or(0); at != told_) {
                told_ = at;
                line = std::format("w {}\n", at);
            }
        }
        if (line.empty()) return;
        tell(line);
        if (line[0] == 'w' && line != "w 0\n") (void)os::WriteFile(minuteFile(), std::string_view(line).substr(2), 0600);
    }

    void read(const ptr<os::File>& r, const std::string& id) {
        auto in = make_ptr<bufio::Reader>(r);
        for (;;) {
            auto [line, err] = in->ReadString('\n');
            if (line.view().starts_with('{')) {
                struct Event {
                    std::string eventMessage;
                } e;
                if (!json::Unmarshal(line.view(), &e)) {
                    if (auto d = mac::ParseDenial(e.eventMessage)) {
                        if (auto p = mac::ParsePumpPath(d->target)) {
                            {
                                std::lock_guard lock(mu_);
                                gaps_->See(*p);
                                if (p->id == id) pumped_ = std::max(pumped_, p->time);
                            }
                            tellMinute();
                        } else if (d->tag.starts_with(prefix_)) {
                            std::lock_guard lock(mu_);
                            denials_[d->tag].push_back(std::move(*d));
                        }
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
    ptr<os::exec::Cmd> stream_, pump_;
    gopp::sync::WaitGroup reader_;
    gopp::sync::Mutex tellMu_;
    ptr<os::File> toPump_;
    gopp::sync::Mutex mu_;
    std::map<std::string, std::vector<mac::Denial>> denials_;  // by tag
    std::optional<mac::LogGaps> gaps_;
    std::int64_t pumped_ = 0;  // when the last of the pump's that was read was made
    std::int64_t told_ = 0;    // the minute the pump was told
    bool ended_ = false;       // log stream has
    int unread_ = 0;           // the jobs whose denials it couldn't tell
};

AuditLog& auditLog() {
    static AuditLog log;
    return log;
}

// What the probe found missing, or nothing: a process that confines itself,
// which one that is confined already can't.
std::optional<std::string> probe() {
    auto cmd = self({std::string(probeArg)});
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
    if (argc == 2 && argv[1] == probeArg) {
        if (auto err = unix::SandboxInit("(version 1)\n(allow default)\n")) {
            (void)os::Stderr.WriteString(errText(err));
            return 125;
        }
        return 0;
    }
    if (argc == 3 && argv[1] == pumpArg) return pumpMain(argv[2]);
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

int UnreadAudits() { return auditLog().Unread(); }

std::optional<std::string> AuditUnavailable() {
    constexpr int admin = 80;  // the group of macOS' administrators
    auto [groups, err] = os::Getgroups();
    if (os::Geteuid() == 0 || os::Getegid() == admin || (!err && std::find(groups.begin(), groups.end(), admin) != groups.end())) return std::nullopt;
    return "an audit on macOS needs an administrator's account, which can read what the sandbox denied (SANDBOX-011)";
}

namespace {

// Runs spec, whose private directory is dir, if it has one.
Result run(const Spec& spec, const std::string& dir) {
    Result res;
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
    // Its working directory too: on a worker, the recipe's directory isn't
    // there for a job that declares none of its files (DIST-001 rule 8).
    if (!spec.cwd.empty()) {
        if (auto err = os::MkdirAll(spec.cwd, 0777)) {
            res.error = std::format("can't create the working directory {}: {}", spec.cwd, errText(err));
            return res;
        }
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
    AuditLog::Job job;
    struct Audited {
        bool on = false;
        ~Audited() {
            if (on) auditLog().End();
        }
    } audited;
    if (spec.detect) {
        if (auto why = auditLog().Begin(job)) {
            res.error = *why;
            return res;
        }
        audited.on = true;
    }

    const std::string profile = filepath::Join(spec.scratch, "profile.sb").str();
    if (auto err = os::WriteFile(profile, std::string_view(mac::Profile(spec, access, job.tag)), 0600)) {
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
    if (!dir.empty()) {
        for (auto& p : parts->shown) p.emplace(dir);
    }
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
        if (auto why = auditLog().Collect(job, denials)) {
            res.error = *why;
            return res;
        }
        res.violations = mac::Violations(denials, spec, access, osFiles());
    }
    return res;
}

}  // namespace

Result Run(const Spec& spec) {
    Result res;
    if (auto why = Unavailable()) {
        res.error = *why;
        return res;
    }
    if (!PrivateView::Needed(spec)) return run(spec, "");
    auto made = PrivateView::Make(spec);
    if (auto* e = std::get_if<std::string>(&made)) {
        res.error = *e;
        return res;
    }
    PrivateView& view = *std::get<0>(made);
    res = run(view.JobSpec(), view.Dir());
    if (auto why = view.Close(); why && !res.error) res.error = *why;
    auto fixed = [&](std::string s) {
        PrivateOutput o(view.Dir());
        std::string t = o.Write(s);
        return t + o.Close();
    };
    if (res.error) res.error = fixed(*res.error);
    for (auto& v : res.violations) v.target = fixed(v.target);
    return res;
}

}  // namespace jolt::sandbox

#endif  // __APPLE__
