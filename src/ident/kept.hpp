// What a toolchain's own program answers about it (go env, zig env,
// javac -version, ...), kept in a cache directory between runs (IDENT-003):
// for the toolchains whose discovery runs one program and takes a few
// strings from what it prints. A C/C++ toolchain's is CachedToolchainSpec's
// (ident/fingerprint.hpp).
#pragma once

#include "ident/fingerprint.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::ident {

// One kept answer: under this program, the kind, the toolchain's programs
// and the variables they read (rule 2); for a program outside the Nix store,
// or found on a PATH outside it, with the programs' DiscoveryFileStamps
// (rule 4), and for programs in it while they exist (rule 3).
class KeptAnswer {
public:
    // also names the variables the programs read besides those that
    // DiscoveryEnvironmentKey always holds. Nothing is kept if dir is empty
    // or this program's own file isn't known.
    KeptAnswer(const std::string& kind, std::vector<std::string> programs, const EnvOverlay& env, const std::string& dir,
               const std::function<bool(std::string_view)>& also);

    // The count strings kept, if they are there, intact and as they were.
    std::optional<std::vector<std::string>> Read(std::size_t count) const;
    void Write(const std::vector<std::string>& answer) const;

private:
    std::string encode(const std::vector<std::string>& answer) const;

    std::vector<std::string> programs_;
    std::string header_, key_, file_;  // file_ is empty if nothing is kept
    std::optional<std::string> stamps_;
};

// query's answer, or the one kept for it unless probe is set (rule 6). An
// answer is kept as the count strings of fields(answer), and used if
// parse(those strings) accepts them. ran, if given, is set to true when
// query runs. An error is never kept.
template <class T, class Query, class Fields, class Parse>
std::variant<T, std::string> KeptQuery(const KeptAnswer& kept, bool probe, bool* ran, Query query, std::size_t count, Fields fields, Parse parse) {
    using R = std::variant<T, std::string>;
    if (!probe) {
        if (auto answer = kept.Read(count)) {
            if (std::optional<T> t = parse(*answer)) return R(std::in_place_index<0>, std::move(*t));
        }
    }
    if (ran) *ran = true;
    R q = query();
    if (auto* t = std::get_if<0>(&q)) kept.Write(fields(*t));
    return q;
}

// The same for a program that answers with its version alone.
template <class Query>
std::variant<std::string, std::string> KeptVersion(const KeptAnswer& kept, bool probe, bool* ran, Query query) {
    return KeptQuery<std::string>(
        kept, probe, ran, query, 1, [](const std::string& v) { return std::vector{v}; },
        [](const std::vector<std::string>& f) { return f[0].empty() ? std::nullopt : std::optional(f[0]); });
}

}  // namespace jolt::ident
