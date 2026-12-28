#include "dsl/config_file.hpp"

#include "files/paths.hpp"
#include "util/errors.hpp"

#include <gopp/os.hpp>

#include <format>

namespace jolt::dsl {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

void ConfigFile::fail(Pos pos, std::string msg) const { throw Fail{Error{f_.path, pos, std::move(msg)}}; }

const Stmt* ConfigFile::findBlock(std::string_view keyword) const {
    const Stmt* found = nullptr;
    for (const auto& s : f_.stmts) {
        if (s.kind != Stmt::Kind::block || s.keyword != keyword || s.label) fail(s.pos, std::format("the file holds one {} {{ ... }} block", keyword));
        if (found) fail(s.pos, std::format("there is more than one {} block; the first is on line {}", keyword, found->pos.line));
        found = &s;
    }
    return found;
}

const Stmt& ConfigFile::block(std::string_view keyword) const {
    const Stmt* found = findBlock(keyword);
    if (!found) fail(Pos{1, 1}, std::format("the file has no {} {{ ... }} block", keyword));
    return *found;
}

bool ConfigFile::isSetting(const Stmt& s) { return s.kind == Stmt::Kind::assign && s.target.size() == 1 && s.op == "="; }

const std::string& ConfigFile::setting(const Stmt& s, std::string_view keyword, std::string_view settings) const {
    if (!isSetting(s)) fail(s.pos, std::format("the {} block holds only settings: {}", keyword, settings));
    return s.target[0];
}

void ConfigFile::unknown(const Stmt& s, std::string_view keyword, std::string_view settings) const {
    fail(s.pos, std::format("unknown setting \"{}\"; the {} block holds {}", s.target[0], keyword, settings));
}

Value ConfigFile::eval(const Expr& e, const std::optional<ValueType>& t) const {
    auto r = Evaluate(e, Scope(), ctx_, t);
    if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
    return std::get<Value>(r);
}

std::string ConfigFile::string(const Stmt& s) const {
    Value v = eval(*s.value, ValueType::Of(ValueType::Kind::string));
    if (!v.IsPlainString()) fail(s.value->pos, std::format("{} can't contain placeholders", s.target[0]));
    std::string out = v.Plain();
    if (out.empty()) fail(s.value->pos, std::format("{} can't be empty", s.target[0]));
    return out;
}

std::string ConfigFile::path(const Stmt& s) const {
    std::string p = string(s);
    return filepath::IsAbs(p) ? p : filepath::Join(dir_, p).str();
}

std::uint64_t ConfigFile::size(const Stmt& s) const {
    Value v = eval(*s.value, ValueType::Of(ValueType::Kind::size));
    if (v.i <= 0) fail(s.value->pos, std::format("{} must be more than 0 B", s.target[0]));
    return static_cast<std::uint64_t>(v.i);
}

std::chrono::seconds ConfigFile::duration(const Stmt& s) const {
    Value v = eval(*s.value, ValueType::Of(ValueType::Kind::duration));
    if (v.i <= 0) fail(s.value->pos, std::format("{} must be more than 0 s", s.target[0]));
    return std::chrono::seconds(v.i);
}

std::variant<ParseResult, std::string> ParseConfigFile(const std::string& file, std::string_view what, std::string& dir) {
    auto unreadable = [&](const gopp::error& err) { return std::format("can't read {}{}: {}", what, file, util::ErrnoText(err)); };
    auto [data, rerr] = gopp::os::ReadFile(file);
    if (rerr) return unreadable(rerr);
    auto parsed = Parse(SourceFile{file, std::string(gopp::asStringView(data)), FileKind::workspace});
    if (parsed.error) return parsed.error->String();
    auto [abs, aerr] = filepath::Abs(file);
    if (aerr) return unreadable(aerr);
    dir = filepath::Dir(abs).str();
    return parsed;
}

}  // namespace jolt::dsl
