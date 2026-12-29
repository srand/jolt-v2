// The logon session a job on Windows runs in (windows_session.hpp). The
// frames are portable; the rest is Windows's.
#include "sandbox/windows_session.hpp"

#include <charconv>

#if defined(_WIN32)
#include "files/acl.hpp"

#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <array>
#include <cstddef>
#include <format>
#include <map>
#include <mutex>
#include <random>
#include <span>
#endif

namespace jolt::sandbox::win {

std::string Frame(const std::vector<std::string>& fields) {
    std::string body;
    for (const auto& f : fields) {
        body += f;
        body += '\0';
    }
    std::string out;
    for (int i = 0; i < 4; ++i) out += static_cast<char>((body.size() >> (8 * i)) & 0xff);
    return out + body;
}

std::vector<std::string> Fields(std::string_view body) {
    std::vector<std::string> out;
    while (!body.empty()) {
        const std::size_t end = body.find('\0');
        if (end == std::string_view::npos) break;
        out.emplace_back(body.substr(0, end));
        body.remove_prefix(end + 1);
    }
    return out;
}

namespace {

constexpr std::string_view startWord = "start";

std::optional<std::uint64_t> number(const std::string& s) {
    std::uint64_t n = 0;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (ec != std::errc() || end != s.data() + s.size()) return std::nullopt;
    return n;
}

}  // namespace

std::vector<std::string> StartFields(const StartRequest& r) {
    std::vector<std::string> f = {std::string(startWord), r.program, r.command_line, r.cwd, r.drive, r.sid, r.network ? "1" : "0",
                                  std::to_string(r.job), std::to_string(r.out), std::to_string(r.err), std::to_string(r.args.size())};
    f.insert(f.end(), r.args.begin(), r.args.end());
    f.insert(f.end(), r.env.begin(), r.env.end());
    return f;
}

std::optional<StartRequest> ParseStart(const std::vector<std::string>& f) {
    constexpr std::size_t head = 11;
    if (f.size() < head || f[0] != startWord) return std::nullopt;
    const auto job = number(f[7]), out = number(f[8]), err = number(f[9]), args = number(f[10]);
    if (!job || !out || !err || !args || *args > f.size() - head) return std::nullopt;
    StartRequest r;
    r.program = f[1];
    r.command_line = f[2];
    r.cwd = f[3];
    r.drive = f[4];
    r.sid = f[5];
    r.network = f[6] == "1";
    r.job = *job;
    r.out = *out;
    r.err = *err;
    const auto env = f.begin() + static_cast<std::ptrdiff_t>(head + *args);
    r.args.assign(f.begin() + static_cast<std::ptrdiff_t>(head), env);
    r.env.assign(env, f.end());
    return r;
}

#if defined(_WIN32)

namespace {

namespace os = gopp::os;
namespace syscall = gopp::syscall;
namespace windows = gopp::windows;
using gopp::byte;
using gopp::uint32;
using gopp::uintptr;
using windows::Handle;

std::string errText(const gopp::error& err) { return err ? err->Error().str() : std::string("unknown error"); }

void closeHandle(Handle& h) {
    if (h) (void)windows::CloseHandle(h);
    h = 0;
}

bool writeAll(Handle h, std::string_view data) {
    while (!data.empty()) {
        auto [n, err] = syscall::Write(h, std::span<const byte>(reinterpret_cast<const byte*>(data.data()), data.size()));
        if (err || n <= 0) return false;
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

bool readAll(Handle h, std::span<byte> to) {
    while (!to.empty()) {
        auto [n, err] = syscall::Read(h, to);
        if (err || n <= 0) return false;
        to = to.subspan(static_cast<std::size_t>(n));
    }
    return true;
}

// The next frame's fields, or nothing at the end.
std::optional<std::vector<std::string>> readFrame(Handle h) {
    std::array<byte, 4> size{};
    if (!readAll(h, size)) return std::nullopt;
    std::size_t n = 0;
    for (std::size_t i = 0; i < 4; ++i) n |= static_cast<std::size_t>(size[i]) << (8 * i);
    std::string body(n, '\0');
    if (!readAll(h, std::span<byte>(reinterpret_cast<byte*>(body.data()), n))) return std::nullopt;
    return Fields(body);
}

// The words that aren't startWord, and the answers.
constexpr const char* breakWord = "break";
constexpr const char* endWord = "end";
constexpr const char* drivesWord = "drives";
constexpr const char* okWord = "ok";

// --- the helper ---------------------------------------------------------

// The security of what the helper makes for the AppContainer sid: rights
// for it, everything for its owner, this user.
struct Security {
    gopp::ptr<windows::SECURITY_DESCRIPTOR> sd;
    windows::SecurityAttributes attr;
};
std::variant<Security, std::string> security(const std::string& sddl) {
    auto [sd, err] = windows::SecurityDescriptorFromString(sddl);
    if (err) return errText(err);
    Security s;
    s.sd = sd;
    s.attr.Length = sizeof(s.attr);
    s.attr.SecurityDescriptor = sd->Pointer();
    return s;
}

// Serves a job's NUL: each client of the pipe reads its end, and what it
// writes is dropped. There are always more instances that wait for a
// client, as opening a pipe whose instances are all taken fails.
class NulServer {
public:
    // The name of a pipe that Serve can serve, below \\.\pipe\.
    static std::string NewName() {
        std::random_device rd;
        return std::format("jolt-nul-{}-{:08x}{:08x}", os::Getpid(), rd(), rd());
    }
    // Serves the pipe name to sid, or says why it can't be. Several servers
    // of one name, of which one is the first, share its clients: one alone
    // is slower than a program that opens and closes NUL over and over.
    static std::variant<std::unique_ptr<NulServer>, std::string> Serve(const std::string& sid, const std::string& name, bool first) {
        // Every process may be of low integrity, as an AppContainer's is.
        auto sec = security(std::format("D:(A;;GA;;;OW)(A;;GRGW;;;{})S:(ML;;NW;;;LW)", sid));
        if (auto* e = std::get_if<std::string>(&sec)) return *e;
        auto s = std::unique_ptr<NulServer>(new NulServer);
        s->security_ = std::get<Security>(std::move(sec));
        s->name_ = name;
        s->first_ = first;
        auto [port, err] = windows::CreateIoCompletionPort(windows::InvalidHandle, 0, 0, 1);
        if (err) return errText(err);
        s->port_ = port;
        if (auto e = s->offer()) return *e;
        s->wg_.Go([p = s.get()] { p->serve(); });
        s->serving_ = true;
        return s;
    }
    ~NulServer() {
        if (serving_) {
            (void)windows::PostQueuedCompletionStatus(port_, 0, endKey, nullptr);
            wg_.Wait();
        }
        // Closing an instance ends its I/O, whose completions come before
        // its memory may go.
        for (auto& [p, i] : instances_) closeHandle(i->pipe);
        std::erase_if(instances_, [](const auto& e) { return e.second->pending == 0; });
        while (!instances_.empty() && next(5000)) {
        }
        for (auto& [p, i] : instances_) (void)i.release();  // never seen: Windows may still write to it
        closeHandle(port_);
    }
    NulServer(const NulServer&) = delete;
    NulServer& operator=(const NulServer&) = delete;

private:
    static constexpr uintptr endKey = 1;
    static constexpr uint32 tick = 10;  // milliseconds between two looks for reads that wait
    // The machine's named pipes: "pipe" leads to a part of them here.
    static constexpr const char* pipes = "\\\\.\\GLOBALROOT\\Device\\NamedPipe\\";
    static constexpr int waiting = 64;  // instances of each server that wait for a client
    // The empty messages a client finds, each the end to one read; after
    // them a read ends the pipe (endReads), and a write to it then fails.
    static constexpr int ends = 2;

    struct Instance;
    enum class Kind { connect, read, write };
    struct Operation {
        windows::Overlapped o;  // first: Windows gives its address back
        Instance* of = nullptr;
        Kind kind = Kind::connect;
    };
    struct Instance {
        Handle pipe = 0;
        Operation connect, read, write;
        int pending = 0;      // completions to come
        bool client = false;  // counted in clients_
    };

    NulServer() = default;

    // Whether an operation will complete on the port: one that is done at
    // once doesn't (SetFileCompletionNotificationModes).
    static bool waits(const gopp::error& err) { return gopp::errors::Is(err, windows::ERROR_IO_PENDING_); }

    // Keeps enough instances waiting.
    std::optional<std::string> offer() {
        while (listening_ < waiting) {
            const uint32 first = std::exchange(first_, false) ? windows::FILE_FLAG_FIRST_PIPE_INSTANCE_ : 0;
            auto [pipe, err] = windows::CreateNamedPipe(pipes + name_, windows::PIPE_ACCESS_DUPLEX_ | windows::FILE_FLAG_OVERLAPPED_ | first,
                                                        windows::PIPE_TYPE_MESSAGE_ | windows::PIPE_REJECT_REMOTE_CLIENTS_, windows::PIPE_UNLIMITED_INSTANCES_,
                                                        4096, 65536, 0, &security_.attr);
            if (err) return errText(err);
            auto i = std::make_unique<Instance>();
            i->pipe = pipe;
            i->connect.of = i->read.of = i->write.of = i.get();
            i->read.kind = Kind::read;
            i->write.kind = Kind::write;
            Instance* at = i.get();
            instances_.emplace(at, std::move(i));
            auto perr = windows::CreateIoCompletionPort(pipe, port_, 0, 0).second;
            if (!perr) perr = windows::SetFileCompletionNotificationModes(pipe, windows::FILE_SKIP_COMPLETION_PORT_ON_SUCCESS_);
            if (!perr) perr = await(*at);
            if (perr) {
                closeHandle(at->pipe);
                drop(*at);
                return errText(perr);
            }
        }
        return std::nullopt;
    }
    // Waits for i's next client.
    gopp::error await(Instance& i) {
        for (;;) {
            const auto err = windows::ConnectNamedPipe(i.pipe, &i.connect.o);
            if (waits(err)) {
                ++i.pending;
                ++listening_;
                return nullptr;
            }
            if (err && !gopp::errors::Is(err, windows::ERROR_PIPE_CONNECTED_)) return err;
            if (serveClient(i)) return nullptr;
            if (auto derr = windows::DisconnectNamedPipe(i.pipe)) return derr;
        }
    }
    // A client came: it finds empty messages, each the end to one read.
    // False if it is gone already.
    bool serveClient(Instance& i) {
        for (int k = 0; k < ends; ++k) {
            const auto err = windows::WriteFile(i.pipe, {}, nullptr, &i.write.o);
            if (waits(err)) ++i.pending;
            else if (err) break;
        }
        if (!read(i)) return false;
        i.client = true;
        ++clients_;
        return true;
    }
    // Reads what the client writes until a read waits; false if it is gone.
    bool read(Instance& i) {
        for (;;) {
            const auto err = windows::ReadFile(i.pipe, buf_, nullptr, &i.read.o);
            if (waits(err)) {
                ++i.pending;
                return true;
            }
            if (err) return false;
        }
    }
    // Ends the reads that wait: one that began before the empty messages
    // came, which Windows doesn't wake for them, or after they were read. A
    // closed pipe is the end of a file to programs.
    void endReads() {
        for (auto& [p, i] : instances_) {
            if (!i->client || !i->pipe) continue;
            auto [info, err] = windows::NtQueryPipeLocalInformation(i->pipe);
            if (!err && info.WriteQuotaAvailable < info.OutboundQuota) closeHandle(i->pipe);  // its read completes
        }
    }
    // Forgets an instance that is closed and has no I/O left.
    void drop(Instance& i) {
        if (!i.pipe && i.pending == 0) instances_.erase(&i);
    }
    // Takes the next completion; false at the end.
    bool next(uint32 timeout) {
        uint32 n = 0;
        uintptr key = 0;
        windows::Overlapped* o = nullptr;
        const auto err = windows::GetQueuedCompletionStatus(port_, &n, &key, &o, timeout);
        if (!o) return err ? timeout == tick : key != endKey;
        auto* op = reinterpret_cast<Operation*>(o);
        Instance& i = *op->of;
        --i.pending;
        bool here = i.pipe != 0;
        if (op->kind == Kind::connect) {
            --listening_;
            here = here && !err && serveClient(i);
        } else if (op->kind == Kind::read) {
            here = here && !err && read(i);
            if (!here) {
                --clients_;
                i.client = false;
            }
        } else {
            return true;
        }
        if (here) return true;
        // Its client is gone: the instance waits for another, but for one
        // that is closed.
        if (!i.pipe || i.pending || windows::DisconnectNamedPipe(i.pipe) || await(i)) closeHandle(i.pipe);
        drop(i);
        return true;
    }
    void serve() {
        auto last = gopp::time::Now();
        while (next(clients_ ? tick : windows::INFINITE_)) {
            (void)offer();
            if (clients_ && gopp::time::Since(last) >= tick * gopp::time::Millisecond) {
                endReads();
                last = gopp::time::Now();
            }
        }
    }

    std::string name_;
    bool first_ = false;  // the next instance is the name's first
    Security security_;
    Handle port_ = 0;
    std::map<Instance*, std::unique_ptr<Instance>> instances_;
    int clients_ = 0;  // instances with a client
    int listening_ = 0;
    std::vector<byte> buf_ = std::vector<byte>(65536);  // what is written, never looked at
    bool serving_ = false;
    gopp::sync::WaitGroup wg_;
};

class Helper {
public:
    int Run() {
        in_ = windows::Handle(os::Stdin.Fd());
        out_ = windows::Handle(os::Stdout.Fd());
        const auto why = prepare();
        if (!writeAll(out_, Frame(why ? std::vector<std::string>{*why} : std::vector<std::string>{okWord})) || why) return 1;
        while (auto f = readFrame(in_)) {
            if (f->empty()) continue;
            if (f->front() == breakWord) {
                if (pid_) (void)windows::GenerateConsoleCtrlEvent(windows::CTRL_BREAK_EVENT_, pid_);
                if (!writeAll(out_, Frame({okWord}))) break;
            } else if (f->front() == drivesWord) {
                // For as long as this process runs.
                std::optional<std::string> e;
                for (std::size_t k = 1; k + 1 < f->size() && !e; k += 2) {
                    Handle drive = 0;
                    e = link((*f)[k], (*f)[k + 1], drive);
                }
                if (!writeAll(out_, Frame({e ? *e : std::string(okWord)}))) break;
            } else if (f->front() == endWord) {
                end();
                if (!writeAll(out_, Frame({okWord}))) break;
            } else if (auto r = ParseStart(*f)) {
                auto e = start(*r);
                if (e) end();
                if (!writeAll(out_, Frame(e ? std::vector<std::string>{*e} : std::vector<std::string>{okWord, std::to_string(process_)}))) break;
            } else {
                break;
            }
        }
        // Jolt is gone, or done with this session: its job's processes end
        // with the job object's last handle.
        end();
        return 0;
    }

private:
    std::optional<std::string> prepare() {
        // The jobs' standard input: the device, before NUL is another.
        auto [nul, nerr] = windows::CreateFile("NUL", windows::GENERIC_READ_, windows::FILE_SHARE_READ_ | windows::FILE_SHARE_WRITE_, nullptr, windows::OPEN_EXISTING_, 0, 0);
        if (nerr) return std::format("NUL can't be opened: {}", errText(nerr));
        nul_ = nul;
        served_ = !files::AllPackagesUseDevice("\\\\.\\NUL");
        auto [dir, derr] = windows::NtOpenDirectoryObject("\\??", windows::DIRECTORY_QUERY_ | windows::DIRECTORY_TRAVERSE_ | windows::DIRECTORY_CREATE_OBJECT_);
        if (derr) return std::format("the session's device names can't be opened: {}", errText(derr));
        names_ = dir;
        // Everyone may follow the names, AppContainers included.
        auto sec = security("D:(A;;GRGX;;;WD)(A;;GRGX;;;AC)(A;;GA;;;OW)");
        if (auto* e = std::get_if<std::string>(&sec)) return *e;
        links_ = std::get<Security>(std::move(sec));
        Handle pipe = 0;  // lives as long as this process
        return link("pipe", "\\Device\\NamedPipe\\LOCAL", pipe);
    }
    std::optional<std::string> link(const std::string& name, const std::string& target, Handle& to) {
        auto [l, err] = windows::NtCreateSymbolicLinkObject(names_, name, target, &links_.attr);
        if (err) return std::format("{} can't be set in the job's session: {}", name, errText(err));
        to = l;
        return std::nullopt;
    }
    std::optional<std::string> start(const StartRequest& r) {
        end();
        job_ = static_cast<Handle>(r.job);
        Handle out = static_cast<Handle>(r.out), err = static_cast<Handle>(r.err);
        struct Closer {
            Handle &a, &b;
            ~Closer() {
                closeHandle(a);
                closeHandle(b);
            }
        } closer{out, err};
        auto [sid, serr] = windows::StringToSid(r.sid);
        if (serr) return errText(serr);
        if (served_) {
            const std::string name = NulServer::NewName();
            for (int k = 0; k < nulServers; ++k) {
                auto s = NulServer::Serve(r.sid, name, k == 0);
                if (auto* e = std::get_if<std::string>(&s)) return std::format("the job's NUL can't be served: {}", *e);
                servers_.push_back(std::get<0>(std::move(s)));
            }
            if (auto e = link("NUL", "\\Device\\NamedPipe\\" + name, nulLink_)) return e;
        }
        if (!r.drive.empty()) {
            std::string to = r.drive;
            for (char& c : to) {
                if (c == '/') c = '\\';
            }
            if (auto e = link(JobDrive, "\\??\\" + to, drive_)) return e;
        }
        windows::SECURITY_CAPABILITIES container;
        container.AppContainerSid = sid;
        if (r.network) {
            auto caps = NetworkCapabilities();
            if (auto* e = std::get_if<std::string>(&caps)) return *e;
            container.Capabilities = std::get<0>(std::move(caps));
        }
        syscall::SysProcAttr sys;
        // A process group of its own, for CTRL_BREAK_EVENT (SANDBOX-003).
        sys.CreationFlags = windows::CREATE_NEW_PROCESS_GROUP_ | windows::NORMAL_PRIORITY_CLASS_;
        sys.JobObject = job_;
        sys.CmdLine = gopp::string(r.command_line);
        sys.ProcThreadAttributes = {container.ProcThreadAttribute()};
        syscall::ProcAttr attr;
        attr.Dir = gopp::string(r.cwd);
        for (const auto& e : r.env) attr.Env = gopp::append(attr.Env, gopp::string(e));
        attr.Files = {nul_, out, err};
        attr.Sys = &sys;
        const std::vector<gopp::string> args(r.args.begin(), r.args.end());
        auto [pid, process, perr] = syscall::StartProcess(r.program, args, &attr);
        if (perr) return errText(perr);
        pid_ = static_cast<uint32>(pid);
        process_ = process;
        return std::nullopt;
    }
    // Lets go of the job that ended.
    void end() {
        pid_ = 0;
        closeHandle(process_);
        closeHandle(job_);
        closeHandle(drive_);
        closeHandle(nulLink_);
        servers_.clear();
    }

    Handle in_ = 0, out_ = 0, nul_ = 0, names_ = 0;
    Handle job_ = 0, process_ = 0, drive_ = 0, nulLink_ = 0;
    uint32 pid_ = 0;
    bool served_ = true;
    Security links_;
    static constexpr int nulServers = 4;
    std::vector<std::unique_ptr<NulServer>> servers_;
};

// --- Jolt's side --------------------------------------------------------

// The sessions that no job uses: at most as many as jobs ran at once.
gopp::sync::Mutex idleMu;
std::vector<std::shared_ptr<Session>>& idle() {
    static auto* sessions = new std::vector<std::shared_ptr<Session>>;  // never destroyed: the helpers end with the process
    return *sessions;
}

// The drives that subst made for this logon session, each with the
// directory it stands for: no other session sees them. J: is the job's.
std::vector<std::string> substDrives() {
    std::vector<std::string> out;
    for (char c = 'A'; c <= 'Z'; ++c) {
        const std::string name = {c, ':'};
        if (name == JobDrive) continue;
        auto [to, err] = windows::QueryDosDevice(name);
        if (err || !to.view().starts_with("\\??\\") || to.view().starts_with("\\??\\UNC\\")) continue;
        out.push_back(name);
        out.push_back(to.str());
    }
    return out;
}

// The helper serves a job's NUL while the job may keep every CPU busy; it
// has little to do otherwise.
constexpr uint32 helperFlags = windows::CREATE_NO_WINDOW_ | windows::HIGH_PRIORITY_CLASS_;

// Starts this executable in a new logon session.
std::pair<Handle, std::optional<std::string>> startHelper(Handle in, Handle out) {
    auto [exe, xerr] = os::Executable();
    if (xerr) return {0, errText(xerr)};
    const std::string line = std::format("\"{}\" {}", exe.str(), SessionArg);
    const std::array<Handle, 3> files = {in, out, 0};
    // Not in this process's directory, which could then not be removed.
    const std::string dir = os::Getenv("SystemRoot").str();
    // The name and password are for other machines, which a job never asks.
    auto [p, pid, err] = windows::CreateProcessWithLogon("jolt", ".", "jolt", windows::LOGON_NETCREDENTIALS_ONLY_, line, helperFlags, dir, files);
    if (!err) return {p, std::nullopt};
    // LocalSystem, as which a service may run, can't call it, but may start
    // a process with a token.
    auto [token, terr] = windows::LogonUser("jolt", ".", "jolt", windows::LOGON32_LOGON_NEW_CREDENTIALS_, windows::LOGON32_PROVIDER_WINNT50_);
    if (!terr) {
        syscall::SysProcAttr sys;
        sys.Token = decltype(sys.Token)(token.Value);
        sys.CreationFlags = helperFlags;
        sys.CmdLine = gopp::string(line);
        syscall::ProcAttr attr;
        attr.Dir = gopp::string(dir);
        attr.Env = os::Environ();
        attr.Files = {in, out, 0};
        attr.Sys = &sys;
        auto [spid, sp, serr] = syscall::StartProcess(exe.view(), {}, &attr);
        (void)windows::CloseHandle(token.Value);
        if (!serr) return {sp, std::nullopt};
    }
    return {0, std::format("CreateProcessWithLogonW: {} (it needs Windows's service Secondary Logon, seclogon)", errText(err))};
}

}  // namespace

// The capabilities of a job with caps.network (SANDBOX-004): the
// internet as a client and a server, and the private networks. Without
// them an AppContainer has no network at all.
std::variant<std::vector<windows::SIDAndAttributes>, std::string> NetworkCapabilities() {
    std::vector<windows::SIDAndAttributes> caps;
    for (auto type : {windows::WinCapabilityInternetClientSid, windows::WinCapabilityInternetClientServerSid,
                      windows::WinCapabilityPrivateNetworkClientServerSid}) {
        auto [sid, err] = windows::CreateWellKnownSid(type);
        if (err) return std::format("the network capabilities' SIDs can't be made: {}", errText(err));
        caps.push_back({sid, windows::SE_GROUP_ENABLED_});
    }
    return caps;
}

std::variant<std::shared_ptr<Session>, std::string> Session::create() {
    std::array<Handle, 2> in{}, out{};
    if (auto err = syscall::Pipe(in)) return errText(err);
    auto s = std::shared_ptr<Session>(new Session);
    s->in_ = in[1];
    if (auto err = syscall::Pipe(out)) {
        closeHandle(in[0]);
        return errText(err);
    }
    s->out_ = out[0];
    // Its ends alone may be inherited: the helper ends when this process
    // holds the other no more.
    syscall::CloseOnExec(s->in_);
    syscall::CloseOnExec(s->out_);
    auto [p, why] = startHelper(in[0], out[1]);
    closeHandle(in[0]);
    closeHandle(out[1]);
    if (why) return std::format("a logon session for a job can't be started: {}", *why);
    s->process_ = p;
    auto ready = readFrame(s->out_);
    if (!ready || ready->empty()) return std::string("the helper of a job's logon session ended before it was ready");
    if (ready->front() != okWord) return std::format("a job's logon session can't be prepared: {}", ready->front());
    if (auto drives = substDrives(); !drives.empty()) {
        drives.insert(drives.begin(), drivesWord);
        auto answer = s->ask(drives);
        if (!answer || answer->front() != okWord) return std::format("a job's logon session can't be given the drives that subst made: {}", answer ? answer->front() : std::string("its helper ended"));
    }
    return s;
}

std::variant<std::shared_ptr<Session>, std::string> Session::Take() {
    {
        std::lock_guard lock(idleMu);
        if (!idle().empty()) {
            auto s = std::move(idle().back());
            idle().pop_back();
            return s;
        }
    }
    return create();
}

void Session::Release(const std::shared_ptr<Session>& s) {
    if (!s->ask({endWord})) return;
    std::lock_guard lock(idleMu);
    idle().push_back(s);
}

Session::~Session() {
    closeHandle(in_);  // the helper ends
    closeHandle(out_);
    closeHandle(process_);
}

std::optional<std::vector<std::string>> Session::ask(const std::vector<std::string>& fields) {
    std::lock_guard lock(mu_);
    if (broken_) return std::nullopt;
    if (writeAll(in_, Frame(fields))) {
        if (auto answer = readFrame(out_); answer && !answer->empty()) return answer;
    }
    broken_ = true;
    return std::nullopt;
}

std::variant<Handle, std::string> Session::Start(StartRequest r, Handle job, Handle out, Handle err) {
    const Handle self = syscall::GetCurrentProcess();
    for (auto [from, to] : {std::pair{job, &r.job}, std::pair{out, &r.out}, std::pair{err, &r.err}}) {
        Handle there = 0;
        if (auto e = syscall::DuplicateHandle(self, from, process_, &there, 0, false, syscall::DUPLICATE_SAME_ACCESS_)) return errText(e);
        *to = static_cast<std::uint64_t>(there);
    }
    auto answer = ask(StartFields(r));
    if (!answer) return std::string("the helper of the job's logon session ended");
    if (answer->front() != okWord) return answer->front();
    const auto there = answer->size() > 1 ? number((*answer)[1]) : std::nullopt;
    if (!there) return std::string("the helper of the job's logon session gave no process");
    Handle process = 0;
    if (auto e = syscall::DuplicateHandle(process_, static_cast<Handle>(*there), self, &process, 0, false, syscall::DUPLICATE_SAME_ACCESS_)) return errText(e);
    return process;
}

void Session::Break() { (void)ask({breakWord}); }

std::optional<int> HelperMain(int argc, char** argv) {
    if (argc != 2 || std::string_view(argv[1]) != SessionArg) return std::nullopt;
    return Helper().Run();
}

#endif

}  // namespace jolt::sandbox::win
