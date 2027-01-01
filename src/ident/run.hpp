// Running a program to read its output, as toolchain discovery does
// (IDENT-001, CXX-005). The program is started directly, without a shell:
// popen needs /bin/sh, which a sandboxed job doesn't have (SANDBOX-001).
#pragma once

#include <gopp/context.hpp>

#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::ident {

// The null device as gcc and clang take it, for the input and the output of
// one command: gcc refuses an input that is also the output, except its own
// name for the null device, which is "nul" on Windows, not os.DevNull's
// "NUL".
#if defined(_WIN32)
inline constexpr const char* CompilerNull = "nul";
#else
inline constexpr const char* CompilerNull = "/dev/null";
#endif

struct OutputOptions {
    std::string dir;            // its working directory; this process's if empty
    std::vector<std::pair<std::string, std::string>> env;  // set in addition to this process's environment
    bool only_env = false;      // its environment is env alone, not this process's with env
    bool with_stderr = true;    // stderr goes to the output too; otherwise to /dev/null
    std::vector<std::string> unset;  // removed from the environment it gets
    std::string* failed_output = nullptr;  // if it exits with anything but 0: what it printed
    // If set: its wait status (waitpid), or -1 if it couldn't be started.
    int* wait_status = nullptr;
    // If set, and with_stderr is false: what it printed to stderr.
    std::string* stderr_text = nullptr;
    // If set: its stdin is this file, rather than /dev/null; and its stdout
    // goes to this file, created or truncated, rather than to the output,
    // which then holds only what it printed to stderr (with_stderr).
    std::string stdin_file;
    std::string stdout_file;
    // Its stdout and stderr also go, as it writes them, to this process's
    // stdout and stderr: a Jolt helper shows what the tool it runs printed
    // on the stream the tool printed it to, which the job's output keeps
    // apart (ENGINE-006 rules 7 and 28), and still reads it as the options
    // above say (stdout_file takes stdout instead). A stream passed that
    // nothing else takes (stderr with with_stderr false and no stderr_text,
    // or with pass_only) is this process's own, which the program writes
    // directly, so that what it writes to the two keeps its order as well
    // as the reader of this process's streams can tell.
    bool pass_stdout = false;
    bool pass_stderr = false;
    // With pass_stdout or pass_stderr: what is passed goes nowhere else,
    // not to the output nor to stderr_text.
    bool pass_only = false;
    // If set: once it is done, the program is killed at once (SIGKILL),
    // with its process group if it has one of its own (on Windows, with
    // its job object: what it started too).
    gopp::ptr<gopp::context::Context> ctx;
    // It runs in a process group of its own, as do the programs it starts,
    // so that a terminal's Ctrl-C, which goes to the client's, doesn't
    // reach them: jolt build takes it as an interrupt (ENGINE-003). On
    // Windows a console process group of its own (CREATE_NEW_PROCESS_GROUP),
    // in a job object of its own, which the programs it starts join.
    bool own_group = false;
};

// The output of argv, with argv[0] found on PATH if it has no "/"; nothing
// if it can't be started or exits with anything but 0. Its stdin is
// /dev/null unless stdin_file is set.
std::optional<std::string> Output(const std::vector<std::string>& argv, const OutputOptions& opts = {});

// exe, or, on macOS, for one of Apple's stand-ins in /usr/bin, the tool that
// it runs, as xcrun -f finds it (DSL-015 rule 9); the second of the
// alternatives says why there is none.
std::variant<std::string, std::string> BehindStandIn(const std::string& exe);

// What a job that runs exe may read besides its dirs entry, one relative to
// the executable, where Homebrew installed exe (DSL-015 rule 6): if exe is
// a link <prefix>/bin/<name> to a file below <prefix>/Cellar, the
// directories of <prefix>/share that entry names relative to <prefix>/bin,
// and the links directly in them. Sorted; none for any other exe.
std::vector<std::string> HomebrewData(const std::string& exe, const std::string& entry);

// The dynamic loader an ELF executable names, and the shared libraries it
// loads, as the loader lists them (<loader> --list <exe>, which is what ldd
// runs); nothing for a static executable or a file that isn't ELF. A
// library the loader can't find is left out, with the others listed
// (SANDBOX-001 rule 19). With loader_of, the loader that executable names lists them, for a
// shared object, which names none.
// On macOS, the libraries a Mach-O file loads (MachOLibraries).
std::vector<std::string> SharedLibraries(const std::string& exe, const std::string& loader_of = {});

// The dynamic loader an ELF executable names (PT_INTERP); nothing for a
// static executable or a file that isn't ELF.
std::optional<std::string> Interpreter(const std::string& exe);

// The shared libraries exe loads when loader starts it and searches dirs
// first, as LD_LIBRARY_PATH's directories (<loader> --library-path <dirs>
// --list <exe>): what SharedLibraries lists, for a loader and directories
// other than the machine's (DSL-034).
std::vector<std::string> SharedLibrariesWith(const std::string& loader, const std::vector<std::string>& dirs, const std::string& exe);

// The shared libraries an ELF executable or library names as needed: its
// DT_NEEDED entries, in order, as written (sonames such as libc.so.6);
// nothing for a static executable or a file that isn't ELF.
std::vector<std::string> NeededLibraries(const std::string& file);

// The DLLs a Windows program or DLL names as imported, in order, as written
// (libwinpthread-1.dll, KERNEL32.dll); nothing for a file that isn't PE.
std::vector<std::string> ImportedDlls(const std::string& file);

// The directories in which an ELF executable or library has the loader look
// for the libraries it needs, as written ($ORIGIN/../lib): its DT_RUNPATH, or
// without one its DT_RPATH; nothing for a file that isn't ELF.
std::vector<std::string> RunPath(const std::string& file);

// The DT_SONAME of an ELF shared library, if it has one (AUTOTOOLS-001
// rule 9); nothing for a file that isn't ELF.
std::optional<std::string> Soname(const std::string& file);

}  // namespace jolt::ident
