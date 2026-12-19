// The layout of a named artifact whose export block places files with the
// placement operators "<dir>" / <source> and <source> as "<dest>"
// (DSL-037): the entries of its artifact.layout job, which Jolt performs.
#pragma once

#include "dsl/value.hpp"

#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dsl {

// The job kind that lays out such an artifact (DSL-037 rule 5).
inline constexpr const char* LayoutKind = "artifact.layout";

// Whether v, or a path in it, has a place given by a placement operator.
bool Placed(const Value& v);

// A file or directory a job produces, and its place in the artifact: under
// a directory with a strip, as a destination, or at its own path (default).
struct LayoutEntry {
    enum class Kind { default_, under, as };
    Value source;  // a path that a job produces, without a place
    Kind kind = Kind::default_;
    std::string dest;  // under: the directory ("." is the root); as: the destination
    int strip = 0;     // under: -1 for "all"
    // source's text is a pattern with * or ** (DSL-037 rule 3): the files
    // of its job's output that match it, found by the layout job.
    bool pattern = false;
    bool operator==(const LayoutEntry&) const = default;
};

// The directory of a pattern entry's job output that holds the files its
// pattern may match: its parts before the first with * or ?, ending with
// "/" (lib/ for lib/*.dll).
std::string PatternDir(const LayoutEntry& e);

// The entry of a path of an artifact's field.
LayoutEntry EntryOf(const Value& path);

// The entries as the job's field "entries", and back.
Value EntriesValue(const std::vector<LayoutEntry>& entries);
std::variant<std::vector<LayoutEntry>, std::string> EntriesOf(const std::map<std::string, Value>& fields);

// Where the file at path in its job's output (path is the file's own path
// there, below the entry's source if that is a directory) is placed in the
// artifact, or an error naming the file and the strip when its path has no
// more parts than the strip (DSL-037 rule 2).
std::variant<std::string, std::string> PlaceOf(const LayoutEntry& e, const std::string& path);

// The place of the entry's source itself, as dependents' fields name it
// (DSL-037 rule 6): a file's place, or the directory that holds the files
// a directory places, ending with "/" ("" for the artifact's root).
std::string SourcePlace(const LayoutEntry& e);

// The place of the entry's source if it is a file whose place evaluation
// knows (not a directory, and its path long enough for its strip).
std::optional<std::string> KnownFilePlace(const LayoutEntry& e);

// The source as written in errors: its path in its job's output.
std::string SourceText(const LayoutEntry& e);

}  // namespace jolt::dsl
