#include "cxx/archive.hpp"

#include "util/errors.hpp"
#include "util/files.hpp"

#include <gopp/os.hpp>

#include <format>
#include <string_view>

namespace jolt::cxx {

bool SettleArchive(std::string& content) {
    constexpr std::string_view magic = "!<arch>\n", date = "0           ", owner = "0     ", mode = "100644  ";
    constexpr std::size_t header = 60;
    if (!content.starts_with(magic)) return false;
    std::string out = content;
    for (std::size_t at = magic.size(); at < out.size();) {
        if (out.size() - at < header || out.compare(at + 58, 2, "`\n") != 0) return false;
        std::size_t size = 0;
        for (char c : std::string_view(out).substr(at + 48, 10)) {
            if (c == ' ') break;
            if (c < '0' || c > '9') return false;
            size = size * 10 + static_cast<std::size_t>(c - '0');
        }
        out.replace(at + 16, date.size(), date);
        out.replace(at + 28, owner.size(), owner);
        out.replace(at + 34, owner.size(), owner);
        out.replace(at + 40, mode.size(), mode);
        if (size > out.size() - at - header) return false;
        at += header + size + size % 2;
    }
    if (out == content) return false;
    content = std::move(out);
    return true;
}

std::optional<std::string> SettleArchiveFile(const std::string& path) {
    auto text = util::ReadFile(path);
    if (!text) return std::format("{}: can't read the archive", path);
    if (!SettleArchive(*text)) return std::nullopt;
    if (auto err = gopp::os::WriteFile(path, std::string_view(*text), 0644)) return std::format("{}: can't write the archive: {}", path, util::ErrnoText(err));
    return std::nullopt;
}

}  // namespace jolt::cxx
