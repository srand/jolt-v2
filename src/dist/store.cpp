#include "dist/store.hpp"

#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

#include <unistd.h>

namespace jolt::dist {

namespace fs = std::filesystem;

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

DirStore::DirStore(std::string dir) : dir_(std::move(dir)) {
    std::error_code ec;
    fs::create_directories(dir_, ec);
}

std::string DirStore::PathOf(const Digest& d) const {
    std::string hex = ident::Hex(d);
    return fs::path(dir_) / hex.substr(0, 2) / hex;
}

std::vector<bool> DirStore::Has(const std::vector<Digest>& digests) {
    std::vector<bool> out;
    for (const auto& d : digests) {
        std::error_code ec;
        out.push_back(fs::is_regular_file(PathOf(d), ec));
    }
    return out;
}

std::optional<std::string> DirStore::Put(const std::vector<std::pair<Digest, std::string>>& objects) {
    if (auto e = CheckObjects(objects)) return e;
    for (const auto& [d, content] : objects) {
        fs::path p = PathOf(d);
        std::error_code ec;
        if (fs::is_regular_file(p, ec)) continue;
        fs::create_directories(p.parent_path(), ec);
        // Written aside and renamed, so that a reader never sees part of it.
        fs::path tmp = p;
        tmp += std::format(".{}.tmp", ::getpid());
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            out << content;
            if (!out) return std::format("{}: can't write the object", p.string());
        }
        fs::permissions(tmp, fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read, ec);
        fs::rename(tmp, p, ec);
        if (ec) {
            fs::remove(tmp, ec);
            return std::format("{}: can't store the object", p.string());
        }
    }
    return std::nullopt;
}

std::map<Digest, std::string> DirStore::Get(const std::vector<Digest>& digests) {
    std::map<Digest, std::string> out;
    for (const auto& d : digests) {
        std::ifstream f(PathOf(d), std::ios::binary);
        if (!f) continue;
        std::stringstream ss;
        ss << f.rdbuf();
        out.emplace(d, ss.str());
    }
    return out;
}

}  // namespace jolt::dist
