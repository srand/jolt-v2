// The primitives tree and archive (FILES-001, FILES-002): Jolt lays out a
// directory from workspace files, dependencies' artifacts and earlier
// results (rule.tree), and packs a directory into a deterministic tar,
// tar.gz, tar.zst or zip archive (rule.archive), with go++ (ADR-0003),
// without a host program, a command or a sandbox.
//
// This file holds what both need apart from the cache and the executor:
// their fields and checks, the layout of a tree and its conflicts, and the
// listing and packing of a directory.
#pragma once

#include "cxx/primitives.hpp"
#include "dsl/layout.hpp"

#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::files {

// ---- fields

// The fields of tree: files (map<string, path>).
const std::vector<cxx::FieldDecl>& TreeFields();
// The fields of archive: dir (a directory path), format and name.
const std::vector<cxx::FieldDecl>& ArchiveFields();

// The formats rule.archive writes, as its param format lists them.
const std::vector<std::string>& Formats();

// A field's value that can't be used, and why; key is the destination of
// the entry of tree's files it is about, if any.
struct FieldError {
    std::string field;
    std::string message;
    std::string key = {};
};

// An entry of tree's files: where in the tree, and what is placed there:
// a workspace path, or a path of a job's output (producer set).
struct TreeEntry {
    std::string dest;
    dsl::Value source;
};

// A tree job's fields, checked: its entries sorted by destination; or,
// when files is a layout (DSL-039 rule 5), its elements, each source with
// its place, in the order written, as the artifact.layout job's entries
// (DSL-037).
struct TreeJob {
    std::vector<TreeEntry> entries;
    std::optional<std::vector<dsl::LayoutEntry>> layout;
};

// What the tree job reads: each entry's source, or each element's (a
// pattern's output directory, DSL-037 rule 3).
std::vector<dsl::Value> TreeSources(const TreeJob& j);

// Why key isn't a destination of the tree, or nothing: a relative path
// with / as separator, of one or more parts, none of them empty, . or ..,
// without a leading or trailing / and without \, or exactly "." (FILES-001
// rule 2). Whether "." names a directory source is checked where the
// source's kind is known.
std::optional<std::string> BadDestination(const std::string& key);

// The job the fields describe, or the first field that can't be used: a
// destination that isn't one, or a source that isn't a path. names gives
// the name messages call a field by, as tree.files (DSL-008).
std::variant<TreeJob, FieldError> CheckTree(const cxx::FieldValues& fields, const std::string& task,
                                            const std::function<std::string(const std::string&)>& names = {});

// Its outputs, relative to ${out}: tree/.
std::vector<std::string> TreeOutputs();

// An archive job's fields, checked.
struct ArchiveJob {
    dsl::Value dir;      // a workspace directory or a directory of a job's output
    std::string format;  // tar, tar.gz, tar.zst or zip
    std::string name;    // the file name without its extension
};

// Why name can't name an archive, or nothing: empty, . or .., or with / or \.
std::optional<std::string> BadArchiveName(const std::string& name);

// The job the fields describe, or the first field that can't be used. An
// empty name is the task's name (the param's default); a task that sets
// it empty is refused where it sets it.
std::variant<ArchiveJob, FieldError> CheckArchive(const cxx::FieldValues& fields, const std::string& task,
                                                  const std::function<std::string(const std::string&)>& names = {});

// Its outputs, relative to ${out}: <name>.<format>.
std::vector<std::string> ArchiveOutputs(const ArchiveJob& j);

// ---- the entries of a tree or an archive

// A file, symbolic link or directory, by its path relative to the tree's
// (or the packed directory's) root, with / as separator.
struct Item {
    enum class Kind { file, link, dir };
    std::string path;
    Kind kind = Kind::file;
    bool executable = false;  // a file's executable flag (IDENT-001 rule 5)
    std::string target;       // a link's target string, never followed
    std::string key;          // the entry of the tree that places it
    std::string from;         // where its content is read on this machine, for a file
};

// Two entries of a tree that place a file or link at the same path, or one
// a file or link where the other places a directory (FILES-001 rule 5).
struct Conflict {
    std::string path;
    std::string first, second;  // their keys, in the order the items come
};

// The first conflict among the items, in their order; directories that
// hold an item are placed by its entry too, and two directories at the
// same path merge.
std::optional<Conflict> FindConflict(const std::vector<Item>& items);

// "the path "<path>" of the tree is placed by both "<first>" and
// "<second>"", for errors.
std::string ConflictMessage(const Conflict& c);

// The first link of the items that breaks the target rule of CACHE-004
// rule 3 within the tree (absolute, leading outside it, or naming nothing
// in it), as "the symbolic link "<path>" has the target "<target>",
// which ..."; nothing if every link keeps it.
std::optional<std::string> BadLink(const std::vector<Item>& items);

// The files and symbolic links below dir on this machine, links never
// followed, by their paths relative to it, sorted; with emptyDirs also its
// empty directories (a job's output, CACHE-005); and every directory that
// holds one of them, as Item::Kind::dir. The output directory .jolt is
// skipped when skipJolt (a workspace directory, DSL-003). Each file's
// from is its path on this machine. An error if dir can't be read.
std::variant<std::vector<Item>, std::string> ListDirectory(const std::string& dir, bool emptyDirs, bool skipJolt);

// The items in the order an archive holds them: by path in UTF-8 byte
// order, a directory's path ending with /, so that each directory precedes
// everything below it (FILES-002 rule 3).
void SortForArchive(std::vector<Item>& items);

// Writes the items, sorted as SortForArchive sorts them, as an archive of
// format to the file to (FILES-002 rules 2 to 4): fixed metadata, a tar in
// the ustar format with a PAX header only for what ustar can't hold,
// gzip and zstd at fixed levels, a zip with deflated files and stored
// directories and links, without extra fields. An error names what failed.
std::optional<std::string> WriteArchive(std::vector<Item> items, const std::string& format, const std::string& to);

}  // namespace jolt::files
