#include "java/maven.hpp"
#include "files/paths.hpp"

#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <memory>
#include <set>

namespace jolt::java {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

std::string hexOf(const std::array<gopp::byte, 32>& sum) {
    std::string out;
    for (auto b : sum) out += std::format("{:02x}", static_cast<unsigned>(b));
    return out;
}

std::string sha256Hex(std::string_view data) { return hexOf(gopp::sha256::Sum256(data)); }

std::optional<std::string> sha256Of(const std::string& file) {
    auto [data, err] = os::ReadFile(file);
    if (err) return std::nullopt;
    return sha256Hex(gopp::asStringView(data));
}

bool validPart(std::string_view p) {
    if (p.empty()) return false;
    for (char c : p) {
        if (std::isspace(static_cast<unsigned char>(c)) || c == ':' || c == '/' || c == '\\') return false;
    }
    return true;
}

std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    std::size_t k = 0;
    while (true) {
        std::size_t at = s.find(sep, k);
        out.push_back(s.substr(k, at == std::string_view::npos ? std::string_view::npos : at - k));
        if (at == std::string_view::npos) break;
        k = at + 1;
    }
    return out;
}

bool hexLower64(std::string_view s) {
    if (s.size() != 64) return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// ---- Maven's ComparableVersion

struct Item;
using ItemPtr = std::shared_ptr<Item>;
struct Item {
    enum class Kind { integer, string, list } kind;
    std::string text;            // integer: digits without leading zeros; string: the qualifier
    std::vector<ItemPtr> items;  // list
};

const std::vector<std::string>& qualifiers() {
    static const std::vector<std::string> q = {"alpha", "beta", "milestone", "rc", "snapshot", "", "sp"};
    return q;
}

std::string comparableQualifier(const std::string& q) {
    const auto& all = qualifiers();
    auto it = std::find(all.begin(), all.end(), q);
    if (it == all.end()) return std::format("{}-{}", all.size(), q);
    return std::to_string(it - all.begin());
}

ItemPtr intItem(std::string digits) {
    std::size_t k = 0;
    while (k + 1 < digits.size() && digits[k] == '0') ++k;
    return std::make_shared<Item>(Item{Item::Kind::integer, digits.substr(k), {}});
}

ItemPtr stringItem(std::string value, bool followedByDigit) {
    if (followedByDigit && value.size() == 1) {
        if (value == "a") value = "alpha";
        else if (value == "b") value = "beta";
        else if (value == "m") value = "milestone";
    }
    if (value == "ga" || value == "final" || value == "release") value = "";
    else if (value == "cr") value = "rc";
    return std::make_shared<Item>(Item{Item::Kind::string, std::move(value), {}});
}

ItemPtr listItem() { return std::make_shared<Item>(Item{Item::Kind::list, {}, {}}); }

bool isNull(const Item& i) {
    switch (i.kind) {
    case Item::Kind::integer: return i.text == "0";
    case Item::Kind::string: return i.text.empty();
    case Item::Kind::list: return i.items.empty();
    }
    return false;
}

void normalize(Item& list) {
    for (std::size_t k = list.items.size(); k-- > 0;) {
        const Item& last = *list.items[k];
        if (isNull(last)) list.items.erase(list.items.begin() + static_cast<std::ptrdiff_t>(k));
        else if (last.kind != Item::Kind::list) break;
    }
}

ItemPtr parseVersion(std::string_view text) {
    std::string version;
    for (char c : text) version += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    ItemPtr root = listItem();
    Item* list = root.get();
    std::vector<Item*> stack = {list};
    bool isDigit = false;
    std::size_t start = 0;
    auto parseItem = [](bool digit, const std::string& buf) { return digit ? intItem(buf) : stringItem(buf, false); };
    auto push = [&] {
        auto l = listItem();
        Item* raw = l.get();
        list->items.push_back(std::move(l));
        list = raw;
        stack.push_back(list);
    };
    for (std::size_t i = 0; i < version.size(); ++i) {
        char c = version[i];
        if (c == '.') {
            if (i == start) list->items.push_back(intItem("0"));
            else list->items.push_back(parseItem(isDigit, version.substr(start, i - start)));
            start = i + 1;
        } else if (c == '-') {
            if (i == start) list->items.push_back(intItem("0"));
            else list->items.push_back(parseItem(isDigit, version.substr(start, i - start)));
            start = i + 1;
            push();
        } else if (c >= '0' && c <= '9') {
            if (!isDigit && i > start) {
                // 1.0.0.X1 < 1.0.0-X2: a qualifier followed by a number.
                if (!list->items.empty()) push();
                list->items.push_back(stringItem(version.substr(start, i - start), true));
                start = i;
                push();
            }
            isDigit = true;
        } else {
            if (isDigit && i > start) {
                list->items.push_back(parseItem(true, version.substr(start, i - start)));
                start = i;
                push();
            }
            isDigit = false;
        }
    }
    if (version.size() > start) {
        if (!isDigit && !list->items.empty()) push();
        list->items.push_back(parseItem(isDigit, version.substr(start)));
    }
    while (!stack.empty()) {
        normalize(*stack.back());
        stack.pop_back();
    }
    return root;
}

int compareInts(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
    int c = a.compare(b);
    return c < 0 ? -1 : c > 0 ? 1 : 0;
}

int compareItems(const Item* a, const Item* b);

// a against nothing.
int compareToNull(const Item& a) {
    switch (a.kind) {
    case Item::Kind::integer: return a.text == "0" ? 0 : 1;
    case Item::Kind::string: {
        int c = comparableQualifier(a.text).compare(comparableQualifier(""));
        return c < 0 ? -1 : c > 0 ? 1 : 0;
    }
    case Item::Kind::list: return a.items.empty() ? 0 : compareToNull(*a.items.front());
    }
    return 0;
}

int compareItems(const Item* a, const Item* b) {
    if (!b) return compareToNull(*a);
    switch (a->kind) {
    case Item::Kind::integer:
        if (b->kind == Item::Kind::integer) return compareInts(a->text, b->text);
        return 1;
    case Item::Kind::string:
        if (b->kind == Item::Kind::string) {
            int c = comparableQualifier(a->text).compare(comparableQualifier(b->text));
            return c < 0 ? -1 : c > 0 ? 1 : 0;
        }
        return -1;
    case Item::Kind::list:
        if (b->kind == Item::Kind::integer) return -1;
        if (b->kind == Item::Kind::string) return 1;
        for (std::size_t k = 0; k < std::max(a->items.size(), b->items.size()); ++k) {
            const Item* l = k < a->items.size() ? a->items[k].get() : nullptr;
            const Item* r = k < b->items.size() ? b->items[k].get() : nullptr;
            int result = !l ? (!r ? 0 : -compareToNull(*r)) : compareItems(l, r);
            if (result != 0) return result;
        }
        return 0;
    }
    return 0;
}

std::string jsonString(std::string_view s) {
    std::string out = "\"";
    for (char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\t': out += "\\t"; break;
        case '\r': out += "\\r"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) out += std::format("\\u{:04x}", static_cast<unsigned>(c));
            else out += c;
        }
    }
    return out + "\"";
}

}  // namespace

std::string Coordinate::ArtifactDir() const {
    std::string g = group;
    std::replace(g.begin(), g.end(), '.', '/');
    return g + "/" + artifact;
}

std::string Coordinate::VersionDir() const { return ArtifactDir() + "/" + version; }

std::string Coordinate::JarPath() const {
    return std::format("{}/{}-{}{}.jar", VersionDir(), artifact, version, classifier.empty() ? std::string() : "-" + classifier);
}

std::optional<Coordinate> ParseCoordinate(std::string_view text, bool versionless) {
    auto parts = split(text, ':');
    if (parts.size() != 3 && !(versionless && parts.size() == 2)) return std::nullopt;
    for (auto p : parts) {
        if (!validPart(p)) return std::nullopt;
    }
    Coordinate c;
    c.group = parts[0];
    c.artifact = parts[1];
    if (parts.size() == 3) c.version = parts[2];
    return c;
}

std::optional<Coordinate> ParseKey(std::string_view key) {
    auto parts = split(key, ':');
    if (parts.size() != 3 && parts.size() != 4) return std::nullopt;
    for (auto p : parts) {
        if (!validPart(p)) return std::nullopt;
    }
    Coordinate c;
    c.group = parts[0];
    c.artifact = parts[1];
    c.version = parts[2];
    if (parts.size() == 4) c.classifier = parts[3];
    return c;
}

bool IsSnapshot(std::string_view version) { return version.ends_with("-SNAPSHOT"); }

bool IsRange(std::string_view version) {
    return version.find_first_of("[]()") != std::string_view::npos || (version.find(',') != std::string_view::npos);
}

int CompareVersions(std::string_view a, std::string_view b) {
    auto x = parseVersion(a), y = parseVersion(b);
    return compareItems(x.get(), y.get());
}

bool VersionRange::Contains(std::string_view v) const {
    for (const auto& i : intervals) {
        bool ok = true;
        if (!i.lower.empty()) {
            int c = CompareVersions(v, i.lower);
            ok = ok && (i.lower_closed ? c >= 0 : c > 0);
        }
        if (!i.upper.empty()) {
            int c = CompareVersions(v, i.upper);
            ok = ok && (i.upper_closed ? c <= 0 : c < 0);
        }
        if (ok) return true;
    }
    return false;
}

std::optional<VersionRange> ParseRange(std::string_view text) {
    VersionRange r;
    std::size_t k = 0;
    auto trim = [](std::string_view s) {
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
        return s;
    };
    while (k < text.size()) {
        while (k < text.size() && (text[k] == ',' || std::isspace(static_cast<unsigned char>(text[k])))) ++k;
        if (k >= text.size()) break;
        if (text[k] != '[' && text[k] != '(') return std::nullopt;
        const bool lowerClosed = text[k] == '[';
        std::size_t end = text.find_first_of("])", k);
        if (end == std::string_view::npos) return std::nullopt;
        const bool upperClosed = text[end] == ']';
        std::string_view inside = text.substr(k + 1, end - k - 1);
        VersionRange::Interval i;
        i.lower_closed = lowerClosed;
        i.upper_closed = upperClosed;
        if (auto comma = inside.find(','); comma == std::string_view::npos) {
            // [1.5]: exactly that version.
            if (!lowerClosed || !upperClosed || trim(inside).empty()) return std::nullopt;
            i.lower = i.upper = std::string(trim(inside));
        } else {
            i.lower = std::string(trim(inside.substr(0, comma)));
            i.upper = std::string(trim(inside.substr(comma + 1)));
            if (i.upper.find(',') != std::string::npos) return std::nullopt;
        }
        r.intervals.push_back(std::move(i));
        k = end + 1;
    }
    if (r.intervals.empty()) return std::nullopt;
    return r;
}

std::optional<EntryError> CheckEntries(const std::vector<std::string>& artifacts, const std::vector<std::string>& boms,
                                       const std::vector<std::string>& exclusions) {
    std::map<std::string, std::size_t> seen;
    for (std::size_t list = 0; list < 2; ++list) {
        const auto& entries = list == 0 ? artifacts : boms;
        for (std::size_t k = 0; k < entries.size(); ++k) {
            const std::string& e = entries[k];
            auto c = ParseCoordinate(e, list == 0);
            if (!c) {
                return EntryError{list, k,
                                  std::format("the entry \"{}\" isn't of the form <groupId>:<artifactId>:<version>{}", e,
                                              list == 0 ? " or <groupId>:<artifactId>" : "")};
            }
            if (IsSnapshot(c->version)) {
                return EntryError{list, k, std::format("the entry \"{}\" has a -SNAPSHOT version, which can't be pinned by its hash", e)};
            }
            if (IsRange(c->version)) {
                return EntryError{list, k, std::format("the entry \"{}\" has a version range; write one version, which jolt generate maven.lock pins", e)};
            }
            if (list == 0 && c->version.empty() && boms.empty()) {
                return EntryError{list, k, std::format("the entry \"{}\" has no version, and the toolchain sets no boms to manage it", e)};
            }
            if (list == 0) {
                if (auto [it, added] = seen.emplace(c->GA(), k); !added) {
                    return EntryError{list, k, std::format("the entry \"{}\" names {} again, as \"{}\" does", e, c->GA(), artifacts[it->second])};
                }
            }
        }
    }
    for (std::size_t k = 0; k < exclusions.size(); ++k) {
        const std::string& e = exclusions[k];
        auto parts = split(e, ':');
        if (parts.size() != 2 || !validPart(parts[0]) || !validPart(parts[1])) {
            return EntryError{2, k, std::format("the exclusion \"{}\" isn't of the form <groupId>:<artifactId>", e)};
        }
        if (auto it = seen.find(e); it != seen.end()) {
            return EntryError{2, k, std::format("the exclusion \"{}\" is also an entry of artifacts, \"{}\"", e, artifacts[it->second])};
        }
    }
    return std::nullopt;
}

std::string InputHash(std::vector<std::string> artifacts, std::vector<std::string> boms, std::vector<std::string> exclusions) {
    std::string text;
    for (auto* list : {&artifacts, &boms, &exclusions}) {
        std::sort(list->begin(), list->end());
        text += list == &artifacts ? "artifacts\n" : list == &boms ? "boms\n" : "exclusions\n";
        for (const auto& e : *list) text += e + "\n";
    }
    return sha256Hex(text);
}

const LockEntry* Lock::Find(std::string_view ga) const {
    const LockEntry* found = nullptr;
    for (const auto& [key, e] : entries) {
        if (e.coordinate.GA() != ga) continue;
        if (e.coordinate.classifier.empty()) return &e;
        if (!found) found = &e;
    }
    return found;
}

std::vector<std::string> Lock::Closure(const std::vector<std::string>& keys) const {
    std::set<std::string> seen;
    std::vector<std::string> todo = keys;
    while (!todo.empty()) {
        std::string k = std::move(todo.back());
        todo.pop_back();
        if (!seen.insert(k).second) continue;
        if (auto it = entries.find(k); it != entries.end()) {
            for (const auto& d : it->second.deps) todo.push_back(d);
        }
    }
    return {seen.begin(), seen.end()};
}

std::string LockError::String() const {
    if (line > 0) return std::format("line {}: {}", line, message);
    if (!field.empty()) return std::format("{}: {}", field, message);
    return message;
}

std::variant<Lock, LockError> ParseLock(std::string_view text) {
    gopp::json::Value v;
    if (auto err = gopp::json::Unmarshal(text, &v)) {
        int line = 1;
        if (const auto* se = gopp::errors::As<gopp::json::SyntaxError>(err)) {
            std::size_t upto = std::min<std::size_t>(static_cast<std::size_t>(std::max<gopp::int64>(se->offset, 0)), text.size());
            line += static_cast<int>(std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(upto), '\n'));
        }
        return LockError{line, {}, std::format("it isn't valid JSON: {}", err.Error().str())};
    }
    if (!v.IsObject()) return LockError{0, "", "it isn't a JSON object"};
    const auto& o = v.AsObject();
    auto version = o.find("version");
    if (version == o.end() || !version->second.IsNumber()) return LockError{0, "version", "it has no format version"};
    if (version->second.AsNumber() != 1) return LockError{0, "version", std::format("its format version is {}, not 1", version->second.AsNumber())};
    Lock lock;
    auto hash = o.find("input_hash");
    if (hash == o.end() || !hash->second.IsString() || !hexLower64(hash->second.AsString().view())) {
        return LockError{0, "input_hash", "it has no input_hash of 64 lower-case hexadecimal characters"};
    }
    lock.input_hash = hash->second.AsString().str();
    auto arts = o.find("artifacts");
    if (arts == o.end() || !arts->second.IsObject()) return LockError{0, "artifacts", "it has no object artifacts"};
    for (const auto& [key, e] : arts->second.AsObject()) {
        const std::string k = key.str();
        const std::string field = "artifacts." + k;
        auto c = ParseKey(k);
        if (!c) return LockError{0, field, "the key isn't <groupId>:<artifactId>:<version>[:<classifier>]"};
        if (!e.IsObject()) return LockError{0, field, "the entry isn't a JSON object"};
        const auto& eo = e.AsObject();
        LockEntry entry;
        entry.coordinate = *c;
        auto sha = eo.find("sha256");
        if (sha == eo.end() || !sha->second.IsString() || !hexLower64(sha->second.AsString().view())) {
            return LockError{0, field + ".sha256", "it isn't 64 lower-case hexadecimal characters"};
        }
        entry.sha256 = sha->second.AsString().str();
        auto deps = eo.find("deps");
        if (deps == eo.end() || !deps->second.IsArray()) return LockError{0, field + ".deps", "it isn't a list of keys"};
        for (const auto& d : deps->second.AsArray()) {
            if (!d.IsString()) return LockError{0, field + ".deps", "it isn't a list of keys"};
            entry.deps.push_back(d.AsString().str());
        }
        lock.entries.emplace(k, std::move(entry));
    }
    for (const auto& [k, e] : lock.entries) {
        for (const auto& d : e.deps) {
            if (!lock.entries.contains(d)) return LockError{0, "artifacts." + k + ".deps", std::format("it names \"{}\", which isn't an entry of the lock", d)};
        }
    }
    return lock;
}

std::string WriteLock(const Lock& lock) {
    std::string out = "{\n  \"artifacts\": {";
    bool first = true;
    for (const auto& [key, e] : lock.entries) {
        out += first ? "\n" : ",\n";
        first = false;
        out += std::format("    {}: {{\n      \"deps\": [", jsonString(key));
        std::vector<std::string> deps = e.deps;
        std::sort(deps.begin(), deps.end());
        deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
        for (std::size_t k = 0; k < deps.size(); ++k) out += std::format("{}\n        {}", k ? "," : "", jsonString(deps[k]));
        out += deps.empty() ? "]," : "\n      ],";
        out += std::format("\n      \"sha256\": {}\n    }}", jsonString(e.sha256));
    }
    out += first ? "}," : "\n  },";
    out += std::format("\n  \"input_hash\": {},\n  \"version\": 1\n}}\n", jsonString(lock.input_hash));
    return out;
}

std::variant<Lock, std::string> CheckLock(const std::optional<std::string>& text, const std::string& toolchain, const std::string& lock_path,
                                          const std::vector<std::string>& artifacts, const std::vector<std::string>& boms,
                                          const std::vector<std::string>& exclusions) {
    auto again = [&](const std::string& why) {
        return std::format("the lock file {} of the java toolchain \"{}\" {}; run jolt generate maven.lock {}", lock_path, toolchain, why, toolchain);
    };
    if (!text) return again("doesn't exist");
    auto parsed = ParseLock(*text);
    if (auto* e = std::get_if<LockError>(&parsed)) return again("can't be read: " + e->String());
    Lock lock = std::get<Lock>(std::move(parsed));
    if (lock.input_hash != InputHash(artifacts, boms, exclusions)) {
        return again("is stale: its input_hash isn't that of the definition's artifacts, boms and exclusions as they are now");
    }
    return lock;
}

std::string RepositoryOf(std::string_view url) {
    std::string v(url);
    while (v.size() > 1 && v.ends_with("/")) v.pop_back();
    return v;
}

bool HttpsUrl(std::string_view url) { return url.starts_with("https://") && url.size() > std::string_view("https://").size(); }

std::optional<std::string> FetchJars(const Lock& lock, const std::string& repository, const std::string& dir, const std::string& tmp,
                                     const download::Options& o, std::vector<std::string>* fetched) {
    const std::string repo = RepositoryOf(repository);
    if (!HttpsUrl(repo)) return std::format("the Maven repository \"{}\" isn't an https:// URL", repository);
    (void)os::MkdirAll(dir, 0777);
    (void)os::MkdirAll(tmp, 0777);
    for (const auto& [key, e] : lock.entries) {
        const Coordinate& c = e.coordinate;
        download::Job j;
        j.method = "GET";
        j.url = repo + "/" + c.JarPath();
        j.redirect = "follow";
        j.sha256 = "";  // checked below, for an error naming both hashes
        j.extract = false;
        j.filename = filepath::Base(c.JarPath()).str();
        if (fetched) fetched->push_back(j.url);
        const std::string file = filepath::Join(tmp, j.filename).str();
        if (auto err = download::Fetch(j, file, o)) return std::format("{} {}: {}", c.Id(), c.version, *err);
        auto sum = sha256Of(file);
        if (!sum) return std::format("{} {}: can't read {}", c.Id(), c.version, file);
        if (*sum != e.sha256) {
            return std::format("{} {}: the jar fetched from {} has the sha256 {}, but the lock expects {}", c.Id(), c.version, j.url, *sum, e.sha256);
        }
        const std::string to = filepath::Join(dir, c.JarPath()).str();
        (void)os::MkdirAll(filepath::Dir(to).str(), 0777);
        if (auto err = os::Rename(file, to)) return std::format("{} {}: can't keep it: {}", c.Id(), c.version, err.Error().str());
    }
    return std::nullopt;
}

}  // namespace jolt::java
