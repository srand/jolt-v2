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

namespace {

// Copies n bytes, n at most 32, with moves of fixed sizes that may overlap:
// a fingerprint is hashed from thousands of strings of a few bytes each,
// for which a call of memcpy costs more than the copy.
inline void copyShort(char* to, const char* from, std::size_t n) {
    if (n > 16) {
        char a[16], b[16];
        std::memcpy(a, from, 16);
        std::memcpy(b, from + n - 16, 16);
        std::memcpy(to, a, 16);
        std::memcpy(to + n - 16, b, 16);
    } else if (n >= 8) {
        std::uint64_t a, b;
        std::memcpy(&a, from, 8);
        std::memcpy(&b, from + n - 8, 8);
        std::memcpy(to, &a, 8);
        std::memcpy(to + n - 8, &b, 8);
    } else if (n >= 4) {
        std::uint32_t a, b;
        std::memcpy(&a, from, 4);
        std::memcpy(&b, from + n - 4, 4);
        std::memcpy(to, &a, 4);
        std::memcpy(to + n - 4, &b, 4);
    } else if (n > 0) {
        // One to three bytes: the first, the middle and the last.
        const char a = from[0], b = from[n / 2], c = from[n - 1];
        to[0] = a;
        to[n / 2] = b;
        to[n - 1] = c;
    }
}

}  // namespace

void Hasher::UpdateTag(char tag, std::uint64_t n) {
    Impl& m = *impl_;
    char buf[9];
    buf[0] = tag;
    for (int k = 0; k < 8; ++k) buf[1 + k] = static_cast<char>((n >> (8 * k)) & 0xff);
    if (sizeof(m.buf) - m.n < sizeof(buf)) {
        Update(std::string_view(buf, sizeof(buf)));
        return;
    }
    std::memcpy(m.buf + m.n, buf, sizeof(buf));
    m.n += sizeof(buf);
}

void Hasher::Update(std::string_view bytes) {
    Impl& m = *impl_;
    if (bytes.size() <= sizeof(m.buf) - m.n) {
        if (bytes.size() <= 32) copyShort(m.buf + m.n, bytes.data(), bytes.size());
        else std::memcpy(m.buf + m.n, bytes.data(), bytes.size());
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

void Encoder::tag(char t, std::uint64_t len) { h_.UpdateTag(t, len); }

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

void AppendEncodedList(std::string& out, std::size_t n) {
    char buf[9];
    tagBytes(buf, 'l', n);
    out.append(buf, sizeof(buf));
}

void AppendEncodedString(std::string& out, std::initializer_list<std::string_view> parts) {
    std::size_t n = 0;
    for (std::string_view part : parts) n += part.size();
    char buf[9];
    tagBytes(buf, 's', n);
    out.append(buf, sizeof(buf));
    for (std::string_view part : parts) out += part;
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
