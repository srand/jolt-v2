#include "cxx/embed.hpp"

#include <algorithm>
#include <iterator>
#include <format>
#include <map>

namespace jolt::cxx::embed {

using dsl::ValueType;

const std::vector<FieldDecl>& Fields() {
    static const std::vector<FieldDecl> fields = [] {
        auto field = [](std::string name, ValueType type, bool required) {
            FieldDecl d;
            d.name = std::move(name);
            d.type = std::move(type);
            d.required = required;
            return d;
        };
        const ValueType str = ValueType::Of(ValueType::Kind::string);
        return std::vector<FieldDecl>{
            field("files", ValueType::ListOf(ValueType::Of(ValueType::Kind::path)), true),
            field("prefix", str, false),
            field("header", str, false),
            field("ids", ValueType::ListOf(str), false),
        };
    }();
    return fields;
}

const std::vector<FieldDecl>& HeaderFields() {
    static const std::vector<FieldDecl> fields = [] {
        auto field = [](std::string name, ValueType type) {
            FieldDecl d;
            d.name = std::move(name);
            d.type = std::move(type);
            return d;
        };
        const ValueType str = ValueType::Of(ValueType::Kind::string);
        return std::vector<FieldDecl>{
            field("files", ValueType::ListOf(ValueType::Of(ValueType::Kind::path))),
            field("prefix", str),
            field("header", str),
            field("ids", ValueType::ListOf(str)),
        };
    }();
    return fields;
}

std::vector<std::string> HeaderOutputs(const std::string& header) {
    const std::string dir(HeaderDir);
    return {dir + "/" + header + ".h", dir + "/"};
}

namespace {

bool asciiAlnum(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }

// The major version: the digits it starts with, or -1.
int major(const std::string& version) {
    int n = -1;
    for (char c : version) {
        if (c < '0' || c > '9') break;
        n = (n < 0 ? 0 : n * 10) + (c - '0');
        if (n > 100000) break;
    }
    return n;
}

}  // namespace

std::string Identifier(const std::string& prefix, const std::string& path) {
    std::string id = prefix + path;
    for (char& c : id) {
        if (!asciiAlnum(c)) c = '_';
    }
    return id;
}

bool IsKeyword(std::string_view s) {
    static constexpr std::string_view keywords[] = {
        // C23
        "_Alignas", "_Alignof", "_Atomic", "_BitInt", "_Bool", "_Complex", "_Decimal128", "_Decimal32", "_Decimal64", "_Generic", "_Imaginary",
        "_Noreturn", "_Static_assert", "_Thread_local", "alignas", "alignof", "auto", "bool", "break", "case", "char", "const", "constexpr",
        "continue", "default", "do", "double", "else", "enum", "extern", "false", "float", "for", "goto", "if", "inline", "int", "long", "nullptr",
        "register", "restrict", "return", "short", "signed", "sizeof", "static", "static_assert", "struct", "switch", "thread_local", "true",
        "typedef", "typeof", "typeof_unqual", "union", "unsigned", "void", "volatile", "while",
        // C++26, and the alternative operator names
        "and", "and_eq", "asm", "bitand", "bitor", "catch", "char8_t", "char16_t", "char32_t", "class", "compl", "concept", "consteval",
        "constinit", "const_cast", "contract_assert", "co_await", "co_return", "co_yield", "decltype", "delete", "dynamic_cast", "explicit",
        "export", "friend", "mutable", "namespace", "new", "noexcept", "not", "not_eq", "operator", "or", "or_eq", "private", "protected",
        "public", "reinterpret_cast", "requires", "static_cast", "template", "this", "throw", "try", "typeid", "typename", "using", "virtual",
        "wchar_t", "xor", "xor_eq"};
    if (s.empty()) return false;
    return std::find(std::begin(keywords), std::end(keywords), s) != std::end(keywords);
}

std::optional<std::string> HeaderError(const std::string& header) {
    if (header.empty()) return std::string("is empty");
    if (header == "." || header == "..") return std::format("is \"{}\"", header);
    for (char c : header) {
        if (c == '/' || c == '\\') return std::string("names a directory");
        if (static_cast<unsigned char>(c) < 32 || c == 127) return std::string("holds a control character");
        // Not in a file name on Windows.
        if (c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            return std::format("holds \"{}\", which a file name can't hold on Windows", c);
        }
    }
    if (header.back() == '.' || header.back() == ' ') return std::string("ends with a dot or a space, which a file name can't on Windows");
    return std::nullopt;
}

bool UsesEmbed(const std::string& kind, const std::string& version) {
    const int m = major(version);
    if (kind == "gcc") return m >= 15;
    if (kind == "clang") return m >= 19;
    return false;
}

bool WritesCopies(const std::string& kind) { return kind != "msvc"; }

std::string CopyName(const std::string& header, const std::string& id) { return header + ".data/" + id + ".bin"; }

std::vector<std::string> Outputs(const std::string& header, const std::vector<std::string>& ids, bool copies) {
    const std::string dir(Dir);
    std::vector<std::string> out = {dir + "/" + header + ".c"};
    if (copies) {
        for (const auto& id : ids) out.push_back(dir + "/" + CopyName(header, id));
    }
    return out;
}

namespace {

std::string guard(const std::string& header) {
    std::string g = "JOLT_EMBED_";
    for (char c : header) g += asciiAlnum(c) ? static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c) : '_';
    return g + "_H";
}

}  // namespace

std::string HeaderText(const std::string& header, const std::vector<std::string>& ids) {
    const std::string g = guard(header);
    std::string out = std::format("/* Generated by Jolt's rule.cxx.embed. */\n#ifndef {0}\n#define {0}\n\n#include <stddef.h>\n\n", g);
    out += "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n";
    for (const auto& id : ids) out += std::format("extern const unsigned char {0}[];\nextern const size_t {0}_size;\n", id);
    out += "\n#ifdef __cplusplus\n}\n#endif\n\n#endif\n";
    return out;
}

std::string SourceText(const std::string& header, const std::vector<File>& files, bool embed) {
    std::string out = std::format("/* Generated by Jolt's rule.cxx.embed. */\n#include \"{}.h\"\n", header);
    // #embed before C23 is an extension, which -Wpedantic reports.
    if (embed) {
        out += "\n#if defined(__clang__)\n#pragma clang diagnostic ignored \"-Wc23-extensions\"\n#elif defined(__GNUC__)\n"
               "#pragma GCC diagnostic ignored \"-Wpedantic\"\n#endif\n";
    }
    static constexpr char hex[] = "0123456789abcdef";
    for (const auto& f : files) {
        out += std::format("\nconst unsigned char {}[] = {{\n", f.id);
        if (f.bytes.empty()) {
            out += "0\n";
        } else if (embed) {
            out += std::format("#embed \"{}\"\n", CopyName(header, f.id));
        } else {
            for (std::size_t k = 0; k < f.bytes.size(); ++k) {
                const auto b = static_cast<unsigned char>(f.bytes[k]);
                out += "0x";
                out += hex[b >> 4];
                out += hex[b & 15];
                out += k + 1 == f.bytes.size() ? "\n" : k % 16 == 15 ? ",\n" : ", ";
            }
        }
        out += std::format("}};\nconst size_t {}_size = {};\n", f.id, f.bytes.size());
    }
    return out;
}

std::optional<Clash> FindClash(const std::vector<std::string>& ids) {
    // Each name the files define, with the file that defines it.
    std::map<std::string, std::size_t> defined;
    std::optional<Clash> first;
    auto clash = [&](std::size_t a, std::size_t b, const std::string& id) {
        Clash c{std::min(a, b), std::max(a, b), id};
        if (!first || c.b < first->b || (c.b == first->b && c.a < first->a)) first = c;
    };
    for (std::size_t k = 0; k < ids.size(); ++k) {
        for (const std::string& name : {ids[k], ids[k] + "_size"}) {
            auto [it, fresh] = defined.emplace(name, k);
            if (!fresh && it->second != k) clash(it->second, k, name);
        }
    }
    return first;
}

std::optional<std::size_t> FindInvalid(const std::vector<std::string>& ids) {
    for (std::size_t k = 0; k < ids.size(); ++k) {
        if (ids[k].empty() || (ids[k][0] >= '0' && ids[k][0] <= '9') || IsKeyword(ids[k])) return k;
    }
    return std::nullopt;
}

}  // namespace jolt::cxx::embed
