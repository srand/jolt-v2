#include "sec/token.hpp"

#include "ident/hash.hpp"

#include "files/sys.hpp"

#include <gopp/crypto/rand.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/runtime.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <format>
#include <set>
#include <sstream>
#include <system_error>

namespace jolt::sec {

namespace os = gopp::os;
namespace syscall = gopp::syscall;

namespace {

// The errno of a system call's error, EIO for any other.
int codeOf(const gopp::error& err) {
    if (const auto* e = gopp::errors::As<syscall::Errno>(err)) return e->Code;
    return EIO;
}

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
    std::optional<std::string> machine;  // DIST-008
};

// A machine name as the store writes it: %XX for a space, a control
// character, a byte outside ASCII and %.
std::string escapeName(std::string_view s) {
    std::string out;
    for (unsigned char c : s) {
        if (c <= ' ' || c >= 0x7f || c == '%') out += std::format("%{:02X}", c);
        else out += static_cast<char>(c);
    }
    return out;
}

std::optional<std::string> unescapeName(std::string_view s) {
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '%') {
            out += s[i];
            continue;
        }
        if (i + 2 >= s.size()) return std::nullopt;
        int hi = hex(s[i + 1]), lo = hex(s[i + 2]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out += static_cast<char>(hi * 16 + lo);
        i += 2;
    }
    if (out.empty()) return std::nullopt;
    return out;
}

struct StoreData {
    std::uint64_t next = 1;
    std::vector<StoredToken> tokens;
};

// The file's content; or nothing, with missing set if the file doesn't
// exist, and error the errno of why it can't be read.
std::optional<std::string> readFile(const std::string& p, bool& missing, int* error = nullptr) {
    missing = false;
    auto [data, err] = os::ReadFile(p);
    if (err) {
        const int code = codeOf(err);
        missing = code == ENOENT || code == ENOTDIR;
        if (error) *error = code;
        return std::nullopt;
    }
    return std::string(gopp::asStringView(data));
}

// The store's content, or an error naming the file and the line.
std::variant<StoreData, std::string> parseStore(const std::string& file, std::string_view text) {
    StoreData d;
    std::size_t lineNo = 0;
    std::set<std::string> ids, hashes;
    bool sawNext = false;
    while (!text.empty()) {
        auto nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view() : text.substr(nl + 1);
        ++lineNo;
        auto bad = [&] { return std::format("{}:{}: not a valid token store line", file, lineNo); };
        if (lineNo == 1) {
            if (line != Header) return std::format("{} isn't a token store", file);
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
        if (f.size() < 4 || f.size() % 2 != 0) return bad();
        StoredToken t;
        t.id = std::string(f[0]);
        auto role = ParseRole(f[1]);
        auto created = parseNumber<std::int64_t>(f[2]);
        if (!t.id.starts_with("t-") || !role || !created || f[3].size() != 64) return bad();
        t.role = *role;
        t.created = fromSeconds(*created);
        t.hash = std::string(f[3]);
        // Then "machine <name>" and "revoked <time>", each at most once.
        for (std::size_t k = 4; k < f.size(); k += 2) {
            if (f[k] == "revoked" && !t.revoked) {
                auto revoked = parseNumber<std::int64_t>(f[k + 1]);
                if (!revoked) return bad();
                t.revoked = fromSeconds(*revoked);
            } else if (f[k] == "machine" && !t.machine) {
                t.machine = unescapeName(f[k + 1]);
                if (!t.machine) return bad();
            } else {
                return bad();
            }
        }
        if (!ids.insert(t.id).second || !hashes.insert(t.hash).second) return bad();
        d.tokens.push_back(std::move(t));
    }
    if (lineNo == 0) return std::format("{} isn't a token store", file);
    return d;
}

std::string encodeStore(const StoreData& d) {
    std::string out(Header);
    out += std::format("\nnext {}\n", d.next);
    for (const auto& t : d.tokens) {
        out += std::format("{} {} {} {}", t.id, RoleName(t.role), toSeconds(t.created), t.hash);
        if (t.machine) out += std::format(" machine {}", escapeName(*t.machine));
        if (t.revoked) out += std::format(" revoked {}", toSeconds(*t.revoked));
        out += '\n';
    }
    return out;
}

std::string errnoText(int e) { return std::generic_category().message(e); }
std::string errnoText(const gopp::error& err) { return errnoText(codeOf(err)); }

// Writes data to p at once: aside, then renamed over it. Mode 0600. With
// sync, the data is on disk before the rename.
std::optional<std::string> replaceFile(const std::string& p, std::string_view data, bool sync = true) {
    const std::string tmp = p + std::format(".tmp-{}", os::Getpid());
    auto [f, err] = os::OpenFile(tmp, os::O_WRONLY_ | os::O_CREATE_ | os::O_TRUNC_, 0600);
    if (err) return std::format("can't write {}: {}", tmp, errnoText(err));
    if (auto [n, werr] = f->WriteString(data); werr) {
        (void)f->Close();
        (void)os::Remove(tmp);
        return std::format("can't write {}: {}", tmp, errnoText(werr));
    }
    gopp::error serr = sync ? f->Sync() : nullptr;
    gopp::error cerr = f->Close();
    if (serr || cerr) {
        (void)os::Remove(tmp);
        return std::format("can't write {}: {}", tmp, errnoText(serr ? serr : cerr));
    }
    if (auto rerr = os::Rename(tmp, p)) {
        (void)os::Remove(tmp);
        return std::format("can't write {}: {}", p, errnoText(rerr));
    }
    return std::nullopt;
}

std::string sidecar(const std::string& store, std::string_view suffix) { return store + std::string(suffix); }

// An exclusive lock on <store>.lock for one change, which creates the
// store's directory (mode 0700) if needed.
class ChangeLock {
public:
    explicit ChangeLock(const std::string& store) {
        // The store's directory, as std::filesystem::path::parent_path
        // gave it: none for a name without one.
        const auto slash = store.rfind('/');
        std::string dir = slash == std::string::npos ? std::string() : slash == 0 ? std::string("/") : store.substr(0, slash);
        if (!dir.empty() && os::Stat(dir).second) {
            if (auto err = os::MkdirAll(dir, 0777)) {
                error_ = std::format("can't create {}: {}", dir, errnoText(err));
                return;
            }
            (void)os::Chmod(dir, 0700);
        }
        const std::string lock = sidecar(store, ".lock");
        auto [f, err] = os::OpenFile(lock, os::O_RDWR_ | os::O_CREATE_, 0600);
        if (err) {
            error_ = std::format("can't open {}: {}", lock, errnoText(err));
            return;
        }
        file_ = f;
        // Waits as a blocking call, which hands the processor to another
        // thread meanwhile.
        for (;;) {
            auto ferr = files::Flock(*file_, files::LOCK_EX);
            if (!ferr) break;
            if (ferr != syscall::EINTR_) {
                error_ = std::format("can't lock {}: {}", lock, errnoText(ferr));
                return;
            }
        }
    }
    ~ChangeLock() {
        if (file_) (void)file_->Close();
    }
    ChangeLock(const ChangeLock&) = delete;
    ChangeLock& operator=(const ChangeLock&) = delete;
    const std::optional<std::string>& Error() const { return error_; }

private:
    gopp::ptr<os::File> file_;
    std::optional<std::string> error_;
};

// The store in file, empty if it doesn't exist.
std::variant<StoreData, std::string> loadStore(const std::string& file) {
    bool missing = false;
    int error = 0;
    auto text = readFile(file, missing, &error);
    if (!text) {
        if (missing) return StoreData{};
        return std::format("can't read {}: {}", file, errnoText(error));
    }
    return parseStore(file, *text);
}

std::map<std::string, Time> readLastUse(const std::string& store) {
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

TokenInfo infoOf(const StoredToken& t) { return TokenInfo{t.id, t.role, t.created, std::nullopt, t.machine}; }

// Runs change on the store under its lock and writes the result.
template <class T, class F>
Result<T> change(const std::string& file, F&& fn) {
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
        case Role::inspect: return "inspect";
    }
    return "developer";
}

std::optional<Role> ParseRole(std::string_view s) {
    if (s == "developer") return Role::developer;
    if (s == "ci") return Role::ci;
    if (s == "worker") return Role::worker;
    if (s == "inspect") return Role::inspect;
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
        StoredToken t{std::format("t-{}", d.next++), role, std::chrono::floor<std::chrono::seconds>(now), hashOf(token), std::nullopt, std::nullopt};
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
                return StoreError{std::format("{} already holds that token, as {}{}", file_, t.id, t.revoked ? " (revoked)" : "")};
            }
        }
        StoredToken t{std::format("t-{}", d.next++), role, std::chrono::floor<std::chrono::seconds>(now), hash, std::nullopt, std::nullopt};
        d.tokens.push_back(t);
        return infoOf(t);
    });
}

Result<TokenStore::Imported> TokenStore::ImportIfAbsent(Role role, std::string_view token, Time now) {
    if (!IsToken(token)) {
        return StoreError{"that isn't a token: a token is jolt_ followed by 43 base64url characters"};
    }
    std::string hash = hashOf(token);
    // A store that holds it isn't written.
    {
        auto loaded = loadStore(file_);
        if (auto* e = std::get_if<std::string>(&loaded)) return StoreError{*e};
        for (const auto& t : std::get<StoreData>(loaded).tokens) {
            if (t.hash != hash) continue;
            if (t.role != role) {
                return StoreError{std::format("{} already holds that token as {} with the role {}, not {}", file_, t.id, RoleName(t.role), RoleName(role))};
            }
            return Imported{infoOf(t), false, t.revoked.has_value()};
        }
    }
    return change<Imported>(file_, [&](StoreData& d) -> Result<Imported> {
        // Added meanwhile, by another import.
        for (const auto& t : d.tokens) {
            if (t.hash != hash) continue;
            if (t.role != role) {
                return StoreError{std::format("{} already holds that token as {} with the role {}, not {}", file_, t.id, RoleName(t.role), RoleName(role))};
            }
            return Imported{infoOf(t), false, t.revoked.has_value()};
        }
        StoredToken t{std::format("t-{}", d.next++), role, std::chrono::floor<std::chrono::seconds>(now), hash, std::nullopt, std::nullopt};
        d.tokens.push_back(t);
        return Imported{infoOf(t), true, false};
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
        if (it == d.tokens.end()) return StoreError{std::format("{} has no token {}", file_, id)};
        if (it->revoked) return StoreError{std::format("{} is already revoked", it->id)};
        it->revoked = std::chrono::floor<std::chrono::seconds>(now);
        return infoOf(*it);
    });
}


std::optional<StoreError> TokenStore::Init() {
    ChangeLock lock(file_);
    if (lock.Error()) return StoreError{*lock.Error()};
    if (!os::Stat(file_).second) return std::nullopt;
    if (auto err = replaceFile(file_, encodeStore(StoreData{}))) return StoreError{*err};
    return std::nullopt;
}

namespace {

// The number of an id "t-<n>", or 0.
std::uint64_t idNumber(std::string_view id) {
    if (!id.starts_with("t-")) return 0;
    return parseNumber<std::uint64_t>(id.substr(2)).value_or(0);
}

// Both stores of a cluster, locked for one change: the scheduler's first.
struct BothStores {
    std::string a, b;  // the scheduler's and the cache's files
    ChangeLock la, lb;
    StoreData da, db;
    StoreData oldA;
    bool aMissing = false;
    std::optional<std::string> error;

    BothStores(const std::string& sched, const std::string& cache) : a(sched), b(cache), la(sched), lb(cache) {
        if (la.Error()) error = *la.Error();
        else if (lb.Error()) error = *lb.Error();
        if (error) return;
        aMissing = !!os::Stat(a).second;
        auto x = loadStore(a);
        if (auto* e = std::get_if<std::string>(&x)) {
            error = *e;
            return;
        }
        auto y = loadStore(b);
        if (auto* e = std::get_if<std::string>(&y)) {
            error = *e;
            return;
        }
        da = std::move(std::get<StoreData>(x));
        db = std::move(std::get<StoreData>(y));
        oldA = da;
    }

    // Writes both; if the cache's store can't be written, the scheduler's
    // is restored.
    std::optional<std::string> write() {
        if (auto err = replaceFile(a, encodeStore(da))) return err;
        if (auto err = replaceFile(b, encodeStore(db))) {
            if (aMissing) (void)os::Remove(a);
            else (void)replaceFile(a, encodeStore(oldA));
            return err;
        }
        return std::nullopt;
    }
};

StoredToken* findId(StoreData& d, std::string_view id) {
    auto it = std::find_if(d.tokens.begin(), d.tokens.end(), [&](const StoredToken& t) { return t.id == id; });
    return it == d.tokens.end() ? nullptr : &*it;
}

}  // namespace

Result<TokenStore::Created> EnrolledTokens::Enroll(Role role, std::string_view machine, Time now) {
    std::string token = NewToken();
    BothStores s(scheduler_, cache_);
    if (s.error) return StoreError{*s.error};
    // The next id that neither store has used (SEC-001 rule 7).
    std::uint64_t n = std::max(s.da.next, s.db.next);
    for (const auto* d : {&s.da, &s.db}) {
        for (const auto& t : d->tokens) n = std::max(n, idNumber(t.id) + 1);
    }
    StoredToken t{std::format("t-{}", n), role, std::chrono::floor<std::chrono::seconds>(now), hashOf(token), std::nullopt,
                  std::string(machine)};
    s.da.tokens.push_back(t);
    s.db.tokens.push_back(t);
    s.da.next = s.db.next = n + 1;
    if (auto err = s.write()) return StoreError{*err};
    return TokenStore::Created{token, infoOf(t)};
}

Result<std::vector<TokenInfo>> EnrolledTokens::List() const {
    auto x = loadStore(scheduler_);
    if (auto* e = std::get_if<std::string>(&x)) return StoreError{*e};
    auto y = loadStore(cache_);
    if (auto* e = std::get_if<std::string>(&y)) return StoreError{*e};
    auto& da = std::get<StoreData>(x);
    auto& db = std::get<StoreData>(y);
    auto useA = readLastUse(scheduler_), useB = readLastUse(cache_);
    std::vector<TokenInfo> out;
    for (const auto& t : da.tokens) {
        if (!t.machine || t.revoked) continue;
        const StoredToken* other = findId(db, t.id);
        if (!other || other->hash != t.hash || other->revoked) continue;
        TokenInfo i = infoOf(t);
        for (const auto* uses : {&useA, &useB}) {
            if (auto it = uses->find(t.id); it != uses->end() && (!i.last_use || it->second > *i.last_use)) i.last_use = it->second;
        }
        out.push_back(std::move(i));
    }
    std::sort(out.begin(), out.end(), [](const TokenInfo& l, const TokenInfo& r) { return idNumber(l.id) < idNumber(r.id); });
    return out;
}

Result<TokenInfo> EnrolledTokens::Revoke(std::string_view id, Time now) {
    BothStores s(scheduler_, cache_);
    if (s.error) return StoreError{*s.error};
    StoredToken* a = findId(s.da, id);
    StoredToken* b = findId(s.db, id);
    if (!a || !b || !a->machine || a->hash != b->hash) {
        return StoreError{std::format("{} isn't a token of jolt cluster join: revoke a token of jolt token with jolt token revoke", id)};
    }
    if (a->revoked && b->revoked) return StoreError{std::format("{} is already revoked", id)};
    const Time at = std::chrono::floor<std::chrono::seconds>(now);
    if (!a->revoked) a->revoked = at;
    if (!b->revoked) b->revoked = at;
    TokenInfo info = infoOf(*a);
    if (auto err = s.write()) return StoreError{*err};
    return info;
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

// The writer of <store>.last-use. One fiber at a time writes the latest
// last uses recorded, outside the verifier's lock and without fsync: the
// record is best effort and informational, and a crash may lose the latest
// times, never the file (a complete file is renamed over it).
struct Verifier::UseWriter {
    std::string file;
    gopp::sync::Mutex mu;
    gopp::sync::Cond idle{&mu};
    std::optional<std::string> pending;  // what to write next
    bool writing = false;                // a fiber writes
};

Verifier::Verifier(std::string store, Options options)
    : store_(std::move(store)), options_(std::move(options)), uses_(std::make_shared<UseWriter>()) {
    if (!options_.now) options_.now = [] { return std::chrono::system_clock::now(); };
    uses_->file = sidecar(store_, ".last-use");
    std::lock_guard g(mu_);
    lastUse_ = readLastUse(store_);
    refresh();
}

Verifier::~Verifier() { Flush(); }

void Verifier::Flush() {
    std::lock_guard g(uses_->mu);
    while (uses_->writing) uses_->idle.Wait();
}

void Verifier::refresh() {
    files::Stat_t st;
    std::optional<std::tuple<std::uintmax_t, std::int64_t, std::uint64_t>> stamp;
    if (!files::Stat(store_, &st)) {
        stamp = std::tuple{static_cast<std::uintmax_t>(st.Size), files::ModTimeNs(st), static_cast<std::uint64_t>(st.Ino)};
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
            options_.log(std::format("token store {} can't be used, refusing every token: {}", store_, *e));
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
        options_.log(std::format("{} token store {}: {} token{}", first ? "loaded" : "reloaded", store_, active,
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
    // Handed to the writer under mu_, so that what it writes last is the
    // latest.
    std::lock_guard g(uses_->mu);
    uses_->pending = std::move(out);
    if (uses_->writing) return;
    uses_->writing = true;
    gopp::go([w = uses_] { writeUses(w); });
}

void Verifier::writeUses(const std::shared_ptr<UseWriter>& w) {
    for (;;) {
        std::string out;
        {
            std::lock_guard g(w->mu);
            if (!w->pending) {
                w->writing = false;
                w->idle.Broadcast();
                return;
            }
            out = std::move(*w->pending);
            w->pending.reset();
        }
        (void)replaceFile(w->file, out, /*sync=*/false);  // best effort: last use is informational
    }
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
