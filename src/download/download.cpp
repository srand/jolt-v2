#include "download/download.hpp"

#include "cache/links.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/archive/zip.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/context.hpp>
#include <gopp/crypto/sha256.hpp>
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

namespace jolt::download {

namespace filepath = gopp::filepath;
namespace gos = gopp::os;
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
    field("method", str(), {"GET", "POST"}, true),
    field("url", str(), {}, true),
    field("sha256", str(), {}, true),
    field("headers", ValueType::MapOf(str())),
    field("body", str()),
    field("redirect", str(), {"follow", "error"}),
    field("extract", ValueType::Of(ValueType::Kind::boolean)),
    field("strip", ValueType::Of(ValueType::Kind::integer)),
    field("filename", str()),
};

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// The archive formats Jolt unpacks, by extension (DOWNLOAD-001).
enum class Format { none, tar, tgz, zip };
Format formatOf(const std::string& filename) {
    if (filename.ends_with(".tar")) return Format::tar;
    if (filename.ends_with(".tar.gz") || filename.ends_with(".tgz")) return Format::tgz;
    if (filename.ends_with(".zip")) return Format::zip;
    return Format::none;
}

// An absolute http:// or https:// URL, parsed; nothing if it isn't one.
std::optional<gopp::url::URL> httpURL(const std::string& s) {
    auto [u, err] = gopp::url::Parse(s);
    if (err) return std::nullopt;
    std::string scheme = lower(u.Scheme.str());
    if ((scheme != "http" && scheme != "https") || u.Host.str().empty()) return std::nullopt;
    return u;
}

// A redirect's Location against the URL it came from: absolute, or
// relative to it as RFC 3986 resolves a reference. Nothing if the result
// isn't an http:// or https:// URL.
std::optional<std::string> resolve(const std::string& base, const std::string& loc) {
    if (httpURL(loc)) return loc;
    auto [ref, err] = gopp::url::Parse(loc);
    if (err || !ref.Scheme.str().empty()) return std::nullopt;  // another scheme
    auto b = httpURL(base);
    if (!b) return std::nullopt;
    std::string origin = b->Scheme.str() + "://" + b->Host.str();
    if (loc.starts_with("//")) return httpURL(b->Scheme.str() + ":" + loc) ? std::optional(b->Scheme.str() + ":" + loc) : std::nullopt;
    if (loc.starts_with("/")) return origin + loc;
    std::string path = b->EscapedPath().str();
    if (loc.starts_with("?")) return origin + path + loc;
    path = path.substr(0, path.rfind('/') + 1);
    if (path.empty()) path = "/";
    // Remove the dot segments of the merged path (RFC 3986, 5.2.4).
    std::string merged = path + loc, query;
    if (auto q = merged.find_first_of("?#"); q != std::string::npos) {
        query = merged.substr(q);
        merged.resize(q);
    }
    std::vector<std::string> parts;
    std::size_t k = 1;
    for (;;) {
        std::size_t slash = merged.find('/', k);
        std::string part = merged.substr(k, slash == std::string::npos ? std::string::npos : slash - k);
        if (part == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (part != ".") {
            parts.push_back(part);
        }
        if (slash == std::string::npos) break;
        k = slash + 1;
    }
    std::string out;
    for (const auto& p : parts) out += "/" + p;
    if (merged.ends_with("/..") || merged.ends_with("/.")) out += "/";
    return origin + (out.empty() ? "/" : out) + query;
}

std::string hex(gopp::slice<gopp::byte> b) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (auto c : b) {
        auto v = static_cast<unsigned char>(c);
        out += digits[v >> 4];
        out += digits[v & 15];
    }
    return out;
}

std::string secondsText(gopp::time::Duration d) { return std::format("{} s", static_cast<long long>(d.Seconds())); }

// One attempt: the request and its redirects. retry is set for a failure
// worth trying again (DOWNLOAD-001).
struct Attempt {
    std::optional<std::string> error;
    bool retry = false;
};

Attempt once(const Job& j, const std::string& file, const Options& o, gopp::http::RoundTripper& rt) {
    namespace http = gopp::http;
    std::string url = j.url, method = j.method, body = j.body;
    for (int redirects = 0;;) {
        auto [ctx, cancel] = gopp::context::WithCancel(gopp::context::Background());
        // No data for o.idle cancels the request.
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
            if (idled->load()) return Attempt{std::format("{}: no data for {}", url, secondsText(o.idle)), true};
            return Attempt{std::format("{}: {}", url, e.Error().str()), true};
        };
        gopp::ptr<gopp::io::Reader> rb;
        if (!body.empty()) rb = gopp::strings::NewReader(gopp::string(body));
        auto [req, err] = http::NewRequestWithContext(ctx, method, url, rb);
        if (err) return Attempt{std::format("{}: {}", url, err.Error().str()), false};
        for (const auto& [k, v] : j.headers) req->Header.Set(k, gopp::string(v));
        auto [resp, rerr] = rt.RoundTrip(*req);
        if (rerr) return failed(rerr);
        struct Close {
            gopp::ptr<http::Response> r;
            ~Close() {
                if (r && r->Body) r->Body->Close();
            }
        } close{resp};
        int code = resp->StatusCode;
        if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
            std::string loc = resp->Header.Get("Location").str();
            if (j.redirect == "error") return Attempt{std::format("{}: status {}, a redirect to \"{}\"", url, code, loc), false};
            auto next = resolve(url, loc);
            if (loc.empty() || !next) return Attempt{std::format("{}: status {}, a redirect to \"{}\", which isn't an http:// or https:// URL", url, code, loc), false};
            if (++redirects > 10) return Attempt{std::format("{}: more than 10 redirects, the last to \"{}\"", j.url, *next), false};
            // A POST redirected with 301, 302 or 303 becomes a GET, as in browsers and Go.
            if (code != 307 && code != 308 && method == "POST") {
                method = "GET";
                body.clear();
            }
            url = *next;
            continue;
        }
        if (code == 429 || code >= 500) return Attempt{std::format("{}: status {}", url, code), true};
        if (code < 200 || code > 299) return Attempt{std::format("{}: status {}", url, code), false};

        auto h = gopp::sha256::New();
        auto [out, oerr] = gos::OpenFile(file, gos::O_WRONLY_ | gos::O_CREATE_ | gos::O_TRUNC_, 0666);
        if (oerr) return Attempt{std::format("{}: can't write {}", url, file), false};
        // A write that fails is reported once the body is read.
        bool written = true;
        std::array<gopp::byte, 65536> buf;
        for (;;) {
            auto [n, e] = resp->Body->Read(std::span<gopp::byte>(buf.data(), buf.size()));
            if (n > 0) {
                timer->Reset(o.idle);
                auto got = std::span<const gopp::byte>(buf.data(), static_cast<std::size_t>(n));
                (void)h->Write(got);
                if (written) written = !out->Write(got).second;
            }
            if (e == gopp::io::EOF_) break;
            if (e) return failed(e);
        }
        if (out->Close()) written = false;
        if (!written) return Attempt{std::format("{}: can't write {}", url, file), false};
        std::string sum = hex(h->Sum(gopp::slice<gopp::byte>()));
        if (sum != j.sha256) return Attempt{std::format("{}: the SHA-256 of the response body is {}, but {} is expected", url, sum, j.sha256), false};
        return Attempt{};
    }
}

// ---- unpacking

// An entry's path after strip: its parts, without empty and "." ones.
// Nothing if it has no more than strip parts.
std::optional<std::vector<std::string>> stripped(const std::string& name, std::int64_t strip) {
    std::vector<std::string> parts;
    std::size_t k = 0;
    for (;;) {
        std::size_t slash = name.find('/', k);
        std::string part = name.substr(k, slash == std::string::npos ? std::string::npos : slash - k);
        if (!part.empty() && part != ".") parts.push_back(part);
        if (slash == std::string::npos) break;
        k = slash + 1;
    }
    if (static_cast<std::int64_t>(parts.size()) <= strip) return std::nullopt;
    parts.erase(parts.begin(), parts.begin() + strip);
    return parts;
}

std::string joined(const std::vector<std::string>& parts) {
    std::string out;
    for (const auto& p : parts) out += (out.empty() ? "" : "/") + p;
    return out;
}

// A link inside the tree, made once every entry is out: a symbolic link as
// a link with the archive's target (CACHE-004), a hard link as a copy of
// what it names.
struct Link {
    std::string entry;  // as the archive names it, for errors
    std::string path;   // where it goes, relative to the tree
    std::string target; // what it names, relative to the tree
    std::string symbolic = {};  // a symbolic link's target as the archive gives it; empty for a hard link
};

class Unpacker {
public:
    Unpacker(const Job& j, std::string dir) : j_(j), dir_(std::move(dir)) {}

    // Where an entry goes in the tree, relative to it; nothing to skip it;
    // an error for a path that leaves the tree.
    std::variant<std::optional<std::string>, std::string> place(const std::string& name) {
        if (name.starts_with("/")) return std::format("the entry \"{}\" has an absolute path", name);
        auto parts = stripped(name, j_.strip);
        if (!parts) return std::optional<std::string>();
        for (const auto& p : *parts) {
            if (p == "..") return std::format("the entry \"{}\" leaves the tree", name);
        }
        return std::optional<std::string>(joined(*parts));
    }

    std::optional<std::string> file(const std::string& rel, gopp::io::Reader& r, bool exec) {
        std::string to = filepath::Join(dir_, rel).str();
        (void)gos::MkdirAll(filepath::Dir(to), 0777);
        (void)gos::Remove(to);
        // A file that can't be written is reported once the entry is read.
        auto [out, oerr] = gos::OpenFile(to, gos::O_WRONLY_ | gos::O_CREATE_ | gos::O_TRUNC_, 0666);
        bool written = !oerr;
        std::array<gopp::byte, 65536> buf;
        for (;;) {
            auto [n, e] = r.Read(std::span<gopp::byte>(buf.data(), buf.size()));
            if (n > 0 && written) written = !out->Write(std::span<const gopp::byte>(buf.data(), static_cast<std::size_t>(n))).second;
            if (e == gopp::io::EOF_) break;
            if (e) return e.Error().str();
        }
        if (out && out->Close()) written = false;
        if (!written) return std::format("can't write {}", to);
        executable(to, exec);
        return std::nullopt;
    }

    void directory(const std::string& rel) { (void)gos::MkdirAll(filepath::Join(dir_, rel), 0777); }

    // A symbolic link: an absolute target is first rewritten as the
    // relative target that names the same path counted from tree/
    // (CACHE-004); the target, relative to the link's directory, must then
    // stay in the tree.
    std::optional<std::string> symlink(const std::string& entry, const std::string& rel, const std::string& archived) {
        const std::string target = archived.starts_with("/") ? cache::RelativeLinkTarget(rel, archived) : archived;
        if (target.empty()) return std::format("the symbolic link \"{}\" points to \"{}\", outside the tree", entry, archived);
        std::vector<std::string> parts;
        auto dirParts = stripped(rel, 0).value_or(std::vector<std::string>{});
        if (!dirParts.empty()) dirParts.pop_back();
        parts = dirParts;
        auto t = stripped(target, 0).value_or(std::vector<std::string>{});
        for (const auto& p : t) {
            if (p == "..") {
                if (parts.empty()) return std::format("the symbolic link \"{}\" points to \"{}\", outside the tree", entry, archived);
                parts.pop_back();
            } else {
                parts.push_back(p);
            }
        }
        links_.push_back(Link{entry, rel, joined(parts), target});
        return std::nullopt;
    }

    // A hard link names another entry of the archive.
    std::optional<std::string> hardlink(const std::string& entry, const std::string& rel, const std::string& target) {
        auto to = place(target);
        if (std::holds_alternative<std::string>(to)) return std::format("the hard link \"{}\" points to \"{}\", outside the tree", entry, target);
        auto& t = std::get<std::optional<std::string>>(to);
        if (!t) return std::format("the hard link \"{}\" points to \"{}\", outside the tree", entry, target);
        links_.push_back(Link{entry, rel, *t});
        return std::nullopt;
    }

    // The symbolic links as links with their targets, which must name a
    // file or directory of the tree (CACHE-004); then the hard links, as
    // copies of what they name, links to links followed.
    std::optional<std::string> finish() {
        std::set<std::string> done;
        for (const auto& l : links_) {
            if (l.symbolic.empty()) continue;
            std::string to = filepath::Join(dir_, l.path).str();
            (void)gos::MkdirAll(filepath::Dir(to), 0777);
            (void)gos::RemoveAll(to);
            if (auto lec = cache::PlaceLink(l.symbolic, to)) return std::format("the link \"{}\": {}", l.entry, lec.message());
            done.insert(l.path);
        }
        for (std::size_t round = 0; done.size() < links_.size(); ++round) {
            if (round > links_.size()) {
                for (const auto& l : links_) {
                    if (!done.contains(l.path)) return std::format("the link \"{}\" points to \"{}\", which isn't in the archive", l.entry, l.target);
                }
            }
            for (const auto& l : links_) {
                if (done.contains(l.path)) continue;
                // Wait until a link it points to, or below, is copied.
                bool pending = false;
                for (const auto& m : links_) {
                    if (!done.contains(m.path) && &m != &l && (l.target == m.path || l.target.starts_with(m.path + "/"))) pending = true;
                }
                if (pending) continue;
                std::string from = filepath::Join(dir_, l.target).str(), to = filepath::Join(dir_, l.path).str();
                if (l.target.empty()) return std::format("the link \"{}\" points to \"{}\", which isn't in the archive", l.entry, l.target);
                if (gos::Stat(from).second) return std::format("the link \"{}\" points to \"{}\", which isn't in the archive", l.entry, l.target);
                (void)gos::MkdirAll(filepath::Dir(to), 0777);
                (void)gos::RemoveAll(to);
                auto [fi, serr] = gos::Stat(from);
                if (!serr && fi->IsDir() && to.starts_with(from + "/")) {
                    return std::format("the link \"{}\" points to \"{}\", a directory that holds it", l.entry, l.target);
                }
                if (auto err = copy(from, to)) return std::format("the link \"{}\": {}", l.entry, errorText(err));
                done.insert(l.path);
            }
        }
        return checkLinks();
    }

private:
    const Job& j_;
    std::string dir_;
    std::vector<Link> links_;

    // A copy of from at to, which doesn't exist, as std::filesystem::copy
    // with copy_options::recursive makes it: symbolic links followed, a
    // directory made with from's mode (before umask), a file with its mode.
    static gopp::error copy(const std::string& from, const std::string& to) {
        auto [fi, err] = gos::Stat(from);
        if (err) return err;
        gos::FileMode mode = fi->Mode() & (gos::ModePerm | gos::ModeSetuid | gos::ModeSetgid | gos::ModeSticky);
        if (fi->IsDir()) {
            if (auto merr = gos::Mkdir(to, mode)) return merr;
            auto [entries, rerr] = gos::ReadDir(from);
            if (rerr) return rerr;
            for (const auto& e : entries) {
                if (auto cerr = copy(filepath::Join(from, e->Name()).str(), filepath::Join(to, e->Name()).str())) return cerr;
            }
            return nullptr;
        }
        if (!fi->Mode().IsRegular()) return gopp::syscall::ENOTSUP_;  // as std::filesystem::copy
        auto [in, oerr] = gos::Open(from);
        if (oerr) return oerr;
        auto [out, cerr] = gos::OpenFile(to, gos::O_WRONLY_ | gos::O_CREATE_ | gos::O_EXCL_, mode);
        if (cerr) {
            in->Close();
            return cerr;
        }
        auto [n, werr] = gopp::io::Copy(*out, *in);
        (void)n;
        in->Close();
        if (!werr) werr = out->Chmod(mode);
        if (auto clerr = out->Close(); !werr) werr = clerr;
        return werr;
    }

    // The tree's symbolic links against CACHE-004's target rule; an empty
    // directory, which the tree keeps, is one a link may name (CACHE-005).
    std::optional<std::string> checkLinks() const {
        std::vector<cache::FileEntry> entries;
        bool root = true;
        // With a trailing slash, the root's Lstat follows a link, as a
        // directory iterator does. The walk ends at the first error.
        filepath::WalkDir(dir_ + "/", [&](std::string_view path, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
            if (err) return err;
            if (root) {
                root = false;
                return nullptr;
            }
            gos::FileMode type = d->Type();
            const std::string p(path);
            const bool empty = type.IsDir() && cache::IsEmptyDirectory(p);
            const bool link = static_cast<bool>(type & gos::ModeSymlink);
            if (!type.IsRegular() && !link && !empty) return nullptr;
            cache::FileEntry e;
            e.path = filepath::Rel(dir_, p).first.str();
            e.directory = empty;
            if (link) e.link_target = gos::Readlink(p).first.str();
            entries.push_back(std::move(e));
            return nullptr;
        });
        return cache::CheckLinks(entries);
    }

    static void executable(const std::string& p, bool exec) { (void)gos::Chmod(p, exec ? 0755 : 0644); }
};

std::optional<std::string> untar(Unpacker& u, gopp::ptr<gopp::io::Reader> in) {
    namespace tar = gopp::tar;
    auto tr = tar::NewReader(in);
    for (;;) {
        auto [hdr, err] = tr->Next();
        if (err == gopp::io::EOF_) return std::nullopt;
        // Its path is checked below, after strip.
        if (err && err != tar::ErrInsecurePath) return std::format("can't be read as a tar archive: {}", err.Error().str());
        std::string name = hdr.Name.str();
        auto where = u.place(name);
        if (auto* e = std::get_if<std::string>(&where)) return *e;
        auto rel = std::get<std::optional<std::string>>(where);
        switch (hdr.Typeflag) {
        case tar::TypeChar:
        case tar::TypeBlock:
        case tar::TypeFifo: return std::format("the entry \"{}\" is a device or FIFO", name);
        default: break;
        }
        if (!rel) continue;
        if (hdr.Typeflag == tar::TypeDir) {
            u.directory(*rel);
        } else if (hdr.Typeflag == tar::TypeSymlink) {
            if (auto e = u.symlink(name, *rel, hdr.Linkname.str())) return e;
        } else if (hdr.Typeflag == tar::TypeLink) {
            if (auto e = u.hardlink(name, *rel, hdr.Linkname.str())) return e;
        } else if (hdr.Typeflag == tar::TypeReg || hdr.Typeflag == '\0' || hdr.Typeflag == tar::TypeCont) {
            if (auto e = u.file(*rel, *tr, (hdr.Mode & 0100) != 0)) return std::format("the entry \"{}\": {}", name, *e);
        }
    }
}

std::optional<std::string> unzip(Unpacker& u, const std::string& file) {
    namespace zip = gopp::zip;
    auto [zr, err] = zip::OpenReader(file);
    if (err && err != zip::ErrInsecurePath) return std::format("can't be read as a zip archive: {}", err.Error().str());
    struct Close {
        gopp::ptr<zip::ReadCloser> r;
        ~Close() {
            if (r) r->Close();
        }
    } close{zr};
    for (const auto& f : zr->File) {
        std::string name = f->Name.str();
        auto where = u.place(name);
        if (auto* e = std::get_if<std::string>(&where)) return *e;
        auto rel = std::get<std::optional<std::string>>(where);
        auto mode = f->Mode();
        if ((mode & gopp::fs::ModeDevice) || (mode & gopp::fs::ModeNamedPipe) || (mode & gopp::fs::ModeSocket)) {
            return std::format("the entry \"{}\" is a device, FIFO or socket", name);
        }
        if (!rel) continue;
        if (mode.IsDir() || name.ends_with("/")) {
            u.directory(*rel);
            continue;
        }
        auto [rc, oerr] = f->Open();
        if (oerr) return std::format("the entry \"{}\": {}", name, oerr.Error().str());
        struct CloseEntry {
            gopp::ptr<gopp::io::ReadCloser> r;
            ~CloseEntry() { r->Close(); }
        } closeEntry{rc};
        if (mode & gopp::fs::ModeSymlink) {
            auto [target, rerr] = gopp::io::ReadAll(*rc);
            if (rerr) return std::format("the entry \"{}\": {}", name, rerr.Error().str());
            if (auto e = u.symlink(name, *rel, std::string(gopp::asStringView(target)))) return e;
            continue;
        }
        if (auto e = u.file(*rel, *rc, (static_cast<std::uint32_t>(mode.Perm()) & 0100) != 0)) return std::format("the entry \"{}\": {}", name, *e);
    }
    return std::nullopt;
}

}  // namespace

const std::vector<FieldDecl>& Fields() { return fields; }

std::variant<Job, FieldError> Check(const cxx::FieldValues& f, const std::string& task, const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& field) { return names ? names(field) : field; };
    auto get = [&](const char* name, std::string fallback = {}) {
        auto it = f.find(name);
        return it == f.end() ? fallback : it->second.Plain();
    };
    Job j;
    j.method = get("method", "GET");
    j.url = get("url");
    j.body = get("body");
    j.redirect = get("redirect", "follow");
    j.sha256 = get("sha256");
    if (auto it = f.find("extract"); it != f.end()) j.extract = it->second.b;
    if (auto it = f.find("strip"); it != f.end()) j.strip = it->second.i;
    auto in = [&](std::string what) { return std::format("the task \"{}\": {}", task, what); };

    auto u = httpURL(j.url);
    if (!u) return FieldError{"url", in(std::format("{} \"{}\" isn't an absolute http:// or https:// URL", n("url"), j.url))};
    bool hexOnly = j.sha256.size() == 64 && std::all_of(j.sha256.begin(), j.sha256.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) || (c >= 'a' && c <= 'f'); });
    if (!hexOnly) return FieldError{"sha256", in(std::format("{} \"{}\" isn't 64 lower-case hexadecimal characters", n("sha256"), j.sha256))};
    if (auto it = f.find("headers"); it != f.end()) {
        for (const auto& [name, v] : it->second.entries) {
            std::string l = lower(name);
            if (l == "authorization" || l == "proxy-authorization" || l == "cookie") {
                return FieldError{name, in(std::format("the header \"{}\" carries credentials, which jobs can't receive", name))};
            }
            j.headers.emplace_back(name, v.Plain());
        }
    }
    if (!j.body.empty() && j.method == "GET") return FieldError{"body", in("a GET request has no body")};
    if (j.strip < 0) return FieldError{"strip", in(std::format("{} can't be negative ({})", n("strip"), j.strip))};
    if (j.strip != 0 && !j.extract) return FieldError{"strip", in(std::format("{} applies only when the file is unpacked ({} = true)", n("strip"), n("extract")))};
    auto given = f.find("filename");
    if (given != f.end() && !given->second.Plain().empty()) {
        j.filename = given->second.Plain();
    } else {
        // The last segment of url's path.
        std::string path = u->Path.str();
        j.filename = path.substr(path.rfind('/') == std::string::npos ? 0 : path.rfind('/') + 1);
        if (j.filename.empty()) return FieldError{"filename", in(std::format("the {} \"{}\" names no file; set {}", n("url"), j.url, n("filename")))};
    }
    if (j.filename == "." || j.filename == ".." || j.filename.find_first_of("/\\") != std::string::npos) {
        return FieldError{"filename", in(std::format("{} \"{}\" isn't one file name", n("filename"), j.filename))};
    }
    if (j.extract && formatOf(j.filename) == Format::none) {
        return FieldError{"filename", in(std::format("the file \"{}\" can't be unpacked: it doesn't end with .tar, .tar.gz, .tgz or .zip; "
                                                     "set {} = false to keep it as it is",
                                                     j.filename, n("extract")))};
    }
    return j;
}

std::vector<std::string> Outputs(const Job& j) {
    if (j.extract) return {"tree/"};
    return {"file/" + j.filename, "file/"};
}

std::vector<std::vector<std::string>> Influences(const Job& j) {
    std::vector<std::vector<std::string>> out = {{"method", j.method}, {"url", j.url}};
    std::vector<std::pair<std::string, std::string>> headers;
    for (const auto& [k, v] : j.headers) headers.emplace_back(lower(k), v);
    std::sort(headers.begin(), headers.end());
    for (const auto& [k, v] : headers) out.push_back({"header", k, v});
    out.push_back({"body", j.body});
    out.push_back({"redirect", j.redirect});
    out.push_back({"sha256", j.sha256});
    out.push_back({"extract", j.extract ? "true" : "false"});
    out.push_back({"strip", std::to_string(j.strip)});
    out.push_back({"filename", j.filename});
    return out;
}

std::optional<std::string> Fetch(const Job& j, const std::string& file, const Options& o) {
    gopp::ptr<gopp::http::RoundTripper> rt = o.transport;
    if (!rt) {
        // The bytes as served: no compression asked for, none undone.
        auto t = gopp::make_ptr<gopp::http::Transport>();
        t->DisableCompression = true;
        rt = t;
    }
    Attempt last;
    std::size_t attempts = 0;
    for (std::size_t k = 0; k <= o.waits.size(); ++k) {
        if (k > 0) gopp::time::Sleep(o.waits[k - 1]);
        ++attempts;
        last = once(j, file, o, *rt);
        if (!last.error) return std::nullopt;
        if (!last.retry) return last.error;
    }
    return std::format("{} attempts failed; the last: {}", attempts, *last.error);
}

std::optional<std::string> Unpack(const Job& j, const std::string& file, const std::string& dir) {
    (void)gos::MkdirAll(dir, 0777);
    Unpacker u(j, dir);
    std::optional<std::string> err;
    switch (formatOf(j.filename)) {
    case Format::none: return std::format("the file \"{}\" can't be unpacked", j.filename);
    case Format::zip: err = unzip(u, file); break;
    case Format::tar:
    case Format::tgz: {
        auto [f, oerr] = gopp::os::Open(file);
        if (oerr) return std::format("{}: {}", file, oerr.Error().str());
        struct Close {
            gopp::ptr<gopp::os::File> f;
            ~Close() { f->Close(); }
        } close{f};
        if (formatOf(j.filename) == Format::tar) {
            err = untar(u, f);
            break;
        }
        auto [zr, zerr] = gopp::gzip::NewReader(f);
        if (zerr) return std::format("can't be read as a gzip-compressed tar archive: {}", zerr.Error().str());
        err = untar(u, zr);
        break;
    }
    }
    if (err) return err;
    return u.finish();
}

std::variant<std::vector<Entry>, std::string> Entries(const Job& j, const std::string& file) {
    std::vector<Entry> out;
    Format format = formatOf(j.filename);
    if (format == Format::none) return std::format("the file \"{}\" can't be unpacked", j.filename);
    if (format == Format::zip) {
        namespace zip = gopp::zip;
        auto [zr, err] = zip::OpenReader(file);
        if (err && err != zip::ErrInsecurePath) return std::format("can't be read as a zip archive: {}", err.Error().str());
        for (const auto& f : zr->File) {
            std::string name = f->Name.str();
            out.push_back(Entry{name, f->Mode().IsDir() || name.ends_with("/")});
        }
        zr->Close();
        return out;
    }
    namespace tar = gopp::tar;
    auto [f, oerr] = gopp::os::Open(file);
    if (oerr) return std::format("{}: {}", file, oerr.Error().str());
    struct Close {
        gopp::ptr<gopp::os::File> f;
        ~Close() { f->Close(); }
    } close{f};
    gopp::ptr<gopp::io::Reader> in = f;
    if (format == Format::tgz) {
        auto [zr, zerr] = gopp::gzip::NewReader(f);
        if (zerr) return std::format("can't be read as a gzip-compressed tar archive: {}", zerr.Error().str());
        in = zr;
    }
    auto tr = tar::NewReader(in);
    for (;;) {
        auto [hdr, err] = tr->Next();
        if (err == gopp::io::EOF_) return out;
        if (err && err != tar::ErrInsecurePath) return std::format("can't be read as a tar archive: {}", err.Error().str());
        out.push_back(Entry{hdr.Name.str(), hdr.Typeflag == tar::TypeDir});
    }
}

std::optional<std::string> TopDirectory(const std::vector<Entry>& entries) {
    std::optional<std::string> top;
    for (const auto& e : entries) {
        if (e.name.starts_with("/")) return std::nullopt;
        auto parts = stripped(e.name, 0);
        if (!parts) continue;  // the archive's root itself
        if ((*parts)[0] == ".." || (parts->size() == 1 && !e.directory)) return std::nullopt;
        if (top && *top != (*parts)[0]) return std::nullopt;
        top = (*parts)[0];
    }
    return top;
}

}  // namespace jolt::download
