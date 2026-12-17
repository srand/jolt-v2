// Join strings and join secrets (DIST-008, SEC-001 rule 7).
//
// A join string is "jolt_join_" followed by the unpadded base64url encoding
// (RFC 4648 section 5) of these bytes, in order:
//
//   1 byte         the format version: 1
//   1 byte         the role: 0 developer, 1 ci, 2 worker, 3 inspect
//   uvarint + n    the length and the UTF-8 bytes of the scheduler's url
//   uvarint + n    the length and the UTF-8 bytes of the shared cache's url
//   32 bytes       the SHA-256 hash of the cluster's CA certificate (DER)
//   32 bytes       the role's join secret
//
// A uvarint is protobuf's: 7 bits per byte, low bits first, the high bit
// set on every byte but the last. Nothing follows the join secret.
//
// A join string and a join secret are credentials: they never appear in
// output, logs or errors other than the join strings that jolt cluster init
// and jolt cluster join-string print. ParseJoinString's errors never repeat
// the string.
#pragma once

#include "sec/token.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>

namespace jolt::sec {

inline constexpr std::string_view JoinPrefix = "jolt_join_";
inline constexpr std::uint8_t JoinFormatVersion = 1;
inline constexpr std::size_t JoinSecretSize = 32;

struct JoinString {
    Role role = Role::developer;
    std::string scheduler_url;              // https://<advertise address>:<port>
    std::string cache_url;                  // https://<advertise address>:<port>
    std::array<std::uint8_t, 32> ca_hash{};  // SHA-256 of the CA certificate's DER
    std::string secret;                     // JoinSecretSize bytes
};

// A new join secret: 256 bits from the OS's secure random source.
std::string NewJoinSecret();

std::string EncodeJoinString(const JoinString& j);

// The join string s, or why it isn't a well-formed one of a format version
// this Jolt knows; the error never contains s or any part of it.
std::variant<JoinString, std::string> ParseJoinString(std::string_view s);

}  // namespace jolt::sec
