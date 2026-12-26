// BLAKE3 hashing (ADR-0009) and the unambiguous encoding fingerprints are
// computed over (IDENT-001).
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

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
    // Update with a byte and a number, its eight bytes from the least
    // significant: what an Encoder writes before each value.
    void UpdateTag(char tag, std::uint64_t n);
    Digest Final() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

Digest HashBytes(std::string_view bytes);

// The BLAKE3 hash of a file's content, or nothing if it can't be read.
std::optional<Digest> HashFile(const std::string& p);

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
    // Bytes an encoding wrote before, as EncodedStrings gives them, written
    // again as they are: the same as encoding their values again.
    void Encoded(std::string_view bytes);

private:
    Hasher& h_;
    void tag(char t, std::uint64_t len);
};

// What an Encoder writes for a list of strings: List(v.size()), then
// String of each, in order. Made once for strings that many encodings
// cover (Encoder::Encoded).
std::string EncodedStrings(const std::vector<std::string>& v);
// The same in pieces, for strings that aren't held as a vector: the start
// of a list of n strings, then each string, given whole or as the parts
// it is joined of.
void AppendEncodedList(std::string& out, std::size_t n);
void AppendEncodedString(std::string& out, std::initializer_list<std::string_view> parts);
// What a list of n strings of that many bytes together takes.
inline std::size_t EncodedStringsSize(std::size_t n, std::size_t bytes) { return 9 + 9 * n + bytes; }

}  // namespace jolt::ident
