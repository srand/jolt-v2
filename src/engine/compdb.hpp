// jolt compdb (IDE-002): the compilation database's text, where it is
// written, and the files it names below .jolt/compdb.
#pragma once

#include "cache/local.hpp"
#include "engine/execute.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace jolt::engine {

// The entries as clang's JSON Compilation Database: an array of objects
// with directory, file, arguments and output, in their order (IDE-002 rule
// 5); "[]" for none (rule 14). Ends with a newline.
std::string CompdbJson(const std::vector<CompdbEntry>& entries);

// The entry of a header source (CXX-012 rule 4) at the absolute path
// header, from the entry of the compile whose arguments it gets, of the
// language c or c++: the same directory and arguments, with header in
// place of the compile's source, without the output and dependency
// options (-o <file>, -MD, -MF <file>; msvc's /Fo<file>,
// /clang:-object-file-name=<file> and /showIncludes), and with the
// language as a header's: -x c++-header or c-header, or with msvc, whose
// compile names it with /TP or /TC already, that. No output, no
// placements beyond the compile's.
CompdbEntry CompdbHeaderEntry(const CompdbEntry& compile, const std::string& language, const std::string& header);

// Why the database can't be written to path (absolute), named as given:
// its directory doesn't exist, or it names a directory (IDE-002 rule 11);
// none if it can.
std::optional<std::string> CompdbOutputError(const std::string& given, const std::string& path);

// Writes text to path, replacing what is there all at once: a reader sees
// the old file or the new one, never part of one (IDE-002 rule 11).
std::optional<std::string> ReplaceFile(const std::string& path, std::string_view text);

// Places the placements below dir, .jolt/compdb, from the local cache as
// ENGINE-004 rule 15 places requested artifacts (a clone, a hard link or a
// copy), in a directory beside it that then replaces it, so that dir holds
// what the database names and nothing else (IDE-002 rules 6 and 12). The
// same placement given twice is placed once. dir is unchanged on an error.
// keep, an absolute path, is the database's file: when it lies below dir,
// it stays in place while dir's other files are replaced around it, so
// that it is never missing (IDE-002 rule 12).
std::optional<std::string> PlaceCompdb(cache::LocalCache& cache, const std::string& dir, const std::vector<CompdbPlacement>& placements,
                                       const std::string& keep = {});

}  // namespace jolt::engine
