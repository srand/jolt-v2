#include "golang/modules.hpp"
#include "files/paths.hpp"

#include <gopp/archive/zip.hpp>
#include <gopp/context.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/errors.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <set>
#include <system_error>

namespace jolt::golang {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;
using cxx::FieldDecl;
using dsl::Value;
using dsl::ValueType;

namespace {

const std::vector<FieldDecl> modulesFields = [] {
    FieldDecl d;
    d.name = "module";
    d.type = ValueType::Of(ValueType::Kind::path);
    d.required = true;
    d.directory = true;
    FieldDecl p;
    p.name = "goproxy";
    p.type = ValueType::Of(ValueType::Kind::string);
    return std::vector<FieldDecl>{d, p};
}();

std::string hexOf(std::span<const gopp::byte> b) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (auto c : b) {
        auto v = static_cast<unsigned char>(c);
        out += digits[v >> 4];
        out += digits[v & 15];
    }
    return out;
}

std::string sha256Hex(std::string_view data) {
    auto sum = gopp::sha256::Sum256(data);
    return hexOf(std::span<const gopp::byte>(reinterpret_cast<const gopp::byte*>(sum.data()), sum.size()));
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

std::vector<std::string> fieldsOf(std::string_view s) {
    std::vector<std::string> out;
    std::size_t k = 0;
    while (k < s.size()) {
        while (k < s.size() && (s[k] == ' ' || s[k] == '\t' || s[k] == '\r')) ++k;
        std::size_t start = k;
        while (k < s.size() && s[k] != ' ' && s[k] != '\t' && s[k] != '\r') ++k;
        if (k > start) out.emplace_back(s.substr(start, k - start));
    }
    return out;
}

// The tokens of a go.mod line without its comment: words, "=>", and quoted
// strings ("..." with Go escapes kept simple, or `...`), unquoted. Nothing
// for a string that isn't closed.
std::optional<std::vector<std::string>> tokens(std::string_view s) {
    std::vector<std::string> out;
    std::size_t k = 0;
    while (k < s.size()) {
        char c = s[k];
        if (c == ' ' || c == '\t' || c == '\r') {
            ++k;
            continue;
        }
        if (s.substr(k).starts_with("//")) break;
        if (c == '"' || c == '`') {
            std::string t;
            std::size_t j = k + 1;
            for (; j < s.size() && s[j] != c; ++j) {
                if (c == '"' && s[j] == '\\' && j + 1 < s.size()) ++j;
                t += s[j];
            }
            if (j >= s.size()) return std::nullopt;
            out.push_back(std::move(t));
            k = j + 1;
            continue;
        }
        std::size_t start = k;
        while (k < s.size() && s[k] != ' ' && s[k] != '\t' && s[k] != '\r' && !s.substr(k).starts_with("//")) ++k;
        out.emplace_back(s.substr(start, k - start));
    }
    return out;
}

// Whether a replacement names a directory, as Go's modfile decides it.
bool isDirectory(const std::string& p) {
    return p == "." || p == ".." || p.starts_with("./") || p.starts_with("../") || p.starts_with("/") || p.starts_with(".\\") ||
           p.starts_with("..\\") || (p.size() > 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':' && (p[2] == '\\' || p[2] == '/'));
}

// An error's text as std::error_code's message gives it for a system
// call's errno ("No such file or directory"), or as the error gives it.
std::string errorText(const gopp::error& err) {
    if (const auto* n = gopp::errors::As<gopp::syscall::Errno>(err)) return std::generic_category().message(n->Code);
    return err.Error().str();
}

std::optional<std::string> readAll(const std::string& p) {
    auto [data, err] = gos::ReadFile(p);
    if (err) return std::nullopt;
    return std::string(reinterpret_cast<const char*>(data.data()), data.size());
}

std::optional<std::string> writeAll(const std::string& p, std::string_view data) {
    (void)gos::MkdirAll(filepath::Dir(p), 0777);
    if (gos::WriteFile(p, data, 0666)) return std::format("can't write {}", p);
    return std::nullopt;
}

// GETs url into file. The status for an answer that isn't 200, or the
// transport's error. o.progress, if not null, is told the bytes of the
// body as they come (ENGINE-006 rule 26); o.ctx stops it (ENGINE-003).
std::optional<std::string> get(const std::string& url, const std::string& file, const gopp::ptr<gopp::http::RoundTripper>& rt, const download::Options& o) {
    namespace http = gopp::http;
    download::Progress* progress = o.progress.get();
    auto [ctx, cancel] = gopp::context::WithCancel(download::ContextOf(o));
    struct Stop {
        gopp::context::CancelFunc c;
        ~Stop() { c(); }
    } stop{cancel};
    auto [req, err] = http::NewRequestWithContext(ctx, "GET", url, nullptr);
    if (err) return err.Error().str();
    // The proxy's credential, if the machine has one (DOWNLOAD-003 rules 2
    // and 4): private modules come through the proxy as any other.
    const download::Credential* sent = nullptr;
    if (o.credentials) {
        auto c = o.credentials->Resolve(url);
        if (c.error) return *c.error;
        if (c.entry) {
            req->Header.Set("Authorization", gopp::string(download::AuthorizationValue(*c.entry, c.value)));
            sent = c.entry;
        }
    }
    auto [resp, rerr] = download::RoundTrip(rt, req);
    if (rerr) return rerr.Error().str();
    struct Close {
        gopp::ptr<http::Response> r;
        ~Close() {
            if (r && r->Body) r->Body->Close();
        }
    } close{resp};
    if ((resp->StatusCode == 401 || resp->StatusCode == 403) && o.credentials) return download::RefusedError(url, resp->StatusCode, sent);
    if (resp->StatusCode != 200) return std::format("the proxy answered with status {}", resp->StatusCode);
    (void)gos::MkdirAll(filepath::Dir(file), 0777);
    auto [out, oerr] = gos::OpenFile(file, gos::O_WRONLY_ | gos::O_CREATE_ | gos::O_TRUNC_, 0666);
    if (oerr) return std::format("can't write {}", file);
    // A write that fails is reported once the body is read.
    bool written = true;
    std::array<gopp::byte, 65536> buf;
    for (;;) {
        auto [n, e] = resp->Body->Read(std::span<gopp::byte>(buf.data(), buf.size()));
        if (n > 0 && written) written = !out->Write(std::span<const gopp::byte>(buf.data(), static_cast<std::size_t>(n))).second;
        if (n > 0 && progress) progress->Add(n);
        if (e == gopp::io::EOF_) break;
        if (e) return e.Error().str();
    }
    if (out->Close()) written = false;
    if (!written) return std::format("can't write {}", file);
    return std::nullopt;
}

}  // namespace

const std::vector<FieldDecl>& ModulesFields() { return modulesFields; }

std::variant<ModulesJob, FieldError> CheckModules(const cxx::FieldValues& f, const std::string& task,
                                                  const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& name) { return names ? names(name) : name; };
    ModulesJob j;
    auto it = f.find("module");
    if (it == f.end()) return FieldError{"module", std::format("the task \"{}\": {} isn't set", task, n("module"))};
    const Value& v = it->second.kind == Value::Kind::list && it->second.items.size() == 1 ? it->second.items.front() : it->second;
    if (!v.producer.empty()) {
        return FieldError{"module", std::format("the task \"{}\": {} names a directory of another job's output; it must be a directory of the workspace", task, n("module"))};
    }
    j.module = v.text == "." ? std::string() : v.text;
    while (j.module.ends_with("/")) j.module.pop_back();
    if (auto g = f.find("goproxy"); g != f.end()) j.goproxy = g->second.Plain();
    return j;
}

std::vector<std::string> ModulesInputs(const ModulesJob& j) {
    std::string dir = j.module.empty() ? std::string() : j.module + "/";
    return {dir + "go.mod", dir + "go.sum"};
}

std::vector<std::string> ModulesOutputs() { return {"modcache/"}; }

std::variant<std::string, std::string> ProxyURL(const std::string& goproxy) {
    using R = std::variant<std::string, std::string>;
    if (trim(goproxy).empty()) return R(std::in_place_index<0>, DefaultProxy);
    std::string_view v = goproxy;
    while (!v.empty()) {
        std::size_t sep = v.find_first_of(",|");
        std::string_view entry = trim(v.substr(0, sep));
        if (entry.starts_with("https://") && entry.size() > std::string_view("https://").size()) {
            std::string out(entry);
            while (out.ends_with("/")) out.pop_back();
            return R(std::in_place_index<0>, out);
        }
        if (sep == std::string_view::npos) break;
        v.remove_prefix(sep + 1);
    }
    return R(std::in_place_index<1>, std::format("GOPROXY is \"{}\", which names no https:// module proxy; Jolt fetches modules only from one, as "
                                                 "GOPROXY=https://proxy.golang.org",
                                                 goproxy));
}

std::vector<std::vector<std::string>> ModulesInfluences(const ModulesJob& j) {
    auto proxy = ProxyURL(j.goproxy);
    if (auto* url = std::get_if<0>(&proxy)) return {{"proxy", *url}};
    return {{"goproxy", j.goproxy}};
}

std::variant<std::vector<SumLine>, ParseError> ParseGoSum(std::string_view text) {
    std::vector<SumLine> out;
    int line = 0;
    std::size_t k = 0;
    while (k <= text.size()) {
        std::size_t nl = text.find('\n', k);
        std::string_view l = text.substr(k, nl == std::string_view::npos ? std::string_view::npos : nl - k);
        ++line;
        auto f = fieldsOf(l);
        if (!f.empty()) {
            if (f.size() != 3) return ParseError{line, "it isn't \"<module> <version> <hash>\""};
            SumLine s;
            s.path = f[0];
            s.version = f[1];
            if (s.version.ends_with("/go.mod")) {
                s.mod = true;
                s.version.resize(s.version.size() - std::string_view("/go.mod").size());
            }
            s.hash = f[2];
            s.line = line;
            out.push_back(std::move(s));
        }
        if (nl == std::string_view::npos) break;
        k = nl + 1;
    }
    return out;
}

std::variant<GoMod, ParseError> ParseGoMod(std::string_view text) {
    GoMod m;
    int line = 0;
    std::string block;  // the verb of the block the line is in
    std::size_t k = 0;
    auto directive = [&](const std::string& verb, std::vector<std::string> t, std::string_view raw) -> std::optional<ParseError> {
        if (verb == "module") {
            if (t.size() != 1) return ParseError{line, "the module directive names one module path"};
            m.module = t[0];
        } else if (verb == "require") {
            if (t.size() != 2) return ParseError{line, "a require directive names a module path and a version"};
            m.requires_.push_back({t[0], t[1], line});
        } else if (verb == "replace") {
            auto arrow = std::find(t.begin(), t.end(), "=>");
            std::size_t left = static_cast<std::size_t>(arrow - t.begin());
            if (arrow == t.end() || left < 1 || left > 2 || t.size() - left - 1 < 1 || t.size() - left - 1 > 2) {
                return ParseError{line, "a replace directive is \"<module> [<version>] => <module> <version>\" or \"<module> [<version>] => <directory>\""};
            }
            GoMod::Replace r;
            r.path = t[0];
            if (left == 2) r.version = t[1];
            r.new_path = t[left + 1];
            if (t.size() - left - 1 == 2) r.new_version = t[left + 2];
            r.line = line;
            r.text = std::string(trim(raw));
            if (!block.empty()) r.text = verb + " " + r.text;
            m.replaces.push_back(std::move(r));
        }
        return std::nullopt;
    };
    while (k <= text.size()) {
        std::size_t nl = text.find('\n', k);
        std::string_view l = text.substr(k, nl == std::string_view::npos ? std::string_view::npos : nl - k);
        ++line;
        auto t = tokens(l);
        if (!t) return ParseError{line, "a quoted string isn't closed"};
        if (!t->empty()) {
            if (!block.empty()) {
                if ((*t)[0] == ")") {
                    block.clear();
                } else if (auto e = directive(block, *t, l)) {
                    return *e;
                }
            } else if (t->size() == 2 && (*t)[1] == "(") {
                block = (*t)[0];
            } else {
                std::string verb = (*t)[0];
                t->erase(t->begin());
                std::string_view raw = trim(l);
                if (auto e = directive(verb, *t, raw)) return *e;
            }
        }
        if (nl == std::string_view::npos) break;
        k = nl + 1;
    }
    if (!block.empty()) return ParseError{line, std::format("the {} block isn't closed", block)};
    return m;
}

std::variant<std::vector<Fetch>, std::string> Plan(const GoMod& mod, const std::vector<SumLine>& sum, const std::string& go_mod,
                                                   const std::string& go_sum) {
    using R = std::variant<std::vector<Fetch>, std::string>;
    // Replace directives naming a directory must name one inside the module
    // directory (GO-003).
    for (const auto& r : mod.replaces) {
        if (!isDirectory(r.new_path)) continue;
        std::string p = r.new_path;
        std::replace(p.begin(), p.end(), '\\', '/');
        std::string rel = filepath::Clean(p).str();
        if (filepath::IsAbs(rel) || p.starts_with("/") || (p.size() > 1 && p[1] == ':') || rel.starts_with("..")) {
            return R(std::in_place_index<1>, std::format("{}:{}: the directive \"{}\" names the directory {}, outside the module directory, which Jolt doesn't support",
                                                         go_mod, r.line, r.text, r.new_path));
        }
    }
    auto listed = [&](const std::string& path, const std::string& version) {
        return std::any_of(sum.begin(), sum.end(), [&](const SumLine& s) { return s.mod && s.path == path && s.version == version; });
    };
    for (const auto& q : mod.requires_) {
        std::string path = q.path, version = q.version;
        bool local = false;
        for (const auto& r : mod.replaces) {
            if (r.path != q.path || (!r.version.empty() && r.version != q.version)) continue;
            if (r.new_version.empty()) {
                local = true;
            } else {
                path = r.new_path;
                version = r.new_version;
            }
            if (!r.version.empty()) break;  // a versioned replacement wins over one for every version
        }
        if (local) continue;
        if (!listed(path, version)) {
            return R(std::in_place_index<1>, std::format("{}:{}: the module {} {} that it requires isn't listed in {}", go_mod, q.line, path, version, go_sum));
        }
    }
    std::vector<Fetch> out;
    std::set<std::tuple<std::string, std::string, bool>> seen;
    for (const auto& s : sum) {
        if (!seen.insert({s.path, s.version, !s.mod}).second) continue;
        out.push_back(Fetch{s.path, s.version, !s.mod, s.hash});
    }
    return out;
}

std::string Escape(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c >= 'A' && c <= 'Z') {
            out += '!';
            out += static_cast<char>(c - 'A' + 'a');
        } else {
            out += c;
        }
    }
    return out;
}

std::variant<std::string, std::string> Hash1(std::vector<std::pair<std::string, std::string>> files) {
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::string summary;
    for (const auto& [name, content] : files) {
        if (name.find('\n') != std::string::npos) {
            return std::variant<std::string, std::string>(std::in_place_index<1>, std::format("the file name \"{}\" holds a newline", name));
        }
        summary += sha256Hex(content) + "  " + name + "\n";
    }
    auto sum = gopp::sha256::Sum256(summary);
    std::span<const gopp::byte> b(reinterpret_cast<const gopp::byte*>(sum.data()), sum.size());
    return std::variant<std::string, std::string>(std::in_place_index<0>, "h1:" + gopp::base64::StdEncoding.EncodeToString(b).str());
}

std::string HashMod(std::string_view content) { return std::get<0>(Hash1({{"go.mod", std::string(content)}})); }

namespace {

// The files of a zip, by name and content, or why it can't be read.
std::variant<std::vector<std::pair<std::string, std::string>>, std::string> zipFiles(const std::string& file) {
    namespace zip = gopp::zip;
    using R = std::variant<std::vector<std::pair<std::string, std::string>>, std::string>;
    auto [zr, err] = zip::OpenReader(file);
    if (err && err != zip::ErrInsecurePath) return R(std::in_place_index<1>, std::format("it can't be read as a zip archive: {}", err.Error().str()));
    struct Close {
        gopp::ptr<zip::ReadCloser> r;
        ~Close() {
            if (r) r->Close();
        }
    } close{zr};
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& f : zr->File) {
        std::string name = f->Name.str();
        if (name.ends_with("/")) continue;  // a directory, which module zips don't hold
        auto [rc, oerr] = f->Open();
        if (oerr) return R(std::in_place_index<1>, std::format("the entry \"{}\": {}", name, oerr.Error().str()));
        auto [data, rerr] = gopp::io::ReadAll(*rc);
        rc->Close();
        if (rerr) return R(std::in_place_index<1>, std::format("the entry \"{}\": {}", name, rerr.Error().str()));
        out.emplace_back(std::move(name), std::string(gopp::asStringView(data)));
    }
    return out;
}

}  // namespace

std::variant<std::string, std::string> HashZip(const std::string& zip) {
    auto files = zipFiles(zip);
    if (auto* e = std::get_if<1>(&files)) return std::variant<std::string, std::string>(std::in_place_index<1>, *e);
    return Hash1(std::move(std::get<0>(files)));
}

std::optional<std::string> UnpackZip(const std::string& zip, const std::string& path, const std::string& version, const std::string& dir) {
    auto files = zipFiles(zip);
    if (auto* e = std::get_if<1>(&files)) return *e;
    const std::string prefix = path + "@" + version + "/";
    for (const auto& [name, content] : std::get<0>(files)) {
        if (!name.starts_with(prefix) || name.size() == prefix.size()) return std::format("the entry \"{}\" isn't below {}", name, prefix);
        std::string rel = name.substr(prefix.size());
        std::string r = filepath::Clean(rel).str();
        if (rel.starts_with("/") || rel.find('\\') != std::string::npos || filepath::IsAbs(r) || r.starts_with("..")) {
            return std::format("the entry \"{}\" leaves the module's directory", name);
        }
        if (auto e = writeAll(filepath::Join(dir, r).str(), content)) return std::format("the entry \"{}\": {}", name, *e);
    }
    return std::nullopt;
}

std::optional<std::string> FetchAll(const std::vector<Fetch>& fetches, const std::string& proxy, const std::string& modcache, const std::string& tmp,
                                    const download::Options& o) {
    gopp::ptr<gopp::http::RoundTripper> rt = o.transport;
    // Through the proxy, as for the primitive http (GO-003 rule 1,
    // DOWNLOAD-001 rule 18).
    if (!rt) rt = download::NewTransport();
    std::size_t n = 0;
    for (const auto& f : fetches) {
        const std::string what = std::format("the module {} {}", f.path, f.version);
        const std::string ext = f.zip ? ".zip" : ".mod";
        const std::string url = std::format("{}/{}/@v/{}{}", proxy, Escape(f.path), Escape(f.version), ext);
        const std::string file = filepath::Join(tmp, std::format("fetch-{}{}", n++, ext)).str();
        if (auto e = get(url, file, rt, o)) return std::format("{}: {} can't be fetched: {}", what, url, *e);
        std::string hash;
        if (f.zip) {
            auto h = HashZip(file);
            if (auto* e = std::get_if<1>(&h)) return std::format("{}: the zip from {}: {}", what, url, *e);
            hash = std::get<0>(h);
        } else {
            auto text = readAll(file);
            if (!text) return std::format("{}: can't read {}", what, file);
            hash = HashMod(*text);
        }
        if (hash != f.hash) {
            return std::format("{}: the {} from {} has the hash {}, but go.sum lists {}", what, f.zip ? "zip" : "go.mod", url, hash, f.hash);
        }
        const std::string at = filepath::Join(modcache, "cache", "download", Escape(f.path), "@v").str();
        (void)gos::MkdirAll(at, 0777);
        if (auto err = gos::Rename(file, filepath::Join(at, Escape(f.version) + ext))) return std::format("{}: can't keep its {}: {}", what, ext, errorText(err));
        if (f.zip) {
            if (auto e = writeAll(filepath::Join(at, Escape(f.version) + ".ziphash").str(), hash)) return std::format("{}: {}", what, *e);
            std::string dir = filepath::Join(modcache, Escape(f.path) + "@" + Escape(f.version)).str();
            if (auto e = UnpackZip(filepath::Join(at, Escape(f.version) + ".zip").str(), f.path, f.version, dir)) return std::format("{}: the zip from {}: {}", what, url, *e);
        }
    }
    return std::nullopt;
}

}  // namespace jolt::golang
