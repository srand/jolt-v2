// The primitives of the documentation rules: mkdocs.build, which builds a
// MkDocs site strictly with the python toolchain's packages (rule.mkdocs,
// DOCS-001), and doxygen, which runs the host program doxygen on a
// Doxyfile and the task's declared inputs (rule.doxygen, DOCS-002).
//
// mkdocs.build runs MkDocs's build with the interpreter and environment of
// the configuration's python toolchain (PYTHON-001 rule 9), through
// MkdocsRunner, which runs it as python -m mkdocs build does, in the
// directory of the configuration file, with docs_dir set to the task's
// docs.
//
// doxygen runs doxygen on a configuration Jolt writes in the job's ${tmp}:
// the task's Doxyfile, included, followed by its overrides and then by the
// tags Jolt sets (DOCS-002 rule 3).
#pragma once

#include "cxx/primitives.hpp"
#include "dsl/rules.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::docs {

// mkdocs.build or doxygen.
bool IsPrimitive(const std::string& kind);

// Whether a job of the kind runs MkDocs with the python toolchain.
bool IsMkdocs(const std::string& kind);

const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);

// The command of a job of the kind (DOCS-001 rules 2 and 3, DOCS-002 rules
// 2 and 3); an error for fields it can't run with.
std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// The script in a mkdocs.build job's ${tmp} that runs MkDocs:
//   jolt-mkdocs.py <docs> build --strict --config-file <config> --site-dir <site>
inline constexpr const char* MkdocsRunnerFile = "jolt-mkdocs.py";
std::string_view MkdocsRunner();

// The configuration a doxygen job runs doxygen on, in its ${tmp}.
inline constexpr const char* DoxyfileName = "jolt.Doxyfile";

// The field Jolt adds to a doxygen job when the rule's use block grants
// the host program dot (DOCS-002 rule 3).
inline constexpr const char* DotField = "dot";

// The placeholder of the timestamp tag in a doxygen job's configuration,
// which the executor replaces with the tag that the doxygen it runs knows
// (TimestampTag).
inline constexpr const char* TimestampPlaceholder = "doxygen.timestamp";

// The tag that turns doxygen's timestamps off for the version that
// doxygen --version printed: TIMESTAMP for 1.9.8 and later, HTML_TIMESTAMP
// before (DOCS-002 rule 3).
std::string TimestampTag(const std::string& version_output);

// The tags rule.doxygen sets itself, which overrides can't set (DOCS-002
// rules 3 and 4): HAVE_DOT only when dot isn't granted.
bool SetsTag(const std::string& tag, bool dot);

// An error of a doxygen job's fields found when the task is evaluated
// (DOCS-002 rule 4): the field, the key of overrides it is about, if any,
// and the message.
struct FieldError {
    std::string field;
    std::string message;
    std::string key = {};
};

// The errors of rule 4: a key of overrides that rule.doxygen sets, or that
// isn't an upper-case Doxyfile tag name. names gives a field's name as the
// task writes it.
std::optional<FieldError> CheckDoxygen(const cxx::FieldValues& fields, const std::string& task,
                                       const std::function<std::string(const std::string&)>& names = {});

// The warnings in doxygen's output: its lines with "warning:", or with
// "error:", as doxygen reports them with WARN_AS_ERROR.
std::size_t DoxygenWarnings(const std::string& output);

// Why a mkdocs.build or doxygen job whose program exited with exit_code
// failed: for MkDocs, its warnings and errors as it printed them; for
// doxygen with warnings_as_errors, the number of warnings, otherwise its
// output (DOCS-001 rule 4, DOCS-002 rule 5).
std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::string& output);

// The file of doxygen's XML output that records its configuration, with
// absolute paths.
inline constexpr std::string_view DoxyfileXml = "xml/Doxyfile.xml";

// text with the workspace's root on this machine written as /jolt/ws, the
// workspace's fixed path (CXX-001 rule 2).
std::string WithFixedWorkspace(std::string text, const std::string& root);

// Whether the artifact art of a job of the kind is placed in .jolt/out
// without the job's directory of the same name: the html artifact of
// mkdocs.build and doxygen jobs, and doxygen's xml, so that
// .jolt/out/<config>/<task>/html/ holds index.html (DOCS-001 rule 6,
// DOCS-002 rule 7).
bool RootedArtifact(const std::string& kind, const std::string& art);

// rel, a path in the job's output, without the directory art/: "html/"
// for "html/" itself, and "html/index.html" for "html/html/index.html".
std::string RootedPath(const std::string& art, const std::string& rel);

// doxygen and dot when the workspace doesn't define them: builtin host
// programs, doxygen without dirs and dot with "../lib", where its plugins
// are, which a workspace may define (DOCS-002 rule 9).
std::optional<dsl::HostDef> FallbackHost(const std::string& name);

}  // namespace jolt::docs
