#include "engine/machine.hpp"
#include "files/paths.hpp"

#include "dsl/eval.hpp"
#include "dsl/parser.hpp"
#include "files/acl.hpp"
#include "ident/hash.hpp"
#include "sandbox/sandbox.hpp"

#include "files/sys.hpp"

#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#if !defined(_WIN32)
#include <gopp/sys/unix.hpp>
#endif
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstring>
#include <format>
#include <set>

namespace jolt::engine {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

std::string DefaultMachineFile() {
#if defined(_WIN32)
    auto [appdata, ok] = os::LookupEnv("APPDATA");
    return filepath::Join(ok ? appdata.view() : ".", "jolt", "machine.conf").str();
#else
    if (auto x = os::Getenv("XDG_CONFIG_HOME"); !x.empty()) return filepath::Join(x, "jolt", "machine.conf").str();
    auto [home, ok] = os::LookupEnv("HOME");
    return filepath::Join(ok ? home.view() : ".", ".config", "jolt", "machine.conf").str();
#endif
}

namespace {

// The C library's text for the error's errno, as strerror writes it.
std::string errnoText(const gopp::error& err) {
    if (const auto* e = gopp::errors::As<gopp::syscall::Errno>(err)) return std::strerror(e->Code);
    return err ? std::string(err.Error().view()) : std::string();
}

// name below dir, as dir / name of a path writes it: without cleaning.
std::string below(const std::string& dir, const std::string& name) {
    if (dir.empty() || dir.ends_with('/')) return dir + name;
    return dir + "/" + name;
}

constexpr std::string_view Settings = "cpus, devices { <name> = \"<path>\" } and secrets_dir";

struct Fail {
    dsl::Error err;
};

class Loader {
public:
    Loader(const dsl::File& f, std::string dir) : f_(f), dir_(std::move(dir)), ctx_{f.path, {}, nullptr} {}

    MachineFile Load() {
        const dsl::Stmt* block = nullptr;
        for (const auto& s : f_.stmts) {
            if (s.kind == dsl::Stmt::Kind::block && s.keyword == "machine" && !s.label) {
                if (block) fail(s.pos, std::format("there is more than one machine block; the first is on line {}", block->pos.line));
                block = &s;
            } else {
                fail(s.pos, "the file holds one machine { ... } block");
            }
        }
        MachineFile m;
        if (!block) return m;
        for (const auto& s : block->body->stmts) {
            if (s.kind == dsl::Stmt::Kind::block && s.keyword == "devices" && !s.label) {
                devices(s, m);
                continue;
            }
            if (s.kind != dsl::Stmt::Kind::assign || s.target.size() != 1 || s.op != "=") {
                fail(s.pos, std::format("the machine block holds only settings: {}", Settings));
            }
            const std::string& key = s.target[0];
            if (key == "cpus") {
                // An integer of at least 1 (SANDBOX-006, ENGINE-005).
                dsl::Value v = eval(*s.value);
                if (v.kind != dsl::Value::Kind::integer || v.i < 1 || v.i > INT_MAX) {
                    fail(s.value->pos, std::format("cpus = {} isn't an integer of at least 1", v.String()));
                }
                m.cpus = static_cast<int>(v.i);
            } else if (key == "secrets_dir") {
                m.secrets_dir = path(s);
            } else {
                fail(s.pos, std::format("unknown setting \"{}\"; the machine block holds {}", key, Settings));
            }
        }
        return m;
    }

private:
    const dsl::File& f_;
    std::string dir_;
    dsl::EvalContext ctx_;

    [[noreturn]] void fail(dsl::Pos pos, std::string msg) const { throw Fail{dsl::Error{f_.path, pos, std::move(msg)}}; }

    dsl::Value eval(const dsl::Expr& e, const std::optional<dsl::ValueType>& t = std::nullopt) const {
        auto r = dsl::Evaluate(e, dsl::Scope(), ctx_, t);
        if (auto* err = std::get_if<dsl::EvalError>(&r)) throw Fail{*err};
        return std::get<dsl::Value>(r);
    }

    std::string path(const dsl::Stmt& s) const {
        dsl::Value v = eval(*s.value, dsl::ValueType::Of(dsl::ValueType::Kind::string));
        if (!v.IsPlainString() || v.Plain().empty()) fail(s.value->pos, std::format("{} must be a path", s.target[0]));
        std::string p = v.Plain();
        return filepath::IsAbs(p) ? p : below(dir_, p);
    }

    void devices(const dsl::Stmt& b, MachineFile& m) const {
#if defined(_WIN32)
        // No devices on Windows (SANDBOX-006 rule 7).
        fail(b.pos, "the devices block: Windows machines offer no devices");
#endif
        for (const auto& s : b.body->stmts) {
            if (s.kind != dsl::Stmt::Kind::assign || s.target.size() != 1 || s.op != "=") {
                fail(s.pos, "a devices block holds <name> = \"<path>\" lines, as board1 = \"/dev/ttyUSB0\"");
            }
            if (m.devices.contains(s.target[0])) fail(s.pos, std::format("the device {} is declared twice", s.target[0]));
            m.devices[s.target[0]] = path(s);
        }
    }
};

std::string upper(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::vector<std::pair<std::string, std::string>> processEnvironment() {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& e : os::Environ()) {
        std::string kv = e.str();
        auto eq = kv.find('=');
        if (eq != std::string::npos) out.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
    return out;
}

const std::vector<std::pair<std::string, std::string>>& environmentOf(const Machine& m, std::vector<std::pair<std::string, std::string>>& own) {
    if (m.environment) return *m.environment;
    own = processEnvironment();
    return own;
}

#if defined(_WIN32)
// Others than its owner, SYSTEM and the Administrators group may access it
// through its ACL (SANDBOX-007 rule 2, SEC-001 rule 11): the error names
// the file and the user or group, and how to remove that entry.
std::optional<std::string> refused(const std::string& p, const char* what) {
    auto [fi, serr] = os::Stat(p);
    if (serr) return std::nullopt;
    auto seen = files::ExposedTo(p);
    if (seen.error) return *seen.error;
    if (!seen.exposed) return std::nullopt;
    return std::format("{}: the {} can be read or written by others than its owner: its ACL grants {} access; remove that entry, for "
                       "example with: {}",
                       p, what, seen.exposed->account, files::IcaclsHint(p, seen.exposed->owner));
}

std::optional<std::string> refusedDir(const std::string& dir) { return refused(dir, "secrets directory"); }

std::optional<std::string> refusedFile(const std::string& file) { return refused(file, "secret file"); }
#else
// Others than its owner may read or write it (SANDBOX-007, SEC-001).
bool exposed(const std::string& p) {
    auto [fi, err] = os::Stat(p);
    if (err) return false;
    return static_cast<bool>(fi->Mode().Perm() & 077);
}

std::optional<std::string> refusedDir(const std::string& dir) {
    if (!exposed(dir)) return std::nullopt;
    return std::format("{}: the secrets directory can be read or written by others than its owner; restrict it with: chmod 700 {}", dir, dir);
}

std::optional<std::string> refusedFile(const std::string& file) {
    if (!exposed(file)) return std::nullopt;
    return std::format("{}: the secret file can be read or written by others than its owner; restrict it with: chmod 600 {}", file, file);
}
#endif

// p with its symbolic links resolved, as far as it exists, made absolute
// (std::filesystem's weakly_canonical); p itself if it can't be.
std::string weaklyCanonical(const std::string& p) {
    auto [abs, err] = filepath::Abs(p);
    if (err) return p;
    std::string head = abs.str(), tail;
    for (;;) {
        if (auto [real, rerr] = filepath::EvalSymlinks(head); !rerr) return tail.empty() ? real.str() : filepath::Join(real, tail).str();
        std::string parent = filepath::Dir(head).str();
        if (parent == head) return abs.str();
        tail = tail.empty() ? filepath::Base(head).str() : filepath::Join(filepath::Base(head), tail).str();
        head = parent;
    }
}

// A secret's name: an identifier in lower case (SANDBOX-007).
bool secretName(const std::string& n) {
    if (n.empty() || !(std::islower(static_cast<unsigned char>(n[0])) || n[0] == '_')) return false;
    return std::all_of(n.begin(), n.end(), [](char c) { return std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)) || c == '_'; });
}

}  // namespace

std::variant<MachineFile, std::string> LoadMachineFile(const std::string& file) {
    if (auto [fi, serr] = os::Stat(file); serr) return MachineFile{};
    auto [data, rerr] = os::ReadFile(file);
    if (rerr) return std::format("can't read the machine file {}: {}", file, errnoText(rerr));
    dsl::SourceFile src{file, std::string(gopp::asStringView(data)), dsl::FileKind::workspace};
    auto parsed = dsl::Parse(src);
    if (parsed.error) return parsed.error->String();
    auto [abs, aerr] = filepath::Abs(file);
    if (aerr) return std::format("can't read the machine file {}: {}", file, errnoText(aerr));
    try {
        return Loader(*parsed.file, filepath::Dir(abs).str()).Load();
    } catch (const Fail& f) {
        return f.err.String();
    }
}

std::string DefaultDeviceLocksDir() {
#ifdef _WIN32
    auto [pd, ok] = os::LookupEnv("ProgramData");
    return filepath::Join(ok ? pd.view() : "C:\\ProgramData", "jolt", "device-locks").str();
#else
    return "/tmp/jolt-device-locks";
#endif
}

bool OffersKvm(const Machine& m) {
#if defined(_WIN32)
    (void)m;
    return false;
#else
    return !gopp::unix::Access(m.kvm, gopp::unix::R_OK_ | gopp::unix::W_OK_);
#endif
}

std::string SecretVariable(const std::string& name) { return "JOLT_SECRET_" + upper(name); }

SecretValue LookUpSecret(const Machine& m, const std::string& name) {
    SecretValue out;
    const std::string var = SecretVariable(name);
    std::vector<std::pair<std::string, std::string>> own;
    for (const auto& [k, v] : environmentOf(m, own)) {
        if (k == var) {
            out.value = v;
            return out;
        }
    }
    if (m.secrets_dir) {
        if (auto e = refusedDir(*m.secrets_dir)) {
            out.error = *e;
            return out;
        }
        std::string file = below(*m.secrets_dir, name);
        if (auto [fi, serr] = os::Stat(file); !serr && fi->Mode().IsRegular()) {
            if (auto e = refusedFile(file)) {
                out.error = *e;
                return out;
            }
            auto [data, rerr] = os::ReadFile(file);
            if (rerr) {
                out.error = std::format("{}: can't read the secret {}: {}", file, name, errnoText(rerr));
                return out;
            }
            out.value = std::string(gopp::asStringView(data));
            return out;
        }
        out.error = std::format("the machine {} has no secret {}: it was looked for in the environment variable {} and the file {}", m.name, name, var,
                                file);
        return out;
    }
    out.error = std::format("the machine {} has no secret {}: it was looked for in the environment variable {}, and no secrets directory is set "
                            "(secrets_dir)",
                            m.name, name, var);
    return out;
}

std::shared_ptr<download::Credentials> MachineCredentials(const Machine& m) {
    return std::make_shared<download::Credentials>(m.credentials, [m](const std::string& name) {
        SecretValue v = LookUpSecret(m, name);
        return download::SecretLookup{v.value, v.error};
    });
}

bool OffersEmulation(const Machine& m) { return !sandbox::Emulators(m.binfmt_dir).empty(); }

std::variant<std::vector<std::string>, std::string> OfferedCaps(const Machine& m) {
    std::set<std::string> caps;
    if (OffersKvm(m)) caps.insert("kvm");
    if (OffersEmulation(m)) caps.insert("emulation");
#if !defined(_WIN32)
    // A Windows machine never offers devices (SANDBOX-006 rule 7).
    for (const auto& [name, path] : m.devices) caps.insert("device." + name);
#endif
    std::vector<std::pair<std::string, std::string>> own;
    for (const auto& [k, v] : environmentOf(m, own)) {
        if (!k.starts_with("JOLT_SECRET_") || k.size() == 12) continue;
        std::string name = k.substr(12);
        for (auto& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (secretName(name) && SecretVariable(name) == k) caps.insert("secret." + name);
    }
    if (m.secrets_dir) {
        if (auto [fi, serr] = os::Stat(*m.secrets_dir); !serr && fi->IsDir()) {
            if (auto e = refusedDir(*m.secrets_dir)) return *e;
            auto [entries, rerr] = os::ReadDir(*m.secrets_dir);
            for (const auto& entry : entries) {
                std::string name = entry->Name().str();
                if (!secretName(name)) continue;
                std::string file = below(*m.secrets_dir, name);
                // A regular file, or a symbolic link to one.
                if (auto [efi, eerr] = os::Stat(file); eerr || !efi->Mode().IsRegular()) continue;
                if (auto e = refusedFile(file)) return *e;
                caps.insert("secret." + name);
            }
        }
    }
    // The hosts of its credentials whose secret it has (DOWNLOAD-003 rule 7).
    for (const auto& c : m.credentials) {
        if (caps.contains("secret." + c.secret)) caps.insert("credential." + c.host);
    }
    return std::vector<std::string>(caps.begin(), caps.end());
}

bool CapsWatch::Check(std::string* error) {
    if (error) error->clear();
    auto now = OfferedCaps(machine_);
    if (auto* e = std::get_if<std::string>(&now)) {
        if (error) *error = *e;
        return false;
    }
    auto& caps = std::get<std::vector<std::string>>(now);
    if (caps == caps_) return false;
    caps_ = std::move(caps);
    return true;
}

std::string Redact(std::string text, const std::vector<std::string>& secrets) {
    std::vector<std::string> values;
    for (const auto& s : secrets) {
        if (!s.empty()) values.push_back(s);
    }
    std::sort(values.begin(), values.end(), [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    for (const auto& v : values) {
        for (std::size_t at = 0; (at = text.find(v, at)) != std::string::npos;) {
            text.replace(at, v.size(), "****");
            at += 4;
        }
    }
    return text;
}

DeviceLock& DeviceLock::operator=(DeviceLock&& o) noexcept {
    if (this != &o) {
        if (f_) f_->Close();
        f_ = std::move(o.f_);
        o.f_ = nullptr;
    }
    return *this;
}

DeviceLock::~DeviceLock() {
    if (f_) f_->Close();  // closing releases the lock
}

std::variant<DeviceLock, std::monostate, std::string> DeviceLock::TryAcquire(const std::string& dir, const std::string& path) {
    os::MkdirAll(dir, 0777);
    // Shared by every user's builds and workers on the machine.
    os::Chmod(dir, os::ModeSticky | 0777);
    // By the device's path, whatever name a build or worker gives it.
    std::string real = weaklyCanonical(path);
    std::string file = below(dir, ident::Hex(ident::HashBytes(real)).substr(0, 32) + ".lock");
    auto [f, err] = os::OpenFile(file, os::O_RDWR_ | os::O_CREATE_, 0666);
    if (err) return std::format("can't open the lock of the device {}: {}: {}", path, file, errnoText(err));
    f->Chmod(0666);
    if (files::Flock(*f, files::LOCK_EX | files::LOCK_NB)) {
        f->Close();
        return std::monostate{};
    }
    return DeviceLock(std::move(f));
}

std::variant<DeviceLock, std::string> DeviceLock::Acquire(const std::string& dir, const std::string& path, const std::function<bool()>& stopped) {
    for (;;) {
        auto r = TryAcquire(dir, path);
        if (auto* l = std::get_if<DeviceLock>(&r)) return std::move(*l);
        if (auto* e = std::get_if<std::string>(&r)) return *e;
        if (stopped && stopped()) return std::string("stopped while waiting for the device ") + path;
        gopp::time::Sleep(gopp::time::Millisecond * 20);
    }
}

}  // namespace jolt::engine
