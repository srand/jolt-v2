#include "sec/join.hpp"

#include <gopp/crypto/rand.hpp>
#include <gopp/encoding/base64.hpp>

#include <format>

namespace jolt::sec {

namespace {

void putUvarint(std::string& out, std::uint64_t v) {
    while (v >= 0x80) {
        out += static_cast<char>((v & 0x7f) | 0x80);
        v >>= 7;
    }
    out += static_cast<char>(v);
}

// Reads a uvarint at in[at], advancing at; nothing if it is cut short or
// longer than 64 bits.
std::optional<std::uint64_t> getUvarint(std::string_view in, std::size_t& at) {
    std::uint64_t v = 0;
    for (int shift = 0; shift < 64; shift += 7) {
        if (at >= in.size()) return std::nullopt;
        auto b = static_cast<unsigned char>(in[at++]);
        v |= static_cast<std::uint64_t>(b & 0x7f) << shift;
        if (!(b & 0x80)) return v;
    }
    return std::nullopt;
}

std::uint8_t roleByte(Role r) {
    switch (r) {
    case Role::developer: return 0;
    case Role::ci: return 1;
    case Role::worker: return 2;
    case Role::inspect: return 3;
    }
    return 0;
}

}  // namespace

std::string NewJoinSecret() {
    std::array<gopp::byte, JoinSecretSize> bits{};
    gopp::rand::Read(bits);
    return std::string(reinterpret_cast<const char*>(bits.data()), bits.size());
}

std::string EncodeJoinString(const JoinString& j) {
    std::string raw;
    raw += static_cast<char>(JoinFormatVersion);
    raw += static_cast<char>(roleByte(j.role));
    putUvarint(raw, j.scheduler_url.size());
    raw += j.scheduler_url;
    putUvarint(raw, j.cache_url.size());
    raw += j.cache_url;
    raw.append(reinterpret_cast<const char*>(j.ca_hash.data()), j.ca_hash.size());
    raw += j.secret;
    gopp::string enc = gopp::base64::RawURLEncoding.EncodeToString(gopp::as_bytes(std::string_view(raw)));
    return std::string(JoinPrefix) + std::string(enc.view());
}

std::variant<JoinString, std::string> ParseJoinString(std::string_view s) {
    if (!s.starts_with(JoinPrefix)) return std::format("it doesn't start with {}", JoinPrefix);
    std::string_view body = s.substr(JoinPrefix.size());
    for (char c : body) {
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok) return std::format("after {} it has a character that isn't base64url", JoinPrefix);
    }
    auto [dec, err] = gopp::base64::RawURLEncoding.DecodeString(body);
    if (err) return std::format("after {} it isn't base64url without padding", JoinPrefix);
    std::string_view raw(reinterpret_cast<const char*>(dec.data()), dec.size());
    if (raw.empty()) return std::string("it is empty after its prefix");
    auto version = static_cast<unsigned char>(raw[0]);
    if (version != JoinFormatVersion) {
        return std::format("its format version is {}, and this Jolt knows only version {}", version, JoinFormatVersion);
    }
    const std::string cut = "it is cut short";
    if (raw.size() < 2) return cut;
    JoinString j;
    switch (static_cast<unsigned char>(raw[1])) {
    case 0: j.role = Role::developer; break;
    case 1: j.role = Role::ci; break;
    case 2: j.role = Role::worker; break;
    case 3: j.role = Role::inspect; break;
    default: return std::string("it names no role Jolt knows");
    }
    std::size_t at = 2;
    for (std::string* url : {&j.scheduler_url, &j.cache_url}) {
        auto n = getUvarint(raw, at);
        if (!n || *n > raw.size() - at) return cut;
        *url = std::string(raw.substr(at, *n));
        at += *n;
        if (!url->starts_with("https://") || url->size() == 8) return std::string("a url in it isn't https://<host>:<port>");
    }
    if (raw.size() - at < j.ca_hash.size() + JoinSecretSize) return cut;
    for (auto& b : j.ca_hash) b = static_cast<std::uint8_t>(raw[at++]);
    j.secret = std::string(raw.substr(at, JoinSecretSize));
    at += JoinSecretSize;
    if (at != raw.size()) return std::string("it has bytes after its join secret");
    return j;
}

}  // namespace jolt::sec
