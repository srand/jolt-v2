// What the macOS sandbox (darwin.cpp, ADR-0008 "macOS (partial)") decides
// before and after it calls macOS: a job's Seatbelt profile, where its
// program is, and which of the denials macOS logs are violations. Portable,
// so that the decisions are tested on every OS.
#pragma once

#include "sandbox/sandbox.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::sandbox::mac {

// What the plan asks of the file system.
struct Files {
    // The target of a symbolic link, as it holds it; nothing if path isn't one.
    std::function<std::optional<std::string>(const std::string& path)> readlink;
    std::function<bool(const std::string& path)> exists;  // following links
    std::function<bool(const std::string& path)> is_dir;
};

// path with every symbolic link on its way resolved, as the kernel does,
// which is how Seatbelt names it. steps, if given, gets every directory and
// link passed on the way, path's own links included and the result not.
std::string Resolve(const std::string& path, const Files& files, std::vector<std::string>* steps = nullptr);

// What a job may read, and what of it it may write: real paths, a
// directory for all below it.
struct Access {
    std::vector<std::string> readable;  // writable's too
    std::vector<std::string> writable;
    std::vector<std::string> passed;    // the directories and links on the way to them
    std::string cwd;                    // the working directory
    bool Reads(std::string_view path) const;
};
// The access of spec: its mounts that exist, its temp and home directories
// (SANDBOX-001 rules 2 and 4). A mount it would see elsewhere than at its
// path can't be shown on macOS (SANDBOX-001 rule 18): an error naming it.
std::variant<Access, std::string> AccessOf(const Spec& spec, const Files& files);

// The Seatbelt profile (SBPL) of a job: everything is denied but what
// macOS' own system.sb lets every program do, reading and running what the
// job may read, writing its own directories, its own processes and the
// loopback, or with spec.network any network (SANDBOX-001, SANDBOX-002,
// SANDBOX-004). It can list its working directory, without which getcwd(3)
// fails. A path outside that exists is denied; one that doesn't
// looks as it is. Denials are logged with tag as their message's last line,
// or not at all if tag is "".
std::string Profile(const Spec& spec, const Access& access, std::string_view tag);

// A profile that allows everything but creating path, whose denial, logged
// with tag, says that every denial before it has been logged.
std::string MarkerProfile(const std::string& path, std::string_view tag);

// text as a string of SBPL, quoted.
std::string Quote(std::string_view text);

// Where the command's program is: argv0 itself if it has a directory, else
// the first file argv0 in a directory of env's PATH.
std::optional<std::string> FindProgram(const std::string& argv0, const std::vector<std::pair<std::string, std::string>>& env,
                                       const std::function<bool(const std::string&)>& is_file);

// A denial, from the text of the kernel's log message:
//   Sandbox: <program>(<pid>) deny(1) <operation> <target>\n<tag>
// also as "<n> duplicate reports for Sandbox: ...".
struct Denial {
    std::string program;
    long pid = 0;
    std::string operation;  // file-read-data, process-exec*, network-outbound...
    std::string target;     // a path, remote:*:<port>, or another; may be empty
    std::string tag;
};
std::optional<Denial> ParseDenial(std::string_view message);

// The violations among a job's denials (SANDBOX-001 rules 6, 7, 8 and 14),
// in their order, each once. A connection is named by its port and program,
// "port 443 (nc)", and a DNS lookup by its program, "a host name (curl)", as
// macOS tells neither the address nor the name.
std::vector<Violation> Violations(const std::vector<Denial>& denials, const Spec& spec, const Access& access, const Files& files);

}  // namespace jolt::sandbox::mac
