// BLAKE3 hashing (ADR-0009) and the unambiguous encoding fingerprints are
// computed over (IDENT-001).
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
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

// The hashes of files, kept between builds, so that a file is hashed again
// only when its size or modification time changed (DIST-001). A file
// modified less than 2 seconds before it was hashed isn't trusted later, as
// another change in the same tick of the clock wouldn't show in its
// modification time. Not for checking the local cache's own files, whose
// corruption doesn't change their size or time (CACHE-001).
class DigestIndex {
public:
    // The index in file, empty if it doesn't exist or can't be read.
    explicit DigestIndex(std::filesystem::path file);

    // The file's hash, from the index if it still applies.
    std::optional<Digest> Hash(const std::filesystem::path& p);

    // Writes the index, with the entries other processes saved meanwhile,
    // replacing the file at once. Does nothing if nothing changed.
    void Save();

    std::size_t Hashed() const;  // files hashed, not found in the index

private:
    struct Entry {
        std::uint64_t size = 0;
        std::int64_t mtime_ns = 0;
        Digest digest{};
    };
    static std::map<std::string, Entry> read(const std::filesystem::path& file);

    std::filesystem::path file_;
    mutable std::mutex mu_;
    std::map<std::string, Entry> entries_;
    std::size_t hashed_ = 0;
    bool changed_ = false;
};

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
