#include "ident/hash.hpp"

#include <blake3.h>

#include <chrono>
#include <format>
#include <fstream>
#include <sstream>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace jolt::ident {

std::string Hex(const Digest& d) {
    static const char digits[] = "0123456789abcdef";
    std::string s;
    s.reserve(64);
    for (std::uint8_t b : d) {
        s += digits[b >> 4];
        s += digits[b & 15];
    }
    return s;
}

struct Hasher::Impl {
    blake3_hasher h;
};

Hasher::Hasher() : impl_(std::make_unique<Impl>()) { blake3_hasher_init(&impl_->h); }
Hasher::~Hasher() = default;

void Hasher::Update(std::string_view bytes) { blake3_hasher_update(&impl_->h, bytes.data(), bytes.size()); }

Digest Hasher::Final() const {
    Digest d;
    blake3_hasher_finalize(&impl_->h, d.data(), d.size());
    return d;
}

Digest HashBytes(std::string_view bytes) {
    Hasher h;
    h.Update(bytes);
    return h.Final();
}

std::optional<Digest> HashFile(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return std::nullopt;
    Hasher h;
    std::vector<char> buf(1 << 16);
    while (f) {
        f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        std::streamsize n = f.gcount();
        if (n > 0) h.Update(std::string_view(buf.data(), static_cast<std::size_t>(n)));
    }
    if (f.bad()) return std::nullopt;
    return h.Final();
}

namespace {

// The size and modification time of a regular file, in nanoseconds.
bool statFile(const std::filesystem::path& p, std::uint64_t& size, std::int64_t& mtime_ns) {
    struct stat st;
    if (::stat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    size = static_cast<std::uint64_t>(st.st_size);
#if defined(__APPLE__)
    mtime_ns = static_cast<std::int64_t>(st.st_mtimespec.tv_sec) * 1000000000 + st.st_mtimespec.tv_nsec;
#else
    mtime_ns = static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
#endif
    return true;
}

std::int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

constexpr std::int64_t racyNs = 2'000'000'000;

}  // namespace

DigestIndex::DigestIndex(std::filesystem::path file) : file_(std::move(file)), entries_(read(file_)) {}

// One line per file: <size> <mtime ns> <hash> <absolute path>.
std::map<std::string, DigestIndex::Entry> DigestIndex::read(const std::filesystem::path& file) {
    std::map<std::string, Entry> out;
    std::ifstream f(file, std::ios::binary);
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream in(line);
        Entry e;
        std::string hex;
        if (!(in >> e.size >> e.mtime_ns >> hex) || hex.size() != 64 || in.get() != ' ') continue;
        std::string path;
        std::getline(in, path);
        if (path.empty()) continue;
        bool ok = true;
        for (std::size_t k = 0; k < 32 && ok; ++k) {
            auto nib = [&](char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
            int hi = nib(hex[2 * k]), lo = nib(hex[2 * k + 1]);
            if (hi < 0 || lo < 0) ok = false;
            else e.digest[k] = static_cast<std::uint8_t>(hi * 16 + lo);
        }
        if (ok) out[path] = e;
    }
    return out;
}

std::optional<Digest> DigestIndex::Hash(const std::filesystem::path& p) {
    std::string key = std::filesystem::absolute(p).lexically_normal().string();
    std::uint64_t size;
    std::int64_t mtime;
    if (!statFile(p, size, mtime)) return HashFile(p);
    {
        std::lock_guard lock(mu_);
        if (auto it = entries_.find(key); it != entries_.end() && it->second.size == size && it->second.mtime_ns == mtime) {
            return it->second.digest;
        }
    }
    std::int64_t before = nowNs();
    auto d = HashFile(p);
    if (!d) return d;
    std::lock_guard lock(mu_);
    ++hashed_;
    // Not kept if it may change again within the same tick, nor if it
    // changed while it was hashed; nor a path a line can't hold.
    std::uint64_t size2;
    std::int64_t mtime2;
    bool same = statFile(p, size2, mtime2) && size2 == size && mtime2 == mtime;
    if (same && mtime < before - racyNs && key.find('\n') == std::string::npos) {
        entries_[key] = Entry{size, mtime, *d};
        changed_ = true;
    } else {
        entries_.erase(key);
    }
    return d;
}

std::size_t DigestIndex::Hashed() const {
    std::lock_guard lock(mu_);
    return hashed_;
}

void DigestIndex::Save() {
    std::lock_guard lock(mu_);
    if (!changed_) return;
    std::map<std::string, Entry> all = read(file_);
    for (const auto& [k, e] : entries_) all[k] = e;
    std::error_code ec;
    std::filesystem::create_directories(file_.parent_path(), ec);
    std::filesystem::path tmp = file_;
    tmp += std::format(".{}.tmp", ::getpid());
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        for (const auto& [k, e] : all) out << e.size << ' ' << e.mtime_ns << ' ' << Hex(e.digest) << ' ' << k << '\n';
        if (!out) {
            std::filesystem::remove(tmp, ec);
            return;
        }
    }
    std::filesystem::rename(tmp, file_, ec);
    if (ec) std::filesystem::remove(tmp, ec);
    changed_ = false;
}

void Encoder::tag(char t, std::uint64_t len) {
    char buf[9];
    buf[0] = t;
    for (int k = 0; k < 8; ++k) buf[1 + k] = static_cast<char>((len >> (8 * k)) & 0xff);  // little-endian, fixed width
    h_.Update(std::string_view(buf, sizeof(buf)));
}

void Encoder::String(std::string_view s) {
    tag('s', s.size());
    h_.Update(s);
}

void Encoder::Int(std::int64_t i) { tag('i', static_cast<std::uint64_t>(i)); }

void Encoder::Bool(bool b) { tag('b', b ? 1 : 0); }

void Encoder::Bytes(const Digest& d) {
    tag('h', d.size());
    h_.Update(std::string_view(reinterpret_cast<const char*>(d.data()), d.size()));
}

void Encoder::List(std::size_t n) { tag('l', n); }

}  // namespace jolt::ident
