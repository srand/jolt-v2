// BLAKE3 hashing (ADR-0009) and the unambiguous encoding fingerprints are
// computed over (IDENT-001).
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace jolt::ident {

using Digest = std::array<std::uint8_t, 32>;

// 64 lower-case hexadecimal characters.
std::string Hex(const Digest& d);

// Incremental BLAKE3 with 256-bit output.
class Hasher {
public:
    Hasher();
    ~Hasher();
    Hasher(const Hasher&) = delete;
    Hasher& operator=(const Hasher&) = delete;

    void Update(std::string_view bytes);
    Digest Final() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

Digest HashBytes(std::string_view bytes);

// The BLAKE3 hash of a file's content, or nothing if it can't be read.
std::optional<Digest> HashFile(const std::filesystem::path& p);

// Writes values into a hasher so that different sequences of values never
// give the same bytes: each value is a type tag followed by its length and
// content (IDENT-001).
class Encoder {
public:
    explicit Encoder(Hasher& h) : h_(h) {}

    void String(std::string_view s);
    void Int(std::int64_t i);
    void Bool(bool b);
    void Bytes(const Digest& d);
    // A list or a record of n elements; its elements follow.
    void List(std::size_t n);
    // A field name in a record, for readability of the encoding's structure.
    void Field(std::string_view name) { String(name); }

private:
    Hasher& h_;
    void tag(char t, std::uint64_t len);
};

}  // namespace jolt::ident
