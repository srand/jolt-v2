// Jolt's helper that splits a program's debug information (CXX-015): see
// splitdebug.hpp.
#include "cxx/splitdebug.hpp"
#include "files/paths.hpp"

#include "ident/run.hpp"

#include <gopp/fmt.hpp>
#include <gopp/os.hpp>
#include <gopp/syscall.hpp>

#include <cstdint>
#include <format>
#include <vector>

namespace jolt::cxx {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

// An unsigned integer of n bytes at at, in the file's byte order; 0 past
// its end.
std::uint64_t word(std::string_view b, std::size_t at, int n, bool big) {
    if (at > b.size() || static_cast<std::size_t>(n) > b.size() - at) return 0;
    std::uint64_t v = 0;
    for (int k = 0; k < n; ++k) {
        const auto byte = static_cast<unsigned char>(b[at + (big ? k : n - 1 - k)]);
        v = v << 8 | byte;
    }
    return v;
}

// The build ID in the notes of size bytes at offset: the description of
// the first note NT_GNU_BUILD_ID (3) of owner "GNU".
std::optional<std::string> buildIdIn(std::string_view f, std::uint64_t offset, std::uint64_t size, bool big) {
    if (offset > f.size() || size > f.size() - offset) return std::nullopt;
    auto align4 = [](std::uint64_t n) { return (n + 3) & ~std::uint64_t(3); };
    for (std::uint64_t at = offset; at + 12 <= offset + size;) {
        const std::uint64_t namesz = word(f, at, 4, big), descsz = word(f, at + 4, 4, big), type = word(f, at + 8, 4, big);
        const std::uint64_t name = at + 12, desc = name + align4(namesz);
        if (desc + descsz > offset + size) return std::nullopt;
        if (type == 3 && namesz == 4 && f.substr(name, 4) == std::string_view("GNU\0", 4) && descsz > 0) {
            std::string hex;
            for (std::uint64_t k = 0; k < descsz; ++k) hex += std::format("{:02x}", static_cast<unsigned char>(f[desc + k]));
            return hex;
        }
        at = desc + align4(descsz);
    }
    return std::nullopt;
}

int exitCode(int status) {
    if (status == -1) return 127;
    const gopp::syscall::WaitStatus ws(static_cast<gopp::uint32>(status));
    if (ws.Exited()) return ws.ExitStatus();
    return 128 + (ws.Signaled() ? static_cast<int>(ws.Signal().value) : 0);
}

void printErr(const std::string& s) { (void)gos::Stderr.WriteString(s); }

// Runs argv, what it prints going to the helper's stdout and stderr, each
// to the stream it printed it to (ENGINE-006 rules 7 and 28); its exit
// code.
int run(const std::vector<std::string>& argv) {
    ident::OutputOptions opts;
    opts.with_stderr = true;
    opts.pass_stdout = true;
    opts.pass_stderr = true;
    int status = -1;
    std::string failed;
    opts.wait_status = &status;
    opts.failed_output = &failed;
    auto out = ident::Output(argv, opts);
    const std::string output = out ? *out : failed;
    const int code = exitCode(status);
    if (code == 127 && output.empty()) printErr(std::format("jolt-split-debug: can't run {}\n", argv.empty() ? std::string() : argv[0]));
    return code;
}

struct Options {
    std::string objcopy, build_id_dir, file, debug;
    bool compress = false;
};

int split(const Options& o) {
    // The debug sections compressed with zstd where objcopy supports it,
    // and uncompressed otherwise (rule 8).
    bool zstd = false;
    if (o.compress) {
        ident::OutputOptions opts;
        opts.with_stderr = true;
        if (auto help = ident::Output({o.objcopy, "--help"}, opts)) zstd = ObjcopySupportsZstd(*help);
    }
    std::vector<std::string> keep = {o.objcopy, "--only-keep-debug", zstd ? "--compress-debug-sections=zstd" : "--decompress-debug-sections", o.file,
                                     o.debug};
    if (int code = run(keep); code != 0) return code;
    // The .gnu_debuglink names the debug file by its name, with its CRC.
    if (int code = run({o.objcopy, "--strip-debug", "--add-gnu-debuglink=" + o.debug, o.file}); code != 0) return code;
    if (o.build_id_dir.empty()) return 0;
    auto [data, err] = gos::ReadFile(o.debug);
    if (err) {
        printErr(std::format("jolt-split-debug: {}: {}\n", o.debug, err.Error()));
        return 1;
    }
    const std::string_view bytes(reinterpret_cast<const char*>(data.data()), data.size());
    auto id = ElfBuildId(bytes);
    auto rel = id ? BuildIdPath(*id) : std::nullopt;
    if (!rel) {
        printErr(std::format("jolt-split-debug: {} has no build ID (NT_GNU_BUILD_ID), which the link writes with -Wl,--build-id=sha1\n", o.debug));
        return 1;
    }
    const std::string to = filepath::Join(o.build_id_dir, *rel).str();
    if (auto e = gos::MkdirAll(filepath::Dir(to).str(), 0777)) {
        printErr(std::format("jolt-split-debug: {}: {}\n", filepath::Dir(to).str(), e.Error()));
        return 1;
    }
    if (auto e = gos::WriteFile(to, bytes, 0666)) {
        printErr(std::format("jolt-split-debug: {}: {}\n", to, e.Error()));
        return 1;
    }
    return 0;
}

}  // namespace

std::optional<std::string> ElfBuildId(std::string_view f) {
    if (f.size() < 52 || f.substr(0, 4) != "\x7f" "ELF") return std::nullopt;
    const bool wide = f[4] == 2, big = f[5] == 2;
    if ((f[4] != 1 && !wide) || (f[5] != 1 && !big)) return std::nullopt;
    // The section headers: the notes of SHT_NOTE (7) sections, which a
    // debug file made by --only-keep-debug keeps.
    const std::uint64_t shoff = wide ? word(f, 0x28, 8, big) : word(f, 0x20, 4, big);
    const std::uint64_t shentsize = word(f, wide ? 0x3a : 0x2e, 2, big), shnum = word(f, wide ? 0x3c : 0x30, 2, big);
    for (std::uint64_t k = 0; k < shnum; ++k) {
        const std::uint64_t h = shoff + k * shentsize;
        if (word(f, h + 4, 4, big) != 7) continue;
        const std::uint64_t offset = wide ? word(f, h + 24, 8, big) : word(f, h + 16, 4, big);
        const std::uint64_t size = wide ? word(f, h + 32, 8, big) : word(f, h + 20, 4, big);
        if (auto id = buildIdIn(f, offset, size, big)) return id;
    }
    // Else the program headers' PT_NOTE (4) segments.
    const std::uint64_t phoff = wide ? word(f, 0x20, 8, big) : word(f, 0x1c, 4, big);
    const std::uint64_t phentsize = word(f, wide ? 0x36 : 0x2a, 2, big), phnum = word(f, wide ? 0x38 : 0x2c, 2, big);
    for (std::uint64_t k = 0; k < phnum; ++k) {
        const std::uint64_t h = phoff + k * phentsize;
        if (word(f, h, 4, big) != 4) continue;
        const std::uint64_t offset = wide ? word(f, h + 8, 8, big) : word(f, h + 4, 4, big);
        const std::uint64_t size = wide ? word(f, h + 32, 8, big) : word(f, h + 16, 4, big);
        if (auto id = buildIdIn(f, offset, size, big)) return id;
    }
    return std::nullopt;
}

std::optional<std::string> BuildIdPath(const std::string& id) {
    if (id.size() < 3) return std::nullopt;
    return id.substr(0, 2) + "/" + id.substr(2) + ".debug";
}

bool ObjcopySupportsZstd(std::string_view help) {
    // GNU objcopy lists it in --compress-debug-sections[={none|zlib|...|zstd}],
    // llvm-objcopy in "Supported formats: zlib, zstd".
    for (std::size_t at = help.find("compress-debug-sections"); at != std::string_view::npos; at = help.find("compress-debug-sections", at + 1)) {
        std::size_t end = help.find('\n', at);
        // llvm-objcopy describes it on the option's line or the next.
        if (end != std::string_view::npos) end = help.find('\n', end + 1);
        if (help.substr(at, end == std::string_view::npos ? std::string_view::npos : end - at).find("zstd") != std::string_view::npos) return true;
    }
    return false;
}

std::optional<int> SplitDebugMain(int argc, char** argv) {
    if (argc < 1 || filepath::Base(argv[0]) != "jolt-split-debug") return std::nullopt;
    Options o;
    std::vector<std::string> files;
    for (int k = 1; k < argc; ++k) {
        std::string a = argv[k];
        if (!a.starts_with("--")) {
            files.push_back(a);
            continue;
        }
        auto eq = a.find('=');
        std::string key = a.substr(0, eq), value = eq == std::string::npos ? std::string() : a.substr(eq + 1);
        if (key == "--objcopy") o.objcopy = value;
        else if (key == "--build-id-dir") o.build_id_dir = value;
        else if (a == "--compress") o.compress = true;
        else {
            (void)gopp::fmt::Print(gos::Stderr, "jolt-split-debug: unknown option {}\n", a);
            return 2;
        }
    }
    if (o.objcopy.empty() || files.size() != 2) {
        (void)gopp::fmt::Print(gos::Stderr, "usage: jolt-split-debug --objcopy=<objcopy> [--compress] [--build-id-dir=<dir>] <file> <debug file>\n");
        return 2;
    }
    o.file = files[0];
    o.debug = files[1];
    return split(o);
}

}  // namespace jolt::cxx
