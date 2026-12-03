#include "sec/token.hpp"

#include "ident/hash.hpp"

#include <gopp/crypto/rand.hpp>
#include <gopp/encoding/base64.hpp>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>
#include <sstream>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace jolt::sec {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view Header = "jolt-token-store 1";
constexpr std::string_view Base64Url = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::string hashOf(std::string_view token) { return ident::Hex(ident::HashBytes(token)); }

std::int64_t toSeconds(Time t) { return std::chrono::duration_cast<std::chrono::seconds>(t.time_since_epoch()).count(); }
Time fromSeconds(std::int64_t s) { return Time(std::chrono::duration_cast<Time::duration>(std::chrono::seconds(s))); }

template <class T>
std::optional<T> parseNumber(std::string_view s) {
    T v{};
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || p != s.data() + s.size() || s.empty()) return std::nullopt;
    return v;
}

std::vector<std::string_view> fields(std::string_view line) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && line[i] == ' ') ++i;
        std::size_t j = i;
        while (j < line.size() && line[j] != ' ') ++j;
        if (j > i) out.push_back(line.substr(i, j - i));
        i = j;
    }
    return out;
}

struct StoredToken {
    std::string id;
    Role role = Role::developer;
    Time created{};
    std::string hash;  // hex
    std::optional<Time> revoked;
};

struct StoreData {
    std::uint64_t next = 1;
    std::vector<StoredToken> tokens;
};

std::optional<std::string> readFile(const fs::path& p, bool& missing) {
    missing = false;
    std::ifstream f(p, std::ios::binary);
    if (!f) {
        missing = !fs::exists(p);
        return std::nullopt;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    if (f.bad()) return std::nullopt;
    return ss.str();
}

// The store's content, or an error naming the file and the line.
std::variant<StoreData, std::string> parseStore(const fs::path& file, std::string_view text) {
    StoreData d;
    std::size_t lineNo = 0;
    std::set<std::string> ids, hashes;
    bool sawNext = false;
    while (!text.empty()) {
        auto nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view() : text.substr(nl + 1);
        ++lineNo;
        auto bad = [&] { return std::format("{}:{}: not a valid token store line", file.string(), lineNo); };
        if (lineNo == 1) {
            if (line != Header) return std::format("{} isn't a token store", file.string());
            continue;
        }
        if (line.empty()) continue;
        auto f = fields(line);
        if (f.size() == 2 && f[0] == "next" && !sawNext) {
            auto n = parseNumber<std::uint64_t>(f[1]);
            if (!n) return bad();
            d.next = *n;
            sawNext = true;
            continue;
        }
        if (f.size() != 4 && !(f.size() == 6 && f[4] == "revoked")) return bad();
        StoredToken t;
        t.id = std::string(f[0]);
        auto role = ParseRole(f[1]);
        auto created = parseNumber<std::int64_t>(f[2]);
        if (!t.id.starts_with("t-") || !role || !created || f[3].size() != 64) return bad();
        t.role = *role;
        t.created = fromSeconds(*created);
        t.hash = std::string(f[3]);
        if (f.size() == 6) {
            auto revoked = parseNumber<std::int64_t>(f[5]);
            if (!revoked) return bad();
            t.revoked = fromSeconds(*revoked);
        }
        if (!ids.insert(t.id).second || !hashes.insert(t.hash).second) return bad();
        d.tokens.push_back(std::move(t));
    }
    if (lineNo == 0) return std::format("{} isn't a token store", file.string());
    return d;
}

std::string encodeStore(const StoreData& d) {
    std::string out(Header);
    out += std::format("\nnext {}\n", d.next);
    for (const auto& t : d.tokens) {
        out += std::format("{} {} {} {}", t.id, RoleName(t.role), toSeconds(t.created), t.hash);
        if (t.revoked) out += std::format(" revoked {}", toSeconds(*t.revoked));
        out += '\n';
    }
    return out;
}

std::string errnoText(int e) { return std::strerror(e); }

// Writes data to p at once: aside, then renamed over it. Mode 0600.
std::optional<std::string> replaceFile(const fs::path& p, std::string_view data) {
    fs::path tmp = p;
    tmp += std::format(".tmp-{}", ::getpid());
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return std::format("can't write {}: {}", tmp.string(), errnoText(errno));
    std::size_t done = 0;
    while (done < data.size()) {
        ssize_t n = ::write(fd, data.data() + done, data.size() - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            int e = errno;
            ::close(fd);
            ::unlink(tmp.c_str());
            return std::format("can't write {}: {}", tmp.string(), errnoText(e));
        }
        done += static_cast<std::size_t>(n);
    }
    if (::fsync(fd) != 0 || ::close(fd) != 0) {
        int e = errno;
        ::unlink(tmp.c_str());
        return std::format("can't write {}: {}", tmp.string(), errnoText(e));
    }
    if (::rename(tmp.c_str(), p.c_str()) != 0) {
        int e = errno;
        ::unlink(tmp.c_str());
        return std::format("can't write {}: {}", p.string(), errnoText(e));
    }
    return std::nullopt;
}

fs::path sidecar(const fs::path& store, std::string_view suffix) {
    fs::path p = store;
    p += suffix;
    return p;
}

// An exclusive lock on <store>.lock for one change, which creates the
// store's directory (mode 0700) if needed.
class ChangeLock {
public:
    explicit ChangeLock(const fs::path& store) {
        std::error_code ec;
        fs::path dir = store.parent_path();
        if (!dir.empty() && !fs::exists(dir, ec)) {
            fs::create_directories(dir, ec);
            if (ec) {
                error_ = std::format("can't create {}: {}", dir.string(), ec.message());
                return;
            }
            fs::permissions(dir, fs::perms::owner_all, ec);
        }
        fs::path lock = sidecar(store, ".lock");
        fd_ = ::open(lock.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd_ < 0) {
            error_ = std::format("can't open {}: {}", lock.string(), errnoText(errno));
            return;
        }
        while (::flock(fd_, LOCK_EX) != 0) {
            if (errno != EINTR) {
                error_ = std::format("can't lock {}: {}", lock.string(), errnoText(errno));
                return;
            }
        }
    }
    ~ChangeLock() {
        if (fd_ >= 0) ::close(fd_);
    }
    ChangeLock(const ChangeLock&) = delete;
    ChangeLock& operator=(const ChangeLock&) = delete;
    const std::optional<std::string>& Error() const { return error_; }

private:
    int fd_ = -1;
    std::optional<std::string> error_;
};

// The store in file, empty if it doesn't exist.
std::variant<StoreData, std::string> loadStore(const fs::path& file) {
    bool missing = false;
    auto text = readFile(file, missing);
    if (!text) {
        if (missing) return StoreData{};
        return std::format("can't read {}: {}", file.string(), errnoText(errno));
    }
    return parseStore(file, *text);
}

std::map<std::string, Time> readLastUse(const fs::path& store) {
    std::map<std::string, Time> out;
    bool missing = false;
    auto text = readFile(sidecar(store, ".last-use"), missing);
    if (!text) return out;
    std::istringstream in(*text);
    std::string line;
    while (std::getline(in, line)) {
        auto f = fields(line);
        if (f.size() != 2) continue;
        if (auto s = parseNumber<std::int64_t>(f[1])) out[std::string(f[0])] = fromSeconds(*s);
    }
    return out;
}

TokenInfo infoOf(const StoredToken& t) { return TokenInfo{t.id, t.role, t.created, std::nullopt}; }

// Runs change on the store under its lock and writes the result.
template <class T, class F>
Result<T> change(const fs::path& file, F&& fn) {
    ChangeLock lock(file);
    if (lock.Error()) return StoreError{*lock.Error()};
    auto loaded = loadStore(file);
    if (auto* e = std::get_if<std::string>(&loaded)) return StoreError{*e};
    StoreData d = std::move(std::get<StoreData>(loaded));
    Result<T> r = fn(d);
    if (std::holds_alternative<StoreError>(r)) return r;
    if (auto err = replaceFile(file, encodeStore(d))) return StoreError{*err};
    return r;
}

}  // namespace

std::string_view RoleName(Role r) {
    switch (r) {
        case Role::developer: return "developer";
        case Role::ci: return "ci";
        case Role::worker: return "worker";
    }
    return "developer";
}

std::optional<Role> ParseRole(std::string_view s) {
    if (s == "developer") return Role::developer;
    if (s == "ci") return Role::ci;
    if (s == "worker") return Role::worker;
    return std::nullopt;
}

std::string NewToken() {
    std::array<gopp::byte, 32> bits{};
    gopp::rand::Read(bits);
    gopp::string enc = gopp::base64::RawURLEncoding.EncodeToString(bits);
    return std::string(TokenPrefix) + std::string(enc.view());
}

bool IsToken(std::string_view s) {
    if (s.size() != TokenLength || !s.starts_with(TokenPrefix)) return false;
    std::string_view body = s.substr(TokenPrefix.size());
    for (char c : body) {
        if (Base64Url.find(c) == std::string_view::npos) return false;
    }
    // 43 characters carry 258 bits: the last one's two low bits must be 0.
    return (Base64Url.find(body.back()) & 3) == 0;
}

Result<TokenStore::Created> TokenStore::Create(Role role, Time now) {
    std::string token = NewToken();
    return change<Created>(file_, [&](StoreData& d) -> Result<Created> {
        StoredToken t{std::format("t-{}", d.next++), role, std::chrono::floor<std::chrono::seconds>(now), hashOf(token), std::nullopt};
        d.tokens.push_back(t);
        return Created{token, infoOf(t)};
    });
}

Result<TokenInfo> TokenStore::Import(Role role, std::string_view token, Time now) {
    if (!IsToken(token)) {
        return StoreError{"that isn't a token: a token is jolt_ followed by 43 base64url characters"};
    }
    std::string hash = hashOf(token);
    return change<TokenInfo>(file_, [&](StoreData& d) -> Result<TokenInfo> {
        for (const auto& t : d.tokens) {
            if (t.hash == hash) {
                return StoreError{std::format("{} already holds that token, as {}{}", file_.string(), t.id, t.revoked ? " (revoked)" : "")};
            }
        }
        StoredToken t{std::format("t-{}", d.next++), role, std::chrono::floor<std::chrono::seconds>(now), hash, std::nullopt};
        d.tokens.push_back(t);
        return infoOf(t);
    });
}

Result<std::vector<TokenInfo>> TokenStore::List() const {
    auto loaded = loadStore(file_);
    if (auto* e = std::get_if<std::string>(&loaded)) return StoreError{*e};
    auto lastUse = readLastUse(file_);
    std::vector<TokenInfo> out;
    for (const auto& t : std::get<StoreData>(loaded).tokens) {
        if (t.revoked) continue;
        TokenInfo i = infoOf(t);
        if (auto it = lastUse.find(t.id); it != lastUse.end()) i.last_use = it->second;
        out.push_back(std::move(i));
    }
    return out;
}

Result<TokenInfo> TokenStore::Revoke(std::string_view id, Time now) {
    return change<TokenInfo>(file_, [&](StoreData& d) -> Result<TokenInfo> {
        auto it = std::find_if(d.tokens.begin(), d.tokens.end(), [&](const StoredToken& t) { return t.id == id; });
        if (it == d.tokens.end()) return StoreError{std::format("{} has no token {}", file_.string(), id)};
        if (it->revoked) return StoreError{std::format("{} is already revoked", it->id)};
        it->revoked = std::chrono::floor<std::chrono::seconds>(now);
        return infoOf(*it);
    });
}


std::string_view RefusalMessage(Refusal r) {
    switch (r) {
        case Refusal::missing: return "no token: the request has no authorization: Bearer <token> metadata";
        case Refusal::malformed: return "the token is malformed";
        case Refusal::unknown:
        case Refusal::revoked: return "the token is unknown or revoked";
    }
    return "the token is refused";
}

Verifier::Verifier(fs::path store, Options options) : store_(std::move(store)), options_(std::move(options)) {
    if (!options_.now) options_.now = [] { return std::chrono::system_clock::now(); };
    std::lock_guard g(mu_);
    lastUse_ = readLastUse(store_);
    refresh();
}

Verifier::~Verifier() = default;

void Verifier::refresh() {
    struct stat st{};
    std::optional<std::tuple<std::uintmax_t, std::int64_t, std::uint64_t>> stamp;
    if (::stat(store_.c_str(), &st) == 0) {
        stamp = std::tuple{static_cast<std::uintmax_t>(st.st_size),
                           static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec,
                           static_cast<std::uint64_t>(st.st_ino)};
    }
    // A store that couldn't be read is tried again on every request, since
    // what fixes it, such as its permissions, may not change its stamp.
    if (loaded_ && failure_.empty() && stamp == stamp_) return;
    bool first = !loaded_;
    loaded_ = true;
    stamp_ = stamp;
    auto loaded = loadStore(store_);
    byHash_.clear();
    if (auto* e = std::get_if<std::string>(&loaded)) {
        // Fail closed: a store that can't be read refuses every token.
        if (options_.log && *e != failure_) {
            options_.log(std::format("token store {} can't be used, refusing every token: {}", store_.string(), *e));
        }
        failure_ = *e;
        return;
    }
    failure_.clear();
    std::size_t active = 0;
    for (const auto& t : std::get<StoreData>(loaded).tokens) {
        byHash_[t.hash] = Entry{t.id, t.role, t.revoked.has_value()};
        if (!t.revoked) ++active;
    }
    if (options_.log) {
        options_.log(std::format("{} token store {}: {} token{}", first ? "loaded" : "reloaded", store_.string(), active,
                                 active == 1 ? "" : "s"));
    }
}

void Verifier::recordUse(const std::string& id) {
    // Written at most once a minute per token, so that a busy server
    // doesn't rewrite the file on every request.
    Time now = options_.now();
    auto it = lastUse_.find(id);
    if (it != lastUse_.end() && now >= it->second && now - it->second < std::chrono::minutes(1)) return;
    lastUse_[id] = std::chrono::floor<std::chrono::seconds>(now);
    std::string out;
    for (const auto& [i, t] : lastUse_) out += std::format("{} {}\n", i, toSeconds(t));
    replaceFile(sidecar(store_, ".last-use"), out);  // best effort: last use is informational
}

Verified Verifier::Verify(std::string_view token) {
    if (token.empty()) return Refused{Refusal::missing, std::nullopt};
    if (!IsToken(token)) return Refused{Refusal::malformed, std::nullopt};
    std::string hash = hashOf(token);
    std::lock_guard g(mu_);
    refresh();
    auto it = byHash_.find(hash);
    if (it == byHash_.end()) return Refused{Refusal::unknown, std::nullopt};
    if (it->second.revoked) return Refused{Refusal::revoked, it->second.id};
    recordUse(it->second.id);
    return Identity{it->second.id, it->second.role};
}

Verified Verifier::VerifyAuthorization(const std::vector<std::string>& values) {
    if (values.empty()) return Refused{Refusal::missing, std::nullopt};
    if (values.size() != 1) return Refused{Refusal::malformed, std::nullopt};
    std::string_view v = values[0];
    constexpr std::string_view bearer = "Bearer ";
    if (!v.starts_with(bearer)) return Refused{Refusal::malformed, std::nullopt};
    return Verify(v.substr(bearer.size()));
}

}  // namespace jolt::sec
