#include "publish/github.hpp"

#include <gopp/context.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/hex.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http.hpp>
#include <gopp/net/url.hpp>
#include <gopp/os.hpp>
#include <gopp/strings.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <format>
#include <map>
#include <memory>
#include <optional>

namespace jolt::publish {

using cxx::FieldDecl;
using dsl::Value;
using dsl::ValueType;
namespace http = gopp::http;
namespace json = gopp::json;

namespace {

FieldDecl field(std::string name, ValueType type, bool required = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    return d;
}

ValueType str() { return ValueType::Of(ValueType::Kind::string); }
ValueType boolean() { return ValueType::Of(ValueType::Kind::boolean); }

const std::vector<FieldDecl> releaseFields = {
    field("repo", str(), true),
    field("tag", str(), true),
    field("name", str()),
    field("notes", str()),
    field("target", str()),
    field("draft", boolean()),
    field("prerelease", boolean()),
    field("assets", ValueType::ListOf(ValueType::Of(ValueType::Kind::path))),
    field("replace", boolean()),
    field("secret", str()),
    field("api", str()),
};

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// An identifier in lower case, as a secret's name (SANDBOX-007 rule 1).
bool lowerIdentifier(const std::string& s) {
    if (s.empty() || !(std::islower(static_cast<unsigned char>(s[0])) || s[0] == '_')) return false;
    return std::all_of(s.begin(), s.end(), [](char c) {
        auto u = static_cast<unsigned char>(c);
        return std::islower(u) || std::isdigit(u) || c == '_';
    });
}

// A part of <owner>/<name>: letters, digits, ., - and _, not . or ..
bool repoPart(const std::string& s) {
    if (s.empty() || s == "." || s == "..") return false;
    return std::all_of(s.begin(), s.end(), [](char c) {
        auto u = static_cast<unsigned char>(c);
        return std::isalnum(u) || c == '.' || c == '-' || c == '_';
    });
}

// Every occurrence of each value replaced by ****, the longest first.
std::string redacted(std::string text, std::vector<std::string> values) {
    std::sort(values.begin(), values.end(), [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    for (const auto& v : values) {
        if (v.empty()) continue;
        for (std::size_t at = text.find(v); at != std::string::npos; at = text.find(v, at + 4)) text.replace(at, v.size(), "****");
    }
    return text;
}

std::string secondsText(gopp::time::Duration d) { return std::format("{} s", static_cast<long long>(d.Seconds())); }

// The SHA-256 of a file, in lower-case hex.
std::variant<std::string, std::string> sha256Of(const std::string& file) {
    auto [f, err] = gopp::os::Open(file);
    if (err) return std::variant<std::string, std::string>(std::in_place_index<1>, err.Error().str());
    auto h = gopp::sha256::New();
    auto [n, cerr] = gopp::io::Copy(*h, *f);
    (void)n;
    f->Close();
    if (cerr) return std::variant<std::string, std::string>(std::in_place_index<1>, cerr.Error().str());
    auto sum = h->Sum(gopp::slice<gopp::byte>());
    return std::variant<std::string, std::string>(std::in_place_index<0>, gopp::hex::EncodeToString(sum).str());
}

// A JSON number as an integer, as GitHub's ids.
std::string idOf(const json::Value& v) {
    if (v.IsNumber()) return std::to_string(static_cast<long long>(v.AsNumber()));
    if (v.IsString()) return v.AsString().str();
    return {};
}

std::string stringOf(const json::Value& v) { return v.IsString() ? v.AsString().str() : std::string(); }

// A response, its body read whole.
struct Answer {
    int status = 0;
    http::Header header;
    std::string body;
};

// A request's body: text, or a file's content.
struct Body {
    std::string text;
    std::string file;  // if not empty, sent instead of text
    std::string type;  // its Content-Type
};

// One attempt's outcome. retry is set for a failure worth trying again,
// after, if set, the time the server asked to wait.
struct Attempt {
    std::optional<std::string> error;
    bool retry = false;
    std::optional<gopp::time::Duration> after;
    Answer answer;
};

// The bytes of a body as they are read, each read keeping the attempt from
// idling (rule 7, as rule 4: 60 s without data).
struct activeReader final : gopp::io::Reader {
    gopp::ptr<gopp::io::Reader> r;
    std::function<void(gopp::isize)> active;
    std::pair<gopp::isize, gopp::error> Read(std::span<gopp::byte> p) override {
        auto got = r->Read(p);
        if (got.first > 0) active(got.first);
        return got;
    }
};

// The time a rate-limited answer asks to wait: Retry-After in seconds, or
// until x-ratelimit-reset when x-ratelimit-remaining is 0.
std::optional<gopp::time::Duration> rateLimited(const Answer& a) {
    if (a.status != 403 && a.status != 429) return std::nullopt;
    if (std::string after = a.header.Get("Retry-After").str(); !after.empty()) {
        auto [n, err] = gopp::strconv::Atoi(after);
        if (!err && n >= 0) return static_cast<gopp::int64>(n) * gopp::time::Second;
    }
    if (a.header.Get("X-RateLimit-Remaining").str() == "0") {
        auto [reset, err] = gopp::strconv::Atoi(a.header.Get("X-RateLimit-Reset").str());
        if (err) return 61 * gopp::time::Second;
        const gopp::int64 now = gopp::time::Now().Unix();
        return std::max<gopp::int64>(0, static_cast<gopp::int64>(reset) - now) * gopp::time::Second;
    }
    return std::nullopt;
}

class Client {
public:
    Client(const ReleaseJob& j, const std::string& token, const download::Options& o, const std::function<void(const std::string&)>& log)
        : j_(j), token_(token), o_(o), log_(log) {
        rt_ = o.transport;
        if (!rt_) {
            auto t = gopp::make_ptr<http::Transport>();
            t->DisableCompression = true;
            rt_ = t;
        }
    }

    // The answer to a request, of any status that isn't retried, or the
    // error after its last attempt (rule 7).
    std::variant<Answer, std::string> Send(const std::string& method, const std::string& url, const Body& body = {}) {
        if (log_) log_(std::format("request: {} {}", method, url));
        Attempt last;
        std::int64_t attempts = 0;
        const std::int64_t retries = 3;
        std::optional<gopp::time::Duration> after;
        for (std::int64_t k = 0; k <= retries; ++k) {
            // 1, 4 and 10 s (rule 4), or the time the server gave.
            if (k > 0) {
                std::optional<gopp::time::Duration> w = after;
                if (!w && !o_.waits.empty()) w = o_.waits[std::min<std::size_t>(static_cast<std::size_t>(k - 1), o_.waits.size() - 1)];
                if (w && !download::Wait(o_, *w)) return std::format("{} {}: stopped", method, url);
            }
            if (k > 0 && download::Stopped(o_)) return std::format("{} {}: stopped", method, url);
            ++attempts;
            std::int64_t moved = 0;
            last = once(method, url, body, moved);
            if (!last.error) return last.answer;
            if (o_.progress && moved) o_.progress->Add(-moved);
            if (!last.retry) return *last.error;
            after = last.after;
        }
        if (attempts == 1) return *last.error;
        return std::format("{} {}: {} attempts failed; the last: {}", method, url, attempts, *last.error);
    }

    // The error of an answer whose status isn't 2xx: the URL, the status,
    // the secret for 401 and 403, and at most the first 1024 bytes of its
    // body (rule 7).
    std::string StatusError(const std::string& method, const std::string& url, const Answer& a, const std::string& hint = {}) const {
        std::string why = std::format("{} {}: status {}", method, url, a.status);
        if (a.status == 401 || a.status == 403) why += std::format(" (the token of the secret \"{}\" was sent)", j_.secret);
        if (!hint.empty()) why += ": " + hint;
        if (!a.body.empty()) why += ": " + a.body.substr(0, 1024);
        return why;
    }

private:
    Attempt once(const std::string& method, const std::string& url, const Body& b, std::int64_t& moved) {
        auto [ctx, cancel] = gopp::context::WithCancel(download::ContextOf(o_));
        // No data, sent or received, for o.idle cancels the request.
        auto idled = std::make_shared<std::atomic<bool>>(false);
        auto timer = gopp::time::AfterFunc(o_.idle, [cancel, idled] {
            idled->store(true);
            cancel();
        });
        struct Stop {
            gopp::ptr<gopp::time::Timer> t;
            gopp::context::CancelFunc c;
            ~Stop() {
                t->Stop();
                c();
            }
        } stop{timer, cancel};
        const std::string what = std::format("{} {}", method, url);
        auto failed = [&](const gopp::error& e) {
            Attempt a;
            if (download::Stopped(o_)) {
                a.error = std::format("{}: stopped", what);
                return a;
            }
            a.retry = true;
            a.error = idled->load() ? std::format("{}: no data for {}", what, secondsText(o_.idle)) : std::format("{}: {}", what, e.Error().str());
            return a;
        };
        gopp::ptr<gopp::io::Reader> body;
        gopp::int64 size = 0;
        gopp::ptr<gopp::os::File> file;
        struct CloseFile {
            gopp::ptr<gopp::os::File>& f;
            ~CloseFile() {
                if (f) f->Close();
            }
        } closeFile{file};
        if (!b.file.empty()) {
            auto [f, oerr] = gopp::os::Open(b.file);
            if (oerr) return Attempt{std::format("{}: can't read {}: {}", what, b.file, oerr.Error().str()), false, std::nullopt, {}};
            file = f;
            auto [info, serr] = f->Stat();
            if (serr) return Attempt{std::format("{}: can't read {}: {}", what, b.file, serr.Error().str()), false, std::nullopt, {}};
            size = info->Size();
            if (size > 0) {
                auto r = gopp::make_ptr<activeReader>();
                r->r = f;
                r->active = [timer, idle = o_.idle, progress = o_.progress, &moved](gopp::isize n) {
                    timer->Reset(idle);
                    if (progress) {
                        progress->Add(n);
                        moved += n;
                    }
                };
                body = r;
            }
        } else if (!b.text.empty()) {
            size = static_cast<gopp::int64>(b.text.size());
            body = gopp::strings::NewReader(gopp::string(b.text));
        }
        auto [req, err] = http::NewRequestWithContext(ctx, method, url, body);
        if (err) return Attempt{std::format("{}: {}", what, err.Error().str()), false, std::nullopt, {}};
        req->ContentLength = size;
        req->Header.Set("Accept", "application/vnd.github+json");
        req->Header.Set("X-GitHub-Api-Version", "2022-11-28");
        req->Header.Set("User-Agent", "jolt");
        if (!b.type.empty()) req->Header.Set("Content-Type", gopp::string(b.type));
        if (!token_.empty()) req->Header.Set("Authorization", gopp::string("Bearer " + token_));
        auto [resp, rerr] = download::RoundTrip(rt_, req);
        if (rerr) return failed(rerr);
        struct Close {
            gopp::ptr<http::Response> r;
            ~Close() {
                if (r && r->Body) r->Body->Close();
            }
        } close{resp};
        timer->Reset(o_.idle);
        Attempt a;
        a.answer.status = resp->StatusCode;
        a.answer.header = resp->Header;
        if (resp->Body) {
            auto r = gopp::make_ptr<activeReader>();
            r->r = gopp::io::LimitReader(resp->Body, 64 << 20);
            r->active = [timer, idle = o_.idle](gopp::isize) { timer->Reset(idle); };
            auto [data, berr] = gopp::io::ReadAll(*r);
            if (berr) return failed(berr);
            a.answer.body = std::string(gopp::asStringView(data));
        }
        const int code = a.answer.status;
        if (code >= 200 && code < 300) return a;
        if (auto wait = rateLimited(a.answer)) {
            // Retried after the time it gives, if that is at most 60 s.
            if (*wait > 60 * gopp::time::Second) {
                a.error = std::format("{}: status {}: the API's rate limit asks to wait {}, more than 60 s", what, code, secondsText(*wait));
                return a;
            }
            a.retry = true;
            a.after = *wait;
            a.error = std::format("{}: status {}: rate limited for {}", what, code, secondsText(*wait));
            return a;
        }
        if (code == 429 || code >= 500) {
            a.retry = true;
            a.error = StatusError(method, url, a.answer);
            return a;
        }
        return a;  // a status the caller judges
    }

    const ReleaseJob& j_;
    const std::string& token_;
    const download::Options& o_;
    std::function<void(const std::string&)> log_;
    gopp::ptr<http::RoundTripper> rt_;
};

// The JSON of a 2xx answer, or why it isn't.
std::variant<json::Value, std::string> parsed(const std::string& method, const std::string& url, const Answer& a) {
    json::Value v;
    if (auto err = json::Unmarshal(std::string_view(a.body), &v)) {
        return std::format("{} {}: status {}: the answer isn't JSON: {}", method, url, a.status, err.Error().str());
    }
    return v;
}

std::string jsonText(const json::Value& v) {
    auto [b, err] = json::Marshal(v);
    return std::string(gopp::asStringView(b));
}

}  // namespace

bool IsRelease(const std::string& kind) { return kind == "github.release"; }

const std::vector<FieldDecl>& ReleaseFields() { return releaseFields; }

std::variant<ReleaseJob, FieldError> CheckRelease(const cxx::FieldValues& f, const std::string& task, const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& fd) { return names ? names(fd) : fd; };
    auto get = [&](const char* name, std::string fallback = {}) {
        auto it = f.find(name);
        return it == f.end() ? fallback : it->second.Plain();
    };
    auto flag = [&](const char* name) {
        auto it = f.find(name);
        return it != f.end() && it->second.kind == Value::Kind::boolean && it->second.b;
    };
    auto in = [&](std::string what) { return std::format("the task \"{}\": {}", task, what); };
    ReleaseJob j;
    j.repo = get("repo");
    j.tag = get("tag");
    j.name = get("name");
    j.notes = get("notes");
    j.target = get("target");
    j.draft = flag("draft");
    j.prerelease = flag("prerelease");
    j.replace = flag("replace");
    j.secret = get("secret", "github_token");
    j.api = get("api", "https://api.github.com");
    if (auto it = f.find("assets"); it != f.end()) j.assets = it->second.items;

    const auto slash = j.repo.find('/');
    if (slash == std::string::npos || j.repo.find('/', slash + 1) != std::string::npos || !repoPart(j.repo.substr(0, slash)) ||
        !repoPart(j.repo.substr(slash + 1))) {
        return FieldError{"repo", in(std::format("{} \"{}\" isn't a repository as <owner>/<name>, such as \"acme/app\"", n("repo"), j.repo))};
    }
    if (j.tag.empty()) return FieldError{"tag", in(std::format("{} is empty: it is the release's tag", n("tag")))};
    if (j.name.empty()) j.name = j.tag;
    auto [u, uerr] = gopp::url::Parse(j.api);
    if (uerr || lower(u.Scheme.str()) != "https" || u.Host.str().empty()) {
        return FieldError{"api", in(std::format("{} \"{}\" isn't an absolute https:// URL", n("api"), j.api))};
    }
    while (j.api.ends_with("/")) j.api.pop_back();
    if (!lowerIdentifier(j.secret)) {
        return FieldError{"secret", in(std::format("{} \"{}\" isn't a secret's name, an identifier in lower case", n("secret"), j.secret))};
    }
    std::map<std::string, std::string> seen;  // by file name, the first file's path
    for (const auto& a : j.assets) {
        const std::string name = FileName(a.text);
        if (name.empty()) return FieldError{"assets", in(std::format("{} lists \"{}\", which has no file name", n("assets"), a.text))};
        auto [it, added] = seen.emplace(name, a.text);
        if (!added) {
            return FieldError{"assets", in(std::format("{} lists \"{}\" and \"{}\", two files with the same file name \"{}\"", n("assets"), it->second, a.text, name))};
        }
    }
    return j;
}

std::vector<std::vector<std::string>> Influences(const ReleaseJob& j) {
    return {
        {"repo", j.repo},
        {"tag", j.tag},
        {"name", j.name},
        {"notes", j.notes},
        {"target", j.target},
        {"draft", j.draft ? "true" : "false"},
        {"prerelease", j.prerelease ? "true" : "false"},
        {"replace", j.replace ? "true" : "false"},
        {"secret", j.secret},
        {"api", j.api},
    };
}

std::variant<Released, std::string> Release(const ReleaseJob& j, const std::vector<std::string>& files, const std::string& token,
                                            const std::vector<std::string>& redact, const download::Options& o,
                                            const std::function<void(const std::string&)>& log) {
    std::vector<std::string> secrets = redact;
    secrets.push_back(token);
    const std::string where = std::format("the release \"{}\" of {}", j.tag, j.repo);
    auto fail = [&](const std::string& why) { return std::variant<Released, std::string>(redacted(std::format("{}: {}", where, why), secrets)); };
    Client c(j, token, o, log);
    const std::string repoURL = std::format("{}/repos/{}", j.api, j.repo);
    // A request whose answer must be 2xx JSON.
    auto call = [&](const std::string& method, const std::string& url, const Body& body, const std::string& hint404) -> std::variant<json::Value, std::string> {
        auto got = c.Send(method, url, body);
        if (auto* e = std::get_if<std::string>(&got)) return *e;
        const Answer& a = std::get<Answer>(got);
        if (a.status < 200 || a.status >= 300) return c.StatusError(method, url, a, a.status == 404 ? hint404 : std::string());
        if (a.body.empty()) return json::Value();
        return parsed(method, url, a);
    };
    const std::string noRepo = std::format("the repository {} doesn't exist or the token may not read it", j.repo);

    // The release whose tag_name is tag, drafts included (rule 6).
    json::Value release;
    bool found = false;
    for (int page = 1; page <= 1000 && !found; ++page) {
        auto got = call("GET", std::format("{}/releases?per_page=100&page={}", repoURL, page), {}, noRepo);
        if (auto* e = std::get_if<std::string>(&got)) return fail(*e);
        const json::Value& list = std::get<json::Value>(got);
        if (!list.IsArray()) return fail(std::format("GET {}/releases: the answer isn't a list of releases", repoURL));
        for (std::size_t k = 0; k < list.size(); ++k) {
            if (stringOf(list[k]["tag_name"]) == j.tag) {
                release = list[k];
                found = true;
                break;
            }
        }
        if (list.size() < 100) break;
    }
    if (!found) {
        json::Value create = json::Value::object{};
        create["tag_name"] = gopp::string(j.tag);
        if (!j.target.empty()) create["target_commitish"] = gopp::string(j.target);
        create["name"] = gopp::string(j.name);
        create["body"] = gopp::string(j.notes);
        create["draft"] = j.draft;
        create["prerelease"] = j.prerelease;
        auto got = call("POST", repoURL + "/releases", Body{jsonText(create), "", "application/json"}, noRepo);
        if (auto* e = std::get_if<std::string>(&got)) return fail(*e);
        release = std::get<json::Value>(got);
        if (log) log(std::format("created the release {}", j.tag));
    }
    const std::string id = idOf(release["id"]);
    std::string upload = stringOf(release["upload_url"]);
    if (id.empty() || upload.empty()) return fail("the API's release has no id or upload_url");
    upload = upload.substr(0, upload.find('{'));
    Released out;
    out.html_url = stringOf(release["html_url"]);

    // Its assets, by name: id and digest.
    struct Existing {
        std::string id, digest;
    };
    std::map<std::string, Existing> existing;
    for (int page = 1; page <= 1000; ++page) {
        auto got = call("GET", std::format("{}/releases/{}/assets?per_page=100&page={}", repoURL, id, page), {}, {});
        if (auto* e = std::get_if<std::string>(&got)) return fail(*e);
        const json::Value& list = std::get<json::Value>(got);
        if (!list.IsArray()) return fail(std::format("GET {}/releases/{}/assets: the answer isn't a list of assets", repoURL, id));
        for (std::size_t k = 0; k < list.size(); ++k) existing[stringOf(list[k]["name"])] = Existing{idOf(list[k]["id"]), lower(stringOf(list[k]["digest"]))};
        if (list.size() < 100) break;
    }

    // What becomes of each asset: kept if the release has it with the
    // file's digest; else uploaded, after deleting the release's own if
    // replace = true; with replace = false a different one fails the job
    // before any upload.
    struct Plan {
        std::string name, file, remove;  // remove: the id of the asset to delete first
        bool keep = false;
        gopp::int64 size = 0;
    };
    std::vector<Plan> plans;
    gopp::int64 total = 0;
    for (std::size_t k = 0; k < j.assets.size() && k < files.size(); ++k) {
        Plan p;
        p.name = FileName(j.assets[k].text);
        p.file = files[k];
        auto it = existing.find(p.name);
        if (it != existing.end()) {
            auto sum = sha256Of(p.file);
            if (sum.index() == 1) return fail(std::format("can't read {}: {}", p.file, std::get<1>(sum)));
            if (it->second.digest == "sha256:" + std::get<0>(sum)) {
                p.keep = true;
            } else if (!j.replace) {
                return fail(std::format("it has an asset \"{}\" whose digest ({}) differs from the file's (sha256:{}); set replace = true to replace it", p.name,
                                        it->second.digest.empty() ? std::string("none") : it->second.digest, std::get<0>(sum)));
            } else {
                p.remove = it->second.id;
            }
        }
        if (!p.keep) {
            auto [info, serr] = gopp::os::Stat(p.file);
            if (serr) return fail(std::format("can't read {}: {}", p.file, serr.Error().str()));
            p.size = info->Size();
            total += p.size;
        }
        plans.push_back(std::move(p));
    }
    if (o.progress && total > 0) o.progress->SetTotal(total);
    for (const auto& p : plans) {
        if (p.keep) {
            ++out.kept;
            if (log) log(std::format("kept the asset {}", p.name));
            continue;
        }
        if (!p.remove.empty()) {
            const std::string url = std::format("{}/releases/assets/{}", repoURL, p.remove);
            auto got = c.Send("DELETE", url);
            if (auto* e = std::get_if<std::string>(&got)) return fail(*e);
            const Answer& a = std::get<Answer>(got);
            if ((a.status < 200 || a.status >= 300) && a.status != 404) return fail(c.StatusError("DELETE", url, a));
        }
        const std::string url = upload + (upload.find('?') == std::string::npos ? "?" : "&") + "name=" + gopp::url::QueryEscape(p.name).str();
        auto got = call("POST", url, Body{"", p.file, "application/octet-stream"}, {});
        if (auto* e = std::get_if<std::string>(&got)) return fail(*e);
        if (log) log(std::format("{} the asset {}", p.remove.empty() ? "uploaded" : "replaced", p.name));
        ++(p.remove.empty() ? out.uploaded : out.replaced);
    }
    return out;
}

}  // namespace jolt::publish
