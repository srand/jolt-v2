#include "engine/job_paths.hpp"

#include <cctype>
#include <string_view>

namespace jolt::engine {

namespace {

bool nameChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' || c == '%' || c == '+'; }

bool separates(char c) { return std::isspace(static_cast<unsigned char>(c)) || std::string_view("\"'=,;(@").find(c) != std::string_view::npos; }

// Whether a path can start at s[at].
bool startsPath(const std::string& s, std::size_t at) {
    if (at == 0 || separates(s[at - 1])) return true;
    return at >= 2 && s[at - 2] == '-' && std::isalpha(static_cast<unsigned char>(s[at - 1])) && (at == 2 || separates(s[at - 3]));
}

}  // namespace

std::string AtRealPaths(const std::string& s, const std::vector<PlacedPath>& placed) {
    std::string out;
    std::size_t done = 0;
    for (std::size_t at = s.find('/'); at != std::string::npos; at = s.find('/', at + 1)) {
        if (at < done || !startsPath(s, at)) continue;
        const PlacedPath* found = nullptr;
        for (const auto& p : placed) {
            if (p.at.empty() || s.compare(at, p.at.size(), p.at) != 0) continue;
            const std::size_t end = at + p.at.size();
            if (end < s.size() && nameChar(s[end])) continue;
            if (!found || p.at.size() > found->at.size()) found = &p;
        }
        if (!found) continue;
        out.append(s, done, at - done);
        out += found->path;
        done = at + found->at.size();
    }
    if (done == 0) return s;
    out.append(s, done);
    return out;
}

}  // namespace jolt::engine
