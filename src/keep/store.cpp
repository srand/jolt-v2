#include "keep/store.hpp"

#include "files/paths.hpp"

#include <gopp/os.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <atomic>
#include <format>
#include <utility>
#include <vector>

namespace jolt::keep {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths

namespace {

constexpr std::string_view magic = "JOLTKEPT";

std::string_view bytesOf(const ident::Digest& d) { return {reinterpret_cast<const char*>(d.data()), d.size()}; }

std::atomic<std::uint64_t> tmpCount{0};

}  // namespace

std::string Store::DirOf(const std::string& cache_dir) { return filepath::Join(cache_dir, "kept").str(); }

Store::Store(const std::string& cache_dir, const std::string& root, const ident::Digest& build)
    : dir_(filepath::Join(DirOf(cache_dir), ident::Hex(ident::HashBytes(root))).str()), build_(build) {}

std::string Store::FileOf(const std::string& name, const ident::Digest& key) const {
    return filepath::Join(dir_, ident::Hex(ident::HashBytes(name)), ident::Hex(key)).str();
}

std::optional<std::string> Store::readFile(const std::string& file) const {
    auto [data, err] = os::ReadFile(file);
    if (err) return std::nullopt;
    std::string_view all(reinterpret_cast<const char*>(data.data()), data.size());
    const std::size_t head = magic.size() + build_.size();
    if (all.size() < head + build_.size() || !all.starts_with(magic)) return std::nullopt;
    if (all.substr(magic.size(), build_.size()) != bytesOf(build_)) return std::nullopt;
    const std::string_view body = all.substr(0, all.size() - build_.size());
    if (all.substr(body.size()) != bytesOf(ident::HashBytes(body))) return std::nullopt;
    return std::string(body.substr(head));
}

bool Store::writeFile(const std::string& file, std::string_view bytes) const {
    if (os::MkdirAll(filepath::Dir(file).str(), 0777)) return false;
    std::string all;
    all.reserve(magic.size() + 2 * build_.size() + bytes.size());
    all.append(magic);
    all.append(bytesOf(build_));
    all.append(bytes);
    all.append(bytesOf(ident::HashBytes(all)));
    const std::string tmp = std::format("{}.tmp{}.{}", file, os::Getpid(), tmpCount.fetch_add(1));
    if (os::WriteFile(tmp, all, 0666) || os::Rename(tmp, file)) {
        (void)os::Remove(tmp);
        return false;
    }
    written_.fetch_add(all.size());
    return true;
}

std::optional<std::string> Store::Read(const std::string& name, const ident::Digest& key) const {
    const std::string file = FileOf(name, key);
    auto bytes = readFile(file);
    if (!bytes) return std::nullopt;
    // The most recently used now.
    const gopp::time::Time now = gopp::time::Now();
    (void)os::Chtimes(file, now, now);
    return bytes;
}

std::string Store::BlobFile(const ident::Digest& d) const {
    const std::string hex = ident::Hex(d);
    // Of this build of Jolt alone: one that another build wrote can't be
    // read, and would be in the way of keeping it again.
    return filepath::Join(dir_, "blobs", ident::Hex(build_).substr(0, 16), hex.substr(0, 2), hex).str();
}
std::optional<std::string> Store::ReadBlob(const ident::Digest& d) const {
    auto bytes = readFile(BlobFile(d));
    if (bytes) (void)TouchBlob(d);
    return bytes;
}
bool Store::TouchBlob(const ident::Digest& d) const {
    const gopp::time::Time now = gopp::time::Now();
    return !os::Chtimes(BlobFile(d), now, now);
}
bool Store::HasBlob(const ident::Digest& d) const { return !os::Stat(BlobFile(d)).second; }
void Store::WriteBlob(const ident::Digest& d, std::string_view bytes) const { (void)writeFile(BlobFile(d), bytes); }
void Store::DropBlob(const ident::Digest& d) const { (void)os::Remove(BlobFile(d)); }

bool Store::Has(const std::string& name, const ident::Digest& key) const { return !os::Stat(FileOf(name, key)).second; }

void Store::Write(const std::string& name, const ident::Digest& key, std::string_view bytes) const {
    const std::string file = FileOf(name, key);
    const std::string dir = filepath::Dir(file).str();
    if (!writeFile(file, bytes)) return;
    // The least recently used beyond Most go.
    auto [entries, err] = os::ReadDir(dir);
    if (err) return;
    std::vector<std::pair<gopp::time::Time, std::string>> kept;
    for (const auto& e : entries) {
        const std::string n = e->Name().str();
        if (n.find(".tmp") != std::string::npos) continue;
        auto [info, ierr] = e->Info();
        if (ierr) continue;
        kept.emplace_back(info->ModTime(), n);
    }
    if (kept.size() <= Most) return;
    std::sort(kept.begin(), kept.end(), [](const auto& a, const auto& b) { return a.first.After(b.first); });
    for (std::size_t k = Most; k < kept.size(); ++k) {
        if (kept[k].second != ident::Hex(key)) (void)os::Remove(filepath::Join(dir, kept[k].second).str());
    }
}

}  // namespace jolt::keep
