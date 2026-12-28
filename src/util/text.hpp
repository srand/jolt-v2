// Small functions on strings that several areas need.
#pragma once

#include <gopp/base.hpp>

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace jolt::util {

// ASCII letters in the other case.
std::string Lower(std::string_view s);
std::string Upper(std::string_view s);

// Without the white space around it.
std::string_view Trim(std::string_view s);
// The same within a line: only blanks and "\r" are white space.
std::string_view TrimBlanks(std::string_view s);
std::string_view TrimRightBlanks(std::string_view s);

// The lines of a text without their "\r", if it isn't empty.
std::vector<std::string> Lines(std::string_view text);
// Every line, without the blanks and "\r" at its end.
std::vector<std::string> LinesTrimmed(std::string_view text);

// The bytes in lower-case hexadecimal, and the SHA-256 of data so.
std::string Hex(std::span<const gopp::byte> bytes);
std::string Sha256Hex(std::string_view data);
// Whether s is n lower-case hexadecimal digits.
bool IsHex(std::string_view s, std::size_t n);

// Whether s is an identifier in lower case, as a secret's name is
// (SANDBOX-007).
bool IsLowerIdentifier(std::string_view s);

// s as a JSON string, in its quotes.
std::string JsonQuote(std::string_view s);

// text with each of values in it replaced by ****, the longest first, so
// that no part of a value that holds another is left (SANDBOX-007).
std::string Redact(std::string text, std::vector<std::string> values);

// 16 hexadecimal digits, for the names of temporary files and directories.
std::string RandomSuffix();

}  // namespace jolt::util
