// Reading what the tests check in a PE image's resources (CXX-017), in
// place of a resource dumper: the resource directory of an .exe or .dll,
// its VERSIONINFO's fixed values and strings. PE32 and PE32+.
#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace jolt::testing {

namespace pedetail {

inline std::uint32_t le(std::string_view b, std::size_t at, int n) {
    std::uint32_t v = 0;
    if (at + static_cast<std::size_t>(n) > b.size()) return 0;
    for (int k = n - 1; k >= 0; --k) v = v << 8 | static_cast<unsigned char>(b[at + static_cast<std::size_t>(k)]);
    return v;
}

// UTF-16LE code units at at, n of them, or up to a NUL if n is npos, as
// UTF-8.
inline std::string utf8(std::string_view b, std::size_t at, std::size_t n = std::string_view::npos, std::size_t* end = nullptr) {
    std::string out;
    std::size_t k = 0;
    for (; at + 2 * k + 1 < b.size() && k < n; ++k) {
        std::uint32_t c = le(b, at + 2 * k, 2);
        if (n == std::string_view::npos && c == 0) break;
        if (c >= 0xD800 && c < 0xDC00 && k + 1 < n) {
            std::uint32_t lo = le(b, at + 2 * (k + 1), 2);
            c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
            ++k;
        }
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xC0 | c >> 6);
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += static_cast<char>(0xE0 | c >> 12);
            out += static_cast<char>(0x80 | (c >> 6 & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | c >> 18);
            out += static_cast<char>(0x80 | (c >> 12 & 0x3F));
            out += static_cast<char>(0x80 | (c >> 6 & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    if (end) *end = at + 2 * (k + (n == std::string_view::npos ? 1 : 0));
    return out;
}

}  // namespace pedetail

// A resource of a PE image: its type, name and language, each an ID or a
// name (the name when it isn't empty), and its bytes.
struct PeResource {
    std::uint32_t type = 0, id = 0, language = 0;
    std::string type_name, name;
    std::string data;
};

// The resources of a PE image, in the directory's order; nothing if it
// isn't one or has none.
inline std::vector<PeResource> PeResources(std::string_view b) {
    using pedetail::le;
    std::vector<PeResource> out;
    if (b.size() < 0x40 || b.substr(0, 2) != "MZ") return out;
    const std::size_t pe = le(b, 0x3c, 4);
    if (b.substr(pe, 4) != std::string_view("PE\0\0", 4)) return out;
    const std::size_t sections = le(b, pe + 6, 2), optSize = le(b, pe + 20, 2), opt = pe + 24;
    const bool plus = le(b, opt, 2) == 0x20b;
    const std::size_t dirs = opt + (plus ? 112 : 96);
    const std::uint32_t rsrcRva = le(b, dirs + 2 * 8, 4);
    if (rsrcRva == 0) return out;
    struct Section {
        std::uint32_t va, vsize, raw, rawSize;
    };
    std::vector<Section> table;
    for (std::size_t k = 0; k < sections; ++k) {
        const std::size_t s = opt + optSize + 40 * k;
        table.push_back({le(b, s + 12, 4), le(b, s + 8, 4), le(b, s + 20, 4), le(b, s + 16, 4)});
    }
    auto offset = [&](std::uint32_t rva) -> std::optional<std::size_t> {
        for (const auto& s : table) {
            if (rva >= s.va && rva < s.va + std::max(s.vsize, s.rawSize)) return s.raw + (rva - s.va);
        }
        return std::nullopt;
    };
    auto base = offset(rsrcRva);
    if (!base) return out;
    // Each entry of a directory: its ID or name, and the offset of what it
    // points to, a subdirectory or a data entry, from the directory's base.
    auto entries = [&](std::size_t dir) {
        std::vector<std::tuple<std::uint32_t, std::string, std::uint32_t>> e;
        const std::size_t n = le(b, *base + dir + 12, 2) + le(b, *base + dir + 14, 2);
        for (std::size_t k = 0; k < n; ++k) {
            const std::size_t at = *base + dir + 16 + 8 * k;
            const std::uint32_t name = le(b, at, 4), to = le(b, at + 4, 4);
            std::string named;
            if (name & 0x80000000u) {
                const std::size_t s = *base + (name & 0x7fffffffu);
                named = pedetail::utf8(b, s + 2, le(b, s, 2));
            }
            e.emplace_back(name & 0x80000000u ? 0 : name, named, to);
        }
        return e;
    };
    for (const auto& [type, typeName, names] : entries(0)) {
        for (const auto& [id, name, langs] : entries(names & 0x7fffffffu)) {
            for (const auto& [lang, langName, data] : entries(langs & 0x7fffffffu)) {
                PeResource r;
                r.type = type;
                r.type_name = typeName;
                r.id = id;
                r.name = name;
                r.language = lang;
                const std::size_t d = *base + data;
                if (auto at = offset(le(b, d, 4))) r.data = std::string(b.substr(*at, le(b, d + 4, 4)));
                out.push_back(std::move(r));
            }
        }
    }
    return out;
}

// A VERSIONINFO resource's values (VS_VERSIONINFO).
struct VersionInfo {
    std::uint32_t file_ms = 0, file_ls = 0, product_ms = 0, product_ls = 0;
    std::uint32_t flags_mask = 0, flags = 0, os = 0, type = 0;
    // The strings of each string table, by its key ("040904B0").
    std::map<std::string, std::map<std::string, std::string>> strings;
    std::vector<std::uint16_t> translation;
};

inline std::optional<VersionInfo> ParseVersionInfo(std::string_view b) {
    using pedetail::le;
    VersionInfo v;
    auto align = [](std::size_t x) { return (x + 3) & ~std::size_t(3); };
    // A node: its length, value's length, type and key; its value, then its
    // children, each four-byte aligned.
    struct Node {
        std::size_t at, end, value, valueLength, children;
        std::uint32_t type;
        std::string key;
    };
    auto node = [&](std::size_t at) -> std::optional<Node> {
        if (at + 6 > b.size()) return std::nullopt;
        Node n;
        n.at = at;
        n.end = at + le(b, at, 2);
        n.valueLength = le(b, at + 2, 2);
        n.type = le(b, at + 4, 2);
        std::size_t keyEnd = 0;
        n.key = pedetail::utf8(b, at + 6, std::string_view::npos, &keyEnd);
        n.value = align(keyEnd);
        n.children = align(n.value + (n.type == 1 ? 2 * n.valueLength : n.valueLength));
        if (n.end > b.size() || n.end <= at) return std::nullopt;
        return n;
    };
    auto root = node(0);
    if (!root || root->key != "VS_VERSION_INFO" || root->valueLength < 52 || le(b, root->value, 4) != 0xFEEF04BDu) return std::nullopt;
    const std::size_t f = root->value;
    v.file_ms = le(b, f + 8, 4);
    v.file_ls = le(b, f + 12, 4);
    v.product_ms = le(b, f + 16, 4);
    v.product_ls = le(b, f + 20, 4);
    v.flags_mask = le(b, f + 24, 4);
    v.flags = le(b, f + 28, 4);
    v.os = le(b, f + 32, 4);
    v.type = le(b, f + 36, 4);
    for (std::size_t at = root->children; at < root->end;) {
        auto child = node(at);
        if (!child) break;
        if (child->key == "StringFileInfo") {
            for (std::size_t t = child->children; t < child->end;) {
                auto table = node(t);
                if (!table) break;
                for (std::size_t s = table->children; s < table->end;) {
                    auto str = node(s);
                    if (!str) break;
                    std::string value = pedetail::utf8(b, str->value, str->valueLength);
                    while (!value.empty() && value.back() == '\0') value.pop_back();
                    v.strings[table->key][str->key] = value;
                    s = align(str->end);
                }
                t = align(table->end);
            }
        }
        if (child->key == "VarFileInfo") {
            if (auto var = node(child->children)) {
                for (std::size_t k = 0; k + 1 < var->valueLength; k += 2) v.translation.push_back(static_cast<std::uint16_t>(le(b, var->value + k, 2)));
            }
        }
        at = align(child->end);
    }
    return v;
}

// The bytes of the images of an .ico file, in order.
inline std::vector<std::string> IconImages(std::string_view ico) {
    using pedetail::le;
    std::vector<std::string> out;
    const std::size_t n = le(ico, 4, 2);
    for (std::size_t k = 0; k < n; ++k) {
        const std::size_t e = 6 + 16 * k;
        out.emplace_back(ico.substr(le(ico, e + 12, 4), le(ico, e + 8, 4)));
    }
    return out;
}

}  // namespace jolt::testing
