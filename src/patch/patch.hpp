// The primitive patch (PATCH-001): Jolt copies a directory into the job's
// tree/ and applies a list of unified diffs to that copy, without a host
// program. It executes no command and runs in no sandbox.
//
// A patch file is a unified diff, as diff -u and git diff write it, of one
// or more files, with git's headers for a new file, a deleted file, a
// rename and a change of the executable flag. Hunks match exactly, at
// their stated line or else at the nearest line where they do (an
// offset); there is no fuzz. Every file name is checked before anything is
// written: it never leads outside the tree.
#pragma once

#include "cxx/primitives.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::patch {

// Its fields, typed like params.
const std::vector<cxx::FieldDecl>& Fields();

// A field's value that can't be used, and why.
struct FieldError {
    std::string field;
    std::string message;
};

// A patch job's fields, checked.
struct Job {
    dsl::Value dir;                    // a workspace directory or a directory of another job's output
    std::vector<dsl::Value> patches;   // in the order they apply
    std::int64_t strip = 1;
};

// The job the fields describe, or the first field that can't be used:
// patches empty, or a negative strip. names gives the name messages call a
// field by, as for http (DOWNLOAD-001, DSL-008).
std::variant<Job, FieldError> Check(const cxx::FieldValues& fields, const std::string& task,
                                    const std::function<std::string(const std::string&)>& names = {});

// Its outputs, relative to ${out}: tree/.
std::vector<std::string> Outputs();

// ---- unified diffs

// A line of a hunk: ' ' context, '-' removed or '+' added, its text without
// the line ending (a CR before it stays: lines match byte for byte), and
// whether a newline ends it ("\ No newline at end of file" says it doesn't).
struct Line {
    char op = ' ';
    std::string text;
    bool eol = true;
};

struct Hunk {
    std::int64_t old_start = 0, old_count = 1;
    std::int64_t new_start = 0, new_count = 1;
    std::size_t line = 0;  // the line of its @@ header in the patch file
    std::vector<Line> lines;
};

// The changes of one file.
struct FilePatch {
    std::size_t line = 0;  // the first line of its header in the patch file
    bool git = false;      // a git diff section, which starts with diff --git
    // The names as the patch gives them, before strip; empty for /dev/null.
    std::string old_name, new_name;
    // The names come from git's rename from and rename to lines, which have
    // no a/ and b/ prefix: strip drops one part fewer from them.
    bool unprefixed = false;
    bool created = false, deleted = false, renamed = false;
    std::optional<bool> executable;  // the mode it ends with, if a header gives one
    std::vector<Hunk> hunks;
};

// Where a patch file isn't a unified diff, and why.
struct ParseError {
    std::size_t line = 0;
    std::string message;
};

// The files a patch file changes, in order, or where it isn't a unified
// diff: a git binary patch, a context diff, a hunk whose lines don't add up,
// or no file at all. Lines before and between files (a commit message) are
// skipped.
std::variant<std::vector<FilePatch>, ParseError> Parse(std::string_view text);

// The name a patch gives a file, with strip leading parts dropped as
// patch -p drops them (adjacent slashes count as one), checked: an error
// if it is absolute, has a .. part, or has no part left.
std::variant<std::string, std::string> StripName(const std::string& name, std::int64_t strip);

// A hunk that applied at another line than it states.
struct Offset {
    std::size_t hunk = 0;     // its index in the file's hunks
    std::int64_t offset = 0;  // lines later (positive) or earlier (negative)
};

// A hunk that matches nowhere: its index.
struct NoMatch {
    std::size_t hunk = 0;
};

// The hunks applied in order to content, each where its context and
// removed lines match exactly, at its stated line (moved by the lines the
// hunks before it added or removed) or else at the nearest line after the
// previous hunk where they do; offsets records each that moved.
std::variant<std::string, NoMatch> ApplyHunks(std::string_view content, const std::vector<Hunk>& hunks, std::vector<Offset>* offsets = nullptr);

// What applying a patch file printed: one note per hunk that applied at an
// offset.
struct Applied {
    std::vector<std::string> notes;
};

// Applies the files of a patch file in order to the directory tree. name
// is the patch file's name in messages. An error names the patch file, the
// line and the file: a file name that leads outside the tree (absolute, a
// .. part, or through a symbolic link that leads out), a change to a file
// that doesn't exist, a new file or a rename onto a file that exists, a
// hunk that matches nowhere. Nothing is ever written outside tree.
std::variant<Applied, std::string> Apply(const std::vector<FilePatch>& files, const std::string& name, std::int64_t strip,
                                         const std::filesystem::path& tree);

}  // namespace jolt::patch
