// rule.cxx.embed (CXX-014): the primitive cxx.embed, which Jolt runs
// itself, writes <header>.h and <header>.c, which define a byte array and
// its size for each file it embeds, so that C and C++ code reads the files
// through the header. With gcc 15 or later and clang 19 or later the .c
// defines the bytes with #embed of a copy of the file beside it; with an
// older gcc or clang, and with msvc, with a literal byte array.
#pragma once

#include "cxx/primitives.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace jolt::cxx::embed {

// The directory of the job's output that holds <header>.h and <header>.c,
// and the copies of the files that #embed reads, below <header>.data/.
inline constexpr const char* Dir = "embed";

// Its fields: files, prefix and header, as the rule's params give them, and
// ids, the identifier of each file of files in their order, which Jolt sets
// when the task is evaluated.
const std::vector<FieldDecl>& Fields();

// The identifier of a file: prefix followed by its path (relative to the
// task's recipe directory, or to the artifact or output directory it is a
// file of), with every character other than an ASCII letter or digit
// replaced by _ (CXX-014 rule 4).
std::string Identifier(const std::string& prefix, const std::string& path);

// Whether s is a keyword of C (C23) or C++ (C++26), alternative operator
// names included.
bool IsKeyword(std::string_view s);

// Why header isn't a valid file name without directory, if it isn't.
std::optional<std::string> HeaderError(const std::string& header);

// Whether a toolchain of the kind (gcc, clang or msvc) and the version
// its driver reports reads the files with #embed: gcc 15 or later, clang
// 19 or later (CXX-014 rule 3).
bool UsesEmbed(const std::string& kind, const std::string& version);

// Whether the job writes copies of the files for #embed: with gcc and
// clang, whose version decides when the job runs whether the .c reads
// them; never with msvc.
bool WritesCopies(const std::string& kind);

// The outputs of the job, relative to ${out}: <Dir>/<header>.h,
// <Dir>/<header>.c, the directory <Dir>/, and with copies each file's copy
// <Dir>/<header>.data/<id>.bin.
std::vector<std::string> Outputs(const std::string& header, const std::vector<std::string>& ids, bool copies);

// The copy of the file with the identifier id, relative to the directory
// of the .c: <header>.data/<id>.bin.
std::string CopyName(const std::string& header, const std::string& id);

// The text of <header>.h: the declarations of <id> and <id>_size of each
// identifier, in their order, usable from C and C++.
std::string HeaderText(const std::string& header, const std::vector<std::string>& ids);

// A file to define in <header>.c.
struct File {
    std::string id;
    std::string bytes;  // its content
};

// The text of <header>.c: with embed, #embed of each file's copy; without,
// a literal byte array. An empty file is a one-byte array holding 0, with
// size 0.
std::string SourceText(const std::string& header, const std::vector<File>& files, bool embed);

// The identifiers of files that clash: the first pair of files whose <id>
// are equal, or one's <id>_size equals another's <id>, by index; and the
// first file whose <id> starts with a digit or is a keyword.
struct Clash {
    std::size_t a = 0, b = 0;  // a < b
    std::string id;           // the identifier both give
};
std::optional<Clash> FindClash(const std::vector<std::string>& ids);
std::optional<std::size_t> FindInvalid(const std::vector<std::string>& ids);

}  // namespace jolt::cxx::embed
