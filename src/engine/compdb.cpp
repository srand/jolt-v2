#include "engine/compdb.hpp"
#include "files/paths.hpp"

#include <gopp/os.hpp>

#include <format>
#include <random>
#include <set>
#include <tuple>

namespace jolt::engine {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

std::string quote(std::string_view s) {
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

std::string errText(const gopp::error& err) { return err ? std::string(err.Error().view()) : std::string(); }

std::string suffix() {
    static thread_local std::mt19937_64 rng(std::random_device{}());
    return std::format("{:016x}", rng());
}

bool isDir(const std::string& p) {
    auto [fi, err] = os::Stat(p);
    return !err && fi->IsDir();
}

}  // namespace

std::string CompdbJson(const std::vector<CompdbEntry>& entries) {
    if (entries.empty()) return "[]\n";
    std::string s = "[\n";
    for (std::size_t k = 0; k < entries.size(); ++k) {
        const CompdbEntry& e = entries[k];
        s += "  {\n";
        s += "    \"directory\": " + quote(e.directory) + ",\n";
        s += "    \"file\": " + quote(e.file) + ",\n";
        s += "    \"arguments\": [";
        for (std::size_t a = 0; a < e.arguments.size(); ++a) s += (a ? ", " : "") + quote(e.arguments[a]);
        s += "],\n";
        s += "    \"output\": " + quote(e.output) + "\n";
        s += k + 1 < entries.size() ? "  },\n" : "  }\n";
    }
    return s + "]\n";
}

std::optional<std::string> CompdbOutputError(const std::string& given, const std::string& path) {
    if (isDir(path)) return std::format("-o {}: it is a directory", given);
    const std::string dir = filepath::Dir(path).str();
    if (!isDir(dir)) return std::format("-o {}: its directory {} doesn't exist", given, dir);
    return std::nullopt;
}

std::optional<std::string> ReplaceFile(const std::string& path, std::string_view text) {
    // A new file beside it, renamed over it once written whole.
    const std::string tmp = std::format("{}.{}.tmp", path, suffix());
    if (auto err = os::WriteFile(tmp, text, 0666)) return std::format("{}: {}", tmp, errText(err));
    if (auto err = os::Rename(tmp, path)) {
        (void)os::Remove(tmp);
        return std::format("{}: {}", path, errText(err));
    }
    return std::nullopt;
}

std::optional<std::string> PlaceCompdb(cache::LocalCache& cache, const std::string& dir, const std::vector<CompdbPlacement>& placements) {
    const std::string next = std::format("{}.{}.new", dir, suffix());
    (void)os::RemoveAll(next);
    auto failed = [&](std::string why) -> std::optional<std::string> {
        (void)os::RemoveAll(next);
        return why;
    };
    if (auto err = os::MkdirAll(next, 0777)) return failed(std::format("{}: {}", next, errText(err)));
    std::set<std::tuple<int, std::string, std::string, std::string>> done;
    // The files placed by hard link to the local cache's, by artifact.
    std::vector<std::pair<std::string, cache::LocalCache::Linked>> linked;
    for (const auto& p : placements) {
        if (!done.emplace(static_cast<int>(p.kind), p.at, p.fp, p.path).second) continue;
        const std::string to = filepath::Join(next, p.at).str();
        std::optional<std::string> e;
        switch (p.kind) {
        case CompdbPlacement::Kind::artifact: {
            std::vector<cache::LocalCache::Linked> l;
            if (auto err = os::MkdirAll(to, 0777)) e = std::format("{}: {}", to, errText(err));
            else e = cache.ExtractFile(p.fp, "", to, cache::LocalCache::Place::out, &l);
            for (auto& x : l) linked.emplace_back(p.fp, std::move(x));
            break;
        }
        case CompdbPlacement::Kind::file: {
            if (auto [fi, err] = os::Lstat(to); !err) break;  // an artifact placed it already
            std::vector<cache::LocalCache::Linked> l;
            e = cache.ExtractFile(p.fp, p.path, to, cache::LocalCache::Place::out, &l);
            for (auto& x : l) linked.emplace_back(p.fp, std::move(x));
            break;
        }
        case CompdbPlacement::Kind::link:
            if (auto [fi, err] = os::Lstat(to); !err) break;
            os::MkdirAll(filepath::Dir(to).str(), 0777);
            if (auto err = os::Symlink(p.path, to)) e = std::format("{}: {}", to, errText(err));
            break;
        case CompdbPlacement::Kind::text:
            os::MkdirAll(filepath::Dir(to).str(), 0777);
            if (auto err = os::WriteFile(to, p.path, 0666)) e = std::format("{}: {}", to, errText(err));
            break;
        case CompdbPlacement::Kind::tree:
            e = cache.PlaceTree(p.path, to);
            break;
        case CompdbPlacement::Kind::dir:
            if (auto err = os::MkdirAll(to, 0777)) e = std::format("{}: {}", to, errText(err));
            break;
        }
        if (e) return failed(*e);
    }
    // The new directory replaces the old one: removed first, then renamed
    // into its place. The old one's hard links are removed one by one
    // first, as emptying .jolt/out does, so that the local cache records
    // the change time each removal gives its file and doesn't hash it
    // again (CACHE-001 rule 11).
    const std::string links = dir + ".links";
    if (auto [data, err] = os::ReadFile(links); !err) {
        std::string_view text = gopp::asStringView(data);
        std::vector<std::string_view> fields;
        for (std::size_t k = 0; k < text.size();) {
            std::size_t end = text.find('\0', k);
            if (end == std::string_view::npos) break;
            fields.push_back(text.substr(k, end - k));
            k = end + 1;
        }
        for (std::size_t k = 0; k + 3 <= fields.size(); k += 3) {
            cache.RemovePlaced(std::string(fields[k]), cache::LocalCache::Linked{std::string(fields[k + 1]), filepath::Join(dir, std::string(fields[k + 2])).str()});
        }
    }
    (void)os::Remove(links);
    if (auto err = os::RemoveAll(dir)) return failed(std::format("{}: {}", dir, errText(err)));
    if (auto err = os::Rename(next, dir)) return failed(std::format("{}: {}", dir, errText(err)));
    // Its hard links, by their paths below it: "<fingerprint>\0<path in
    // the artifact>\0<file>\0" each.
    std::string text;
    for (const auto& [fp, l] : linked) {
        if (l.at.size() <= next.size() || !l.at.starts_with(next + "/")) continue;
        text += fp + '\0' + l.path + '\0' + l.at.substr(next.size() + 1) + '\0';
    }
    if (!text.empty()) (void)os::WriteFile(links, text, 0666);
    return std::nullopt;
}

}  // namespace jolt::engine
