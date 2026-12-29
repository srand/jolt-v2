// What the Windows sandbox (windows.cpp, ADR-0008 "Windows (partial)")
// decides before it calls Windows: the AppContainer profile's name, the
// access its SID is granted to which paths, the command's environment, its
// CPU affinity and where its program is. Portable, so that the decisions
// are tested on every OS, as wine can't run an AppContainer
// (docs/windows-port.md).
#pragma once

#include "sandbox/sandbox.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::sandbox::win {

// The name of a job's AppContainer profile: jolt.<pid>.<n>.<random>, at
// most 64 characters, unique to this run of the command (pid is this
// process's, n counts its sandboxes, random is 64 random bits).
std::string ProfileName(long pid, std::uint64_t n, std::uint64_t random);
// The process that made the profile name, if it is one of Jolt's: a
// profile whose process no longer runs is a leftover, deleted.
std::optional<long> ProfileProcess(std::string_view name);

// What the job's AppContainer SID may do with a path.
enum class Access {
    read,   // read and execute: its inputs, dependency artifacts, toolchain, host programs
    write,  // read, write, create and delete below it: its output, temp and home directories
    list,   // enter, and see the names of what it holds: those above what it reads, below Spec::listed
    see,    // as enter: the directories beyond the watched ones, for Spec::resolves_paths
    enter,  // only see that it is there and make it the current directory: its working directory, those above what it reads
};

struct Grant {
    std::string path;
    Access access = Access::read;
    friend bool operator==(const Grant&, const Grant&) = default;
};

// The grants of a job (SANDBOX-001 rules 2 and 4): read for each read-only
// mount, write for each writable one and for tmp and home, enter for its
// working directory unless a grant covers it already, and enter for the
// directories above these within the watched directories (Spec::watched:
// the workspace, the cache, the user's home), which on Linux a job sees
// too, holding only what it may read; list instead of enter for those
// below Spec::listed, and for a directory of the job's PATH, which cmd.exe
// lists to find a program. A path is granted
// once, write over read over list over enter over see. A mount the job would see elsewhere
// than at its path (Mount::at) can't be shown on Windows, where a job sees
// every path at its real one (SANDBOX-001 rule 18): an error naming it.
std::variant<std::vector<Grant>, std::string> Grants(const Spec& spec);

// Where p, as the job names it, is on this machine: below the directory
// that spec.drive_links shows it in, or p itself.
std::string OnMachine(const Spec& spec, const std::string& p);

// The path to let every AppContainer read, once, so that jobs can read path,
// whose permissions the user can't change: the uppermost directory that
// holds it, below its drive's root, which they can't read yet, or path
// itself. packages_read says whether they can read a path.
std::string ReadableOnce(const std::string& path, const std::function<bool(const std::string&)>& packages_read);
// What the user is told of it: the command that an administrator runs once.
std::string ReadableOnceHint(const std::string& path);

// The command's environment (SANDBOX-001 rule 9): the Spec's, with
// NUMBER_OF_PROCESSORS the number of CPUs given (SANDBOX-002 rule 14), or
// machine_cpus if none were, and LOCALAPPDATA the job's temp directory, in
// place of those it has. CreateProcess fails with ERROR_ENVVAR_NOT_FOUND
// for an AppContainer whose environment has no LOCALAPPDATA.
std::vector<std::pair<std::string, std::string>> Environment(const Spec& spec, int machine_cpus);

// The directory that Windows sets TEMP and TMP to in a process of the
// AppContainer profile whose LOCALAPPDATA is tmp; it sets LOCALAPPDATA to
// the directory above it. Windows creates neither.
std::string ContainerTemp(const std::string& tmp, const std::string& profile);

// The CPU affinity mask of the job object for the CPUs given (ENGINE-005);
// 0 for all of the machine's (none given). Windows's affinity mask holds
// the 64 CPUs of one processor group: a CPU beyond them is an error.
std::variant<std::uint64_t, std::string> AffinityMask(const std::vector<int>& cpus);

// The name a command is given of itself, the first word of its command line:
// argv0, but with backslashes for '/' if it is cmd.exe, which takes the first '/'
// on its command line, its own path's too, for the start of its options.
std::string NameOfItself(const std::string& argv0);

// The program a command line starts, its first word, without its quotes.
std::string ProgramOf(std::string_view command_line);

// Whether a program's name or path is cmd.exe's.
bool IsCmd(std::string_view program);

// A command line of cmd.exe (its name, its options and a command) that does
// the same in an AppContainer: cmd.exe looks at the root of the drive that a
// command without quotes names, C:\ for C:\gcc\bin\gcc.exe a.c, which no
// AppContainer may see, and doesn't start the program. In quotes, it does.
// is_file tells what cmd.exe's rule for a quoted command needs. A command
// line without /C or /K stays as it is.
std::string CmdLine(const std::string& command_line, const std::function<bool(const std::string&)>& is_file);

// Where the command's program is: argv0 itself if it has a directory,
// else the first directory of the environment's PATH (';'-separated)
// where argv0, or argv0 with an extension of PATHEXT (";"-separated, as
// cmd.exe looks), is a file. Case doesn't matter, as on Windows.
std::optional<std::string> FindProgram(const std::string& argv0, const std::vector<std::pair<std::string, std::string>>& env,
                                       const std::function<bool(const std::string&)>& is_file);

}  // namespace jolt::sandbox::win
