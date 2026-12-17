// The primitives of rule.autotools (AUTOTOOLS-001): autotools.configure,
// which copies a project's srcdir into a work directory at a fixed path,
// runs autoreconf -fi there if it has no configure, and then ./configure,
// and whose artifact is the configured tree; and autotools.build, which
// places that tree at the same path and runs make and make install. Both
// are jobs of the native modes' kind (src/cmake/native.hpp): their work
// directory is cmake::native::BuildDir, the same on every machine, and they
// see their dependencies at cmake::native::DepsDir.
#pragma once

#include "cxx/primitives.hpp"
#include "dsl/rules.hpp"

#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::autotools {

bool IsPrimitive(const std::string& kind);  // autotools.configure or autotools.build
const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);
std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// An error unless the configuration names a gcc or clang toolchain,
// naming the task, the configuration and its toolchain (AUTOTOOLS-001
// rule 19).
std::optional<std::string> CheckToolchain(const cxx::Context& ctx);

// The placeholder of the target triple the configuration's C/C++ driver
// reports (the Target line of gcc -v or clang -v), which --host names when
// the configure job cross-compiles (AUTOTOOLS-001 rule 6).
inline constexpr const char* TargetPlaceholder = "toolchain.target";

// The utilities that configure scripts and makefiles run, which both jobs
// use without a use host line: fallback host programs of rule.autotools,
// not builtin ones (AUTOTOOLS-001 rule 14).
const std::vector<std::string>& Utilities();

// autoreconf and the programs it runs, builtin host programs that the
// configure job uses only when it runs autoreconf (AUTOTOOLS-001 rule 14).
const std::vector<std::string>& AutoreconfPrograms();

// The Perl programs among them that the configure job runs with the
// configuration's perl toolchain (PERL-001 rule 10, AUTOTOOLS-001 rule
// 14), each with the variable that tells autoreconf and the others where
// it is (none for autoreconf itself). A configure script that autoconf 2.69
// installs as a shell script is run by perl through its #! line.
const std::vector<std::pair<std::string, std::string>>& PerlPrograms();
// The job file, in ${tmp}, of the executable wrapper that runs one of
// them with the perl toolchain's interpreter.
std::string WrapperFile(const std::string& program);
// ${toolchain.perl} (perl::InterpreterPlaceholder).
inline constexpr const char* PerlPlaceholder = "toolchain.perl";

// Jolt's fallback definition of a utility of rule.autotools, without dirs,
// for a workspace that doesn't define it (AUTOTOOLS-001 rule 14); nothing
// for any other name.
std::optional<dsl::HostDef> FallbackHost(const std::string& name);

// The job file, written into the job's temp directory, that lists the
// files of the dependencies' headers and archive artifacts the jobs read
// where their sandbox shows them: listing them stages them at those paths,
// below cmake::native::DepsDir, for both jobs alike (AUTOTOOLS-001 rule 12).
inline constexpr const char* DepsFile = "jolt-autotools-deps";

// The file at the top of the build job's ${out}, stored in its artifact,
// that lists the files the job added to the shared artifact's files when
// it finished: the one field of an export a job completes rather than the
// evaluation (AUTOTOOLS-001 rule 9, an exception to DSL-009 rule 3). Each
// line is "<file>\t<added>": <file> a library lib<name>.so of the shared
// artifact's files, <added> the file its DT_SONAME names, both at the top
// of ${out}. Wherever the artifact's files are placed or staged (the
// requested artifacts in .jolt/out, the files of a tool, the dependencies
// staged by name), each added file goes beside the file it is listed with,
// so that a task's export shared block can't name it or remove it apart
// from its library. The build job stores the list only when it adds a
// file: the artifact, as its fingerprint, doesn't depend on the name.
inline constexpr const char* AddedFile = "jolt-autotools.added";
// The list's text, from (file, added) pairs.
std::string EncodeAdded(const std::vector<std::pair<std::string, std::string>>& added);
// The files the list's text adds with file, in order.
std::vector<std::string> AddedWith(const std::string& text, const std::string& file);

// The modification time every file of the work directory gets when a job
// places it (AUTOTOOLS-001 rules 4 and 7), so that make remakes none of
// configure, Makefile.in or a Makefile from its sources.
std::int64_t FixedTime();

// Copies the files rels, relative to from, into to, each with its
// permissions and the owner's write permission; an error naming the file
// that can't be copied.
std::optional<std::string> CopyFiles(const std::string& from, const std::vector<std::string>& rels, const std::string& to);

// Copies the tree below from into to: its directories, its files, with
// their permissions and the owner's write permission, and its symbolic
// links as links.
std::optional<std::string> CopyTree(const std::string& from, const std::string& to);

// Gives dir and every directory and file below it, but not symbolic links,
// the modification time FixedTime() and the owner's write permission.
std::optional<std::string> Settle(const std::string& dir);

// The last n lines of text, or all of it if it has fewer (AUTOTOOLS-001
// rule 18).
std::string LastLines(const std::string& text, std::size_t n);

// Whether path is one of the programs that every configure script autoconf
// generates tries by absolute path for config.log's description of the
// machine, each as "(<path> ...) 2>/dev/null || echo unknown":
// /usr/bin/uname, /bin/uname, /bin/arch, /usr/bin/arch,
// /usr/convex/getsysinfo, /usr/bin/oslevel, /bin/universe,
// /usr/bin/hostinfo and /bin/machine. The jobs of rule.autotools don't see
// them (uname is found on PATH, AUTOTOOLS-001 rule 14), so the attempt
// fails and configure writes "unknown", the same on every machine; it
// isn't reported as a violation of the sandbox (an open question of
// AUTOTOOLS-001).
bool IsPlatformProbe(const std::string& path);

}  // namespace jolt::autotools
