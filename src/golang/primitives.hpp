// The primitives of the Go rules rule.go.executable and rule.go.test
// (GO-001, GO-002): go.build, go.test, go.list and go.report; go.modules
// is in modules.hpp (GO-003).
//
// go.build, go.test and go.list run the configuration's go toolchain in
// the job's sandbox through Jolt's Go helper: this executable, at
// HelperPath, which answers under that name (ProgramMain). The helper sets
// go's environment from its options (GOOS, GOARCH, cgo's CC and flags, the
// module cache), runs go, and writes what Jolt reads back: a go.build
// job's and a go.test job's depfile (IDENT-002), a go.test job's JUnit XML
// report, and a go.list job's listing of the packages with tests and their
// files, from which Jolt creates one go.test job per package (ADR-0004).
#pragma once

#include "cmake/native.hpp"
#include "cxx/primitives.hpp"
#include "dsl/rules.hpp"

#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::golang {

// go.build, go.test, go.list, go.report, go.modules, go.stdcache or
// go.depcache.
bool IsPrimitive(const std::string& kind);

// Whether a job of the kind runs go: go.build, go.test, go.list,
// go.stdcache and go.depcache.
bool RunsGo(const std::string& kind);

// ---- the Go build caches (GO-001 rule 9)
//
// A go.stdcache job runs go build std with a go.build, go.test or go.list
// job's toolchain, GOOS, GOARCH, tags, cgo, race and -trimpath, and go
// test's vet of the packages of std another module can import, and
// publishes its GOCACHE, gocache/. A go.depcache job starts from a copy of
// that cache, runs go build for the packages of each module the go.modules
// job fetched, and go test's vet of them, and publishes the entries it
// added, gocache/. The go job's
// GOCACHE starts as the union of both. Jolt declares them (the session),
// one go.stdcache job per configuration and settings, one go.depcache job
// per module and settings.

// The settings of a go.build, go.test or go.list job that its caches are
// built with, as a key: two jobs with the same key share them. nullopt
// for a job of another kind.
std::optional<std::string> CacheKey(const dsl::DeclaredJob& job);

// What a go.build, go.test or go.list job's caches are named by in the
// build's status: its tags and race, as " race tags=a,b", "" for neither.
std::string CacheLabel(const dsl::DeclaredJob& job);

// The go.stdcache job, of id, for a go.build, go.test or go.list job. It
// asks for cpus CPUs, the machine's (ENGINE-005 caps them by -j and the
// machine's limit), and go build -p gets those it was given, ${cpus}.
dsl::DeclaredJob StdCacheJob(const std::string& id, const dsl::DeclaredJob& job, std::int64_t cpus = 1);

// The go.depcache job, of id, for a go.build, go.test or go.list job,
// which starts from the go.stdcache job std's cache; nullopt for a job
// without a module cache or go.sum.
std::optional<dsl::DeclaredJob> DepCacheJob(const std::string& id, const dsl::DeclaredJob& job, const std::string& std);

// The workspace path of a go job's go.sum, "" if it has none.
std::string GoSumOf(const dsl::DeclaredJob& job);

// Whether a go.sum lists a module whose .zip the go.modules job fetches:
// a module the go.depcache job builds (GO-001 rule 9, GO-003).
bool HasDependencyModules(const std::string& go_sum);

// Makes a go.build, go.test or go.list job start from the caches of the
// go.stdcache job std and, unless empty, the go.depcache job dep: inputs
// that its fingerprint covers, and --cache= options of its helper.
void WithCaches(dsl::DeclaredJob& job, const std::string& std, const std::string& dep);

// Whether a job runs go with cgo: its field cgo, or race, which needs cgo
// (GO-001 rule 7, GO-002 rule 3).
bool UsesCgo(const dsl::DeclaredJob& job);

// The fields of a kind of IsPrimitive but go.modules.
const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);

struct CheckError {
    std::string field;
    std::string message;
};

// A job's fields checked where the task sets them (GO-002): count at least
// 1, and a timeout that is a positive Go duration.
// names gives the name messages call a field by, as go.count.
std::optional<CheckError> Check(const std::string& kind, const cxx::FieldValues& fields,
                                const std::function<std::string(const std::string&)>& names = {});

// Whether Go's race detector supports a configuration's os and arch (as
// DSL-013 names them): linux/amd64, linux/arm64, macos/amd64, macos/arm64
// and windows/amd64, as of Go 1.24 (GO-001 rule 7).
bool RaceSupported(const std::string& os, const std::string& arch);

// Whether text is a positive Go duration, as time.ParseDuration reads it:
// "10m", "1h30m", "1.5s", "300ms".
bool PositiveGoDuration(const std::string& text);

// The command of a job of the kind (not go.modules): for go.build, its
// program's name, the name of the directory of module/package, unless the
// field name sets one (GO-001).
std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// Where the helper is in a job's sandbox, and the placeholders of the go
// executable and of the helper in its command.
inline constexpr const char* HelperPath = "/jolt/go/bin/jolt-go";
inline constexpr const char* GoPlaceholder = "go";
inline constexpr const char* HelperPlaceholder = "go.helper";

// The go.test jobs a go.list job creates from its listing: one per listed
// package, which tests that package with the listed files as its declared
// inputs (GO-002). Their ids follow the list job's.
std::variant<std::vector<cmake::native::CreatedJob>, std::string> CreatedJobs(const dsl::DeclaredJob& list, const std::string& listing);

// Why a go.test job whose go test exited with exit_code failed: the
// packages and failed tests its report names (GO-002).
std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report);

// Why a test tool (go test, cargo test) that exited with exit_code failed,
// from the JUnit report it wrote: "<tool> failed: " and each suite with its
// failed test cases ("<suite> failed" for a suite whose own case failed),
// as GO-002 and RUST-002 name them.
std::string TestFailure(const std::string& tool, int exit_code, const std::optional<std::string>& report);

// The helper's main, when this executable is started as jolt-go; nothing
// otherwise.
std::optional<int> ProgramMain(int argc, char** argv);

// ---- the helper's parts, for tests

// The files a package of go list -json lists that the depfile names, as
// absolute paths: its GoFiles, CgoFiles, CFiles, HFiles, SFiles, SysoFiles,
// EmbedFiles, IgnoredGoFiles and IgnoredOtherFiles, and with tests its
// TestGoFiles, XTestGoFiles, TestEmbedFiles and XTestEmbedFiles, each
// relative to its Dir (GO-001 rule 2, GO-002 rule 3).
struct ListedPackage {
    std::string import_path;
    std::string dir;
    std::vector<std::string> files;  // absolute
    bool has_tests = false;          // TestGoFiles or XTestGoFiles
};

// The packages of go list -json's output, a sequence of JSON objects; an
// error says why it can't be read.
std::variant<std::vector<ListedPackage>, std::string> ParseGoList(const std::string& text, bool tests);

// A depfile naming files, in the Makefile format of gcc -MD.
std::string Depfile(const std::string& target, const std::vector<std::string>& files);

// A package that go list -f '{{.ImportPath}} {{.Name}}' printed.
struct ListedName {
    std::string import_path;
    std::string name;
    bool operator==(const ListedName&) const = default;
};

// The packages of that output, one per line; lines without both are left out.
std::vector<ListedName> ParseListedNames(const std::string& text);

// Whether a package of another module can import the package (GO-001 rule
// 9): not a command (package main), and no element of its import path is
// internal or vendor; std's vendored packages are below vendor/.
bool Importable(const std::string& import_path, const std::string& name);

// The source of a Go package named name that does nothing but import each
// of imports for its side effects (_), in their order: the package whose
// go test runs go test's vet of them, which the go.stdcache and
// go.depcache jobs keep (GO-001 rule 9).
std::string VetImports(const std::string& name, const std::vector<std::string>& imports);

}  // namespace jolt::golang
