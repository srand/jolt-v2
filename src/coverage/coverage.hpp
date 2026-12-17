// Code coverage (COVERAGE-001): Jolt's own coverage data, which the test
// jobs of a coverage configuration write and the coverage.report jobs
// merge, the converters from what the toolchains' tools report into it,
// and the HTML report.
//
// The data hold, for each measured source file by its path relative to the
// root of the build's workspace, every executable line with its hit count,
// every function with its name, first line and call count, and the branches
// the tool reports, each with its line, its index among the line's branches
// and whether it was taken (rule 7). They are Jolt's own format, read only
// by Jolt's coverage jobs (Encode, Decode): not a stable interface.
//
// Converters, one per tool, each taking the tool's output and the workspace
// root as the job saw it (/jolt/ws, CXX-001 rule 2), keep only the files
// under that root: FromGcovJson (gcc's gcov), FromLcov (llvm-cov export
// -format=lcov, clang's, and a rust toolchain's llvm-tools', COVERAGE-001
// rule 6) and FromGoCoverProfile (go test -coverprofile, rule 5).
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::coverage {

// The file of a coverage artifact's data/ that holds its merged data
// (rule 9).
inline constexpr const char* DataFile = "coverage.data";

// The coverage of one source file.
struct FileData {
    std::map<std::int64_t, std::int64_t> lines;  // line -> hit count
    // (first line, name) -> call count; a function is the same function by
    // its file, name and first line (rule 8).
    std::map<std::pair<std::int64_t, std::string>, std::int64_t> functions;
    // (line, index among the line's branches) -> taken.
    std::map<std::pair<std::int64_t, std::int64_t>, bool> branches;
    bool operator==(const FileData&) const = default;
};

struct Data {
    std::map<std::string, FileData> files;  // by path relative to the build's workspace root
    bool operator==(const Data&) const = default;
};

// The data as Jolt writes them: deterministic, the same data give the same
// bytes.
std::string Encode(const Data& d);
// The data Encode wrote, or why they can't be read.
std::variant<Data, std::string> Decode(std::string_view text);

// Merges from into into: hit and call counts summed, a branch taken if
// either took it (rule 8). Independent of order.
void Merge(Data& into, const Data& from);

// ---- Converters (rule 7)

// The JSON documents, one per line, that gcov -b --json-format --stdout
// prints for the data files of a run; root is the workspace root as the
// job's compiles saw it, prefix the directory, relative to the build's
// workspace root, of the workspace whose compiles wrote the data ("" for
// the root's, DSL-022). Branches that exist only for exception handling
// (throw) aren't kept.
std::variant<Data, std::string> FromGcovJson(std::string_view json_lines, const std::string& root, const std::string& prefix = {});

// What llvm-cov export -format=lcov prints: SF, FN, FNDA, DA and BRDA
// records. Function names are demangled: C++'s, and Rust's (DemangleRust).
std::variant<Data, std::string> FromLcov(std::string_view lcov, const std::string& root, const std::string& prefix = {});

// A Rust symbol demangled as rustc-demangle shows it without hashes:
// _RNvNtCs1234_6parser5tests6double (v0) and
// _ZN6parser5tests6double17h0123456789abcdefE (legacy) both as
// parser::tests::double. A symbol that isn't Rust's is returned as it is.
std::string DemangleRust(const std::string& symbol);

// A Go cover profile (go test -coverprofile, mode count or atomic) with
// only the blocks of the module's own files: those whose import path lies
// in the module module_path (rule 5), except the files of skip, by their
// paths relative to the module's directory (generated sources, which go
// reads through -overlay, rule 7).
std::string GoProfileOfModule(std::string_view profile, const std::string& module_path, const std::set<std::string>& skip = {});

// A Go cover profile of the module's files (GoProfileOfModule) and what go
// tool cover -func printed for it, the functions with their first lines:
// dir is the module's directory relative to the build's workspace root (""
// for the root). A line's hit count is the largest of the blocks that hold
// a statement on it, the same block listed again (by another package's
// test binary) counting with the sum of its counts; a function's call count
// is that of its body's first block. No branches (rule 7).
std::variant<Data, std::string> FromGoCoverProfile(std::string_view profile, std::string_view funcs, const std::string& module_path, const std::string& dir);

// A path of the tool's output as a workspace path: relative to root once
// cwd makes it absolute and it is cleaned, and below root; nothing for a
// file elsewhere (the toolchain's, the system's, the output directory's).
std::optional<std::string> WorkspacePath(const std::string& file, const std::string& cwd, const std::string& root);

// ---- The report (rules 11 to 14)

// The files a report lists, by their paths relative to the root of the
// workspace that holds the task writing it (dir, relative to the build's
// workspace root, "" for the root): those of data under dir, except those
// under an included workspace's directory (included, relative to the
// build's root) and those whose path relative to dir matches a pattern of
// exclude, in glob's syntax (DSL-003).
Data Listed(const Data& d, const std::string& dir, const std::vector<std::string>& included, const std::vector<std::string>& exclude);

// covered of total as a percentage truncated to one decimal: "75.0",
// "99.9" for 99.96 %.
std::string Percent(std::int64_t covered, std::int64_t total);

// The totals of a file or of all files: covered and total lines,
// functions and branches.
struct Totals {
    std::int64_t lines = 0, lines_hit = 0, functions = 0, functions_hit = 0, branches = 0, branches_taken = 0;
};
Totals TotalsOf(const FileData& f);

// The pages of the report of listed (Listed's result): index.html, then
// files/<path>.html for each file, as paths relative to html/. source gives
// a file's text by its listed path, nothing if it can't be read. The same
// data and sources give the same bytes: no time, machine or user, and
// nothing loaded from the network.
std::vector<std::pair<std::string, std::string>> Report(const Data& listed, const std::function<std::optional<std::string>(const std::string&)>& source);

}  // namespace jolt::coverage
