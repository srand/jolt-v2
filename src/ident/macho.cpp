#include "ident/macho.hpp"

#include "util/files.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <utility>

namespace jolt::ident {

using namespace gopp;

namespace {

// <mach-o/loader.h>, <mach-o/fat.h> and <mach/machine.h>.
constexpr std::uint32_t MagicFat = 0xcafebabe, MagicFat64 = 0xcafebabf;  // big-endian
constexpr std::uint32_t Magic64 = 0xfeedfacf;                            // little-endian, as all that follows
constexpr std::uint32_t CpuArm64 = 0x0100000c, CpuX86_64 = 0x01000007;
constexpr std::uint32_t ReqDyld = 0x80000000;
constexpr std::uint32_t LoadDylib = 0xc, LoadWeakDylib = 0x18 | ReqDyld, ReexportDylib = 0x1f | ReqDyld, LazyLoadDylib = 0x20,
                        LoadUpwardDylib = 0x23 | ReqDyld, Rpath = 0x1c | ReqDyld;

std::uint32_t le32(const char* p) {
    const auto* u = reinterpret_cast<const unsigned char*>(p);
    return std::uint32_t(u[0]) | std::uint32_t(u[1]) << 8 | std::uint32_t(u[2]) << 16 | std::uint32_t(u[3]) << 24;
}
std::uint32_t be32(const char* p) {
    const auto* u = reinterpret_cast<const unsigned char*>(p);
    return std::uint32_t(u[3]) | std::uint32_t(u[2]) << 8 | std::uint32_t(u[1]) << 16 | std::uint32_t(u[0]) << 24;
}

struct Image {
    std::vector<std::string> libraries, rpaths;  // as the file names them
};

std::optional<Image> readImage(const std::string& path) {
    auto [f, err] = os::Open(path);
    if (err) return std::nullopt;
    struct Closer {
        ptr<os::File> f;
        ~Closer() { (void)f->Close(); }
    } closer{f};
    auto read = [&f](std::uint64_t off, std::size_t n) -> std::optional<std::string> {
        std::string s(n, '\0');
        if (f->ReadAt(std::span<byte>(reinterpret_cast<byte*>(s.data()), n), static_cast<int64>(off)).second) return std::nullopt;
        return s;
    };

    std::uint64_t at = 0;
    auto head = read(0, 8);
    if (!head) return std::nullopt;
    if (const auto magic = be32(head->data()); magic == MagicFat || magic == MagicFat64) {
        // A Java class file starts with the same magic, then its version,
        // which is more than any universal file has slices.
        const std::uint32_t n = be32(head->data() + 4);
        const std::size_t size = magic == MagicFat ? 20 : 32;
        if (n == 0 || n > 30) return std::nullopt;
        auto archs = read(8, n * size);
        if (!archs) return std::nullopt;
        std::optional<std::uint64_t> arm64, x86_64;
        for (std::uint32_t k = 0; k < n; ++k) {
            const char* a = archs->data() + k * size;
            const std::uint64_t off = magic == MagicFat ? be32(a + 8) : std::uint64_t(be32(a + 8)) << 32 | be32(a + 12);
            if (be32(a) == CpuArm64 && !arm64) arm64 = off;
            if (be32(a) == CpuX86_64 && !x86_64) x86_64 = off;
        }
        if (!arm64 && !x86_64) return std::nullopt;
        at = arm64 ? *arm64 : *x86_64;
    }
    auto header = read(at, 32);
    if (!header || le32(header->data()) != Magic64) return std::nullopt;
    const std::uint32_t ncmds = le32(header->data() + 16), size = le32(header->data() + 20);
    if (size > (16u << 20)) return std::nullopt;
    auto commands = read(at + 32, size);
    if (!commands) return std::nullopt;

    Image image;
    std::size_t c = 0;
    for (std::uint32_t k = 0; k < ncmds && c + 8 <= commands->size(); ++k) {
        const char* p = commands->data() + c;
        const std::uint32_t cmd = le32(p), len = le32(p + 4);
        if (len < 8 || len > commands->size() - c) break;
        const bool library = cmd == LoadDylib || cmd == LoadWeakDylib || cmd == ReexportDylib || cmd == LazyLoadDylib || cmd == LoadUpwardDylib;
        if ((library || cmd == Rpath) && len >= 12) {
            // The name, at an offset from the command, up to a NUL or its end.
            if (const std::uint32_t off = le32(p + 8); off < len) {
                std::string name(p + off, ::strnlen(p + off, len - off));
                if (!name.empty()) (library ? image.libraries : image.rpaths).push_back(std::move(name));
            }
        }
        c += len;
    }
    return image;
}

// name with a leading @executable_path or @loader_path replaced.
std::string expand(std::string_view name, const std::string& exe_dir, const std::string& loader_dir) {
    for (const auto& [token, dir] : {std::pair<std::string_view, const std::string&>{"@executable_path", exe_dir}, {"@loader_path", loader_dir}}) {
        if (name == token || name.starts_with(std::string(token) + "/")) {
            return filepath::Clean(dir + std::string(name.substr(token.size()))).str();
        }
    }
    return std::string(name);
}

}  // namespace

std::vector<std::string> MachOLibraries(const std::string& exe) {
    // An image to read, and the run paths of the images that led to it.
    struct Item {
        std::string path;
        std::vector<std::string> rpaths;
    };
    auto dirOf = [](const std::string& p) { return filepath::Dir(util::WeaklyCanonical(p)).str(); };
    const std::string exeDir = dirOf(exe);
    std::vector<Item> queue = {{exe, {}}};
    std::vector<std::string> out;
    std::set<std::string> seen = {exe};
    for (std::size_t k = 0; k < queue.size(); ++k) {
        const Item item = queue[k];
        auto image = readImage(item.path);
        if (!image) continue;
        const std::string dir = dirOf(item.path);
        std::vector<std::string> rpaths = item.rpaths;
        for (const auto& r : image->rpaths) rpaths.push_back(expand(r, exeDir, dir));
        for (const auto& name : image->libraries) {
            std::vector<std::string> candidates;
            if (name.starts_with("@rpath/")) {
                for (const auto& r : rpaths) candidates.push_back(filepath::Clean(r + name.substr(6)).str());
            } else {
                candidates.push_back(expand(name, exeDir, dir));
            }
            for (const auto& path : candidates) {
                if (!util::IsRegularFile(path)) continue;
                if (seen.insert(path).second) {
                    out.push_back(path);
                    queue.push_back({path, rpaths});
                }
                break;
            }
        }
    }
    return out;
}

std::vector<std::string> AppleAssemblerPrograms(const std::string& as) {
    auto [fi, serr] = os::Stat(as);
    if (serr || !fi->Mode().IsRegular() || fi->Size() > 4096) return {};
    const auto text = util::ReadFile(as);
    if (!text || !text->starts_with("#!/bin/zsh\n") || text->find("$DIR/clang") == std::string::npos) return {};
    return {"/bin/zsh", "/usr/bin/dirname", "/bin/realpath", filepath::Join(filepath::Dir(util::WeaklyCanonical(as)), "clang").str()};
}

bool IsAppleStandIn(const std::string& exe, const std::string& dir) {
    const std::string real = util::WeaklyCanonical(exe), name = filepath::Base(real).str();
    if (filepath::Dir(real) != dir || name == "xcrun" || name == "xcode-select") return false;
    const auto image = readImage(real);
    return image && std::find(image->libraries.begin(), image->libraries.end(), "/usr/lib/libxcselect.dylib") != image->libraries.end();
}

std::string SdkOf(const std::string& dir) {
    const std::size_t at = dir.find("/SDKs/");
    if (at == std::string::npos) return {};
    std::string sdk = dir.substr(0, dir.find('/', at + 6));
    return sdk.ends_with(".sdk") ? sdk : std::string();
}

std::vector<std::string> SdkLinks(const std::string& dir) {
    const std::string sdk = SdkOf(dir);
    if (sdk.empty()) return {};
    const std::string sdks = filepath::Dir(sdk).str(), rest = dir.substr(sdk.size());
    std::vector<std::string> out;
    auto [entries, err] = os::ReadDir(sdks);
    for (const auto& e : entries) {
        const std::string p = filepath::Join(sdks, e->Name()).str();
        if ((e->Type() & os::ModeSymlink) && util::WeaklyCanonical(p) == sdk) out.push_back(p + rest);
    }
    return out;
}

std::optional<std::string> FrameworkProgram(const std::string& exe) {
    // <...>/Python.framework/Versions/3.14/bin/python3.14
    const std::string real = util::WeaklyCanonical(exe);
    const std::string bin = filepath::Dir(real).str(), version = filepath::Dir(bin).str(), versions = filepath::Dir(version).str();
    if (filepath::Base(bin) != "bin" || filepath::Base(versions) != "Versions" || filepath::Base(filepath::Dir(versions)) != "Python.framework") return std::nullopt;
    const std::string app = filepath::Join(version, "Resources", "Python.app", "Contents", "MacOS", "Python").str();
    if (!util::IsRegularFile(app)) return std::nullopt;
    return app;
}

}  // namespace jolt::ident
