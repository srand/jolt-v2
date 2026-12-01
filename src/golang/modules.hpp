// The primitive go.modules (GO-003): Jolt itself fetches the modules a Go
// module's go.sum lists from the module proxy, checks each against its h1:
// hash in go.sum, and writes them as a module cache in the layout of
// GOMODCACHE, which go build and go test jobs read with GOPROXY=off
// (GO-001, GO-002). It executes no command and runs in no sandbox; no job
// gets network access.
#pragma once

#include "cxx/primitives.hpp"
#include "download/download.hpp"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::golang {

// Its fields, typed like params: module, the directory that holds go.mod
// and go.sum; and goproxy, the value of GOPROXY of the client's jolt
// process, which the client sets when it declares the job (GO-003 rule 2).
const std::vector<cxx::FieldDecl>& ModulesFields();

// A field's value that can't be used, and why.
struct FieldError {
    std::string field;
    std::string message;
};

// A go.modules job's fields, checked.
struct ModulesJob {
    std::string module;   // the workspace directory of go.mod, "" for the root
    std::string goproxy;  // the client's GOPROXY, "" if unset or empty
};

// The job the fields describe, or the field that can't be used. names gives
// the name messages call a field by, as for http (DOWNLOAD-001, DSL-008).
std::variant<ModulesJob, FieldError> CheckModules(const cxx::FieldValues& fields, const std::string& task,
                                                  const std::function<std::string(const std::string&)>& names = {});

// Its declared inputs, workspace paths: go.mod and go.sum of the module.
std::vector<std::string> ModulesInputs(const ModulesJob& j);

// Its outputs, relative to ${out}: the module cache, modcache/.
std::vector<std::string> ModulesOutputs();

// The default module proxy (GO-003).
inline constexpr const char* DefaultProxy = "https://proxy.golang.org";

// The module proxy a job fetches from, given the value of GOPROXY that
// the client set as its field (GO-003 rule 2): the default proxy when it
// is empty; otherwise the first entry of its list (entries are separated
// by "," or "|") that is an https:// URL, without a trailing "/". An error
// naming GOPROXY and its value when no entry is one.
std::variant<std::string, std::string> ProxyURL(const std::string& goproxy);

// What the fingerprint of a go.modules job covers besides the contents of
// go.mod and go.sum, its kind and outputs: the job's proxy URL (GO-003
// rule 5), or GOPROXY's value if it names none. One (name, value) per
// influence.
std::vector<std::vector<std::string>> ModulesInfluences(const ModulesJob& j);

// ---- go.sum and go.mod

// A line of go.sum: a module version's zip, or its go.mod when mod is set
// (the version is written <version>/go.mod).
struct SumLine {
    std::string path;
    std::string version;
    bool mod = false;
    std::string hash;  // as written, h1:<base64>
    int line = 0;
};

// The lines of a go.sum, or the number of the first line that isn't
// "<path> <version>[/go.mod] <hash>" and why.
struct ParseError {
    int line = 0;
    std::string message;
};
std::variant<std::vector<SumLine>, ParseError> ParseGoSum(std::string_view text);

// What of a go.mod the job needs.
struct GoMod {
    std::string module;  // its module path
    struct Require {
        std::string path, version;
        int line = 0;
    };
    std::vector<Require> requires_;
    struct Replace {
        std::string path, version;           // version empty: every version
        std::string new_path, new_version;   // new_version empty: a directory
        int line = 0;
        std::string text;                    // the directive as written, for errors
    };
    std::vector<Replace> replaces;
};

// The module, require and replace directives of a go.mod, alone or in
// blocks; other directives are skipped. An error names the line.
std::variant<GoMod, ParseError> ParseGoMod(std::string_view text);

// A module version to fetch: its .zip, or only its .mod.
struct Fetch {
    std::string path, version;
    bool zip = false;   // the .zip; otherwise the .mod
    std::string hash;   // the h1: hash go.sum lists for it
};

// The fetches a module needs: one for each line of go.sum, in go.sum's
// order. An error, naming go_mod or go_sum (workspace paths, for messages)
// and the directive: a module version that go.mod requires, after its
// replace directives, whose go.mod go.sum doesn't list; a replace directive
// naming a directory outside the module directory (GO-003).
std::variant<std::vector<Fetch>, std::string> Plan(const GoMod& mod, const std::vector<SumLine>& sum, const std::string& go_mod,
                                                   const std::string& go_sum);

// ---- hashes and the module cache

// A module path or version escaped for the module cache and the proxy
// protocol: each upper-case letter becomes "!" and the lower-case letter.
std::string Escape(std::string_view s);

// Go's dirhash Hash1 of files, given as (name, content) pairs: "h1:" and
// the base64 of the SHA-256 of the lines "<hex SHA-256 of content>  <name>\n",
// sorted by name. An error for a name holding a newline.
std::variant<std::string, std::string> Hash1(std::vector<std::pair<std::string, std::string>> files);

// The h1: hash of a module's go.mod, as go.sum's /go.mod lines list it.
std::string HashMod(std::string_view content);

// The h1: hash of a module zip, over the names and contents of its files,
// or why it can't be read.
std::variant<std::string, std::string> HashZip(const std::filesystem::path& zip);

// Unpacks a module zip of path@version into dir: every entry must lie
// below "<path>@<version>/", which is dropped, and none may leave dir. An
// error names the entry.
std::optional<std::string> UnpackZip(const std::filesystem::path& zip, const std::string& path, const std::string& version,
                                     const std::filesystem::path& dir);

// Fetches every module of fetches from proxy into the module cache
// modcache, checking each against its hash: <modcache>/cache/download/
// <escaped path>/@v/<escaped version>.mod for a .mod; for a .zip also the
// .zip, its .ziphash and the unpacked module in <escaped path>@<escaped
// version>/. tmp is for downloads. An error names the module, its version
// and the reason: both hashes for a mismatch, the status or error for a
// proxy that can't be reached or answers with an error (GO-003).
std::optional<std::string> FetchAll(const std::vector<Fetch>& fetches, const std::string& proxy, const std::filesystem::path& modcache,
                                    const std::filesystem::path& tmp, const download::Options& o);

}  // namespace jolt::golang
