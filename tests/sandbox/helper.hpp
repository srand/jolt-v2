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
//   env                            prints the environment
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
//   sleep <seconds>                sleeps
//   print-sleep <text> <seconds>   prints text, then sleeps
//   ignore-term <seconds>          sleeps, ignoring SIGTERM
//   on-term <seconds>              sleeps; on SIGTERM prints "terminating" and exits with 0
//   spawn-sleep <seconds>          starts "sleep <seconds>" in the background, prints "started"
//   untar <tarball> <dir>          unpacks a tarball into dir, with go++'s archive/tar
//
// Run through a link called nix-store, it prints "error: fake nix-store
// failure" and a second line to stderr and exits with 3 (DIST-005).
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

// Puts the test program on PATH as "jolttest", for recipes that declare
// host jolttest (DSL-015), and returns the directory it is in.
std::filesystem::path HelperOnPath();

}  // namespace jolt::testing
