#include "publish/put.hpp"

#include <gopp/context.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http.hpp>
#include <gopp/net/url.hpp>
#include <gopp/os.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <format>
#include <memory>
#include <optional>

namespace jolt::publish {

using cxx::FieldDecl;
using dsl::Value;
using dsl::ValueType;

namespace {

FieldDecl field(std::string name, ValueType type, std::vector<std::string> allowed = {}, bool required = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.allowed = std::move(allowed);
    d.required = required;
    return d;
}

ValueType str() { return ValueType::Of(ValueType::Kind::string); }

const std::vector<FieldDecl> fields = {
    field("file", ValueType::Of(ValueType::Kind::path), {}, true),
    field("url", str(), {}, true),
    field("headers", ValueType::MapOf(str())),
    field("secret", str()),
    field("auth", str(), {"bearer", "basic", "token"}),
    field("username", str()),
    field("status", ValueType::ListOf(ValueType::Of(ValueType::Kind::integer))),
    field("retries", ValueType::Of(ValueType::Kind::integer)),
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

// The file's bytes as the request's body; each read keeps the attempt
// from idling (PUBLISH-001 rule 4: 60 s without data).
struct timedReader final : gopp::io::Reader {
    gopp::ptr<gopp::os::File> f;
    std::function<void(gopp::isize)> active;
    std::pair<gopp::isize, gopp::error> Read(std::span<gopp::byte> p) override {
        auto r = f->Read(p);
        if (r.first > 0) active(r.first);
        return r;
    }
};

// One attempt. retry is set for a failure worth trying again.
struct Attempt {
    std::optional<std::string> error;
    bool retry = false;
    int status = 0;
};

// moved: the bytes of the file this attempt sent, told to o.progress.
Attempt once(const PutJob& j, const std::string& file, const std::string& authorization, const download::Options& o,
             const gopp::ptr<gopp::http::RoundTripper>& rt, std::int64_t& moved) {
    namespace http = gopp::http;
    const std::string& url = j.target;
    auto [ctx, cancel] = gopp::context::WithCancel(download::ContextOf(o));
    // No data, sent or received, for o.idle cancels the request.
    auto idled = std::make_shared<std::atomic<bool>>(false);
    auto timer = gopp::time::AfterFunc(o.idle, [cancel, idled] {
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
    auto failed = [&](const gopp::error& e) {
        if (download::Stopped(o)) return Attempt{std::format("{}: stopped", url), false, 0};
        if (idled->load()) return Attempt{std::format("{}: no data for {}", url, secondsText(o.idle)), true, 0};
        return Attempt{std::format("{}: {}", url, e.Error().str()), true, 0};
    };
    auto [f, oerr] = gopp::os::Open(file);
    if (oerr) return Attempt{std::format("{}: can't read {}: {}", url, file, oerr.Error().str()), false, 0};
    struct CloseFile {
        gopp::ptr<gopp::os::File> f;
        ~CloseFile() { f->Close(); }
    } closeFile{f};
    auto [info, serr] = f->Stat();
    if (serr) return Attempt{std::format("{}: can't read {}: {}", url, file, serr.Error().str()), false, 0};
    const gopp::int64 size = info->Size();
    gopp::ptr<gopp::io::Reader> body;
    if (size > 0) {
        auto r = gopp::make_ptr<timedReader>();
        r->f = f;
        if (o.progress) o.progress->SetTotal(size);
        r->active = [timer, idle = o.idle, progress = o.progress, &moved](gopp::isize n) {
            timer->Reset(idle);
            if (progress) {
                progress->Add(n);
                moved += n;
            }
        };
        body = r;
    }
    auto [req, err] = http::NewRequestWithContext(ctx, "PUT", url, body);
    if (err) return Attempt{std::format("{}: {}", url, err.Error().str()), false, 0};
    req->ContentLength = size;
    bool typed = false;
    for (const auto& [k, v] : j.headers) {
        req->Header.Set(k, gopp::string(v));
        typed = typed || lower(k) == "content-type";
    }
    if (!typed) req->Header.Set("Content-Type", "application/octet-stream");
    if (!authorization.empty()) req->Header.Set("Authorization", gopp::string(authorization));
    auto [resp, rerr] = download::RoundTrip(rt, req);
    if (rerr) return failed(rerr);
    struct Close {
        gopp::ptr<http::Response> r;
        ~Close() {
            if (r && r->Body) r->Body->Close();
        }
    } close{resp};
    const int code = resp->StatusCode;
    if (std::find(j.status.begin(), j.status.end(), code) != j.status.end()) return Attempt{std::nullopt, false, code};
    // At most the first 1024 bytes of the body (rule 4).
    std::string shown;
    if (resp->Body) {
        auto [b, berr] = gopp::io::ReadAll(*gopp::io::LimitReader(resp->Body, 1024));
        (void)berr;
        shown = std::string(gopp::asStringView(b));
    }
    std::string why = std::format("{}: status {}", url, code);
    if (code == 401 || code == 403) {
        why += j.secret.empty() ? std::string(" (no secret was sent)")
                                : std::format(" (the secret \"{}\" was sent with auth = \"{}\")", j.secret, j.auth);
    }
    if (!shown.empty()) why += ": " + shown;
    return Attempt{why, code == 429 || code >= 500, code};
}

}  // namespace

bool IsPrimitive(const std::string& kind) { return kind == "http.put" || kind == "github.release"; }

const std::vector<FieldDecl>& Fields() { return fields; }

std::string FileName(const std::string& path) {
    std::string p = path;
    while (p.ends_with("/")) p.pop_back();
    auto slash = p.rfind('/');
    return slash == std::string::npos ? p : p.substr(slash + 1);
}

std::variant<PutJob, FieldError> Check(const cxx::FieldValues& f, const std::string& task, const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& fd) { return names ? names(fd) : fd; };
    auto get = [&](const char* name, std::string fallback = {}) {
        auto it = f.find(name);
        return it == f.end() ? fallback : it->second.Plain();
    };
    auto in = [&](std::string what) { return std::format("the task \"{}\": {}", task, what); };
    PutJob j;
    if (auto it = f.find("file"); it != f.end()) j.file = it->second;
    j.url = get("url");
    j.secret = get("secret");
    j.auth = get("auth", "bearer");
    j.username = get("username");
    if (auto it = f.find("status"); it != f.end()) {
        j.status.clear();
        for (const auto& s : it->second.items) j.status.push_back(s.i);
    }
    if (auto it = f.find("retries"); it != f.end()) j.retries = it->second.i;

    auto [u, uerr] = gopp::url::Parse(j.url);
    const std::string scheme = uerr ? std::string() : lower(u.Scheme.str());
    if (uerr || (scheme != "http" && scheme != "https") || u.Host.str().empty()) {
        return FieldError{"url", in(std::format("{} \"{}\" isn't an absolute http:// or https:// URL", n("url"), j.url))};
    }
    // User information would be a credential in the recipe (DOWNLOAD-003
    // rule 8): the host is named, never the password.
    const std::size_t from = j.url.find("://") + 3;
    const std::string authority = j.url.substr(from, j.url.find_first_of("/?#", from) - from);
    if (authority.find('@') != std::string::npos) {
        return FieldError{"url", in(std::format("{} for the host {} has user information; a recipe gives no credentials: name a secret with {}",
                                                n("url"), u.Host.str(), n("secret")))};
    }
    if (auto it = f.find("headers"); it != f.end()) {
        for (const auto& [name, v] : it->second.entries) {
            std::string l = lower(name);
            if (l == "authorization" || l == "proxy-authorization" || l == "cookie") {
                return FieldError{name, in(std::format("the header \"{}\" carries credentials, which a recipe can't give; name a secret with {}", name,
                                                       n("secret")))};
            }
            j.headers.emplace_back(name, v.Plain());
        }
    }
    if (!j.secret.empty() && !lowerIdentifier(j.secret)) {
        return FieldError{"secret", in(std::format("{} \"{}\" isn't a secret's name, an identifier in lower case", n("secret"), j.secret))};
    }
    if (j.auth == "basic" && j.username.empty()) {
        return FieldError{"username", in(std::format("{} = \"basic\" needs {}, the user name", n("auth"), n("username")))};
    }
    if (j.auth == "basic" && j.secret.empty()) {
        return FieldError{"secret", in(std::format("{} = \"basic\" needs {}, the name of the secret that holds the password", n("auth"), n("secret")))};
    }
    for (auto s : j.status) {
        if (s < 100 || s > 599) return FieldError{"status", in(std::format("{} lists {}, which isn't a status code from 100 to 599", n("status"), s))};
    }
    if (j.retries < 0 || j.retries > 10) {
        return FieldError{"retries", in(std::format("{} is {}, but it is from 0 to 10", n("retries"), j.retries))};
    }
    j.target = j.url;
    if (j.url.ends_with("/")) {
        const std::string name = FileName(j.file.text);
        if (name.empty()) return FieldError{"file", in(std::format("the file \"{}\" has no name", j.file.text))};
        j.target += gopp::url::PathEscape(name).str();
    }
    return j;
}

std::vector<std::vector<std::string>> Influences(const PutJob& j) {
    std::vector<std::vector<std::string>> out = {{"url", j.target}};
    std::vector<std::pair<std::string, std::string>> headers;
    for (const auto& [k, v] : j.headers) headers.emplace_back(lower(k), v);
    std::sort(headers.begin(), headers.end());
    for (const auto& [k, v] : headers) out.push_back({"header", k, v});
    out.push_back({"secret", j.secret});
    out.push_back({"auth", j.auth});
    out.push_back({"username", j.username});
    std::vector<std::string> status = {"status"};
    for (auto s : j.status) status.push_back(std::to_string(s));
    out.push_back(std::move(status));
    out.push_back({"retries", std::to_string(j.retries)});
    return out;
}

std::string Authorization(const std::string& auth, const std::string& username, const std::string& value) {
    if (auth == "basic") {
        const std::string up = username + ":" + value;
        return "Basic " + gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view(up))).str();
    }
    if (auth == "token") return value;
    return "Bearer " + value;
}

std::variant<Uploaded, std::string> Put(const PutJob& j, const std::string& file, const std::string& authorization,
                                        const std::vector<std::string>& redact, const download::Options& o) {
    gopp::ptr<gopp::http::RoundTripper> rt = o.transport;
    if (!rt) {
        auto t = gopp::make_ptr<gopp::http::Transport>();
        t->DisableCompression = true;
        rt = t;
    }
    std::vector<std::string> secrets = redact;
    if (!authorization.empty()) secrets.push_back(authorization);
    auto shown = [&](const std::string& s) { return redacted(s, secrets); };
    Attempt last;
    std::int64_t attempts = 0;
    for (std::int64_t k = 0; k <= j.retries; ++k) {
        // 1, 4 and 10 s, then 10 s before each further attempt (rule 4).
        if (k > 0 && !o.waits.empty()) {
            const auto w = o.waits[std::min<std::size_t>(static_cast<std::size_t>(k - 1), o.waits.size() - 1)];
            if (!download::Wait(o, w)) return shown(std::format("{}: stopped", j.target));
        }
        if (k > 0 && download::Stopped(o)) return shown(std::format("{}: stopped", j.target));
        ++attempts;
        std::int64_t moved = 0;
        last = once(j, file, authorization, o, rt, moved);
        if (!last.error) return Uploaded{last.status};
        // The next attempt sends the file again.
        if (o.progress && moved) o.progress->Add(-moved);
        if (!last.retry) return shown(*last.error);
    }
    if (attempts == 1) return shown(*last.error);
    return shown(std::format("{}: {} attempts failed; the last: {}", j.target, attempts, *last.error));
}

}  // namespace jolt::publish
