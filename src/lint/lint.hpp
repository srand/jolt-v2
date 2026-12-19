// The primitives of rule.lint (LINT-001): lint.run, which runs a linter or
// formatter over one batch of a task's files, and lint.report, which Jolt
// runs itself, merging the JUnit reports of the lint.run jobs into the
// task's report, as googletest.report does (CXX-008).
//
// A lint.run job runs in its sandbox through Jolt's lint helper: this
// executable, at HelperPath, which answers under that name (ProgramMain).
// It runs the program once for the batch, or once for each file, compares
// a formatter's output with the file, prints a unified diff of a file that
// isn't formatted, writes the files the lint artifact holds and the job's
// JUnit report, and exits with 1 when a file failed.
#pragma once

#include "cxx/primitives.hpp"
#include "dsl/rules.hpp"

#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::lint {

// lint.run or lint.report.
bool IsPrimitive(const std::string& kind);

// The fields of a kind of IsPrimitive.
const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);

// The text in args that the files a run checks replace (rule 3).
inline constexpr const char* FileText = "${file}";

// Where the helper is in a job's sandbox, and the placeholder of its path in
// a lint.run job's command.
inline constexpr const char* HelperPath = "/jolt/lint/bin/jolt-lint";
inline constexpr const char* HelperPlaceholder = "lint.helper";

// The suffix of a lint.run job's JUnit report, its last output, named after
// the name of its first file (rule 8).
inline constexpr const char* ReportSuffix = ".lint.xml";

// The name of a file in the lint artifact and in the reports (rule 7): its
// path relative to the root of its workspace, or, for a file that a job
// produced or a dependency's artifact holds, the producing task's name
// followed by the file's path in that output (gen/include/version.h).
std::string Name(const dsl::Value& file);

// The files split into batches of n consecutive files, in their order, the
// last one possibly smaller (rule 2).
std::vector<std::vector<dsl::Value>> Batches(const std::vector<dsl::Value>& files, std::size_t n);

// The label of a lint.run job in the build's output: the name of its first
// file, and for a batch of more than one file, " +" and the number of its
// other files: "a.sh +7" for 8 files (rule 2, ENGINE-006).
std::string Label(const dsl::DeclaredJob& job);

struct FieldError {
    std::string field;
    std::string message;
};

// The errors of rule 11 a lint.run job's fields can have, naming the task:
// files empty; batch less than 1; ${file} inside a longer element of args
// while a run checks more than one file; two files with the same name.
// names gives the name the messages call a field by.
std::optional<FieldError> Check(const cxx::FieldValues& fields, const std::string& task,
                                const std::function<std::string(const std::string&)>& names = {});

// The command of a job of the kind. A lint.run job's inputs are its files,
// the files of config and the files of config_names found in the
// directories of its files and their parents up to the root of the
// workspace (rule 4, through ctx.read_file); its outputs the files of the
// lint artifact, then its report.
std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// The name of the program a lint.run job runs, for its errors: a host
// program's name, or a tool's.
std::string ProgramName(const dsl::DeclaredJob& job);

// The error of a lint.run job that failed, naming the task instance and
// each failed file once, as its report names them (rule 5): with no report,
// its exit status and output.
std::string Failure(const std::string& instance, const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report,
                    const std::string& output);

// The names of the testcases of a JUnit report that have a failure.
std::vector<std::string> FailedFiles(const std::string& report);

// A unified diff of a file's content against its formatted content, as diff
// -u writes one without timestamps, with three lines of context, headed
// --- a/<path> and +++ b/<path>; empty when they are equal (rule 6).
std::string UnifiedDiff(const std::string& path, const std::string& before, const std::string& after);

// The builtin host programs of the presets (rule 13): clang-format,
// shellcheck, ruff, gofmt and rustfmt, without dirs, used when the
// workspace defines none of that name.
std::optional<dsl::HostDef> FallbackHost(const std::string& name);

// The helper's main, when this executable is started as jolt-lint; nothing
// otherwise.
std::optional<int> ProgramMain(int argc, char** argv);

}  // namespace jolt::lint
