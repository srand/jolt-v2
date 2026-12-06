#include "ident/hash.hpp"

#include <blake3.h>

#include <gopp/io.hpp>
#include <gopp/os.hpp>

#include <cstring>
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

// The bytes of small updates, such as an Encoder's tags and strings, are
// gathered and given to BLAKE3 several chunks at a time, which it hashes in
// parallel with SIMD (hash_many); one update per small piece would compress
// block by block. BLAKE3 hashes the same bytes to the same digest however
// they are split into updates.
struct Hasher::Impl {
    blake3_hasher h;
    std::size_t n = 0;  // bytes in buf
    char buf[16384];    // not initialized: only buf[0, n) is read
};

Hasher::Hasher() : impl_(new Impl) { blake3_hasher_init(&impl_->h); }
Hasher::~Hasher() = default;

void Hasher::Update(std::string_view bytes) {
    Impl& m = *impl_;
    if (bytes.size() <= sizeof(m.buf) - m.n) {
        std::memcpy(m.buf + m.n, bytes.data(), bytes.size());
        m.n += bytes.size();
        return;
    }
    if (m.n > 0) {
        blake3_hasher_update(&m.h, m.buf, m.n);
        m.n = 0;
    }
    if (bytes.size() < sizeof(m.buf)) {
        std::memcpy(m.buf, bytes.data(), bytes.size());
        m.n = bytes.size();
        return;
    }
    blake3_hasher_update(&m.h, bytes.data(), bytes.size());
}

Digest Hasher::Final() const {
    Digest d;
    if (impl_->n == 0) {
        blake3_hasher_finalize(&impl_->h, d.data(), d.size());
        return d;
    }
    // A copy with the gathered bytes, so that the hasher can go on.
    blake3_hasher h = impl_->h;
    blake3_hasher_update(&h, impl_->buf, impl_->n);
    blake3_hasher_finalize(&h, d.data(), d.size());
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

namespace {

// A type tag and a length: little-endian, fixed width.
void tagBytes(char (&buf)[9], char t, std::uint64_t len) {
    buf[0] = t;
    for (int k = 0; k < 8; ++k) buf[1 + k] = static_cast<char>((len >> (8 * k)) & 0xff);
}

}  // namespace

void Encoder::tag(char t, std::uint64_t len) {
    char buf[9];
    tagBytes(buf, t, len);
    h_.Update(std::string_view(buf, sizeof(buf)));
}

void Encoder::Encoded(std::string_view bytes) { h_.Update(bytes); }

std::string EncodedStrings(const std::vector<std::string>& v) {
    std::size_t n = 9;
    for (const auto& s : v) n += 9 + s.size();
    std::string out;
    out.reserve(n);
    char buf[9];
    tagBytes(buf, 'l', v.size());
    out.append(buf, sizeof(buf));
    for (const auto& s : v) {
        tagBytes(buf, 's', s.size());
        out.append(buf, sizeof(buf));
        out += s;
    }
    return out;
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
