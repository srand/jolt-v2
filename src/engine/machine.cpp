#include "engine/machine.hpp"

#include "dsl/eval.hpp"
#include "dsl/parser.hpp"
#include "ident/hash.hpp"

#include <gopp/time.hpp>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>
#include <sstream>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

extern char** environ;

namespace jolt::engine {

namespace fs = std::filesystem;

std::string DefaultMachineFile() {
#if defined(_WIN32)
    const char* appdata = std::getenv("APPDATA");
    return fs::path(appdata ? appdata : ".") / "jolt" / "machine.conf";
#else
    if (const char* x = std::getenv("XDG_CONFIG_HOME"); x && *x) return fs::path(x) / "jolt" / "machine.conf";
    const char* home = std::getenv("HOME");
    return fs::path(home ? home : ".") / ".config" / "jolt" / "machine.conf";
#endif
}

namespace {

constexpr std::string_view Settings = "cpus, devices { <name> = \"<path>\" } and secrets_dir";

struct Fail {
    dsl::Error err;
};

class Loader {
public:
    Loader(const dsl::File& f, fs::path dir) : f_(f), dir_(std::move(dir)), ctx_{f.path, {}, nullptr} {}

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
    fs::path dir_;
    dsl::EvalContext ctx_;

    [[noreturn]] void fail(dsl::Pos pos, std::string msg) const { throw Fail{dsl::Error{f_.path, pos, std::move(msg)}}; }

    dsl::Value eval(const dsl::Expr& e, const std::optional<dsl::ValueType>& t = std::nullopt) const {
        auto r = dsl::Evaluate(e, dsl::Scope(), ctx_, t);
        if (auto* err = std::get_if<dsl::EvalError>(&r)) throw Fail{*err};
        return std::get<dsl::Value>(r);
    }

    fs::path path(const dsl::Stmt& s) const {
        dsl::Value v = eval(*s.value, dsl::ValueType::Of(dsl::ValueType::Kind::string));
        if (!v.IsPlainString() || v.Plain().empty()) fail(s.value->pos, std::format("{} must be a path", s.target[0]));
        fs::path p = v.Plain();
        return p.is_absolute() ? p : dir_ / p;
    }

    void devices(const dsl::Stmt& b, MachineFile& m) const {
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
    for (char** e = environ; e && *e; ++e) {
        std::string kv = *e;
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

// Others than its owner may read or write it (SANDBOX-007, SEC-001).
bool exposed(const fs::path& p) {
#if defined(_WIN32)
    (void)p;
    return false;
#else
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0) return false;
    return (st.st_mode & 077) != 0;
#endif
}

std::optional<std::string> refusedDir(const fs::path& dir) {
    if (!exposed(dir)) return std::nullopt;
    return std::format("{}: the secrets directory can be read or written by others than its owner; restrict it with: chmod 700 {}", dir.string(),
                       dir.string());
}

std::optional<std::string> refusedFile(const fs::path& file) {
    if (!exposed(file)) return std::nullopt;
    return std::format("{}: the secret file can be read or written by others than its owner; restrict it with: chmod 600 {}", file.string(),
                       file.string());
}

// A secret's name: an identifier in lower case (SANDBOX-007).
bool secretName(const std::string& n) {
    if (n.empty() || !(std::islower(static_cast<unsigned char>(n[0])) || n[0] == '_')) return false;
    return std::all_of(n.begin(), n.end(), [](char c) { return std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)) || c == '_'; });
}

}  // namespace

std::variant<MachineFile, std::string> LoadMachineFile(const std::string& file) {
    std::error_code ec;
    if (!fs::exists(file, ec)) return MachineFile{};
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::format("can't read the machine file {}: {}", file, std::strerror(errno));
    std::stringstream ss;
    ss << in.rdbuf();
    dsl::SourceFile src{file, ss.str(), dsl::FileKind::workspace};
    auto parsed = dsl::Parse(src);
    if (parsed.error) return parsed.error->String();
    try {
        return Loader(*parsed.file, fs::absolute(file).parent_path()).Load();
    } catch (const Fail& f) {
        return f.err.String();
    }
}

std::string DefaultDeviceLocksDir() {
#ifdef _WIN32
    const char* pd = std::getenv("ProgramData");
    return fs::path(pd ? pd : "C:\\ProgramData") / "jolt" / "device-locks";
#else
    return "/tmp/jolt-device-locks";
#endif
}

bool OffersKvm(const Machine& m) {
#if defined(_WIN32)
    (void)m;
    return false;
#else
    return ::access(m.kvm.c_str(), R_OK | W_OK) == 0;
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
        fs::path file = fs::path(*m.secrets_dir) / name;
        std::error_code ec;
        if (fs::is_regular_file(file, ec)) {
            if (auto e = refusedFile(file)) {
                out.error = *e;
                return out;
            }
            std::ifstream in(file, std::ios::binary);
            if (!in) {
                out.error = std::format("{}: can't read the secret {}: {}", file.string(), name, std::strerror(errno));
                return out;
            }
            std::stringstream ss;
            ss << in.rdbuf();
            out.value = ss.str();
            return out;
        }
        out.error = std::format("the machine {} has no secret {}: it was looked for in the environment variable {} and the file {}", m.name, name, var,
                                file.string());
        return out;
    }
    out.error = std::format("the machine {} has no secret {}: it was looked for in the environment variable {}, and no secrets directory is set "
                            "(secrets_dir)",
                            m.name, name, var);
    return out;
}

std::variant<std::vector<std::string>, std::string> OfferedCaps(const Machine& m) {
    std::set<std::string> caps;
    if (OffersKvm(m)) caps.insert("kvm");
    for (const auto& [name, path] : m.devices) caps.insert("device." + name);
    std::vector<std::pair<std::string, std::string>> own;
    for (const auto& [k, v] : environmentOf(m, own)) {
        if (!k.starts_with("JOLT_SECRET_") || k.size() == 12) continue;
        std::string name = k.substr(12);
        for (auto& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (secretName(name) && SecretVariable(name) == k) caps.insert("secret." + name);
    }
    if (m.secrets_dir) {
        std::error_code ec;
        if (fs::is_directory(*m.secrets_dir, ec)) {
            if (auto e = refusedDir(*m.secrets_dir)) return *e;
            for (const auto& entry : fs::directory_iterator(*m.secrets_dir, ec)) {
                std::string name = entry.path().filename().string();
                if (!secretName(name) || !entry.is_regular_file(ec)) continue;
                if (auto e = refusedFile(entry.path())) return *e;
                caps.insert("secret." + name);
            }
        }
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
        if (fd_ >= 0) ::close(fd_);
        fd_ = o.fd_;
        o.fd_ = -1;
    }
    return *this;
}

DeviceLock::~DeviceLock() {
    if (fd_ >= 0) ::close(fd_);  // closing releases the lock
}

std::variant<DeviceLock, std::monostate, std::string> DeviceLock::TryAcquire(const std::string& dir, const std::string& path) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    // Shared by every user's builds and workers on the machine.
    ::chmod(dir.c_str(), 01777);
    // By the device's path, whatever name a build or worker gives it.
    fs::path real = fs::weakly_canonical(path, ec);
    if (ec) real = path;
    fs::path file = fs::path(dir) / (ident::Hex(ident::HashBytes(real.string())).substr(0, 32) + ".lock");
    int fd = ::open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0) return std::format("can't open the lock of the device {}: {}: {}", path, file.string(), std::strerror(errno));
    ::fchmod(fd, 0666);
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return std::monostate{};
    }
    return DeviceLock(fd);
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
