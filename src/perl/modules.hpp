// A perl toolchain's modules (PERL-001): the file that pins CPAN
// distributions by their hashes, the perl.fetch job, which Jolt performs
// itself, and the perl.lib job, whose script the toolchain's interpreter
// runs in its sandbox to install the distributions' pure-Perl modules into
// one library directory.
#pragma once

#include "download/download.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::perl {

// One entry of a modules file: <path> --hash=sha256:<hex>.
struct Module {
    int line = 0;
    std::string path;     // below authors/id/: E/ET/ETHER/Try-Tiny-0.31.tar.gz
    std::string sha256;   // 64 lower-case hexadecimal characters
    std::string archive;  // the archive's name: Try-Tiny-0.31.tar.gz
    std::string dist;     // the distribution's name: Try-Tiny
};

// Why a modules file can't be used: its line and entry (PERL-001 rule 4).
struct ModulesError {
    int line = 0;
    std::string entry;
    std::string message;
};

// The entries of a modules file, or its first error: an entry without a
// sha256 hash or with a malformed one, a path that isn't of the form
// <letter>/<two letters>/<author>/<archive>.tar.gz, two entries of one
// distribution, or any other line. Comments starting with # and blank
// lines are allowed.
std::variant<std::vector<Module>, ModulesError> ParseModules(std::string_view text);

// The distribution name of an archive's name: Try-Tiny for
// Try-Tiny-0.31.tar.gz; the name without .tar.gz if it has no version.
std::string DistributionOf(const std::string& archive);

// The mirror of the client's CPAN_MIRROR (PERL-001 rule 5):
// https://cpan.metacpan.org when it is unset or empty, otherwise the value,
// without a trailing slash, which CheckMirror checks when the job runs.
inline constexpr const char* DefaultMirror = "https://cpan.metacpan.org";
std::string MirrorOf(const std::string& cpan_mirror);
// An error naming CPAN_MIRROR and its value unless mirror is an https URL.
std::optional<std::string> CheckMirror(const std::string& mirror);

// The placeholder of the toolchain's interpreter in a command: ${toolchain.perl}
// (PERL-001 rule 10).
inline constexpr const char* InterpreterPlaceholder = "toolchain.perl";
// The field of a job that uses the library directory of a toolchain with
// modules: that directory, an output of the perl.lib job, which jobs see
// at a fixed path and have on @INC through PERL5LIB (PERL-001 rule 8).
inline constexpr const char* LibField = "perl.lib";
// The field of a job whose interpreter a task provides (PERL-001 rule
// 12): the path of the interpreter, an output of the task's job.
inline constexpr const char* TaskInterpreterField = "perl.interpreter";
// The field of a job that uses a toolchain with modules: the modules
// file's content, which the toolchain's identity covers (rule 9).
inline constexpr const char* ModulesField = "perl.modules";

// The fields of the perl.fetch job: its modules file's workspace path,
// for errors, and its mirror; and the job file that holds the file's text.
inline constexpr const char* ModulesPathField = "modules";
inline constexpr const char* MirrorField = "mirror";
inline constexpr const char* ModulesFile = "jolt-perl-modules";

// Fetches each entry's archive from mirror into dir, at
// <mirror>/authors/id/<path>, and checks its sha256 against the entry's
// (PERL-001 rules 5 and 6). An error names the distribution and the
// reason: for a hash that differs, the expected and the actual one.
// fetched, if given, gets the URLs fetched.
std::optional<std::string> FetchArchives(const std::vector<Module>& modules, const std::string& mirror, const std::string& dir,
                                         const std::string& tmp, const download::Options& o, std::vector<std::string>* fetched = nullptr);

// The script the perl.lib job's interpreter runs, from ${tmp}, with the
// arguments: the directory of the archives, the library directory to
// fill, the modules file's workspace path, the file to write an error to,
// and the archives' names in the file's order (PERL-001 rule 7). It runs
// no code of the distributions, and writes the first error it finds to the
// error file, the job's error.
inline constexpr const char* LibScriptFile = "jolt-perl-lib.pl";
inline constexpr const char* LibErrorFile = "jolt-perl-lib.error";
std::string_view LibScript();

}  // namespace jolt::perl
