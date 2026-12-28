// The configuration files of jolt's programs: client.conf, machine.conf and
// those of the worker, the scheduler and the shared cache. Each is written
// in the recipe language; what they have in common is read here, and each
// one's settings by its own loader, derived from ConfigFile.
#pragma once

#include "dsl/eval.hpp"
#include "dsl/parser.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace jolt::dsl {

class ConfigFile {
public:
    // An error in the file, at a line of it.
    struct Fail {
        Error err;
    };

    // dir is the file's directory, which its relative paths are relative to.
    ConfigFile(const File& f, std::string dir) : f_(f), dir_(std::move(dir)), ctx_{f.path, {}, nullptr} {}

protected:
    const File& f_;
    std::string dir_;
    EvalContext ctx_;

    [[noreturn]] void fail(Pos pos, std::string msg) const;

    // The file's one block, <keyword> { ... }: anything else is an error;
    // nullptr if there is none.
    const Stmt* findBlock(std::string_view keyword) const;
    // The same; a file without it is an error.
    const Stmt& block(std::string_view keyword) const;
    // Whether s is <name> = <value>.
    static bool isSetting(const Stmt& s);
    // The setting s of the block sets; settings says which it holds.
    const std::string& setting(const Stmt& s, std::string_view keyword, std::string_view settings) const;
    [[noreturn]] void unknown(const Stmt& s, std::string_view keyword, std::string_view settings) const;

    Value eval(const Expr& e, const std::optional<ValueType>& t = std::nullopt) const;
    std::string string(const Stmt& s) const;               // not empty
    std::string path(const Stmt& s) const;                 // absolute
    std::uint64_t size(const Stmt& s) const;               // more than 0 B
    std::chrono::seconds duration(const Stmt& s) const;    // more than 0 s
};

// The parsed file, and dir, its directory; or why it can't be read, naming it
// as what ("the machine file ") and its path, or doesn't parse.
std::variant<ParseResult, std::string> ParseConfigFile(const std::string& file, std::string_view what, std::string& dir);

// What Loader, derived from ConfigFile, reads the file as in its Load(), or
// the error.
template <class Loader, class T = decltype(std::declval<Loader&>().Load())>
std::variant<T, std::string> LoadConfigFile(const std::string& file, std::string_view what = "the configuration file ") {
    std::string dir;
    auto parsed = ParseConfigFile(file, what, dir);
    if (auto* e = std::get_if<std::string>(&parsed)) return std::variant<T, std::string>(std::in_place_index<1>, *e);
    try {
        return Loader(*std::get<ParseResult>(parsed).file, dir).Load();
    } catch (const ConfigFile::Fail& f) {
        return std::variant<T, std::string>(std::in_place_index<1>, f.err.String());
    }
}

}  // namespace jolt::dsl
