#include "dist/default_paths.hpp"

#include "files/paths.hpp"
#include "util/files.hpp"

#include <gopp/os.hpp>
#if !defined(_WIN32)
#include <gopp/sys/unix.hpp>
#endif

namespace jolt::dist {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

#if !defined(_WIN32)
constexpr std::string_view SystemWorkerConfig = "/etc/jolt/worker.conf";

// The user's own worker.conf; empty for root and without a home directory.
std::string ownWorkerConfig(const Account& a) {
    if (a.root || a.config_home.empty()) return {};
    return filepath::Join(a.config_home, "jolt", "worker", "worker.conf").str();
}
#endif

}  // namespace

bool CanWriteDir(const std::string& dir) {
#if defined(_WIN32)
    (void)dir;
    return false;
#else
    std::string p = dir;
    while (!util::Exists(p)) {
        std::string parent = filepath::Dir(p).str();
        if (parent == p) return false;
        p = parent;
    }
    auto [fi, err] = os::Stat(p);
    return !err && fi->IsDir() && !gopp::unix::Access(p, gopp::unix::W_OK_ | gopp::unix::X_OK_);
#endif
}

Account ThisAccount() {
    Account a;
    a.root = os::Geteuid() == 0;
    std::string home(os::Getenv("HOME").view());
    auto dir = [&](const char* variable, std::string_view below) -> std::string {
        if (auto x = os::Getenv(variable); !x.empty()) return x.str();
        return home.empty() ? std::string() : filepath::Join(home, below).str();
    };
    a.state_home = dir("XDG_STATE_HOME", ".local/state");
    a.config_home = dir("XDG_CONFIG_HOME", ".config");
    a.can_write = CanWriteDir;
    a.exists = [](const std::string& p) { return util::Exists(p); };
    return a;
}

std::string DefaultClusterDir(const Account& a) {
    std::string shared(SystemClusterDir);
    if (a.root || a.state_home.empty() || a.can_write(shared)) return shared;
    return filepath::Join(a.state_home, "jolt", "cluster").str();
}

#if defined(_WIN32)
std::string DefaultWorkerConfig(const Account&) {
    auto [pd, ok] = os::LookupEnv("ProgramData");
    return filepath::Join(filepath::FromOS(ok && !pd.empty() ? pd.view() : "C:\\ProgramData"), "jolt", "worker.conf").str();
}

std::string DefaultJoinedWorkerConfig(const Account& a) { return DefaultWorkerConfig(a); }
#else
std::string DefaultWorkerConfig(const Account& a) {
    std::string own = ownWorkerConfig(a), shared(SystemWorkerConfig);
    if (!own.empty() && a.exists(own)) return own;
    return a.exists(shared) ? shared : DefaultJoinedWorkerConfig(a);
}

std::string DefaultJoinedWorkerConfig(const Account& a) {
    std::string own = ownWorkerConfig(a), shared(SystemWorkerConfig);
    if (own.empty()) return shared;
    return !a.exists(own) && a.can_write(filepath::Dir(shared).str()) ? shared : own;
}
#endif

}  // namespace jolt::dist
