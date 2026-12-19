#include "oci/oci.hpp"
#include "files/paths.hpp"

#include "oci/build.hpp"
#include "oci/layout.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/compress/bzip2.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/lz4.hpp>
#include <gopp/xz.hpp>
#include <gopp/zstd.hpp>
#include <gopp/context.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/errors.hpp>
#include <gopp/io.hpp>
#include <gopp/net/url.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/strings.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <format>
#include <map>
#include <memory>
#include <set>
#include <system_error>
#include <tuple>

namespace jolt::oci {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;
namespace json = gopp::json;
using cxx::FieldDecl;
using dsl::Value;
using dsl::ValueType;

namespace {

// An error's text as std::error_code's message gives it for a system
// call's errno ("No such file or directory"), or as the error gives it.
std::string errorText(const gopp::error& err) {
    if (const auto* n = gopp::errors::As<gopp::syscall::Errno>(err)) return std::generic_category().message(n->Code);
    return err.Error().str();
}

FieldDecl field(std::string name, ValueType type, bool required = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    return d;
}

ValueType str() { return ValueType::Of(ValueType::Kind::string); }

const std::vector<FieldDecl> pullFields = {
    field("image", str(), true),
    field("digest", str(), true),
    field("name", str()),
    field("platform", str()),
    field("platforms", ValueType::ListOf(str())),
};

const std::vector<FieldDecl> pushFields = {
    field("archive", ValueType::Of(ValueType::Kind::path), true),
    field("refs", ValueType::ListOf(str())),
};

const std::vector<FieldDecl> noFields;

bool isHex(char c) { return std::isdigit(static_cast<unsigned char>(c)) || (c >= 'a' && c <= 'f'); }

std::string hexOf(std::span<const gopp::byte> sum) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (auto c : sum) {
        out += digits[static_cast<unsigned char>(c) >> 4];
        out += digits[static_cast<unsigned char>(c) & 15];
    }
    return out;
}

std::string digestOf(std::string_view data) {
    auto sum = gopp::sha256::Sum256(data);
    return "sha256:" + hexOf(std::span<const gopp::byte>(sum.data(), sum.size()));
}

// A path component of a repository: lower-case letters and digits,
// separated by '.', '_', '__' or runs of '-' (the OCI distribution spec).
bool isComponent(const std::string& s) {
    if (s.empty() || !std::isalnum(static_cast<unsigned char>(s.front())) || !std::isalnum(static_cast<unsigned char>(s.back()))) return false;
    for (std::size_t k = 0; k < s.size(); ++k) {
        char c = s[k];
        if ((c >= 'a' && c <= 'z') || std::isdigit(static_cast<unsigned char>(c))) continue;
        if (c == '.' || c == '_' || c == '-') {
            if (c == '.' && (s[k - 1] == '.' || s[k + 1] == '.')) return false;
            continue;
        }
        return false;
    }
    return true;
}

bool isTag(const std::string& s) {
    if (s.empty() || s.size() > 128) return false;
    if (!std::isalnum(static_cast<unsigned char>(s.front())) && s.front() != '_') return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '-'; });
}

// A registry host: a name with a dot or a port, or localhost.
bool isRegistry(const std::string& s) {
    if (s.empty()) return false;
    if (s != "localhost" && s.find('.') == std::string::npos && s.find(':') == std::string::npos) return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == ':' || c == '[' || c == ']'; });
}

std::string getString(const cxx::FieldValues& f, const char* name) {
    auto it = f.find(name);
    return it == f.end() ? std::string() : it->second.Plain();
}

// ---- the registry's HTTP API

namespace http = gopp::http;

const char* const ociManifest = "application/vnd.oci.image.manifest.v1+json";
const char* const ociIndex = "application/vnd.oci.image.index.v1+json";
const char* const dockerManifest = "application/vnd.docker.distribution.manifest.v2+json";
const char* const dockerList = "application/vnd.docker.distribution.manifest.list.v2+json";

// The most a manifest or a registry's error may have.
constexpr std::size_t maxDocument = 4 << 20;

// The host that serves a registry's API: Docker Hub's is not docker.io.
std::string apiHost(const std::string& registry) {
    if (registry == "docker.io" || registry == "index.docker.io") return "registry-1.docker.io";
    return registry;
}

// A redirect's Location against the URL it came from.
std::string resolve(const std::string& base, const std::string& loc) {
    if (loc.starts_with("https://") || loc.starts_with("http://")) return loc;
    auto [u, err] = gopp::url::Parse(base);
    if (err) return loc;
    if (loc.starts_with("/")) return u.Scheme.str() + "://" + u.Host.str() + loc;
    std::string path = u.Path.str();
    return u.Scheme.str() + "://" + u.Host.str() + path.substr(0, path.rfind('/') + 1) + loc;
}

std::string hostOf(const std::string& url) {
    auto [u, err] = gopp::url::Parse(url);
    return err ? std::string() : u.Host.str();
}

// The parameters of a WWW-Authenticate challenge: its scheme, lower-cased,
// and key="value" pairs.
struct Challenge {
    std::string scheme;
    std::map<std::string, std::string> params;
};

Challenge parseChallenge(const std::string& h) {
    Challenge c;
    std::size_t k = 0;
    while (k < h.size() && h[k] != ' ') c.scheme += static_cast<char>(std::tolower(static_cast<unsigned char>(h[k++])));
    while (k < h.size()) {
        while (k < h.size() && (h[k] == ' ' || h[k] == ',')) ++k;
        std::string key;
        while (k < h.size() && h[k] != '=' && h[k] != ',') key += static_cast<char>(std::tolower(static_cast<unsigned char>(h[k++])));
        if (k >= h.size() || h[k] != '=') continue;
        ++k;
        std::string value;
        if (k < h.size() && h[k] == '"') {
            for (++k; k < h.size() && h[k] != '"'; ++k) {
                if (h[k] == '\\' && k + 1 < h.size()) ++k;
                value += h[k];
            }
            ++k;
        } else {
            while (k < h.size() && h[k] != ',') value += h[k++];
        }
        c.params[key] = value;
    }
    return c;
}

// The first message of a registry's error document, if it has one.
std::string registryError(const std::string& body) {
    json::Value v;
    if (json::Unmarshal(std::string_view(body), &v) || !v.IsObject()) return {};
    const json::Value& errors = v["errors"];
    if (!errors.IsArray() || errors.size() == 0) return {};
    const json::Value& e = errors[0];
    std::string code = e["code"].IsString() ? e["code"].AsString().str() : std::string();
    std::string message = e["message"].IsString() ? e["message"].AsString().str() : std::string();
    if (code.empty()) return message;
    return message.empty() ? code : code + ": " + message;
}

// A response: its status and headers, and its body unless a sink took it.
struct Reply {
    int status = 0;
    std::string location;
    std::string contentType;
    std::string body;
    std::optional<std::string> error;  // the request failed, or authentication did
    bool transient = false;            // worth trying again
};

// A body to send: opened again for each attempt.
struct Body {
    std::function<gopp::ptr<gopp::io::Reader>()> open;
    std::int64_t length = 0;
    std::string type;
};

// Receives a successful response's body, in pieces.
using Sink = std::function<std::optional<std::string>(std::span<const gopp::byte>)>;

// One repository of a registry, with the token or credentials its requests
// carry once it asked for authentication (DOCKER-002, DOCKER-003). No
// secret ever goes into an error or a URL it reports.
class Repository {
public:
    Repository(const Reference& ref, std::string actions, const download::Options& o)
        : ref_(ref), actions_(std::move(actions)), o_(o), base_("https://" + apiHost(ref.registry) + "/v2/" + ref.repository + "/") {
        rt_ = o.transport;
        // Through the proxy, as for the primitive http (DOCKER-002 rule 2,
        // DOWNLOAD-001 rule 18).
        if (!rt_) rt_ = download::NewTransport();
    }

    const std::string& Base() const { return base_; }

    // Sends method to url (relative to the repository's base), retrying
    // transient failures.
    Reply Do(const std::string& method, const std::string& url, const std::vector<std::pair<std::string, std::string>>& headers,
             const Body* body = nullptr, const Sink& sink = {}, const std::function<void()>& restart = {}) {
        std::string target = url.starts_with("https://") || url.starts_with("http://") ? url : base_ + url;
        Reply last;
        std::size_t attempts = 0;
        for (std::size_t k = 0; k <= o_.waits.size(); ++k) {
            // Stopped (ENGINE-003): no retry.
            if (k > 0 && !download::Wait(o_, o_.waits[k - 1])) return last;
            ++attempts;
            if (restart) restart();
            last = once(method, target, headers, body, sink);
            if (!last.transient || download::Stopped(o_)) return last;
        }
        if (last.error) last.error = std::format("{} attempts failed; the last: {}", attempts, *last.error);
        return last;
    }

private:
    Reply once(const std::string& method, std::string url, const std::vector<std::pair<std::string, std::string>>& headers, const Body* body,
               const Sink& sink) {
        bool sendAuth = true;
        bool authenticated = false;
        for (int redirects = 0;;) {
            auto [ctx, cancel] = gopp::context::WithCancel(download::ContextOf(o_));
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
            Reply r;
            auto failed = [&](const gopp::error& e) {
                r.transient = true;
                r.error = idled->load() ? std::format("{} {}: no data for {} s", method, url, static_cast<long long>(o_.idle.Seconds()))
                                        : std::format("{} {}: {}", method, url, e.Error().str());
                return r;
            };
            gopp::ptr<gopp::io::Reader> rb;
            if (body) rb = body->open();
            auto [req, err] = http::NewRequestWithContext(ctx, method, url, rb);
            if (err) {
                r.error = std::format("{} {}: {}", method, url, err.Error().str());
                return r;
            }
            if (body) {
                req->ContentLength = body->length;
                req->Header.Set("Content-Type", gopp::string(body->type));
            }
            for (const auto& [k, v] : headers) req->Header.Set(k, gopp::string(v));
            if (sendAuth && !authorization_.empty()) req->Header.Set("Authorization", gopp::string(authorization_));
            auto [resp, rerr] = download::RoundTrip(rt_, req);
            if (rerr) return failed(rerr);
            struct Close {
                gopp::ptr<http::Response> r;
                ~Close() {
                    if (r && r->Body) r->Body->Close();
                }
            } close{resp};
            r.status = resp->StatusCode;
            r.location = resp->Header.Get("Location").str();
            r.contentType = resp->Header.Get("Content-Type").str();
            if ((method == "GET" || method == "HEAD") && (r.status == 301 || r.status == 302 || r.status == 303 || r.status == 307 || r.status == 308)) {
                if (r.location.empty() || ++redirects > 10) {
                    r.error = std::format("{} {}: status {}, a redirect that can't be followed", method, url, r.status);
                    return r;
                }
                std::string next = resolve(url, r.location);
                // Credentials go to the registry only, never to the
                // storage a blob is redirected to.
                if (hostOf(next) != hostOf(url)) sendAuth = false;
                url = next;
                continue;
            }
            if (r.status == 401 && !authenticated && sendAuth) {
                if (auto e = authenticate(resp->Header.Get("WWW-Authenticate").str())) {
                    r.error = *e;
                    return r;
                }
                authenticated = true;
                continue;
            }
            bool keep = !(sink && r.status >= 200 && r.status <= 299);
            std::size_t kept = 0;
            std::array<gopp::byte, 65536> buf;
            for (;;) {
                auto [n, e] = resp->Body->Read(std::span<gopp::byte>(buf.data(), buf.size()));
                if (n > 0) {
                    timer->Reset(o_.idle);
                    auto got = std::span<const gopp::byte>(buf.data(), static_cast<std::size_t>(n));
                    if (!keep) {
                        if (auto se = sink(got)) {
                            r.error = *se;
                            return r;
                        }
                    } else if (kept < maxDocument) {
                        r.body.append(reinterpret_cast<const char*>(got.data()), got.size());
                        kept += got.size();
                    }
                }
                if (e == gopp::io::EOF_) break;
                if (e) return failed(e);
            }
            if (r.status == 429 || r.status >= 500) {
                r.transient = true;
                std::string why = registryError(r.body);
                r.error = std::format("{} {}: status {}{}", method, url, r.status, why.empty() ? std::string() : ": " + why);
                return r;
            }
            if (r.status == 401 || r.status == 403) {
                r.error = credentials_ ? std::format("the registry {} refused the credentials of the Docker config file {} (status {})", ref_.registry,
                                                     ConfigFile(), r.status)
                                       : std::format("the registry {} requires credentials, and the Docker config file {} has none for it (status {})",
                                                     ref_.registry, ConfigFile(), r.status);
                return r;
            }
            return r;
        }
    }

    // Answers a challenge: the registry's token for the repository, or the
    // credentials themselves with Basic.
    std::optional<std::string> authenticate(const std::string& header) {
        Challenge c = parseChallenge(header);
        if (!loaded_) {
            loaded_ = true;
            auto creds = CredentialsFor(ref_.registry, ConfigFile());
            if (auto* e = std::get_if<std::string>(&creds)) return *e;
            credentials_ = std::get<std::optional<Credentials>>(creds);
        }
        if (c.scheme == "basic") {
            if (!credentials_ || credentials_->username.empty()) {
                return std::format("the registry {} requires credentials, and the Docker config file {} has none for it", ref_.registry, ConfigFile());
            }
            std::string up = credentials_->username + ":" + credentials_->password;
            authorization_ = "Basic " + gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view(up))).str();
            return std::nullopt;
        }
        if (c.scheme != "bearer" || c.params["realm"].empty()) {
            return std::format("the registry {} asks for authentication Jolt doesn't know: \"{}\"", ref_.registry, c.scheme);
        }
        std::string realm = c.params["realm"];
        std::string scope = std::format("repository:{}:{}", ref_.repository, actions_);
        std::string query = "service=" + gopp::url::QueryEscape(c.params["service"]).str() + "&scope=" + gopp::url::QueryEscape(scope).str();
        auto [ctx, cancel] = gopp::context::WithCancel(download::ContextOf(o_));
        struct Stop {
            gopp::context::CancelFunc c;
            ~Stop() { c(); }
        } stop{cancel};
        gopp::ptr<http::Request> req;
        gopp::error err;
        if (credentials_ && !credentials_->identitytoken.empty()) {
            // An identity token is an OAuth2 refresh token.
            std::string form = query + "&grant_type=refresh_token&client_id=jolt&refresh_token=" + gopp::url::QueryEscape(credentials_->identitytoken).str();
            std::tie(req, err) = http::NewRequestWithContext(ctx, "POST", realm, gopp::strings::NewReader(gopp::string(form)));
            if (!err) {
                req->ContentLength = static_cast<std::int64_t>(form.size());
                req->Header.Set("Content-Type", "application/x-www-form-urlencoded");
            }
        } else {
            std::tie(req, err) = http::NewRequestWithContext(ctx, "GET", realm + (realm.find('?') == std::string::npos ? "?" : "&") + query);
            if (!err && credentials_ && !credentials_->username.empty()) {
                std::string up = credentials_->username + ":" + credentials_->password;
                req->Header.Set("Authorization", gopp::string("Basic " + gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view(up))).str()));
            }
        }
        if (err) return std::format("the token service {} of the registry {}: {}", realm, ref_.registry, err.Error().str());
        auto [resp, rerr] = download::RoundTrip(rt_, req);
        if (rerr) return std::format("the token service {} of the registry {}: {}", realm, ref_.registry, rerr.Error().str());
        struct Close {
            gopp::ptr<http::Response> r;
            ~Close() {
                if (r && r->Body) r->Body->Close();
            }
        } close{resp};
        auto [b, berr] = gopp::io::ReadAll(*resp->Body);
        if (resp->StatusCode == 401 || resp->StatusCode == 403) {
            if (credentials_) {
                return std::format("the registry {} refused the credentials of the Docker config file {} (status {})", ref_.registry, ConfigFile(),
                                   resp->StatusCode);
            }
            return std::format("the registry {} requires credentials, and the Docker config file {} has none for it (status {})", ref_.registry,
                               ConfigFile(), resp->StatusCode);
        }
        if (berr || resp->StatusCode < 200 || resp->StatusCode > 299) {
            return std::format("the token service {} of the registry {} answered with status {}", realm, ref_.registry, resp->StatusCode);
        }
        json::Value v;
        if (json::Unmarshal(gopp::asStringView(b), &v) || !v.IsObject()) {
            return std::format("the token service {} of the registry {} answered with something that isn't JSON", realm, ref_.registry);
        }
        std::string token = v["token"].IsString() ? v["token"].AsString().str() : v["access_token"].IsString() ? v["access_token"].AsString().str() : "";
        if (token.empty()) return std::format("the token service {} of the registry {} gave no token", realm, ref_.registry);
        authorization_ = "Bearer " + token;
        return std::nullopt;
    }

    Reference ref_;
    std::string actions_;  // pull, or pull,push
    const download::Options& o_;
    std::string base_;
    gopp::ptr<http::RoundTripper> rt_;
    bool loaded_ = false;
    std::optional<Credentials> credentials_;
    std::string authorization_;  // a secret: never reported
};

// What a request that didn't succeed says.
std::string failure(const std::string& what, const Reply& r) {
    if (r.error) return std::format("{}: {}", what, *r.error);
    std::string why = registryError(r.body);
    return std::format("{}: the registry answered with status {}{}", what, r.status, why.empty() ? std::string() : ": " + why);
}

const std::vector<std::pair<std::string, std::string>> acceptManifests = {
    {"Accept", std::format("{}, {}, {}, {}", ociManifest, ociIndex, dockerManifest, dockerList)}};

}  // namespace

// ---- layouts and archives

std::string DigestOf(std::string_view data) { return digestOf(data); }

std::variant<Document, std::string> ParseDocument(std::string bytes, const std::string& contentType) {
    Document d;
    d.bytes = std::move(bytes);
    if (json::Unmarshal(std::string_view(d.bytes), &d.value) || !d.value.IsObject()) return std::string("it isn't a JSON object");
    if (d.value["mediaType"].IsString()) d.mediaType = d.value["mediaType"].AsString().str();
    if (d.mediaType.empty()) d.mediaType = contentType.substr(0, contentType.find(';'));
    if (d.mediaType.empty() || d.mediaType == "application/json") d.mediaType = d.value["manifests"].IsArray() ? ociIndex : ociManifest;
    return d;
}

bool IsIndex(const std::string& mediaType) { return mediaType == ociIndex || mediaType == dockerList; }

namespace {

// A descriptor's platform as <os>/<arch>[/<variant>].
std::string platformOf(const json::Value& d) {
    const json::Value& p = d["platform"];
    if (!p.IsObject()) return {};
    std::string os = p["os"].IsString() ? p["os"].AsString().str() : "";
    std::string arch = p["architecture"].IsString() ? p["architecture"].AsString().str() : "";
    std::string variant = p["variant"].IsString() ? p["variant"].AsString().str() : "";
    return variant.empty() ? os + "/" + arch : os + "/" + arch + "/" + variant;
}

std::optional<Blob> descriptor(const json::Value& d) {
    if (!d.IsObject() || !d["digest"].IsString() || !IsDigest(d["digest"].AsString().str())) return std::nullopt;
    Blob b;
    b.digest = d["digest"].AsString().str();
    if (d["size"].IsNumber()) b.size = static_cast<std::int64_t>(d["size"].AsNumber());
    if (d["mediaType"].IsString()) b.mediaType = d["mediaType"].AsString().str();
    return b;
}

// The image manifests of an index document, with their platforms.
std::vector<std::pair<std::string, Blob>> indexImages(const Document& index) {
    std::vector<std::pair<std::string, Blob>> out;
    const json::Value& ms = index.value["manifests"];
    for (std::size_t k = 0; ms.IsArray() && k < ms.size(); ++k) {
        std::string p = platformOf(ms[k]);
        if (p.empty() || p.starts_with("unknown/")) continue;  // attestations
        if (auto d = descriptor(ms[k])) out.emplace_back(p, *d);
    }
    return out;
}

// Whether a descriptor's platform is the one asked for: equal, or with a
// variant when the one asked for has none.
bool platformMatches(const std::string& have, const std::string& want) {
    return have == want || (std::count(want.begin(), want.end(), '/') == 1 && have.starts_with(want + "/"));
}

std::string hexPart(const std::string& digest) { return digest.substr(7); }

// A file written in a tar archive: header, then content.
std::optional<std::string> tarFile(gopp::tar::Writer& tw, const std::string& name, const std::string* file, const std::string* text) {
    namespace tar = gopp::tar;
    tar::Header h;
    h.Name = gopp::string(name);
    h.Typeflag = tar::TypeReg;
    h.Mode = 0644;
    h.ModTime = gopp::time::Unix(0, 0);
    if (file) {
        auto [fi, err] = gos::Stat(*file);
        // A size only a regular file has, as std::filesystem::file_size.
        if (!err && fi->IsDir()) err = gopp::syscall::EISDIR_;
        else if (!err && !fi->Mode().IsRegular()) err = gopp::syscall::ENOTSUP_;
        if (err) return std::format("{}: {}", *file, errorText(err));
        h.Size = fi->Size();
    } else {
        h.Size = static_cast<gopp::int64>(text->size());
    }
    if (auto e = tw.WriteHeader(h)) return std::format("can't write {} in the archive: {}", name, e.Error().str());
    if (text) {
        if (auto [n, e] = tw.Write(gopp::as_bytes(std::string_view(*text))); e) return std::format("can't write {} in the archive: {}", name, e.Error().str());
        return std::nullopt;
    }
    // What can be read of the file; the archive's writer notices a short one.
    auto [in, oerr] = gos::Open(*file);
    if (oerr) return std::nullopt;
    std::array<gopp::byte, 65536> buf;
    for (;;) {
        auto [n, rerr] = in->Read(std::span<gopp::byte>(buf.data(), buf.size()));
        if (n > 0) {
            auto [w, e] = tw.Write(std::span<const gopp::byte>(buf.data(), static_cast<std::size_t>(n)));
            if (e) {
                in->Close();
                return std::format("can't write {} in the archive: {}", name, e.Error().str());
            }
        }
        if (rerr) break;
    }
    in->Close();
    return std::nullopt;
}

std::optional<std::string> tarDir(gopp::tar::Writer& tw, const std::string& name) {
    namespace tar = gopp::tar;
    tar::Header h;
    h.Name = gopp::string(name);
    h.Typeflag = tar::TypeDir;
    h.Mode = 0755;
    h.ModTime = gopp::time::Unix(0, 0);
    if (auto e = tw.WriteHeader(h)) return std::format("can't write {} in the archive: {}", name, e.Error().str());
    return std::nullopt;
}

std::string jsonString(const std::string& s) {
    auto [b, err] = json::Marshal(gopp::string(s));
    return std::string(gopp::asStringView(b));
}

}  // namespace

std::variant<std::vector<Blob>, std::string> BlobsOf(const Document& m) {
    std::vector<Blob> out;
    auto config = descriptor(m.value["config"]);
    if (!config) return std::string("the manifest has no config");
    out.push_back(*config);
    const json::Value& layers = m.value["layers"];
    if (!layers.IsArray()) return std::string("the manifest has no layers");
    for (std::size_t k = 0; k < layers.size(); ++k) {
        auto l = descriptor(layers[k]);
        if (!l) return std::format("the manifest's layer {} has no digest", k);
        out.push_back(*l);
    }
    return out;
}

std::optional<std::string> WriteArchive(const std::string& archive, const Document& manifest, const std::string& digest, const std::string& platform,
                                        const std::vector<std::string>& names, const std::vector<ArchiveBlob>& blobs, const std::string& compression) {
    auto [f, err] = gopp::os::Create(archive);
    if (err) return std::format("{}: {}", archive, err.Error().str());
    // The compressor, which the tar writer writes through; none for none.
    gopp::ptr<gopp::io::WriteCloser> zw;
    gopp::error zerr;
    if (compression == "gz") {
        zw = gopp::gzip::NewWriter(f);
    } else if (compression == "bz2") {
        zw = gopp::bzip2::NewWriter(f);
    } else if (compression == "xz") {
        std::tie(zw, zerr) = gopp::xz::NewWriter(f);
    } else if (compression == "zst") {
        std::tie(zw, zerr) = gopp::zstd::NewWriter(f);
    } else if (compression == "lz4") {
        zw = gopp::lz4::NewWriter(f);
    }
    if (zerr) {
        f->Close();
        return std::format("can't write {}: {}", archive, zerr.Error().str());
    }
    gopp::ptr<gopp::tar::Writer> tw = zw ? gopp::tar::NewWriter(zw) : gopp::tar::NewWriter(f);
    std::string layout = R"({"imageLayoutVersion":"1.0.0"})";
    std::string plat;
    if (!platform.empty()) {
        std::string os = platform.substr(0, platform.find('/'));
        std::string rest = platform.substr(platform.find('/') + 1);
        std::string arch = rest.substr(0, rest.find('/'));
        std::string variant = rest.find('/') == std::string::npos ? std::string() : rest.substr(rest.find('/') + 1);
        plat = std::format(R"(,"platform":{{"architecture":"{}","os":"{}"{}}})", arch, os, variant.empty() ? std::string() : std::format(R"(,"variant":"{}")", variant));
    }
    std::string entries;
    auto entry = [&](const std::string& annotations) {
        entries += std::format(R"({}{{"mediaType":"{}","digest":"{}","size":{}{}{}}})", entries.empty() ? "" : ",", manifest.mediaType, digest,
                               manifest.bytes.size(), plat, annotations);
    };
    if (names.empty()) entry("");
    for (const auto& n : names) entry(std::format(R"(,"annotations":{{"org.opencontainers.image.ref.name":{}}})", jsonString(n)));
    std::string index = std::format(R"({{"schemaVersion":2,"manifests":[{}]}})", entries);
    std::optional<std::string> e;
    if (!e) e = tarFile(*tw, "oci-layout", nullptr, &layout);
    if (!e) e = tarFile(*tw, "index.json", nullptr, &index);
    if (!e) e = tarDir(*tw, "blobs/");
    if (!e) e = tarDir(*tw, "blobs/sha256/");
    // The manifest and the blobs, sorted by digest.
    std::vector<const ArchiveBlob*> sorted;
    for (const auto& b : blobs) sorted.push_back(&b);
    std::sort(sorted.begin(), sorted.end(), [](const ArchiveBlob* x, const ArchiveBlob* y) { return x->digest < y->digest; });
    std::set<std::string> written;
    bool manifestWritten = false;
    auto writeManifest = [&] {
        if (manifestWritten || e) return;
        manifestWritten = true;
        if (written.insert(hexPart(digest)).second) e = tarFile(*tw, "blobs/sha256/" + hexPart(digest), nullptr, &manifest.bytes);
    };
    for (const ArchiveBlob* b : sorted) {
        if (e) break;
        if (!manifestWritten && digest < b->digest) writeManifest();
        if (e || !written.insert(hexPart(b->digest)).second) continue;
        e = b->bytes ? tarFile(*tw, "blobs/sha256/" + hexPart(b->digest), nullptr, &*b->bytes)
                     : tarFile(*tw, "blobs/sha256/" + hexPart(b->digest), &b->file, nullptr);
    }
    writeManifest();
    if (auto ce = tw->Close(); ce && !e) e = std::format("can't write {}: {}", archive, ce.Error().str());
    if (zw) {
        if (auto ce = zw->Close(); ce && !e) e = std::format("can't write {}: {}", archive, ce.Error().str());
    }
    if (auto ce = f->Close(); ce && !e) e = std::format("can't write {}: {}", archive, ce.Error().str());
    return e;
}


// ---- fields and references

bool IsPrimitive(const std::string& kind) { return kind == "oci.pull" || kind == "oci.push" || kind == "oci.build" || kind == "oci.run"; }

bool NeverCached(const std::string& kind) { return kind == "oci.push" || kind == "http.put" || kind == "github.release"; }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "oci.pull") return pullFields;
    if (kind == "oci.build" || kind == "oci.run") return BuildFields();
    if (kind == "oci.push") return pushFields;
    return noFields;
}

std::string Reference::String() const {
    std::string s = registry + "/" + repository;
    if (!tag.empty()) s += ":" + tag;
    if (!digest.empty()) s += "@" + digest;
    return s;
}

std::optional<Reference> ParseReference(const std::string& s) {
    Reference r;
    std::string rest = s;
    if (auto at = rest.find('@'); at != std::string::npos) {
        r.digest = rest.substr(at + 1);
        rest = rest.substr(0, at);
        if (!IsDigest(r.digest)) return std::nullopt;
    }
    auto slash = rest.find('/');
    if (slash == std::string::npos) return std::nullopt;
    r.registry = rest.substr(0, slash);
    if (!isRegistry(r.registry)) return std::nullopt;
    std::string path = rest.substr(slash + 1);
    // A tag follows the last colon after the last slash.
    auto lastSlash = path.rfind('/');
    auto colon = path.rfind(':');
    if (colon != std::string::npos && (lastSlash == std::string::npos || colon > lastSlash)) {
        r.tag = path.substr(colon + 1);
        path = path.substr(0, colon);
        if (!isTag(r.tag)) return std::nullopt;
    }
    if (path.empty()) return std::nullopt;
    for (std::size_t k = 0; k <= path.size();) {
        std::size_t next = path.find('/', k);
        if (next == std::string::npos) next = path.size();
        if (!isComponent(path.substr(k, next - k))) return std::nullopt;
        k = next + 1;
    }
    r.repository = path;
    return r;
}

bool IsDigest(const std::string& s) { return s.size() == 71 && s.starts_with("sha256:") && std::all_of(s.begin() + 7, s.end(), isHex); }

bool IsPlatform(const std::string& s) {
    std::vector<std::string> parts;
    for (std::size_t k = 0; k <= s.size();) {
        std::size_t next = s.find('/', k);
        if (next == std::string::npos) next = s.size();
        parts.push_back(s.substr(k, next - k));
        k = next + 1;
    }
    if (parts.size() < 2 || parts.size() > 3) return false;
    return std::all_of(parts.begin(), parts.end(), [](const std::string& p) {
        return !p.empty() && std::all_of(p.begin(), p.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-'; });
    });
}

std::variant<PullJob, FieldError> CheckPull(const cxx::FieldValues& f, const std::string& task, const std::string& platform,
                                            const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& field) { return names ? names(field) : field; };
    auto in = [&](std::string what) { return std::format("the task \"{}\": {}", task, what); };
    PullJob j;
    j.image = getString(f, "image");
    j.digest = getString(f, "digest");
    j.name = getString(f, "name");
    j.platform = getString(f, "platform");
    if (j.platform.empty()) j.platform = platform;
    if (j.name.empty()) j.name = j.image;
    auto ref = ParseReference(j.image);
    if (j.image.empty()) return FieldError{"image", in(std::format("{} isn't set", n("image")))};
    if (!ref || !ref->tag.empty() || !ref->digest.empty()) {
        return FieldError{"image", in(std::format("{} \"{}\" isn't of the form <registry>/<repository>, such as docker.io/library/busybox", n("image"), j.image))};
    }
    j.ref = *ref;
    if (j.digest.empty()) return FieldError{"digest", in(std::format("{} isn't set", n("digest")))};
    if (!IsDigest(j.digest)) {
        return FieldError{"digest", in(std::format("{} \"{}\" isn't sha256: followed by 64 lower-case hexadecimal characters", n("digest"), j.digest))};
    }
    if (!IsPlatform(j.platform)) return FieldError{"platform", in(std::format("{} \"{}\" isn't of the form <os>/<arch>[/<variant>]", n("platform"), j.platform))};
    // Several platforms (DOCKER-002 rule 1, DOCKER-006).
    if (auto it = f.find("platforms"); it != f.end()) {
        for (const auto& v : it->second.items) {
            std::string p = v.Plain();
            if (!IsPlatform(p)) return FieldError{"platforms", in(std::format("{} has \"{}\", which isn't of the form <os>/<arch>[/<variant>]", n("platforms"), p))};
            if (std::find(j.platforms.begin(), j.platforms.end(), p) != j.platforms.end()) {
                return FieldError{"platforms", in(std::format("{} has \"{}\" twice", n("platforms"), p))};
            }
            j.platforms.push_back(p);
        }
    }
    return j;
}

std::variant<PushJob, FieldError> CheckPush(const cxx::FieldValues& f, const std::string& task, const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& field) { return names ? names(field) : field; };
    PushJob j;
    if (auto it = f.find("archive"); it != f.end()) j.archive = it->second;
    if (auto it = f.find("refs"); it != f.end()) {
        for (const auto& r : it->second.items) {
            auto ref = ParseReference(r.Plain());
            if (!ref || ref->tag.empty() || !ref->digest.empty()) {
                return FieldError{"refs", std::format("the task \"{}\": {} has \"{}\", which isn't of the form <registry>/<repository>:<tag>", task, n("refs"),
                                                      r.Plain())};
            }
            j.refs.push_back(*ref);
        }
    }
    return j;
}

std::vector<std::string> PullOutputs(const std::string& task) { return {task + ".oci.tar", task + ".digest"}; }

std::vector<std::vector<std::string>> PullInfluences(const PullJob& j) {
    if (!j.platforms.empty()) {
        std::vector<std::string> ps{"platforms"};
        ps.insert(ps.end(), j.platforms.begin(), j.platforms.end());
        return {{"image", j.image}, {"digest", j.digest}, ps};
    }
    return {{"image", j.image}, {"digest", j.digest}, {"platform", j.platform}};
}

std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx) {
    if (kind == "oci.build" || kind == "oci.run") return TranslateBuild(fields, ctx);  // DOCKER-001, DOCKER-004
    cxx::Command c;
    if (kind == "oci.pull") {
        auto j = CheckPull(fields, ctx.task_name, ctx.target_os + "/" + ctx.target_arch);
        if (auto* e = std::get_if<FieldError>(&j)) return e->message;
        c.outputs = PullOutputs(ctx.task_name);
        return c;
    }
    if (kind == "oci.push") {
        auto j = CheckPush(fields, ctx.task_name);
        if (auto* e = std::get_if<FieldError>(&j)) return e->message;
        // It reads the image's archive and writes nothing.
        c.inputs.push_back(std::get<PushJob>(j).archive);
        return c;
    }
    return std::format("there is no primitive named \"{}\"", kind);
}

// ---- credentials

std::string ConfigFile() {
    if (gopp::string d = gos::Getenv("DOCKER_CONFIG"); !d.empty()) return filepath::Join(d, "config.json").str();
    return filepath::Join(gos::Getenv("HOME"), ".docker", "config.json").str();
}

std::variant<std::optional<Credentials>, std::string> CredentialsFor(const std::string& registry, const std::string& file) {
    if (gos::Stat(file).second) return std::optional<Credentials>{};
    auto [data, rerr] = gos::ReadFile(file);
    // A directory opens, and reads as nothing.
    if (rerr && !gopp::errors::Is(rerr, gopp::syscall::EISDIR_)) return std::format("the Docker config file {} can't be read", file);
    json::Value v;
    if (json::Unmarshal(gopp::asStringView(data), &v) || !v.IsObject()) return std::format("the Docker config file {} isn't a JSON object", file);
    const json::Value& auths = v["auths"];
    if (!auths.IsObject()) return std::optional<Credentials>{};
    // An entry's key may be a URL: https://index.docker.io/v1/ is docker.io's.
    auto hostOfKey = [](std::string k) {
        for (const char* scheme : {"https://", "http://"}) {
            if (k.starts_with(scheme)) k = k.substr(std::string(scheme).size());
        }
        k = k.substr(0, k.find('/'));
        if (k == "index.docker.io" || k == "registry-1.docker.io") k = "docker.io";
        return k;
    };
    std::string want = hostOfKey(registry);
    for (const auto& [key, entry] : auths.AsObject()) {
        if (hostOfKey(key.str()) != want || !entry.IsObject()) continue;
        Credentials c;
        if (entry["identitytoken"].IsString()) c.identitytoken = entry["identitytoken"].AsString().str();
        if (entry["auth"].IsString() && !entry["auth"].AsString().empty()) {
            auto [b, err] = gopp::base64::StdEncoding.DecodeString(entry["auth"].AsString().str());
            std::string up(gopp::asStringView(b));
            auto colon = up.find(':');
            if (err || colon == std::string::npos) {
                return std::format("the Docker config file {}: the auth of {} isn't base64 user:password", file, key.str());
            }
            c.username = up.substr(0, colon);
            c.password = up.substr(colon + 1);
        } else if (entry["username"].IsString()) {
            c.username = entry["username"].AsString().str();
            if (entry["password"].IsString()) c.password = entry["password"].AsString().str();
        }
        if (c.username.empty() && c.identitytoken.empty()) continue;
        return std::optional<Credentials>(c);
    }
    return std::optional<Credentials>{};
}

// ---- pull

std::variant<std::vector<std::string>, std::string> ListTags(const Reference& ref, const download::Options& o) {
    Repository repo(ref, "pull", o);
    std::vector<std::string> tags;
    std::string next = "tags/list";
    for (int pages = 0; !next.empty() && pages < 1000; ++pages) {
        Reply r = repo.Do("GET", next, {{"Accept", "application/json"}});
        if (r.error || r.status != 200) return failure(std::format("{}/{}: the tags", ref.registry, ref.repository), r);
        json::Value v;
        if (json::Unmarshal(std::string_view(r.body), &v) || !v.IsObject()) {
            return std::format("{}/{}: the registry's list of tags isn't JSON", ref.registry, ref.repository);
        }
        if (v["tags"].IsArray()) {
            for (const auto& t : v["tags"].AsArray()) {
                if (t.IsString()) tags.push_back(t.AsString().str());
            }
        }
        next.clear();
        (void)pages;
    }
    return tags;
}

std::variant<Manifest, std::string> GetManifest(const Reference& ref, const std::string& reference, const download::Options& o) {
    Repository repo(ref, "pull", o);
    Reply r = repo.Do("GET", "manifests/" + reference, acceptManifests);
    if (r.error || r.status != 200) return failure(std::format("{}/{}: the manifest {}", ref.registry, ref.repository, reference), r);
    Manifest m;
    m.digest = digestOf(r.body);
    m.media_type = r.contentType;
    m.bytes = std::move(r.body);
    return m;
}

std::optional<std::string> GetBlob(const Reference& ref, const std::string& digest, const std::string& file, const download::Options& o) {
    Repository repo(ref, "pull", o);
    gopp::ptr<gopp::hash::Hash> sum;
    gopp::ptr<gos::File> out;
    bool written = false;
    auto restart = [&] {
        sum = gopp::sha256::New();
        if (out) out->Close();
        auto [f, err] = gos::OpenFile(file, gos::O_WRONLY_ | gos::O_CREATE_ | gos::O_TRUNC_, 0666);
        out = err ? nullptr : f;
        written = !err;
    };
    auto sink = [&](std::span<const gopp::byte> got) -> std::optional<std::string> {
        (void)sum->Write(got);
        if (written) written = !out->Write(got).second;
        if (!written) return std::format("can't write {}", file);
        return std::nullopt;
    };
    Reply r = repo.Do("GET", "blobs/" + digest, {}, nullptr, sink, restart);
    if (out) out->Close();
    if (r.error || r.status != 200) return failure(std::format("{}/{}: the blob {}", ref.registry, ref.repository, digest), r);
    std::string got = "sha256:" + hexOf(sum->Sum(gopp::slice<gopp::byte>()));
    if (got != digest) return std::format("{}/{}: the blob {} has the digest {}", ref.registry, ref.repository, digest, got);
    return std::nullopt;
}

std::variant<std::string, std::string> Pull(const PullJob& j, const std::string& archive, const std::string& tmp, const download::Options& o) {
    auto fail = [&](const std::string& why) { return std::variant<std::string, std::string>(std::in_place_index<1>, std::format("{}: {}", j.image, why)); };
    Repository repo(j.ref, "pull", o);

    // The manifest or index the digest names, checked against it.
    auto fetchDocument = [&](const std::string& digest, const std::string& what) -> std::variant<Document, std::string> {
        Reply r = repo.Do("GET", "manifests/" + digest, acceptManifests);
        if (r.error || r.status != 200) return failure(std::format("the {} {}", what, digest), r);
        std::string got = digestOf(r.body);
        if (got != digest) return std::format("the registry served a {} with the digest {}, but {} is expected", what, got, digest);
        auto d = ParseDocument(std::move(r.body), r.contentType);
        if (auto* e = std::get_if<std::string>(&d)) return std::format("the {} {}: {}", what, digest, *e);
        return d;
    };
    auto first = fetchDocument(j.digest, "manifest");
    if (auto* e = std::get_if<std::string>(&first)) return fail(*e);
    Document top = std::get<Document>(std::move(first));
    const std::string dir = filepath::Join(tmp, "blobs").str();
    if (auto err = gos::MkdirAll(dir, 0777)) return fail(std::format("can't create {}: {}", dir, errorText(err)));
    std::set<std::string> fetched;
    // The transfer's total: the sizes of the blobs of the manifests, each
    // once, if every one is known (ENGINE-006 rule 26).
    auto setTotal = [&](const std::vector<const Document*>& manifests) {
        if (!o.progress) return;
        std::set<std::string> seen;
        std::int64_t total = 0;
        for (const Document* m : manifests) {
            auto blobs = BlobsOf(*m);
            if (blobs.index() != 0) return;
            for (const auto& b : std::get<std::vector<Blob>>(blobs)) {
                if (!seen.insert(b.digest).second) continue;
                if (b.size < 0) return;
                total += b.size;
            }
        }
        o.progress->SetTotal(total);
    };
    // The image manifest of a platform in the index: the first that
    // matches, a platform without a variant matching every variant.
    auto choose = [&](const std::string& platform) -> std::variant<std::string, std::string> {
        std::optional<std::string> chosen;
        std::vector<std::string> platforms;
        for (const auto& [p, d] : indexImages(top)) {
            if (std::find(platforms.begin(), platforms.end(), p) == platforms.end()) platforms.push_back(p);
            if (!chosen && platformMatches(p, platform)) chosen = d.digest;
        }
        if (!chosen) {
            std::string list;
            for (const auto& p : platforms) list += (list.empty() ? "" : ", ") + p;
            return std::variant<std::string, std::string>(std::in_place_index<1>, std::format("the index {} has no image for the platform {}; it has {}", j.digest,
                                                                                              platform, list.empty() ? std::string("none") : list));
        }
        return std::variant<std::string, std::string>(std::in_place_index<0>, *chosen);
    };
    // An image's manifest, config and layers, each checked against its
    // digest; its blobs for the archive.
    auto fetchImage = [&](const Document& manifest, const std::string& digest, std::vector<ArchiveBlob>& parts) -> std::optional<std::string> {
        auto blobs = BlobsOf(manifest);
        if (auto* e = std::get_if<std::string>(&blobs)) return std::format("the manifest {}: {}", digest, *e);
        for (const auto& b : std::get<std::vector<Blob>>(blobs)) {
            if (!fetched.insert(b.digest).second) continue;
            const std::string file = filepath::Join(dir, hexPart(b.digest)).str();
            // Written again from the start by each attempt; once a write fails,
            // the attempt's other writes fail too.
            gopp::ptr<gopp::hash::Hash> sum;
            gopp::ptr<gos::File> out;
            bool written = false;
            std::int64_t moved = 0;  // told to o.progress (ENGINE-006 rule 26)
            auto restart = [&] {
                if (o.progress && moved) o.progress->Add(-moved);
                moved = 0;
                sum = gopp::sha256::New();
                if (out) out->Close();
                auto [f, err] = gos::OpenFile(file, gos::O_WRONLY_ | gos::O_CREATE_ | gos::O_TRUNC_, 0666);
                out = err ? nullptr : f;
                written = !err;
            };
            auto sink = [&](std::span<const gopp::byte> got) -> std::optional<std::string> {
                if (o.progress) {
                    o.progress->Add(static_cast<std::int64_t>(got.size()));
                    moved += static_cast<std::int64_t>(got.size());
                }
                (void)sum->Write(got);
                if (written) written = !out->Write(got).second;
                if (!written) return std::format("can't write {}", file);
                return std::nullopt;
            };
            Reply r = repo.Do("GET", "blobs/" + b.digest, {}, nullptr, sink, restart);
            if (out) out->Close();
            if (r.error || r.status != 200) return failure(std::format("the blob {}", b.digest), r);
            std::string got = "sha256:" + hexOf(sum->Sum(gopp::slice<gopp::byte>()));
            if (got != b.digest) return std::format("the blob {} the manifest {} names has the digest {}", b.digest, digest, got);
            parts.push_back(ArchiveBlob{b.digest, file, std::nullopt});
        }
        return std::nullopt;
    };
    // Several platforms (DOCKER-006): an index of the image of each, in
    // their order.
    if (!j.platforms.empty()) {
        if (!IsIndex(top.mediaType)) return fail(std::format("{} is an image manifest, not an index; platforms needs an index", j.digest));
        std::vector<IndexEntry> entries;
        std::vector<ArchiveBlob> parts;
        // Each platform's manifest, before any of their blobs, whose sizes
        // make the transfer's total.
        std::vector<std::tuple<std::string, std::string, Document>> manifests;  // platform, digest, manifest
        for (const auto& p : j.platforms) {
            auto chosen = choose(p);
            if (chosen.index() == 1) return fail(std::get<1>(chosen));
            const std::string digest = std::get<0>(chosen);
            auto m = fetchDocument(digest, "manifest");
            if (auto* e = std::get_if<std::string>(&m)) return fail(*e);
            if (IsIndex(std::get<Document>(m).mediaType)) return fail(std::format("the index {} names another index, {}, for {}", j.digest, digest, p));
            manifests.emplace_back(p, digest, std::get<Document>(std::move(m)));
        }
        std::vector<const Document*> all;
        for (const auto& [p, d, m] : manifests) all.push_back(&m);
        setTotal(all);
        for (const auto& [p, digest, manifest] : manifests) {
            if (auto e = fetchImage(manifest, digest, parts)) return fail(*e);
            parts.push_back(ArchiveBlob{digest, {}, manifest.bytes});
            entries.push_back(IndexEntry{p, digest, static_cast<std::int64_t>(manifest.bytes.size()), manifest.mediaType});
        }
        Document index = IndexOf(entries);
        const std::string digest = digestOf(index.bytes);
        if (auto e = WriteArchive(archive, index, digest, "", {}, parts)) return fail(*e);
        (void)gos::RemoveAll(dir);
        return std::variant<std::string, std::string>(std::in_place_index<0>, digest);
    }
    Document manifest = top;
    std::string digest = j.digest;
    if (IsIndex(manifest.mediaType)) {
        auto chosen = choose(j.platform);
        if (chosen.index() == 1) return fail(std::get<1>(chosen));
        digest = std::get<0>(chosen);
        auto m = fetchDocument(digest, "manifest");
        if (auto* e = std::get_if<std::string>(&m)) return fail(*e);
        manifest = std::get<Document>(std::move(m));
        if (IsIndex(manifest.mediaType)) return fail(std::format("the index {} names another index, {}, for {}", j.digest, digest, j.platform));
    }
    std::vector<ArchiveBlob> parts;
    setTotal({&manifest});
    if (auto e = fetchImage(manifest, digest, parts)) return fail(*e);
    if (auto e = WriteArchive(archive, manifest, digest, j.platform, {}, parts)) return fail(*e);
    (void)gos::RemoveAll(dir);
    return std::variant<std::string, std::string>(std::in_place_index<0>, digest);
}

// ---- push

namespace {

// The layout's files of an OCI image archive (compressed or not) written
// below dir: blobs/sha256/<hex>, index.json and oci-layout.
std::optional<std::string> extractLayout(const std::string& archive, const std::string& dir) {
    namespace tar = gopp::tar;
    auto [f, oerr] = gopp::os::Open(archive);
    if (oerr) return std::format("{}: {}", archive, oerr.Error().str());
    struct Close {
        gopp::ptr<gopp::os::File> f;
        ~Close() { f->Close(); }
    } close{f};
    // An archive rule.oci.build compressed is read through its
    // decompressor, by its name's extension (DOCKER-001).
    gopp::ptr<gopp::io::Reader> in = f;
    gopp::error zerr;
    if (archive.ends_with(".gz")) {
        auto [zr, e] = gopp::gzip::NewReader(f);
        in = gopp::ptr<gopp::io::Reader>(zr), zerr = e;
    } else if (archive.ends_with(".bz2")) {
        in = gopp::bzip2::NewReader(f);
    } else if (archive.ends_with(".xz")) {
        auto [zr, e] = gopp::xz::NewReader(f);
        in = gopp::ptr<gopp::io::Reader>(zr), zerr = e;
    } else if (archive.ends_with(".zst")) {
        auto [zr, e] = gopp::zstd::NewReader(f);
        in = gopp::ptr<gopp::io::Reader>(zr), zerr = e;
    } else if (archive.ends_with(".lz4")) {
        in = gopp::ptr<gopp::io::Reader>(gopp::lz4::NewReader(f));
    }
    if (zerr) return std::format("{} can't be decompressed: {}", archive, zerr.Error().str());
    auto tr = tar::NewReader(in);
    for (;;) {
        auto [h, err] = tr->Next();
        if (err == gopp::io::EOF_) break;
        if (err) return std::format("{} isn't a tar archive: {}", archive, err.Error().str());
        std::string name = h.Name.str();
        while (name.starts_with("./")) name = name.substr(2);
        if (h.Typeflag != tar::TypeReg) continue;
        // Only the layout's files: blobs/sha256/<hex>, index.json, oci-layout.
        bool blob = name.starts_with("blobs/sha256/") && name.size() == 13 + 64 && std::all_of(name.begin() + 13, name.end(), isHex);
        if (!blob && name != "index.json" && name != "oci-layout") continue;
        const std::string to = filepath::Join(dir, name).str();
        (void)gos::MkdirAll(filepath::Dir(to), 0777);
        auto [out, cerr] = gos::OpenFile(to, gos::O_WRONLY_ | gos::O_CREATE_ | gos::O_TRUNC_, 0666);
        // A file that can't be written is reported once the entry is read.
        bool written = !cerr;
        std::array<gopp::byte, 65536> buf;
        for (;;) {
            auto [n, e] = tr->Read(std::span<gopp::byte>(buf.data(), buf.size()));
            if (n > 0 && written) written = !out->Write(std::span<const gopp::byte>(buf.data(), static_cast<std::size_t>(n))).second;
            if (e == gopp::io::EOF_) break;
            if (e) {
                if (out) out->Close();
                return std::format("{}: {}: {}", archive, name, e.Error().str());
            }
        }
        if (out && out->Close()) written = false;
        if (!written) return std::format("can't write {}", to);
    }
    return std::nullopt;
}

// The document a digest names in the layout's blobs, checked against it.
std::variant<Document, std::string> layoutDocument(const std::string& archive, const std::string& blobs, const std::string& digest,
                                                   const std::string& mediaType) {
    auto [data, err] = gos::ReadFile(filepath::Join(blobs, hexPart(digest)));
    if (err) return std::format("{}: the manifest {} isn't in it", archive, digest);
    std::string bytes(gopp::asStringView(data));
    if (digestOf(bytes) != digest) return std::format("{}: the manifest {} has the digest {}", archive, digest, digestOf(bytes));
    auto doc = ParseDocument(std::move(bytes), mediaType);
    if (auto* e = std::get_if<std::string>(&doc)) return std::format("{}: the manifest {}: {}", archive, digest, *e);
    Document d = std::get<Document>(std::move(doc));
    if (!mediaType.empty()) d.mediaType = mediaType;
    return d;
}

// The top document of an unpacked archive: its one entry of index.json,
// and its names.
std::variant<Image, std::string> layoutTop(const std::string& archive, const std::string& dir) {
    auto [indexData, ierr] = gos::ReadFile(filepath::Join(dir, "index.json"));
    if (ierr) return std::format("{} isn't an OCI image archive: it has no index.json", archive);
    json::Value index;
    if (json::Unmarshal(gopp::asStringView(indexData), &index) || !index.IsObject() || !index["manifests"].IsArray()) {
        return std::format("{}: its index.json isn't an image index", archive);
    }
    Image img;
    img.blobs = filepath::Join(dir, "blobs", "sha256").str();
    const json::Value& ms = index["manifests"];
    std::string mediaType;
    for (std::size_t k = 0; k < ms.size(); ++k) {
        auto d = descriptor(ms[k]);
        if (!d) return std::format("{}: its index.json names a manifest without a digest", archive);
        if (!img.digest.empty() && img.digest != d->digest) return std::format("{} holds more than one image", archive);
        img.digest = d->digest;
        if (ms[k]["mediaType"].IsString()) mediaType = ms[k]["mediaType"].AsString().str();
        const json::Value& name = ms[k]["annotations"]["org.opencontainers.image.ref.name"];
        if (name.IsString()) img.names.push_back(name.AsString().str());
    }
    if (img.digest.empty()) return std::format("{} holds no image", archive);
    auto doc = layoutDocument(archive, img.blobs, img.digest, mediaType);
    if (auto* e = std::get_if<std::string>(&doc)) return *e;
    img.manifest = std::get<Document>(std::move(doc));
    return img;
}

// The image's blobs, checked to be in the layout.
std::optional<std::string> imageParts(const std::string& archive, Image& img) {
    if (IsIndex(img.manifest.mediaType)) return std::format("{}: {} is an index, not an image manifest", archive, img.digest);
    auto parts = BlobsOf(img.manifest);
    if (auto* e = std::get_if<std::string>(&parts)) return std::format("{}: the manifest {}: {}", archive, img.digest, *e);
    img.parts = std::get<std::vector<Blob>>(parts);
    for (const auto& b : img.parts) {
        if (gos::Stat(filepath::Join(img.blobs, hexPart(b.digest))).second) return std::format("{}: the blob {} isn't in it", archive, b.digest);
    }
    return std::nullopt;
}

}  // namespace

std::variant<Image, std::string> UnpackImage(const std::string& archive, const std::string& dir, const std::string& platform) {
    if (auto e = extractLayout(archive, dir)) return *e;
    auto top = layoutTop(archive, dir);
    if (auto* e = std::get_if<std::string>(&top)) return *e;
    Image img = std::get<Image>(std::move(top));
    // An index of several platforms' images (DOCKER-006): the one of platform.
    if (IsIndex(img.manifest.mediaType) && !platform.empty()) {
        std::vector<std::string> have;
        std::optional<Blob> chosen;
        for (const auto& [p, d] : indexImages(img.manifest)) {
            have.push_back(p);
            if (!chosen && platformMatches(p, platform)) chosen = d;
        }
        img.platforms = have;
        if (!chosen) {
            std::string list;
            for (const auto& p : have) list += (list.empty() ? "" : ", ") + p;
            return std::format("{}: the index {} has no image for {}; it has {}", archive, img.digest, platform, list.empty() ? std::string("none") : list);
        }
        auto doc = layoutDocument(archive, img.blobs, chosen->digest, chosen->mediaType);
        if (auto* e = std::get_if<std::string>(&doc)) return *e;
        img.index = img.digest;
        img.digest = chosen->digest;
        img.manifest = std::get<Document>(std::move(doc));
    }
    if (auto e = imageParts(archive, img)) return *e;
    return img;
}

Document IndexOf(const std::vector<IndexEntry>& images) {
    std::string entries;
    for (const auto& i : images) {
        std::string os = i.platform.substr(0, i.platform.find('/'));
        std::string rest = i.platform.substr(i.platform.find('/') + 1);
        std::string arch = rest.substr(0, rest.find('/'));
        std::string variant = rest.find('/') == std::string::npos ? std::string() : rest.substr(rest.find('/') + 1);
        entries += std::format(R"({}{{"mediaType":"{}","digest":"{}","size":{},"platform":{{"architecture":"{}","os":"{}"{}}}}})", entries.empty() ? "" : ",",
                               i.mediaType, i.digest, i.size, arch, os, variant.empty() ? std::string() : std::format(R"(,"variant":"{}")", variant));
    }
    Document d;
    d.bytes = std::format(R"({{"schemaVersion":2,"mediaType":"{}","manifests":[{}]}})", OciIndex, entries);
    d.mediaType = OciIndex;
    (void)json::Unmarshal(std::string_view(d.bytes), &d.value);
    return d;
}

namespace {

// A blob's file as an upload reads it, telling a transfer's progress the
// bytes read (ENGINE-006 rule 26).
class CountingReader final : public gopp::io::Reader {
public:
    CountingReader(gopp::ptr<gopp::io::Reader> r, std::shared_ptr<download::Progress> progress, std::shared_ptr<std::atomic<std::int64_t>> moved)
        : r_(std::move(r)), progress_(std::move(progress)), moved_(std::move(moved)) {}
    std::pair<gopp::isize, gopp::error> Read(std::span<gopp::byte> p) override {
        auto [n, err] = r_->Read(p);
        if (n > 0) {
            progress_->Add(n);
            *moved_ += n;
        }
        return {n, err};
    }

private:
    gopp::ptr<gopp::io::Reader> r_;
    std::shared_ptr<download::Progress> progress_;
    std::shared_ptr<std::atomic<std::int64_t>> moved_;
};

}  // namespace

std::variant<std::vector<Pushed>, std::string> Push(const std::string& archive, const std::vector<Reference>& refs, const std::string& tmp,
                                                    const download::Options& o) {
    const std::string dir = filepath::Join(tmp, "image").str();
    if (auto e = extractLayout(archive, dir)) return *e;
    auto top = layoutTop(archive, dir);
    if (auto* e = std::get_if<std::string>(&top)) return *e;
    Image root = std::get<Image>(std::move(top));
    // The images to upload before the reference's manifest: the one image,
    // or each of an index's (DOCKER-006).
    std::vector<Image> images;
    if (IsIndex(root.manifest.mediaType)) {
        for (const auto& [p, d] : indexImages(root.manifest)) {
            Image img;
            img.blobs = root.blobs;
            img.digest = d.digest;
            auto doc = layoutDocument(archive, root.blobs, d.digest, d.mediaType);
            if (auto* e = std::get_if<std::string>(&doc)) return *e;
            img.manifest = std::get<Document>(std::move(doc));
            if (auto e = imageParts(archive, img)) return *e;
            images.push_back(std::move(img));
        }
    } else {
        if (auto e = imageParts(archive, root)) return *e;
    }
    std::vector<Reference> to = refs;
    if (to.empty()) {
        for (const auto& n : root.names) {
            auto r = ParseReference(n);
            if (!r || r->tag.empty()) return std::format("the image {} is tagged \"{}\", which isn't of the form <registry>/<repository>:<tag>; set refs", root.digest, n);
            to.push_back(*r);
        }
    }
    if (to.empty()) return std::format("the image {} has no tags to push to; set refs", root.digest);
    std::vector<Pushed> out;
    for (const auto& ref : to) {
        const std::string name = ref.String();
        auto fail = [&](const std::string& why) { return std::variant<std::vector<Pushed>, std::string>(std::format("{}: {}", name, why)); };
        Repository repo(ref, "pull,push", o);
        Pushed p{name, root.digest, 0};
        // The bytes of the blobs to upload, so far; -1 once one's size can't be had.
        std::int64_t total = 0;
        std::set<std::string> done;
        auto uploadBlobs = [&](const Image& img) -> std::optional<std::string> {
            // The blobs the registry doesn't have, whose sizes add to the
            // transfer's total (ENGINE-006 rule 26), before any is uploaded.
            std::vector<const Blob*> missing;
            for (const auto& b : img.parts) {
                if (!done.insert(b.digest).second) continue;
                Reply head = repo.Do("HEAD", "blobs/" + b.digest, {});
                if (head.error) return *head.error;
                if (head.status == 200) continue;
                if (head.status != 404) return failure(std::format("the blob {}", b.digest), head);
                missing.push_back(&b);
            }
            if (o.progress) {
                for (const Blob* b : missing) {
                    auto [fi, serr] = gos::Stat(filepath::Join(img.blobs, hexPart(b->digest)));
                    if (serr || !fi->Mode().IsRegular()) {
                        total = -1;
                        break;
                    }
                    if (total >= 0) total += static_cast<std::int64_t>(fi->Size());
                }
                if (total >= 0 && !missing.empty()) o.progress->SetTotal(total);
            }
            for (const Blob* bp : missing) {
                const Blob& b = *bp;
                Reply start = repo.Do("POST", "blobs/uploads/", {});
                if (start.error || start.status != 202 || start.location.empty()) return failure(std::format("starting the upload of the blob {}", b.digest), start);
                std::string loc = resolve(repo.Base(), start.location);
                loc += (loc.find('?') == std::string::npos ? "?" : "&") + std::string("digest=") + gopp::url::QueryEscape(b.digest).str();
                const std::string file = filepath::Join(img.blobs, hexPart(b.digest)).str();
                Body body;
                // -1 for a size that can't be had, as std::filesystem::file_size.
                auto [fi, serr] = gos::Stat(file);
                body.length = serr || !fi->Mode().IsRegular() ? -1 : static_cast<std::int64_t>(fi->Size());
                body.type = "application/octet-stream";
                // Each attempt reads the file from its start, giving back
                // what the one before had read (ENGINE-006 rule 26).
                auto moved = std::make_shared<std::atomic<std::int64_t>>(0);
                body.open = [file, progress = o.progress, moved]() -> gopp::ptr<gopp::io::Reader> {
                    if (progress) {
                        if (auto n = moved->exchange(0)) progress->Add(-n);
                    }
                    auto [f, err] = gopp::os::Open(file);
                    if (err) return gopp::strings::NewReader(gopp::string());
                    if (!progress) return f;
                    return gopp::make_ptr<CountingReader>(f, progress, moved);
                };
                Reply put = repo.Do("PUT", loc, {}, &body);
                if (put.error || (put.status != 201 && put.status != 204)) return failure(std::format("uploading the blob {}", b.digest), put);
                ++p.uploaded;
            }
            return std::nullopt;
        };
        auto putManifest = [&](const Document& m, const std::string& digest, const std::string& at) -> std::optional<std::string> {
            Body manifest;
            manifest.length = static_cast<std::int64_t>(m.bytes.size());
            manifest.type = m.mediaType;
            std::string bytes = m.bytes;
            manifest.open = [bytes]() -> gopp::ptr<gopp::io::Reader> { return gopp::strings::NewReader(gopp::string(bytes)); };
            Reply put = repo.Do("PUT", "manifests/" + at, {}, &manifest);
            if (put.error || (put.status != 201 && put.status != 200 && put.status != 204)) return failure(std::format("uploading the manifest {}", digest), put);
            return std::nullopt;
        };
        if (images.empty()) {
            if (auto e = uploadBlobs(root)) return fail(*e);
        }
        // Each image of an index, by its digest, before the index.
        for (const auto& img : images) {
            if (auto e = uploadBlobs(img)) return fail(*e);
            if (auto e = putManifest(img.manifest, img.digest, img.digest)) return fail(*e);
        }
        if (auto e = putManifest(root.manifest, root.digest, ref.tag)) return fail(*e);
        out.push_back(p);
    }
    return out;
}

}  // namespace jolt::oci
