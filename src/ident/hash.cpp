#include "ident/hash.hpp"

#include <blake3.h>

#include <gopp/io.hpp>
#include <gopp/os.hpp>

#include <vector>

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

std::optional<Digest> HashFile(const std::string& p) {
    auto [f, err] = gopp::os::Open(p);
    if (err) return std::nullopt;
    Hasher h;
    std::vector<gopp::byte> buf(1 << 16);
    for (;;) {
        auto [n, rerr] = f->Read(buf);
        if (n > 0) h.Update(std::string_view(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n)));
        if (rerr == gopp::io::EOF_) break;
        if (rerr) return std::nullopt;
    }
    return h.Final();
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
