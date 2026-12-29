// The Windows sandbox (ADR-0008, "Windows (partial)"; docs/windows-port.md,
// milestone 2), on go++'s x/sys/windows. Each command runs with an
// AppContainer token of its own: an AppContainer profile is created for it
// and deleted when it ends (and the profiles of Jolt processes that no
// longer run are deleted, leftovers of a process that was killed). The
// AppContainer's SID is granted, through ACL entries, read access to what
// the job may read and write access to its own directories
// (windows_plan.hpp's Grants), and nothing else: everything else is denied
// with an access-denied error, except what grants ALL APPLICATION PACKAGES
// access (SANDBOX-001 rule 15). Without the internetClient capabilities
// the command has no network, and no loopback; caps.network gives them
// (SANDBOX-004). The command starts in a job object that kills every
// process of the job when it closes, with the affinity of the CPUs given and
// NUMBER_OF_PROCESSORS their number (SANDBOX-002 rule 14), in a process
// group of its own, which its time limit sends CTRL_BREAK_EVENT before the
// job object is terminated grace later (SANDBOX-003 rule 3).
//
// A job never runs without a sandbox (SANDBOX-001 rule 1): where the
// machine can't create an AppContainer profile or a job object, as under
// wine, Unavailable names the facility and Run fails every job with it,
// before its command starts. Linux's builds compile this file to nothing.
#if defined(_WIN32)

#include "sandbox/sandbox.hpp"

#include "files/acl.hpp"
#include "files/sys.hpp"
#include "sandbox/windows_plan.hpp"

#include <gopp/errors.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/sys/windows.hpp>
#include <gopp/sys/windows/registry.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <atomic>
#include <format>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace jolt::sandbox {

using namespace gopp;
namespace windows = gopp::windows;

namespace {

std::string errText(const gopp::error& err) { return err ? err->Error().str() : std::string("unknown error"); }

// Where Windows keeps the AppContainer profiles of the user, each a subkey
// named by its SID with the profile's name as its value Moniker.
constexpr std::string_view MappingsKey = "Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppContainer\\Mappings";

// Removes the entries of an AppContainer from the devices, and from the
// drive's root and the other directories above the user's home and the
// working directory.
void removeEntries(const ptr<windows::SID>& sid);

// Deletes the AppContainer profiles that Jolt processes which no longer
// run left (a process killed while its job ran).
void deleteLeftoverProfiles() {
    auto [k, err] = registry::OpenKey(registry::CURRENT_USER_, MappingsKey, registry::READ_);
    if (err) return;
    auto [subkeys, rerr] = k.ReadSubKeyNames(0);
    (void)rerr;
    for (const auto& sid : subkeys) {
        auto [sk, serr] = registry::OpenKey(k, sid.view(), registry::QUERY_VALUE_);
        if (serr) continue;
        auto [name, type, nerr] = sk.GetStringValue("Moniker");
        (void)type;
        (void)sk.Close();
        if (nerr) continue;
        auto pid = win::ProfileProcess(name.view());
        if (!pid || *pid == static_cast<long>(os::Getpid()) || files::ProcessAlive(*pid)) continue;
        // Its entries on what outlives its job.
        if (auto [id, ierr] = windows::StringToSid(sid.view()); !ierr) removeEntries(id);
        (void)windows::DeleteAppContainerProfile(name.view());
    }
    (void)k.Close();
}

std::uint64_t randomBits() {
    static thread_local std::mt19937_64 rng(std::random_device{}());
    return rng();
}

std::atomic<std::uint64_t> profiles{0};

std::string newProfileName() { return win::ProfileName(static_cast<long>(os::Getpid()), profiles.fetch_add(1), randomBits()); }

// The capabilities of a job with caps.network (SANDBOX-004): the
// internet as a client and a server, and the private networks. Without
// them an AppContainer has no network at all.
std::variant<std::vector<windows::SIDAndAttributes>, std::string> networkCapabilities() {
    std::vector<windows::SIDAndAttributes> caps;
    for (auto type : {windows::WinCapabilityInternetClientSid, windows::WinCapabilityInternetClientServerSid,
                      windows::WinCapabilityPrivateNetworkClientServerSid}) {
        auto [sid, err] = windows::CreateWellKnownSid(type);
        if (err) return std::format("the network capabilities' SIDs can't be made: {}", errText(err));
        caps.push_back({sid, windows::SE_GROUP_ENABLED_});
    }
    return caps;
}

// What the probe found missing, or nothing (once per process).
std::optional<std::string> probe() {
    deleteLeftoverProfiles();
    const std::string name = newProfileName();
    auto [sid, perr] = windows::CreateAppContainerProfile(name, name, "Jolt's sandbox probe", {});
    if (perr) {
        return std::format(
            "the Windows sandbox can't be set up: an AppContainer profile can't be created (CreateAppContainerProfile: {}); a job runs only in "
            "an AppContainer (ADR-0008), which needs Windows 8 or later (wine has none)",
            errText(perr));
    }
    (void)windows::DeleteAppContainerProfile(name);
    auto [job, jerr] = windows::CreateJobObject(nullptr, "");
    if (jerr) return std::format("the Windows sandbox can't be set up: a job object can't be created (CreateJobObject: {})", errText(jerr));
    windows::JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
    info.BasicLimitInformation.LimitFlags = windows::JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE_;
    auto [n, serr] = windows::SetInformationJobObject(job, windows::JobObjectExtendedLimitInformation, &info, sizeof(info));
    (void)n;
    (void)windows::CloseHandle(job);
    if (serr) {
        return std::format("the Windows sandbox can't be set up: a job object can't kill its processes when it closes (SetInformationJobObject: {})",
                           errText(serr));
    }
    return std::nullopt;
}

constexpr const char* nulDevice = "\\\\.\\NUL";
constexpr const char* mountManager = "\\\\.\\MountPointManager";

// The device map of the jobs' processes (syscall::SysProcAttr::DeviceMap),
// 0 if it can't be made: \\.\pipe leads to the part of the named pipes that
// is the AppContainer's own, \\.\pipe\LOCAL, the only one where it may
// create a pipe. ninja creates one for each command it runs, by a name of
// its own.
windows::Handle deviceMap() {
    static const windows::Handle map = [] -> windows::Handle {
        // Looked up in by everyone, AppContainers included; the link is
        // added by its owner, this process's user.
        auto [sd, err] = windows::SecurityDescriptorFromString("D:(A;;GRGX;;;WD)(A;;GRGX;;;AC)(A;;GA;;;OW)");
        if (err) return 0;
        windows::SecurityAttributes attr;
        attr.Length = sizeof(attr);
        attr.SecurityDescriptor = sd->Pointer();
        auto [dir, derr] = windows::NtCreateDirectoryObject(&attr);
        if (derr) return 0;
        // The link lives while its handle is open: as long as this process.
        auto [link, lerr] = windows::NtCreateSymbolicLinkObject(dir, "pipe", "\\Device\\NamedPipe\\LOCAL", &attr);
        (void)link;
        if (lerr) {
            (void)windows::CloseHandle(dir);
            return 0;
        }
        return dir;
    }();
    return map;
}

// Gives every process that a job starts the device map of its first one,
// which Windows doesn't pass on: Windows reports each new process of the
// job object. A process runs meanwhile, so that one that creates a named
// pipe at once may come too soon; Jolt's launcher waits for the file named
// by the process id in started.
class DeviceMapper {
public:
    DeviceMapper(windows::Handle job, std::string started) : job_(job), started_(std::move(started)) {
        if (!deviceMap()) return;
        auto [port, err] = windows::CreateIoCompletionPort(windows::InvalidHandle, 0, 0, 1);
        if (err) return;
        // JOBOBJECT_ASSOCIATE_COMPLETION_PORT
        struct {
            uintptr CompletionKey;
            windows::Handle CompletionPort;
        } with{0, port};
        auto [n, serr] = windows::SetInformationJobObject(job, windows::JobObjectAssociateCompletionPortInformation, &with, sizeof(with));
        (void)n;
        if (serr) {
            (void)windows::CloseHandle(port);
            return;
        }
        port_ = port;
        wg_.Go([this] { serve(); });
    }
    // Once the job's processes have ended.
    ~DeviceMapper() {
        if (!port_) return;
        (void)windows::PostQueuedCompletionStatus(port_, 0, endKey, nullptr);
        wg_.Wait();
        (void)windows::CloseHandle(port_);
    }
    DeviceMapper(const DeviceMapper&) = delete;
    DeviceMapper& operator=(const DeviceMapper&) = delete;

private:
    void serve() {
        // JOB_OBJECT_MSG_NEW_PROCESS, _EXIT_PROCESS and
        // _ABNORMAL_EXIT_PROCESS, whose process id takes the place of the
        // OVERLAPPED.
        constexpr uint32 newProcess = 6, exitProcess = 7, abnormalExit = 8;
        for (;;) {
            uint32 message = 0;
            uintptr k = 0;
            windows::Overlapped* o = nullptr;
            if (windows::GetQueuedCompletionStatus(port_, &message, &k, &o, windows::INFINITE_) || k == endKey) return;
            const auto pid = static_cast<uint32>(reinterpret_cast<uintptr>(o));
            const std::string file = started_.empty() ? std::string() : filepath::Join(started_, std::to_string(pid)).str();
            if (message == newProcess && map(pid)) {
                if (!file.empty()) (void)os::WriteFile(file, std::string_view(), 0600);
            } else if ((message == exitProcess || message == abnormalExit) && !file.empty()) {
                (void)os::Remove(file);  // its id may be another's next
            }
        }
    }
    bool map(uint32 pid) const {
        constexpr uint32 setInformation = 0x0200;  // PROCESS_SET_INFORMATION
        auto [p, err] = windows::OpenProcess(setInformation | windows::PROCESS_QUERY_LIMITED_INFORMATION_, false, pid);
        if (err) return false;
        // It may have ended, and its id be a process's outside the job.
        bool ours = false;
        const bool done = !windows::IsProcessInJob(p, job_, &ours) && ours && !windows::SetProcessDeviceMap(p, deviceMap());
        (void)windows::CloseHandle(p);
        return done;
    }

    static constexpr uintptr endKey = 1;
    windows::Handle job_, port_ = 0;
    std::string started_;
    gopp::sync::WaitGroup wg_;
};

// The ACL entries of a job's AppContainer: added to a file's or
// directory's DACL, and removed when the command ends. A DACL is read,
// changed and written: one change at a time, in this process (aclMu) and
// among Jolt's processes (a lock file in the user's temp directory), so
// that no job's entry is lost to another's write.
gopp::sync::Mutex aclMu;

class AclLock {
public:
    AclLock() : lock_(aclMu) {
        auto [f, err] = os::OpenFile(filepath::Join(os::TempDir(), "jolt-acl.lock").str(), os::O_RDWR_ | os::O_CREATE_, 0600);
        if (err) return;
        file_ = f;
        // Waits as a blocking call, which hands the processor to another
        // thread meanwhile.
        (void)files::Flock(*file_, files::LOCK_EX);
    }
    ~AclLock() {
        if (file_) {
            (void)files::Flock(*file_, files::LOCK_UN);
            (void)file_->Close();
        }
    }
    AclLock(const AclLock&) = delete;
    AclLock& operator=(const AclLock&) = delete;

private:
    std::lock_guard<gopp::sync::Mutex> lock_;
    ptr<os::File> file_;
};

windows::ACCESS_MASK maskOf(win::Access a) {
    switch (a) {
    case win::Access::read: return windows::FILE_GENERIC_READ_ | windows::FILE_GENERIC_EXECUTE_;
    case win::Access::write:
        return windows::FILE_GENERIC_READ_ | windows::FILE_GENERIC_WRITE_ | windows::FILE_GENERIC_EXECUTE_ | windows::DELETE_ |
               windows::FILE_DELETE_CHILD_;
    case win::Access::list:
        return windows::FILE_GENERIC_READ_ | windows::FILE_TRAVERSE_;  // all of what go opens a directory with
    case win::Access::see:
    case win::Access::enter:
        // All of what a program opens a directory with to look a name up
        // below it (zig), but its listing.
        return (windows::FILE_GENERIC_READ_ | windows::FILE_TRAVERSE_) & ~windows::FILE_LIST_DIRECTORY_;
    }
    return 0;
}

// Whether an entry for a is for the directory alone.
bool alone(win::Access a) { return a == win::Access::see || a == win::Access::enter || a == win::Access::list; }

// changeAcl for see, enter and list, whose entry nothing below the directory
// inherits, and for a device (what says which rights): through a handle, as
// a kernel object's, which changes this directory or device alone.
// SetNamedSecurityInfo goes through the whole tree below, which takes a
// second and a half for 20,000 files.
gopp::error changeAlone(const std::string& path, const ptr<windows::SID>& sid, windows::ACCESS_MODE mode, windows::ACCESS_MASK rights) {
    AclLock lock;
    auto [h, oerr] = windows::CreateFile(path, windows::READ_CONTROL_ | windows::WRITE_DAC_,
                                         windows::FILE_SHARE_READ_ | windows::FILE_SHARE_WRITE_ | windows::FILE_SHARE_DELETE_, nullptr,
                                         windows::OPEN_EXISTING_, static_cast<uint32>(syscall::FILE_FLAG_BACKUP_SEMANTICS_), 0);
    if (oerr) return oerr;
    struct Closer {
        windows::Handle h;
        ~Closer() { (void)windows::CloseHandle(h); }
    } closer{h};
    auto [sd, err] = windows::GetSecurityInfo(h, windows::SE_KERNEL_OBJECT_, windows::DACL_SECURITY_INFORMATION_);
    if (err) return err;
    auto [dacl, def, derr] = sd->DACL();
    (void)def;
    // A null DACL grants everyone everything already.
    if (derr == windows::ERROR_OBJECT_NOT_FOUND_ || (!derr && !dacl)) return nullptr;
    if (derr) return derr;
    auto [control, revision, cerr] = sd->Control();
    (void)revision;
    if (cerr) return cerr;
    windows::EXPLICIT_ACCESS_ ea;
    ea.AccessPermissions = mode == windows::REVOKE_ACCESS_ ? 0 : rights;
    ea.AccessMode = mode;
    ea.Inheritance = windows::NO_INHERITANCE_;
    ea.Trustee.TrusteeForm = windows::TRUSTEE_IS_SID_;
    ea.Trustee.TrusteeType = windows::TRUSTEE_IS_UNKNOWN_;
    ea.Trustee.TrusteeValue = windows::TrusteeValueFromSID(sid);
    auto [acl, aerr] = windows::ACLFromEntries(std::span<const windows::EXPLICIT_ACCESS_>(&ea, 1), dacl);
    if (aerr) return aerr;
    // A protected DACL, as a home directory's, stays protected.
    windows::SECURITY_INFORMATION what = windows::DACL_SECURITY_INFORMATION_;
    if (control & windows::SE_DACL_PROTECTED_) what |= windows::PROTECTED_DACL_SECURITY_INFORMATION_;
    return windows::SetSecurityInfo(h, windows::SE_KERNEL_OBJECT_, what, nullptr, nullptr, acl, nullptr);
}

// Adds (mode GRANT_ACCESS_) or removes (REVOKE_ACCESS_) the entry of sid on
// path; a directory's entry, but one that is for it alone, is inherited by all it
// holds.
gopp::error changeAcl(const std::string& path, const ptr<windows::SID>& sid, windows::ACCESS_MODE mode, win::Access access, bool dir) {
    if (alone(access)) return changeAlone(path, sid, mode, maskOf(access));
    AclLock lock;
    auto [sd, err] = windows::GetNamedSecurityInfo(path, windows::SE_FILE_OBJECT_, windows::DACL_SECURITY_INFORMATION_);
    if (err) return err;
    auto [dacl, def, derr] = sd->DACL();
    (void)def;
    if (derr && derr != windows::ERROR_OBJECT_NOT_FOUND_) return derr;
    windows::EXPLICIT_ACCESS_ ea;
    ea.AccessPermissions = mode == windows::REVOKE_ACCESS_ ? 0 : maskOf(access);
    ea.AccessMode = mode;
    ea.Inheritance = dir ? windows::SUB_CONTAINERS_AND_OBJECTS_INHERIT_ : windows::NO_INHERITANCE_;
    ea.Trustee.TrusteeForm = windows::TRUSTEE_IS_SID_;
    ea.Trustee.TrusteeType = windows::TRUSTEE_IS_UNKNOWN_;
    ea.Trustee.TrusteeValue = windows::TrusteeValueFromSID(sid);
    auto [acl, aerr] = windows::ACLFromEntries(std::span<const windows::EXPLICIT_ACCESS_>(&ea, 1), derr ? nullptr : dacl);
    if (aerr) return aerr;
    return windows::SetNamedSecurityInfo(path, windows::SE_FILE_OBJECT_, windows::DACL_SECURITY_INFORMATION_, nullptr, nullptr, acl, nullptr);
}

// The grants of one command, removed when it is destroyed.
class Granted {
public:
    explicit Granted(ptr<windows::SID> sid) : sid_(std::move(sid)) {}
    ~Granted() {
        for (const auto& [path, access, dir] : done_) (void)changeAcl(path, sid_, windows::REVOKE_ACCESS_, access, dir);
        for (const char* d : devices_) (void)changeAlone(d, sid_, windows::REVOKE_ACCESS_, 0);
    }
    Granted(const Granted&) = delete;
    Granted& operator=(const Granted&) = delete;

    // Grants the devices that Windows Server 2025 lets no AppContainer
    // open: NUL (SANDBOX-002 rule 1), which most programs that start others
    // open for them (go, cargo, cmake, node), and the mount manager, for a
    // job that resolves paths. Their DACLs are the administrators' to
    // change: without their rights, a job runs without them.
    void GrantDevices(bool resolves_paths) {
        if (!changeAlone(nulDevice, sid_, windows::GRANT_ACCESS_, windows::FILE_GENERIC_READ_ | windows::FILE_GENERIC_WRITE_)) devices_.push_back(nulDevice);
        if (resolves_paths && !changeAlone(mountManager, sid_, windows::GRANT_ACCESS_, windows::FILE_GENERIC_READ_)) devices_.push_back(mountManager);
    }

    // Grants g; a path that doesn't exist is left out, as Linux mounts
    // only what exists, and a read of a path that every AppContainer may
    // read already needs no entry.
    std::optional<std::string> Grant(const win::Grant& g) {
        auto [fi, serr] = os::Stat(g.path);
        if (serr) return std::nullopt;
        if (g.access != win::Access::write) {
            auto d = files::ReadDacl(g.path);
            if (auto* dacl = std::get_if<files::Dacl>(&d); dacl && files::AllPackagesRead(*dacl)) return std::nullopt;
        }
        const bool dir = fi->IsDir();
        if (auto err = changeAcl(g.path, sid_, windows::GRANT_ACCESS_, g.access, dir)) {
            // A directory above, whose DACL the user may not change: the
            // job may read what it was granted below it all the same.
            if (alone(g.access)) return std::nullopt;
            return std::format("{}: can't grant the job access: {}", g.path, errText(err));
        }
        done_.push_back({g.path, g.access, dir});
        return std::nullopt;
    }

private:
    struct Done {
        std::string path;
        win::Access access;
        bool dir;
    };
    ptr<windows::SID> sid_;
    std::vector<Done> done_;
    std::vector<const char*> devices_;
};

void removeEntries(const ptr<windows::SID>& sid) {
    std::vector<std::string> on = {nulDevice, mountManager};
    auto [home, herr] = os::UserHomeDir();
    auto [cwd, cerr] = os::Getwd();
    if (herr) home = string();
    if (cerr) cwd = string();
    for (std::string d : {home.str(), cwd.str()}) {
        while (!d.empty()) {
            on.push_back(d);
            std::string up = filepath::Dir(d).str();
            if (up == d) break;
            d = std::move(up);
        }
    }
    for (const auto& p : on) (void)changeAlone(p, sid, windows::REVOKE_ACCESS_, 0);
}

// The AppContainer profile of one command, deleted when it is destroyed.
struct Profile {
    std::string name;
    ptr<windows::SID> sid;
    ~Profile() {
        if (sid) (void)windows::DeleteAppContainerProfile(name);
    }
};

// One of a command's streams, appending what it reads to the parts both
// share, in the order read.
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

}  // namespace

std::vector<std::string> NetworkFiles() {
    // Windows resolves names and trusts certificates through system
    // services, not files a job reads (SANDBOX-004).
    return {};
}

std::optional<int> InitMain(int, char**) { return std::nullopt; }

// Image ids are Linux's user namespaces' (ADR-0022).
std::variant<ImageIds, std::string> MachineImageIds() { return std::string("subordinate ids are Linux's"); }
std::optional<std::string> RunWithImageIds(const std::vector<std::string>&, const ImageIds&) { return "subordinate ids are Linux's"; }
std::optional<std::string> RemoveWithImageIds(const std::string&, const ImageIds&) { return "subordinate ids are Linux's"; }

ProbeResult Probe() {
    // Windows's probe is Unavailable's: its steps are Linux's namespaces.
    return ProbeResult{ProbeResult::Step::None, 0};
}

HostFacts ReadHostFacts() { return HostFacts{}; }

std::optional<std::string> Diagnose(const ProbeResult&, const HostFacts&) { return Unavailable(); }

std::optional<std::string> Unavailable() {
    // Once per process, under sync::Once: the probe parks.
    static gopp::sync::Once once;
    static std::optional<std::string> why;
    once.Do([] { why = probe(); });
    return why;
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
    auto grants = win::Grants(spec);
    if (auto* e = std::get_if<std::string>(&grants)) {
        res.error = *e;
        return res;
    }
    const auto env = win::Environment(spec, static_cast<int>(windows::GetActiveProcessorCount(windows::ALL_PROCESSOR_GROUPS_)));
    auto prog = win::FindProgram(spec.argv[0], env, [](const std::string& p) {
        auto [fi, err] = os::Stat(p);
        return !err && fi->Mode().IsRegular();
    });
    if (!prog) {
        // Not a violation on Windows: blocked accesses aren't detected
        // (SANDBOX-001 rule 15).
        res.error = std::format("{}: not found on the job's PATH", spec.argv[0]);
        return res;
    }
    auto mask = win::AffinityMask(spec.cpus);
    if (auto* e = std::get_if<std::string>(&mask)) {
        res.error = *e;
        return res;
    }

    // Its AppContainer, with the network only for caps.network (SANDBOX-004).
    std::vector<windows::SIDAndAttributes> caps;
    if (spec.network) {
        auto n = networkCapabilities();
        if (auto* e = std::get_if<std::string>(&n)) {
            res.error = *e;
            return res;
        }
        caps = std::get<0>(std::move(n));
    }
    Profile profile;
    profile.name = newProfileName();
    {
        auto [sid, err] = windows::CreateAppContainerProfile(profile.name, profile.name, "a Jolt job (SANDBOX-001)", caps);
        if (err) {
            res.error = std::format("can't create the job's AppContainer profile {}: {}", profile.name, errText(err));
            return res;
        }
        profile.sid = sid;
    }
    // Its own directories exist when it starts (SANDBOX-001 rule 10).
    for (const auto* d : {&spec.tmp, &spec.home}) {
        if (!d->empty()) (void)os::MkdirAll(*d, 0777);
    }
    if (!spec.tmp.empty()) (void)os::MkdirAll(win::ContainerTemp(spec.tmp, profile.name), 0777);
    Granted granted(profile.sid);
    granted.GrantDevices(spec.resolves_paths);
    for (const auto& g : std::get<0>(grants)) {
        if (auto e = granted.Grant(g)) {
            res.error = *e;
            return res;
        }
    }

    // Its job object: every process it starts is in it from its first
    // instruction, and dies when it closes.
    auto [job, jerr] = windows::CreateJobObject(nullptr, "");
    if (jerr) {
        res.error = std::format("can't create the job's job object: {}", errText(jerr));
        return res;
    }
    struct JobHandle {
        windows::Handle h;
        ~JobHandle() { (void)windows::CloseHandle(h); }
    } jobHandle{job};
    {
        windows::JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
        info.BasicLimitInformation.LimitFlags = windows::JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE_;
        if (const std::uint64_t m = std::get<std::uint64_t>(mask)) {
            info.BasicLimitInformation.LimitFlags |= windows::JOB_OBJECT_LIMIT_AFFINITY_;
            info.BasicLimitInformation.Affinity = static_cast<uintptr>(m);
        }
        auto [n, serr] = windows::SetInformationJobObject(job, windows::JobObjectExtendedLimitInformation, &info, sizeof(info));
        (void)n;
        if (serr) {
            res.error = std::format("can't set the limits of the job's job object: {}", errText(serr));
            return res;
        }
    }

    // stdout and stderr, each read on its own fiber and kept in the order
    // read (ENGINE-006 rules 8 and 28): pipes of this process's, which the
    // job's processes inherit, read until every process holding them has
    // ended.
    auto [outR, outW, operr] = os::Pipe();
    if (operr) {
        res.error = std::format("can't start the command: {}", errText(operr));
        return res;
    }
    auto [errR, errW, eperr] = os::Pipe();
    if (eperr) {
        (void)outR->Close();
        (void)outW->Close();
        res.error = std::format("can't start the command: {}", errText(eperr));
        return res;
    }
    auto cmd = make_ptr<os::exec::Cmd>();
    cmd->Path = string(*prog);
    cmd->Args = append(cmd->Args, string(win::NameOfItself(spec.argv[0])));
    for (std::size_t i = 1; i < spec.argv.size(); ++i) cmd->Args = append(cmd->Args, string(spec.argv[i]));
    for (const auto& [k, v] : env) cmd->Env = append(cmd->Env, string(k + "=" + v));
    cmd->Dir = string(spec.cwd);
    cmd->Stdout = outW;
    cmd->Stderr = errW;
    windows::SECURITY_CAPABILITIES security;
    security.AppContainerSid = profile.sid;
    security.Capabilities = caps;
    syscall::SysProcAttr attr;
    // A process group of its own, for CTRL_BREAK_EVENT (SANDBOX-003); Ctrl-C
    // on the client's console doesn't reach it (ENGINE-003).
    attr.CreationFlags = windows::CREATE_NEW_PROCESS_GROUP_;
    attr.JobObject = job;
    attr.DeviceMap = deviceMap();
    attr.CmdLine = string(spec.command_line);
    attr.ProcThreadAttributes = {security.ProcThreadAttribute()};
    cmd->SysProcAttr = attr;

    auto parts = std::make_shared<Parts>();
    parts->on_output = spec.on_output;
    std::optional<DeviceMapper> mapper;
    if (spec.resolves_paths) mapper.emplace(job, spec.started);
    gopp::error err = cmd->Start();
    (void)outW->Close();
    (void)errW->Close();
    gopp::sync::WaitGroup readers;
    readers.Go([parts, r = outR] { readAll(r, *parts, false); });
    readers.Go([parts, r = errR] { readAll(r, *parts, true); });

    // Its time limit: CTRL_BREAK_EVENT to its process group, then the job
    // object terminated grace later (SANDBOX-003 rule 3). The timers act
    // only while the command runs (done unset).
    struct Limit {
        gopp::sync::Mutex mu;
        bool done = false;
        bool timed_out = false;
        ptr<time::Timer> first, kill;
    };
    auto lim = std::make_shared<Limit>();
    if (!err) {
        if (spec.cancel) spec.cancel->Attach([job] { (void)windows::TerminateJobObject(job, 1); });
        if (spec.timeout) {
            const auto grace = spec.grace;
            const auto pid = static_cast<uint32>(cmd->Process->Pid);
            std::lock_guard lock(lim->mu);
            lim->first = time::AfterFunc(time::Duration(*spec.timeout), [lim, job, pid, grace] {
                std::lock_guard lock(lim->mu);
                if (lim->done) return;
                lim->timed_out = true;
                (void)windows::GenerateConsoleCtrlEvent(windows::CTRL_BREAK_EVENT_, pid);
                lim->kill = time::AfterFunc(time::Duration(grace), [lim, job] {
                    std::lock_guard lock(lim->mu);
                    if (!lim->done) (void)windows::TerminateJobObject(job, 1);
                });
            });
        }
        err = cmd->Wait();
        if (spec.cancel) spec.cancel->Detach();
    }
    // Every process it started that still runs is killed when its command
    // ends (SANDBOX-001 rule 11), which closes their ends of the pipes.
    (void)windows::TerminateJobObject(job, 1);
    readers.Wait();
    mapper.reset();
    bool timedOut = false;
    {
        std::lock_guard lock(lim->mu);
        lim->done = true;
        timedOut = lim->timed_out;
        if (lim->first) lim->first->Stop();
        if (lim->kill) lim->kill->Stop();
    }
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
    res.exit_code = cmd->ProcessState->ExitCode();
    res.timed_out = timedOut;
    return res;
}

}  // namespace jolt::sandbox

#endif  // _WIN32
