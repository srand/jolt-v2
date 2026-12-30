// The test program as a command for the tests' own sandboxes and jobs:
// "<tests> __jolt-test <command> <args>...", with each command written in
// C++, so that the tests need no shell or utilities of the machine that
// runs them (jolt.verify).
//
//   copy <from> <to>               copies a file; tmp:<path>: one below $TMPDIR
//   exists <path>                  prints "visible" or "missing"
//   write [--append] [--sleep <s>] [--exit <status>] [--stamp] <path> <text>
//                                  writes text and a newline, as a shell's > or >> would,
//                                  then exits with status (0 by default); with --stamp,
//                                  text is followed by " started <ns>", the Unix time in
//                                  nanoseconds at which it started (before the sleep)
//   read <path>                    prints a file
//   merge <out> <in>...            writes the contents of each in that exists to out, and
//                                  "absent <name>" and a newline for each that doesn't
//                                  (ENGINE-018)
//   try-read <path>                tries to read a file; prints "read" or "error: <why>", and
//                                  succeeds either way
//   try-list <dir>                 as try-read, listing a directory: "<n> entries" or "error: <why>"
//   try-exec <path> <args>...      as try-read, running a program: "ran" or "error: <why>"
//   uring-setup                    prints "ok", "ENOSYS" or "error: <why>" of io_uring_setup(2)
//   lookup <name>                  looks up a host name: "<n> addresses" or "error: <why>",
//                                  and succeeds either way
//   exit <out> <err> <code>        prints out to stdout, err to stderr, and exits with code
//   env [<file>]                   prints the environment; creates file, empty, if given
//   getenv <name> <file>           writes a variable's value, or "unset", to file
//   open <path> <file> [<text>]    opens path for reading and writing, writing text and a
//                                  newline to it if given; writes "opened" or
//                                  "error: <why>" to file
//   ids                            prints the user and group ids
//   chown <id> <path>...           makes id the user and group of each path, not followed
//   procs                          prints the number of processes /proc shows
//   nproc                          prints the number of CPUs it may run on
//   devices                        writes /dev/null and /dev/zero, reads 16 bytes of /dev/urandom
//   session <depth> <file>         on Windows: uses NUL, a named pipe and J: as a job's logon
//                                  session shows them (SANDBOX-002), writes what J: holds to
//                                  file, and has a process it starts do the same, depth times,
//                                  each with "-child" after the file's name
//   connect <ip> <port>            connects over TCP; prints why it failed
//   fetch <ip> <port> <file>       connects over TCP and writes what the server sends to file;
//                                  fails if it can't connect, printing why
//   probe <ip> <port> <file>       as fetch, but writes "error: <why>" to file and succeeds
//                                  if it can't connect
//   link <path>                    prints "link" if path is a symbolic link, what it resolves to and its contents
//   tree <dir> <entry>...          "path=text" writes a file, "path->target" makes a symbolic
//                                  link, "path/" a directory, below dir
//   readlink <out> <path> [<rel>]  writes "link -> <target>: <content>" or "file: <content>"
//                                  of path (or path/rel) to out
//   lsdirs <out> <dir>...          writes each dir, by its name, and every entry below it to
//                                  out, one per line, sorted; a directory with a trailing "/",
//                                  and " (empty)" if it is
//   inotify-limit <n> <program> <args>...
//                                  run as root of a user namespace of its own: sets the
//                                  namespace's user.max_inotify_watches to n, then executes
//                                  program (ENGINE-017)
//   sleep <seconds>                sleeps
//   print-sleep <text> <seconds>   prints text, then sleeps
//   say <stream>:<text>...         writes each text and a newline to stdout ("out:") or
//                                  stderr ("err:"), 100 ms apart; "file:<path>" writes
//                                  "said" and a newline to path instead
//   pass <options> <capture> <program> <args>...
//                                  runs program with ident::Output, the comma-separated
//                                  options setting its pass_stdout (out), pass_stderr
//                                  (err), pass_only (only), with_stderr (merged) and
//                                  stderr_text (text); writes the output to capture and
//                                  stderr_text to capture.err; exits with its code
//   drip <ms> <text>...           writes each text and a newline to stdout, <ms> milliseconds
//                                  apart, each at once; "err:<text>" goes to stderr without
//                                  the prefix, "nonl:<text>" is written without a newline
//   ignore-term <seconds>          sleeps, ignoring SIGTERM
//   on-term <seconds>              sleeps; on SIGTERM prints "terminating" and exits with 0
//   spawn-sleep <seconds>          starts "sleep <seconds>" in the background, prints "started"
//   hold-device <locks> <device> <seconds>
//                                  takes the device's lock (SANDBOX-006), prints "held",
//                                  keeps it for seconds, then prints the monotonic clock's
//                                  nanoseconds and releases it
//   hold-cpus <dir> <limit> <n> <seconds> <after>
//                                  takes n CPUs of the machine's slots in dir (ENGINE-005),
//                                  prints "held", keeps them for seconds, prints the
//                                  monotonic clock's nanoseconds, gives them back and exits
//                                  after another after seconds
//   stage <cache> <path> <seconds> makes a job's staging directory at path in the local
//                                  cache in <cache> (CACHE-001), with the file out/f,
//                                  prints "staged" and keeps it for seconds
//   untar <tarball> <dir>          unpacks a tarball into dir, with go++'s archive/tar
//   tls-exit <n>                   returns while n fibers open and free TLS connections
//                                  to a server of its own (DIST-004)
//   errors-exit <n>                returns while n fibers get go++'s net::ErrClosed from
//                                  a closed listener (ENGINE-003)
//   fake-perl <self> <dir> <version> [<privlib>]
//                                  installs a fake perl in dir, as a task builds one
//                                  (PERL-001 rule 12): self, the test program, as
//                                  <dir>/bin/fake-perl, and the file lib/perl5/version
//                                  saying version; with privlib, it reports that privlib
//
// Run through a link called jolt, it is Jolt's command line, in the working
// directory (CLI-001).
//
// Run through a link called fake-perl, it plays a relocatable perl whose
// privlib is <root>/lib/perl5 (or the one in bin/fake-perl.privlib) and
// archlib <privlib>/x86_64-linux, <root> being the directory above the
// link's: with -e it prints "=", its privlib and archlib, each on a line, as
// perl does for the query of Jolt's check (PERL-001 rule 12); with a script
// and arguments it writes the version file of its privlib and " built" to
// the file its last argument names.
//
// Run through copies called vswhere.exe, cl.exe, lib.exe and link.exe
// (tests/ident/msvc_fake.hpp), it plays an installed msvc (CXX-009): vswhere.exe
// writes its arguments to vswhere.args beside it and prints vswhere.json
// from there ("[]" without it); cl.exe without arguments prints the banner
// of the version cl.version beside it names to stderr, as cl.exe does, and
// adds a character to cl.runs beside it; cl.exe
// with arguments, lib.exe and link.exe write their path and arguments, one a
// line, and the contents of the files that arguments starting with / name,
// to the file /Fo<file> (cl.exe) or /OUT:<file> names.
//
// Run through links called rustc and cargo (FakeRustToolchain), it plays a
// rust toolchain for its discovery (RUST-001): rustc -vV prints the release
// 1.80.0 and the host x86_64-unknown-linux-gnu, and rustc --print sysroot
// the directory above the link's; anything else fails with exit code 1.
//
// Run through links called fake-clang++ and fake-clang (FakeClangToolchain),
// it plays a clang driver whose installation is the directory above the
// link's, <root>: -dumpversion prints 21.1.0; -print-search-dirs reports the
// library directories <root>/lib/gcc/x86_64-linux-gnu/16 and
// <root>/lnk/../lib64, where lnk links to sub/dir, so that it is
// <root>/sub/lib64; -E reports the include directory <root>/include. Any
// other command fails unless it finds crtbegin.o in the first library
// directory and libfake.a in the second, as clang selects a GCC
// installation; it then writes an empty -MF file, if given, and the -o file
// (SANDBOX-001 rule 3). With -static it fails, as "cannot find -lc", unless
// a library directory holds libc.a.
//
// Run through links called logged-clang++ and logged-clang
// (FakeLoggedClangToolchain), it plays fake-clang++ and fake-clang, and
// first appends its name and arguments, as one line, to <root>/drivers.log,
// where it can write it (not in a job's sandbox); -print-search-dirs
// reports the program directories <root>/bin and <root>/libexec (IDENT-003).
//
// Run through links called fake-cross-clang++ and fake-cross-clang
// (FakeCrossClangToolchain), it plays a cross clang for aarch64 the same
// way, with the library directories <root>/lib/gcc-cross/aarch64-linux-gnu/14
// and /usr/aarch64-linux-gnu/lib (FakeCrossLibDir), where a test shows a
// directory of its own in a sandbox: it needs crtbegin.o in the first, and a
// link, without -c, also crt1.o and libc.so in the second, and each -l<name>
// as lib<name>.so or lib<name>.a in one of them ("cannot find -l<name>"
// otherwise); with -Wl,--trace a link prints what it reads.
//
// Run through links called fake-g++ and fake-gcc (FakeGccToolchain), it plays
// a gcc 16.2.0 laid out as conda's, which names its directories from its
// own: the program directory <root>/libexec, and the library directories
// <root>/bin/../lib/gcc/x86_64-linux-gnu/16 and
// <root>/bin/../sysroot/usr/lib/../lib64, where usr/lib links to lib64; the
// include directory is <root>/include. A compile or link fails unless it
// finds crtbegin.o in the first library directory and libfake.a in the
// second by those paths, and a link also unless each file that the file
// plugin-needs of the first lists, if there is one, exists, as a linker that
// loads its plugin needs the plugin's libraries (SANDBOX-001 rule 3).
//
// Run through links called old-g++ and old-gcc (OldGccToolchain), it plays
// a gcc older than 15: -dumpversion and -dumpfullversion print 14.2.0, and
// any other command runs the real driver that <link>.real names with its
// arguments, printing what it prints and exiting as it exits (CXX-014).
//
// Run through links called as, ld and ar (FakeBinutils), it fails,
// printing "fake as: not the toolchain's" or "fake ld: ..." or "fake ar: ...".
//
// Run through a link called nix-store, it prints "error: fake nix-store
// failure" and a second line to stderr and exits with 3 (DIST-005).
//
// Run through links called nix-instantiate and nix-shell (FakeNixPrograms),
// it plays them on a fake shell file (DIST-005), whose lines are:
//
//   NAME=value                     a variable of the shell
//   import <file>                  the lines of another file, relative to this one
//   inherit                        the variables of the environment nix-shell runs
//                                  in, without the fake programs' directory on PATH
//                                  (a shell started from the Nix shell the tests
//                                  run in); the environment is part of the derivation
//   echo <text>                    nix-shell prints text before env -0's output, as a
//                                  shellHook would
//   fail <text>                    nix-shell prints "error: <text>" and a second line
//                                  to stderr and exits with 1
//   fail-instantiate <text>        the same for nix-instantiate
//   list <dir>                     nix-instantiate lists the directory, relative to
//                                  the file, whose entries' names are then part of
//                                  the derivation (builtins.readDir)
//   cache <file>                   nix-instantiate looks at the file, an absolute path,
//                                  and writes it anew, as Nix does its own caches
//
// As Nix does, nix-instantiate examines (lstat) each directory the shell
// file's path and $HOME pass through, without listing them.
//
// nix-instantiate <file> prints /nix/store/<hash>-fake-shell.drv, the hash of
// the lines and of those of nixpkgs' config.nix in $XDG_CONFIG_HOME/nixpkgs
// or $HOME/.config/nixpkgs if it exists; with JOLT_FAKE_NIX_STORE set, it
// writes that file in that directory instead and prints its path. nix-shell accepts only --pure <file> --run 'env -0' and prints
// the variables NUL-separated, with those --pure keeps (HOME, USER, TERM,
// ..., IN_NIX_SHELL=pure, SHLVL=1). Each appends its name to <file>.calls,
// or to $JOLT_FAKE_NIX_CALLS if that is set.
#pragma once

#include "sandbox/sandbox.hpp"
#include "files/paths.hpp"

#include <gopp/path/filepath.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jolt::testing {

inline constexpr const char* helperArg = "__jolt-test";

// The test program's main calls this first, and returns its exit code if it
// gives one.
std::optional<int> HelperMain(int argc, char** argv);

// The test program, as the file it is.
std::string HelperProgram();

// A command line that runs the helper command.
std::vector<std::string> Helper(std::vector<std::string> command);

// What a sandbox needs to run the helper: the test program, its dynamic
// loader and shared libraries, and the loader's cache (SANDBOX-001).
std::vector<sandbox::Mount> HelperMounts();

// A program on this process's PATH, as found there.
std::optional<std::string> OnPath(const std::string& name);
// Whether the machine has the shell that ninja and make run a project's
// commands with: /bin/sh, or cmd.exe, which every Windows has.
bool HasShell();

// A jolt.workspace whose amd64 configurations with gcc build for this
// machine's OS, whatever their names say: for Windows there, where a rule's
// jobs are others (CMAKE-002, MESON-002, NINJA-001 rule 7).
std::string OnThisOs(std::string workspace);
// What a program wrote, with its lines ended as on Linux.
std::string UnixLines(std::string text);

// Whether the machine's Nix store can only be read: the Nix daemon can't
// be reached and the store's database isn't writable, as in a sandboxed
// job such as jolt.verify's (host.nix-store). nix-store then works only on
// a read-only local store (NIX_REMOTE=local?read-only=true), and nothing
// can be realised or rooted in it.
bool NixStoreReadOnly();

// What a program's file name ends with, and what separates the directories
// of PATH.
#if defined(_WIN32)
inline constexpr const char* ExeSuffix = ".exe";
inline constexpr const char* PathSep = ";";
#else
inline constexpr const char* ExeSuffix = "";
inline constexpr const char* PathSep = ":";
#endif

// Puts the test program on PATH as "jolttest", for recipes that declare
// host jolttest (DSL-015), and returns the directory it is in.
std::string HelperOnPath();

// Removes HelperOnPath's directory, if it made one: the test program's main
// does when the tests have run, since it ends with os::Exit, which runs no
// atexit handlers.
void RemoveHelperOnPath();

// Creates dir with the test program in it as nix-instantiate and nix-shell
// (see above), and returns it.
std::string FakeNixPrograms(const std::string& dir);

// Creates a fake rust toolchain's sysroot (see above): <sysroot>/bin with
// the test program in it as rustc and cargo, and the standard library of
// each of targets, <sysroot>/lib/rustlib/<target>/lib; returns its bin.
std::string FakeRustToolchain(const std::string& sysroot, const std::vector<std::string>& targets);

// Creates a fake clang toolchain (see above) below root: <root>/bin with the
// test program in it as fake-clang++ and fake-clang; returns its bin.
std::string FakeClangToolchain(const std::string& root);

// Creates a fake logged clang toolchain (see above) below root, as
// FakeClangToolchain does, with the test program in <root>/bin as
// logged-clang++ and logged-clang too, and an as and an ld in
// <root>/libexec; returns its bin.
std::string FakeLoggedClangToolchain(const std::string& root);

// Creates a fake gcc toolchain (see above) below root: <root>/bin with the
// test program in it as fake-g++ and fake-gcc; returns its bin.
std::string FakeGccToolchain(const std::string& root);

// Creates an old gcc toolchain (see above) below root: <root>/bin with the
// test program in it as old-g++ and old-gcc, which run the real drivers cxx
// and cc, and the real as, ld and ar beside them; returns its bin.
std::string OldGccToolchain(const std::string& root, const std::string& cxx, const std::string& cc, const std::string& as, const std::string& ld,
                            const std::string& ar);

// The target library directory of the fake cross toolchain.
inline constexpr const char* FakeCrossLibDir = "/usr/aarch64-linux-gnu/lib";

// Creates a fake cross clang toolchain (see above) below root: <root>/bin
// with the test program in it as fake-cross-clang++ and fake-cross-clang
// and an empty executable ar, and crtbegin.o in
// <root>/lib/gcc-cross/aarch64-linux-gnu/14; and in sysdir, which a test
// shows at FakeCrossLibDir, crt1.o, libc.so and libz.so. Returns its bin.
std::string FakeCrossClangToolchain(const std::string& root, const std::string& sysdir);

// Creates dir with the test program in it as as, ld and ar, which fail
// printing "fake as: not the toolchain's" (or ld, ar), and returns it.
std::string FakeBinutils(const std::string& dir);

// This process's environment with dir first on its PATH: the environment
// of a client that finds the fake Nix programs there (DIST-005).
std::vector<std::pair<std::string, std::string>> EnvironmentWithPath(const std::string& dir);

// The programs <file>.calls names, in order, one per call (see above).
std::vector<std::string> FakeNixCalls(const std::string& file);

// What jolt build printed without the lines of the client's own work
// (ENGINE-006 rule 23): those whose kind, after their state, is
// nix.prepare, index, toolchain.discover, image.unpack, stage, download or
// upload, and the error that follows a failed download or upload's. For tests
// of what the jobs print.
std::string WithoutClientWork(const std::string& printed);

// Files and paths for the tests, through go++'s os and path/filepath
// (ADR-0021). Paths are std::string. Like the std::filesystem calls with an
// error_code they replace, they ignore the errors a test doesn't check:
// what the test then asserts about the files catches them.

// filepath.Join as a std::string. It cleans the result, as filepath.Join
// does: "a/b/../c" is "a/c", and a trailing "/" is dropped. Like these
// below, in Jolt's form: /-separated on Windows too (files/paths.hpp,
// DSL-002 rule 10).
template <typename... S>
std::string Join(const S&... elem) {
    return std::string(jolt::paths::Join(std::string_view(elem)...));
}
// filepath.Dir (the path without its last element, cleaned) and
// filepath.Base (the last element), as std::string.
std::string Dir(std::string_view path);
std::string Base(std::string_view path);

// os.TempDir: the directory for temporary files ($TMPDIR or /tmp).
std::string TempDir();
// os.MkdirAll with mode 0777 (before the umask), as create_directories.
bool MkdirAll(std::string_view path);
// os.RemoveAll.
void RemoveAll(std::string_view path);
// os.Remove: a file, link or empty directory.
bool Remove(std::string_view path);

// A file's contents; "" if it can't be read.
std::string ReadFile(std::string_view path);
// Writes text to a file, replacing it, after creating its directory; a new
// file gets perm before the umask (0666, as std::ofstream's). False if it
// can't.
bool WriteFile(std::string_view path, std::string_view text, unsigned perm = 0666);
// Appends text to a file, creating it (and its directory) if needed.
bool AppendFile(std::string_view path, std::string_view text);
// A file's lines, without their newlines (std::getline's).
std::vector<std::string> ReadLines(std::string_view path);

// Whether something is at path, following symbolic links (os.Stat), as
// std::filesystem::exists: a dangling link doesn't exist.
bool Exists(std::string_view path);
// Whether path is a directory or a regular file, following links.
bool IsDir(std::string_view path);
bool IsRegular(std::string_view path);
// Whether this process may execute path (access(2) with X_OK); on Windows,
// which has no execute permission, whether it is a regular file.
bool IsExecutable(const std::string& path);
// Skips a test whose workspace builds for Linux with g++, as the
// configuration linux-amd64-gcc or the builtin configuration host there: on
// Windows, which has no g++ (and under wine, which runs no Linux program),
// with that reason (docs/windows-port.md), and on macOS if PATH has no GCC of
// its own (docs/macos-port.md), where the workspace is for macOS
// (OfThisMachine, workspace.hpp). On Linux it does nothing.
#if defined(__APPLE__)
#define JOLT_SKIP_LINUX_WORKSPACE() \
    if (!::jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ but Apple's clang on PATH (docs/macos-port.md)"
#elif !defined(__linux__)
#define JOLT_SKIP_LINUX_WORKSPACE() \
    GTEST_SKIP() << "Linux only: the test's workspace builds for Linux with g++, which this machine doesn't have (docs/windows-port.md)"
#else
#define JOLT_SKIP_LINUX_WORKSPACE() (void)0
#endif

// Whether a file has an executable flag Jolt keeps: on Linux its owner
// execute bit; on Windows no file is executable (IDENT-001 rule 5), so a
// test expects the flag set only where FilesCanBeExecutable.
#if defined(_WIN32)
inline constexpr bool FilesCanBeExecutable = false;
#else
inline constexpr bool FilesCanBeExecutable = true;
#endif
// Whether path is a symbolic link (os.Lstat).
bool IsSymlink(std::string_view path);
// os.Readlink; "" if path isn't a link.
std::string Readlink(std::string_view path);
// os.Symlink: a link at link that points to target.
bool Symlink(std::string_view target, std::string_view link);
// filepath.EvalSymlinks of filepath.Abs, as std::filesystem::canonical:
// path absolute, with every link resolved; "" if it can't be.
std::string Canonical(std::string_view path);
// Whether something is at path, a directory or a regular file, without
// following a link there (os.Lstat), as std::filesystem's tests on
// symlink_status.
bool LstatExists(std::string_view path);
bool LstatIsDir(std::string_view path);
bool LstatIsRegular(std::string_view path);
// The mode's permission bits (fs.FileMode.Perm), following links; 0 if
// path can't be read.
unsigned Perm(std::string_view path);
// os.Chmod with permission bits.
bool Chmod(std::string_view path, unsigned perm);
// The modification time in nanoseconds since the Unix epoch, following
// links; 0 if path can't be read.
long long ModTime(std::string_view path);
// os.Chtimes: sets the modification time (nanoseconds since the Unix
// epoch), keeping the access time.
bool SetModTime(std::string_view path, long long ns);
// Copies a file, replacing to; to gets from's permission bits, as
// std::filesystem::copy_file.
bool CopyFile(std::string_view from, std::string_view to);

// The names in a directory, sorted (os.ReadDir); none if it can't be read.
std::vector<std::string> ReadDirNames(std::string_view dir);
// Everything below dir, in filepath.WalkDir's order (lexical, depth
// first), as paths relative to dir with "/" between elements; dir itself
// isn't among them. Links aren't followed.
std::vector<std::string> WalkTree(std::string_view dir);
// Gives the owner read, write and search permission on everything below
// dir (not following links), so that RemoveAll can remove a tree that a
// program made read-only, such as Go's module cache.
void MakeTreeWritable(std::string_view dir);
// Whether a directory has no entries; false if it can't be read.
bool IsEmptyDir(std::string_view dir);

}  // namespace jolt::testing
