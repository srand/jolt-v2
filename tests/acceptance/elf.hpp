// Reading what the tests check in ELF files and ar archives, in place of
// readelf: the strings of the dynamic section and the debug sections'
// contents. 64-bit little-endian ELF only, as the toolchains of the tests
// produce.
#pragma once

#include <gopp/bytes.hpp>
#include <gopp/compress/zlib.hpp>
#include <gopp/io.hpp>

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace jolt::testing {

namespace elfdetail {

inline std::uint64_t le(std::string_view b, std::size_t at, int n) {
    std::uint64_t v = 0;
    if (at + n > b.size()) return 0;
    for (int k = n - 1; k >= 0; --k) v = v << 8 | static_cast<unsigned char>(b[at + k]);
    return v;
}

struct Section {
    std::string name;
    std::uint32_t type = 0;
    std::uint64_t flags = 0, offset = 0, size = 0;
    std::uint32_t link = 0;
};

inline std::vector<Section> sections(std::string_view f) {
    std::vector<Section> out;
    if (f.size() < 64 || f.substr(0, 4) != "\x7f" "ELF" || f[4] != 2 || f[5] != 1) return out;
    std::uint64_t shoff = le(f, 0x28, 8), shentsize = le(f, 0x3a, 2), shnum = le(f, 0x3c, 2), shstrndx = le(f, 0x3e, 2);
    for (std::uint64_t k = 0; k < shnum; ++k) {
        std::size_t h = shoff + k * shentsize;
        Section s;
        s.name = std::to_string(le(f, h, 4));  // resolved below
        s.type = static_cast<std::uint32_t>(le(f, h + 4, 4));
        s.flags = le(f, h + 8, 8);
        s.offset = le(f, h + 24, 8);
        s.size = le(f, h + 32, 8);
        s.link = static_cast<std::uint32_t>(le(f, h + 40, 4));
        out.push_back(s);
    }
    if (shstrndx < out.size()) {
        const auto& names = out[shstrndx];
        for (auto& s : out) {
            std::size_t at = names.offset + std::stoull(s.name);
            s.name = at < f.size() ? std::string(f.data() + at, strnlen(f.data() + at, f.size() - at)) : std::string();
        }
    }
    return out;
}

}  // namespace elfdetail

// The ELF files an ar archive holds, or the file itself if it isn't one.
inline std::vector<std::string_view> ElfFiles(std::string_view f) {
    if (!f.starts_with("!<arch>\n")) return {f};
    std::vector<std::string_view> out;
    for (std::size_t at = 8; at + 60 <= f.size();) {
        std::size_t size = std::stoull(std::string(f.substr(at + 48, 10)));
        std::string_view member = f.substr(at + 60, size);
        if (member.starts_with("\x7f" "ELF")) out.push_back(member);
        at += 60 + size + (size % 2);
    }
    return out;
}

// The strings of the dynamic section's entries with this tag, as
// DT_SONAME (14) or DT_RUNPATH (29).
inline std::vector<std::string> DynamicStrings(std::string_view f, std::uint64_t tag) {
    std::vector<std::string> out;
    auto secs = elfdetail::sections(f);
    for (const auto& s : secs) {
        if (s.type != 6 || s.link >= secs.size()) continue;  // SHT_DYNAMIC
        const auto& str = secs[s.link];
        for (std::uint64_t at = s.offset; at + 16 <= s.offset + s.size; at += 16) {
            if (elfdetail::le(f, at, 8) != tag) continue;
            std::size_t p = str.offset + elfdetail::le(f, at + 8, 8);
            if (p < f.size()) out.emplace_back(f.data() + p, strnlen(f.data() + p, f.size() - p));
        }
    }
    return out;
}

// The Mach-O files (arm64 and x86-64) an ar archive of Apple's holds, whose
// members' long names come before their contents, or the file itself.
inline std::vector<std::string_view> MachOFiles(std::string_view f) {
    std::vector<std::string_view> out;
    auto add = [&](std::string_view m) {
        if (m.starts_with("\xcf\xfa\xed\xfe")) out.push_back(m);
    };
    if (!f.starts_with("!<arch>\n")) add(f);
    else for (std::size_t at = 8; at + 60 <= f.size();) {
        const std::size_t size = std::stoull(std::string(f.substr(at + 48, 10)));
        const std::size_t name = f.substr(at, 3) == "#1/" ? std::stoull(std::string(f.substr(at + 3, 13))) : 0;
        if (name <= size) add(f.substr(std::min(at + 60 + name, f.size()), size - name));
        at += 60 + size + (size % 2);
    }
    return out;
}

// The strings of a Mach-O file's load commands of a kind, as LC_ID_DYLIB
// (0xd), its install name, or LC_RPATH (0x8000001c).
inline std::vector<std::string> MachOStrings(std::string_view f, std::uint64_t kind) {
    std::vector<std::string> out;
    if (MachOFiles(f).empty()) return out;
    for (std::uint64_t at = 32, n = elfdetail::le(f, 16, 4); n && at + 12 <= f.size(); --n) {
        const std::uint64_t p = at + elfdetail::le(f, at + 8, 4);
        if (elfdetail::le(f, at, 4) == kind && p < f.size()) out.emplace_back(f.data() + p, strnlen(f.data() + p, f.size() - p));
        at += elfdetail::le(f, at + 4, 4);
    }
    return out;
}

// The UUID of a Mach-O file, 16 bytes; "" if it has none.
inline std::string MachOUuid(std::string_view f) {
    for (std::uint64_t at = 32, n = elfdetail::le(f, 16, 4); n && at + 24 <= f.size(); --n, at += elfdetail::le(f, at + 4, 4)) {
        if (elfdetail::le(f, at, 4) == 0x1b) return std::string(f.substr(at + 8, 16));  // LC_UUID
    }
    return "";
}

// Whether a Mach-O file's symbol table has debugging symbols (stabs), as the
// paths of the objects with its debug information. The symbol N_OPT that
// Apple's strip leaves, radr://5614542, is none of them.
inline bool HasDebugSymbols(std::string_view f) {
    for (std::uint64_t at = 32, n = elfdetail::le(f, 16, 4); n && at + 24 <= f.size(); --n, at += elfdetail::le(f, at + 4, 4)) {
        if (elfdetail::le(f, at, 4) != 2) continue;  // LC_SYMTAB
        const std::uint64_t symbols = elfdetail::le(f, at + 8, 4), count = elfdetail::le(f, at + 12, 4);
        for (std::uint64_t k = 0; k < count && symbols + (k + 1) * 16 <= f.size(); ++k) {
            const std::uint64_t type = elfdetail::le(f, symbols + k * 16 + 4, 1);
            if ((type & 0xe0) != 0 && type != 0x3c) return true;  // N_STAB, N_OPT
        }
    }
    return false;
}

// The contents of the .debug* sections of the ELF files in f, or of the
// __debug* ones of the Mach-O files, one after
// another, decompressed where the toolchain compressed them with zlib (as
// Nix's GCC does).
inline std::string DebugSections(std::string_view f) {
    std::string out;
    for (auto file : MachOFiles(f)) {
        for (std::uint64_t at = 32, n = elfdetail::le(file, 16, 4); n && at + 72 <= file.size(); --n) {
            if (elfdetail::le(file, at, 4) == 0x19) {  // LC_SEGMENT_64
                for (std::uint64_t k = 0, s = at + 72; k < elfdetail::le(file, at + 64, 4) && s + 80 <= file.size(); ++k, s += 80) {
                    const std::uint64_t size = elfdetail::le(file, s + 40, 8), offset = elfdetail::le(file, s + 48, 4);
                    if (file.substr(s, 7) == "__debug" && offset + size <= file.size()) out += file.substr(offset, size);
                }
            }
            at += elfdetail::le(file, at + 4, 4);
        }
    }
    for (auto file : ElfFiles(f)) {
        for (const auto& s : elfdetail::sections(file)) {
            if (!s.name.starts_with(".debug") || s.offset + s.size > file.size()) continue;
            std::string_view data = file.substr(s.offset, s.size);
            if (!(s.flags & 0x800)) {  // SHF_COMPRESSED
                out += data;
                continue;
            }
            // An Elf64_Chdr: ch_type, ch_reserved, ch_size, ch_addralign.
            if (data.size() < 24 || elfdetail::le(data, 0, 4) != 1) continue;  // ELFCOMPRESS_ZLIB
            auto [zr, err] = gopp::zlib::NewReader(gopp::bytes::NewReader(gopp::toBytes(data.substr(24))));
            if (err) continue;
            auto [plain, rerr] = gopp::io::ReadAll(*zr);
            if (!rerr) out += gopp::asStringView(plain);
        }
    }
    return out;
}

// The names of the sections of an ELF file (CXX-015).
inline std::vector<std::string> SectionNames(std::string_view f) {
    std::vector<std::string> out;
    for (const auto& s : elfdetail::sections(f)) out.push_back(s.name);
    return out;
}

// Whether an ELF file has a section of this name with contents
// (SHT_NOBITS, 8, has none: --only-keep-debug leaves the other sections
// so).
inline bool HasSection(std::string_view f, std::string_view name) {
    for (const auto& s : elfdetail::sections(f)) {
        if (s.name == name && s.type != 8 && s.size > 0) return true;
    }
    return false;
}

// The file name a .gnu_debuglink section names; empty if there is none.
inline std::string DebugLink(std::string_view f) {
    for (const auto& s : elfdetail::sections(f)) {
        if (s.name != ".gnu_debuglink" || s.offset + s.size > f.size()) continue;
        std::string_view d = f.substr(s.offset, s.size);
        return std::string(d.data(), strnlen(d.data(), d.size()));
    }
    return {};
}

// How the section of this name is compressed: 0 not, else its Elf64_Chdr's
// ch_type (1 zlib, 2 zstd); -1 if there is no such section.
inline int SectionCompression(std::string_view f, std::string_view name) {
    for (const auto& s : elfdetail::sections(f)) {
        if (s.name != name) continue;
        if (!(s.flags & 0x800)) return 0;  // SHF_COMPRESSED
        return static_cast<int>(elfdetail::le(f, s.offset, 4));
    }
    return -1;
}

}  // namespace jolt::testing
