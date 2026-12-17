#include "dist/store.hpp"
#include "files/paths.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <format>

namespace jolt::dist {

using namespace gopp;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

// Whether path is a regular file, following a symbolic link.
bool isRegularFile(const std::string& path) {
    auto [fi, err] = os::Stat(path);
    return !err && fi->Mode().IsRegular();
}

}  // namespace

std::optional<std::string> CheckObjects(const std::vector<std::pair<Digest, std::string>>& objects) {
    for (const auto& [d, content] : objects) {
        if (ObjectDigest(content) != d) return std::format("the object {} doesn't have that digest", ident::Hex(d));
    }
    return std::nullopt;
}

std::vector<bool> MemoryStore::Has(const std::vector<Digest>& digests) {
    std::lock_guard lock(mu_);
    calls_.has.push_back(digests);
    std::vector<bool> out;
    for (const auto& d : digests) out.push_back(objects_.contains(d));
    return out;
}

std::optional<std::string> MemoryStore::Put(const std::vector<std::pair<Digest, std::string>>& objects) {
    if (auto e = CheckObjects(objects)) return e;
    std::lock_guard lock(mu_);
    ++calls_.puts;
    calls_.put_objects += objects.size();
    for (const auto& [d, content] : objects) objects_.emplace(d, content);
    return std::nullopt;
}

std::map<Digest, std::string> MemoryStore::Get(const std::vector<Digest>& digests) {
    std::lock_guard lock(mu_);
    ++calls_.gets;
    std::map<Digest, std::string> out;
    for (const auto& d : digests) {
        if (auto it = objects_.find(d); it != objects_.end()) out.emplace(d, it->second);
    }
    calls_.got_objects += out.size();
    return out;
}

MemoryStore::Calls MemoryStore::calls() const {
    std::lock_guard lock(mu_);
    return calls_;
}

std::size_t MemoryStore::size() const {
    std::lock_guard lock(mu_);
    return objects_.size();
}

DirStore::DirStore(std::string dir) : dir_(std::move(dir)) { os::MkdirAll(dir_, 0777); }

std::string DirStore::PathOf(const Digest& d) const {
    std::string hex = ident::Hex(d);
    return filepath::Join(dir_, hex.substr(0, 2), hex).str();
}

std::vector<bool> DirStore::Has(const std::vector<Digest>& digests) {
    std::vector<bool> out;
    for (const auto& d : digests) out.push_back(isRegularFile(PathOf(d)));
    return out;
}

std::optional<std::string> DirStore::Put(const std::vector<std::pair<Digest, std::string>>& objects) {
    if (auto e = CheckObjects(objects)) return e;
    for (const auto& [d, content] : objects) {
        std::string p = PathOf(d);
        if (isRegularFile(p)) continue;
        os::MkdirAll(filepath::Dir(p), 0777);
        // Written aside and renamed, so that a reader never sees part of it.
        std::string tmp = p + std::format(".{}.tmp", os::Getpid());
        if (os::WriteFile(tmp, std::string_view(content), 0666)) return std::format("{}: can't write the object", p);
        os::Chmod(tmp, 0444);
        if (os::Rename(tmp, p)) {
            os::Remove(tmp);
            return std::format("{}: can't store the object", p);
        }
    }
    return std::nullopt;
}

std::map<Digest, std::string> DirStore::Get(const std::vector<Digest>& digests) {
    std::map<Digest, std::string> out;
    for (const auto& d : digests) {
        auto [data, err] = os::ReadFile(PathOf(d));
        if (err) continue;
        out.emplace(d, std::string(asStringView(data)));
    }
    return out;
}

}  // namespace jolt::dist
