// The test program as a command for the tests' own sandboxes and jobs:
// "<tests> __jolt-test <command> <args>...", with each command written in
// C++, so that the tests need no shell or utilities of the machine that
// runs them (jolt.verify).
//
//   copy <from> <to>               copies a file
//   exists <path>                  prints "visible" or "missing"
//   write [--append] [--sleep <s>] <path> <text>
//                                  writes text and a newline, as a shell's > or >> would
//   read <path>                    prints a file
//   exit <out> <err> <code>        prints out to stdout, err to stderr, and exits with code
//   env [<file>]                   prints the environment; creates file, empty, if given
//   getenv <name> <file>           writes a variable's value, or "unset", to file
//   open <path> <file> [<text>]    opens path for reading and writing, writing text and a
//                                  newline to it if given; writes "opened" or
//                                  "error: <why>" to file
//   ids                            prints the user and group ids
//   procs                          prints the number of processes /proc shows
//   nproc                          prints the number of CPUs it may run on
//   devices                        writes /dev/null and /dev/zero, reads 16 bytes of /dev/urandom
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
//   sleep <seconds>                sleeps
//   print-sleep <text> <seconds>   prints text, then sleeps
//   ignore-term <seconds>          sleeps, ignoring SIGTERM
//   on-term <seconds>              sleeps; on SIGTERM prints "terminating" and exits with 0
//   spawn-sleep <seconds>          starts "sleep <seconds>" in the background, prints "started"
//   untar <tarball> <dir>          unpacks a tarball into dir, with go++'s archive/tar
//   tls-exit <n>                   returns while n fibers open and free TLS connections
//                                  to a server of its own (DIST-004)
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
//
// nix-instantiate <file> prints /nix/store/<hash>-fake-shell.drv, the hash of
// the lines; nix-shell accepts only --pure <file> --run 'env -0' and prints
// the variables NUL-separated, with those --pure keeps (HOME, USER, TERM,
// ..., IN_NIX_SHELL=pure, SHLVL=1). Each appends its name to <file>.calls.
#pragma once

#include "sandbox/sandbox.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace jolt::testing {

inline constexpr const char* helperArg = "__jolt-test";

// The test program's main calls this first, and returns its exit code if it
// gives one.
std::optional<int> HelperMain(int argc, char** argv);

// The test program, as the file it is.
std::filesystem::path HelperProgram();

// A command line that runs the helper command.
std::vector<std::string> Helper(std::vector<std::string> command);

// What a sandbox needs to run the helper: the test program, its dynamic
// loader and shared libraries, and the loader's cache (SANDBOX-001).
std::vector<sandbox::Mount> HelperMounts();

// A program on this process's PATH, as found there.
std::optional<std::filesystem::path> OnPath(const std::string& name);

// Whether the machine's Nix store can only be read: the Nix daemon can't
// be reached and the store's database isn't writable, as in a sandboxed
// job such as jolt.verify's (host.nix-store). nix-store then works only on
// a read-only local store (NIX_REMOTE=local?read-only=true), and nothing
// can be realised or rooted in it.
bool NixStoreReadOnly();

// Puts the test program on PATH as "jolttest", for recipes that declare
// host jolttest (DSL-015), and returns the directory it is in.
std::filesystem::path HelperOnPath();

// Creates dir with the test program in it as nix-instantiate and nix-shell
// (see above), and returns it.
std::filesystem::path FakeNixPrograms(const std::filesystem::path& dir);

// This process's environment with dir first on its PATH: the environment
// of a client that finds the fake Nix programs there (DIST-005).
std::vector<std::pair<std::string, std::string>> EnvironmentWithPath(const std::filesystem::path& dir);

// The programs <file>.calls names, in order, one per call (see above).
std::vector<std::string> FakeNixCalls(const std::filesystem::path& file);

}  // namespace jolt::testing
