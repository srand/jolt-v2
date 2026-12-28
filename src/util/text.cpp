#include "util/text.hpp"

#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/hex.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <random>

namespace jolt::util {

namespace {

bool blank(char c) { return c == ' ' || c == '\t' || c == '\r'; }
bool space(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }

template <class Pred>
std::string_view trimRight(std::string_view s, Pred white) {
    while (!s.empty() && white(s.back())) s.remove_suffix(1);
    return s;
}

template <class Pred>
std::string_view trim(std::string_view s, Pred white) {
    while (!s.empty() && white(s.front())) s.remove_prefix(1);
    return trimRight(s, white);
}

// Calls line with each line of text; the end of the last one needs no "\n".
template <class Fn>
void eachLine(std::string_view text, Fn line) {
    for (std::size_t k = 0; k < text.size();) {
        std::size_t nl = std::min(text.find('\n', k), text.size());
        line(text.substr(k, nl - k));
        k = nl + 1;
    }
}

}  // namespace

std::string Lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string Upper(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

std::string_view Trim(std::string_view s) { return trim(s, space); }
std::string_view TrimBlanks(std::string_view s) { return trim(s, blank); }
std::string_view TrimRightBlanks(std::string_view s) { return trimRight(s, blank); }

std::vector<std::string> Lines(std::string_view text) {
    std::vector<std::string> out;
    eachLine(text, [&](std::string_view l) {
        if (l.ends_with('\r')) l.remove_suffix(1);
        if (!l.empty()) out.emplace_back(l);
    });
    return out;
}

std::vector<std::string> LinesTrimmed(std::string_view text) {
    std::vector<std::string> out;
    eachLine(text, [&](std::string_view l) { out.emplace_back(trimRight(l, [](char c) { return c == '\r' || c == ' '; })); });
    return out;
}

std::string Hex(std::span<const gopp::byte> bytes) { return gopp::hex::EncodeToString(bytes).str(); }

std::string Sha256Hex(std::string_view data) { return Hex(gopp::sha256::Sum256(data)); }

bool IsHex(std::string_view s, std::size_t n) {
    return s.size() == n && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

bool IsLowerIdentifier(std::string_view s) {
    auto letter = [](char c) { return std::islower(static_cast<unsigned char>(c)) || c == '_'; };
    if (s.empty() || !letter(s[0])) return false;
    return std::all_of(s.begin(), s.end(), [&](char c) { return letter(c) || std::isdigit(static_cast<unsigned char>(c)); });
}

std::string JsonQuote(std::string_view s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (c < 0x20) o += std::format("\\u{:04x}", c);
            else o += static_cast<char>(c);
        }
    }
    return o + "\"";
}

std::string Redact(std::string text, std::vector<std::string> values) {
    std::sort(values.begin(), values.end(), [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    for (const auto& v : values) {
        if (v.empty()) continue;
        for (std::size_t at = 0; (at = text.find(v, at)) != std::string::npos; at += 4) text.replace(at, v.size(), "****");
    }
    return text;
}

std::string RandomSuffix() {
    static thread_local std::mt19937_64 rng(std::random_device{}());
    return std::format("{:016x}", rng());
}

}  // namespace jolt::util
