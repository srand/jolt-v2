// Where a cluster's directory and a worker's configuration file are by
// default (DIST-008 rules 1 and 15, DIST-002 rule 1): the system's places
// for root and for a user who can write them, such as a service account,
// and the user's own for any other user.
#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace jolt::dist {

inline constexpr std::string_view SystemClusterDir = "/var/lib/jolt/cluster";

// The user a command runs as.
struct Account {
    bool root = false;
    std::string state_home;   // $XDG_STATE_HOME or ~/.local/state; empty without a home directory
    std::string config_home;  // $XDG_CONFIG_HOME or ~/.config; empty without a home directory
    // Whether the user can write the directory or, if it doesn't exist,
    // create it; and whether a file exists.
    std::function<bool(const std::string&)> can_write;
    std::function<bool(const std::string&)> exists;
};

// The user this process runs as.
Account ThisAccount();

// Whether this process can write dir or, if it doesn't exist, create it:
// whether the nearest of its parents that exists is a directory it can write.
bool CanWriteDir(const std::string& dir);

// The cluster directory without --dir.
std::string DefaultClusterDir(const Account& a = ThisAccount());

// The worker's configuration file that jolt worker reads without --config,
// in Jolt's /-separated form (DSL-002 rule 10): on Linux and macOS the
// user's own, <config_home>/jolt/worker/worker.conf, if it exists, otherwise
// /etc/jolt/worker.conf, and if neither exists the one that
// DefaultJoinedWorkerConfig names. %ProgramData%\jolt\worker.conf on
// Windows, C:/ProgramData/jolt/worker.conf if ProgramData isn't set.
std::string DefaultWorkerConfig(const Account& a = ThisAccount());

// The one jolt cluster join writes without --config. The user's own is in a
// directory of its own, as ca.pem and token are written beside it and the
// user's configuration directory holds a developer's (DIST-008 rule 14).
std::string DefaultJoinedWorkerConfig(const Account& a = ThisAccount());

}  // namespace jolt::dist
