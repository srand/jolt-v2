// Length-prefixed strings, "<bytes> <string>\n" each: how the results of the
// import jobs of CMake, Meson and Ninja are kept in the cache (CMAKE-002,
// MESON-002, NINJA-001).
#pragma once

#include <cstddef>
#include <sstream>
#include <string>

namespace jolt::prefixed {

inline void put(std::ostringstream& o, const std::string& s) { o << s.size() << ' ' << s << '\n'; }

// Reads them back; bad once the text isn't what put writes.
struct Reader {
    const std::string& s;
    std::size_t i = 0;
    bool bad = false;
    std::string get() {
        std::size_t space = s.find(' ', i);
        if (bad || space == std::string::npos) {
            bad = true;
            return {};
        }
        std::size_t n = 0;
        for (std::size_t k = i; k < space; ++k) {
            if (s[k] < '0' || s[k] > '9') {
                bad = true;
                return {};
            }
            n = n * 10 + static_cast<std::size_t>(s[k] - '0');
        }
        if (space + 1 + n + 1 > s.size()) {
            bad = true;
            return {};
        }
        std::string out = s.substr(space + 1, n);
        i = space + 1 + n + 1;
        return out;
    }
    std::size_t count() {
        std::string t = get();
        if (t.empty() || t.find_first_not_of("0123456789") != std::string::npos) {
            bad = true;
            return 0;
        }
        return std::stoul(t);
    }
};

}  // namespace jolt::prefixed
