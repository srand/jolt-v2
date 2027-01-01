// What the macOS sandbox (darwin.cpp, ADR-0008 "macOS (partial)") decides
// before and after it calls macOS: a job's Seatbelt profile, where its
// program is, and which of the denials macOS logs are violations. Portable,
// so that the decisions are tested on every OS.
#pragma once

#include "sandbox/sandbox.hpp"

#include <cstdint>
#include <functional>
#include <map>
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
    std::vector<std::string> kept;      // below a writable one, but only readable
    std::vector<std::string> passed;    // the directories and links on the way to them
    std::vector<std::string> listed;    // the directories it can list: its working directory and those that hold a file it reads
    std::vector<std::string> watched;   // the directories below which a denied read is a violation
    bool Reads(std::string_view path) const;
};
// The access of spec: its mounts that exist, its temp and home directories
// (SANDBOX-001 rules 2 and 4). A mount it would see elsewhere than at its
// path is an error naming it: those below /jolt are in the job's private
// directory by now (private_view.hpp, SANDBOX-001 rule 18).
std::variant<Access, std::string> AccessOf(const Spec& spec, const Files& files);

// The Seatbelt profile (SBPL) of a job: everything is denied but what
// macOS' own system.sb lets every program do, reading and running what the
// job may read, writing its own directories, its own processes and the
// loopback, or with spec.network any network (SANDBOX-001, SANDBOX-002,
// SANDBOX-004). It can list its working directory, without which getcwd(3)
// fails, and those of the files it reads, where Python looks for modules
// (SANDBOX-001 rule 14). A path outside that exists is denied; one that doesn't
// looks as it is. Denials are logged with tag as their message's last line,
// or not at all if tag is "".
std::string Profile(const Spec& spec, const Access& access, std::string_view tag);

// macOS doesn't log eight denials of each minute, whoever's they are: from
// the minute's start on one at a time, while it logs those made meanwhile
// (docs/macos-port.md). So a build that audits has a process of Jolt's,
// the pump, make numbered denials when a minute starts, for those to be the
// eight. What is missing among the numbers says which minutes started when,
// and whether something else's denial, perhaps a job's, was among the eight.

// A pump's denial: what it is denied to create, and the time it was made
// (a steady clock's ns, the same for every process of the machine).
struct PumpEntry {
    std::string id;  // the pump's, without '-'
    long seq = 0;    // from 0, each one more than the last
    std::int64_t time = 0;
};
inline constexpr std::string_view PumpTag = "jolt-pump";
std::string PumpPath(const PumpEntry& e);
std::optional<PumpEntry> ParsePumpPath(std::string_view path);
// A profile that allows everything but a pump's paths.
std::string PumpProfile();

// What the log lacks, from the pumps' entries in the log's order. The
// machine's other builds have pumps too, whose denials count as well.
class LogGaps {
public:
    static constexpr int Unlogged = 8;                                     // denials of a minute that aren't logged
    static constexpr std::int64_t Minute = 60'000'000'000, Second = 1'000'000'000;
    // How long after one that isn't logged the next of the eight may come,
    // while a pump makes denials: more than a second was seen.
    static constexpr std::int64_t Apart = 3 * Second;

    // own is this process's pump.
    explicit LogGaps(std::string own) : own_(std::move(own)) {}
    // That a minute started at time, as an earlier process found out.
    void Known(std::int64_t time);
    void See(const PumpEntry& e);

    // When the last minute that is known of started, at the earliest;
    // nothing if a minute's start is still to be found.
    std::optional<std::int64_t> Started() const { return started_; }
    // Whether the eight of that minute are over: they were all the pumps',
    // or the pump has made denials for a while and missed no more. Until
    // then it goes on, or a job's would be among the rest.
    bool Settled() const { return started_ && (gaps_.back().missing >= Unlogged || now_ > gaps_.back().to + Apart); }
    // What the pump is to know: when the last minute started, which it then
    // sleeps through, or 0 for it to go on making denials. A minute that
    // starts before it was expected wakes it so.
    std::int64_t ForPump() const { return Settled() ? *started_ : 0; }
    // Whether this macOS logs every denial: a pump that never paused for
    // more than a minute missed none.
    bool LogsAll() const { return logs_all_; }
    // Whether the log has every denial made from one time to another but
    // the pumps' own; Pending while a later entry may tell.
    enum class Answer { Complete, Incomplete, Pending };
    Answer Between(std::int64_t from, std::int64_t to) const;

private:
    struct Gap {
        std::int64_t from, to;
        long missing;
    };
    std::string own_;
    std::map<std::string, PumpEntry> last_;  // by pump
    std::vector<Gap> gaps_;                  // the minutes' starts, those of all pumps together
    std::vector<Gap> unknown_;               // when a start went by that no pump noticed
    std::optional<std::int64_t> started_;
    std::int64_t searching_ = 0;  // since when the pump looks for a start
    std::int64_t now_ = 0;        // the last entry's time
    bool logs_all_ = false;
    bool any_ = false;  // a gap was seen
};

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
