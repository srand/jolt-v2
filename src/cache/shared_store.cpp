// The parts of the shared cache's store (CACHE-002) that its clients use
// too, on every platform: the store itself is in shared_store_linux.cpp.
#include "cache/shared_store.hpp"

#include "files/sys.hpp"
#include "ident/hash.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <cstring>
#include <string>
#include <string_view>

namespace jolt::cache {

namespace os = gopp::os;
namespace filepath = gopp::filepath;

// ------------------------------------------------------------ helpers

std::optional<Digest> DigestFromBytes(std::string_view bytes) {
    if (bytes.size() != 32) return std::nullopt;
    Digest d;
    std::memcpy(d.data(), bytes.data(), d.size());
    return d;
}

std::optional<BuildId> BuildIdFromBytes(std::string_view bytes) {
    if (bytes.size() != 16) return std::nullopt;
    BuildId b;
    std::memcpy(b.data(), bytes.data(), b.size());
    return b;
}

std::uint64_t SharedLimitFor(std::uint64_t total) { return total / 10 * 8 + total % 10 * 8 / 10; }

std::uint64_t SharedMinFreeFor(std::uint64_t total) { return total / 10 + total % 10 / 10; }

std::optional<std::uint64_t> FileSystemSize(const std::string& dir) {
    // The nearest directory of dir's that exists, up to its first element.
    std::string p = dir;
    while (os::Stat(p).second) {
        std::string parent = filepath::Dir(p).str();
        if (p.find('/') == std::string::npos || parent == p) break;
        p = std::move(parent);
    }
    auto s = files::SpaceOf(p);
    if (!s) return std::nullopt;
    return s->total;
}

std::uint64_t DefaultSharedLimit(const std::string& dir) {
    auto total = FileSystemSize(dir);
    return total ? SharedLimitFor(*total) : 0;
}

bool ValidStorePathName(std::string_view name) {
    static constexpr std::string_view base32 = "0123456789abcdfghijklmnpqrsvwxyz";
    if (name.size() < 34 || name.size() > 211 || name[32] != '-') return false;
    for (std::size_t k = 0; k < 32; ++k) {
        if (base32.find(name[k]) == std::string_view::npos) return false;
    }
    for (char c : name.substr(33)) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || std::string_view("+-._?=").find(c) != std::string_view::npos;
        if (!ok) return false;
    }
    return name.substr(33) != "." && name.substr(33) != "..";
}

Digest IncludeRecordId(const std::vector<ident::ReadHeader>& sorted_headers) {
    ident::Hasher h;
    ident::Encoder e(h);
    e.List(sorted_headers.size());
    for (const auto& r : sorted_headers) {
        e.List(2);
        e.String(r.path);
        e.Bytes(r.hash);
    }
    return h.Final();
}

}  // namespace jolt::cache
