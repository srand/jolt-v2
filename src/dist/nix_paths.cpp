#include "dist/nix_paths.hpp"

#include "dist/wire.hpp"
#include "ident/hash.hpp"
#include "ident/run.hpp"

#include <gopp/chan.hpp>
#include <gopp/context.hpp>
#include <gopp/net/http.hpp>
#include <gopp/proto.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>

namespace jolt::dist {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view storeDir = "/nix/store/";

std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> out;
    std::stringstream ss(text);
    for (std::string l; std::getline(ss, l);) {
        if (!l.empty()) out.push_back(l);
    }
    return out;
}

std::string firstLine(const std::string& text) {
    auto ls = lines(text);
    return ls.empty() ? std::string() : ls.front();
}

// A Nix program next to the nix-store of the client's PATH, run with the
// client's environment: its output, or nothing, with what it printed in
// failed.
std::optional<std::string> runNix(const ident::EnvVars& client, const std::string& program, std::vector<std::string> args,
                                  std::string* failed = nullptr, const fs::path& out = {}) {
    auto store = ident::FindOnPath("nix-store", ident::EnvValue(client, "PATH").value_or(""));
    if (!store) {
        if (failed) *failed = "nix-store wasn't found on PATH";
        return std::nullopt;
    }
    std::error_code ec;
    fs::path exe = program == "nix-store" ? *store : fs::canonical(*store, ec).parent_path() / program;
    args.insert(args.begin(), exe.string());
    ident::OutputOptions o;
    o.env = client;
    o.only_env = !client.empty();
    o.with_stderr = false;
    std::string err, fout;
    o.stderr_text = &err;
    o.failed_output = &fout;
    o.stdout_file = out;
    auto r = ident::Output(args, o);
    if (!r && failed) *failed = firstLine(err.empty() ? fout : err);
    return r;
}

// The URL of a substituter without its parameters (?priority=...) and
// trailing slashes.
std::string baseUrl(std::string url) {
    if (auto q = url.find('?'); q != std::string::npos) url.resize(q);
    while (url.ends_with('/')) url.pop_back();
    return url;
}

// Whether url (http or https) answers 200 to a GET; nothing if it can't be
// asked.
std::optional<bool> httpExists(const std::string& url, gopp::http::RoundTripper& rt) {
    auto [ctx, cancel] = gopp::context::WithTimeout(gopp::context::Background(), 30 * gopp::time::Second);
    struct Cancel {
        gopp::context::CancelFunc c;
        ~Cancel() { c(); }
    } c{cancel};
    auto [req, err] = gopp::http::NewRequestWithContext(ctx, "GET", url, nullptr);
    if (err) return std::nullopt;
    auto [resp, rerr] = rt.RoundTrip(*req);
    if (rerr) return std::nullopt;
    if (resp->Body) resp->Body->Close();
    if (resp->StatusCode == 200) return true;
    if (resp->StatusCode == 404 || resp->StatusCode == 403) return false;
    return std::nullopt;
}

}  // namespace

std::optional<std::set<std::string>> PathInfoOffers(std::string_view json, const std::vector<std::string>& names) {
    std::set<std::string> out;
    while (!json.empty() && std::isspace(static_cast<unsigned char>(json.front()))) json.remove_prefix(1);
    bool list = json.starts_with("[");
    if (!list && !json.starts_with("{")) return std::nullopt;
    for (const auto& n : names) {
        const std::string full = std::string(storeDir) + n;
        if (list) {
            // [{"path":"/nix/store/...","valid":false}, ...] before Nix 2.19.
            auto at = json.find("\"path\":\"" + full + "\"");
            if (at == std::string_view::npos) continue;
            auto end = json.find('}', at);
            if (json.substr(at, end - at).find("\"valid\":false") != std::string_view::npos) continue;
            out.insert(n);
            continue;
        }
        // {"/nix/store/...":null, "/nix/store/...":{...}} since Nix 2.19:
        // a key, not a reference in another store path's record.
        auto at = json.find("\"" + full + "\":");
        if (at == std::string_view::npos) continue;
        std::string_view rest = json.substr(at + full.size() + 3);
        while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
        if (rest.starts_with("null")) continue;
        out.insert(n);
    }
    return out;
}

namespace {

// Of names, those nix path-info --store <substituter> --json reports;
// nothing if it can't be asked.
std::optional<std::set<std::string>> pathInfo(const std::string& substituter, const std::vector<std::string>& names, const ident::EnvVars& client) {
    std::vector<std::string> args = {"--extra-experimental-features", "nix-command", "path-info", "--json", "--store", substituter};
    for (const auto& n : names) args.push_back(std::string(storeDir) + n);
    auto json = runNix(client, "nix", args);
    if (!json) return std::nullopt;
    return PathInfoOffers(*json, names);
}

void upload(const NixExportOptions& o, const std::vector<std::string>& local, std::vector<std::string>& uploaded) {
    std::vector<cache::NixPathRecord> records;
    std::error_code ec;
    fs::create_directories(o.tmp, ec);
    for (const auto& name : local) {
        auto warn = [&](const std::string& why) {
            if (o.warn) o.warn(std::format("the Nix store path /nix/store/{} can't be uploaded to the shared cache: {}", name, why));
        };
        fs::path nar = o.tmp / (name + ".nar");
        struct Remove {
            fs::path p;
            ~Remove() {
                std::error_code e;
                fs::remove(p, e);
            }
        } remove{nar};
        std::string failed;
        if (!runNix(o.client, "nix-store", {"--dump", std::string(storeDir) + name}, &failed, nar)) {
            warn("nix-store --dump failed: " + failed);
            continue;
        }
        auto refs = runNix(o.client, "nix-store", {"--query", "--references", std::string(storeDir) + name}, &failed);
        if (!refs) {
            warn("nix-store --query --references failed: " + failed);
            continue;
        }
        cache::NixPathRecord r;
        r.name = name;
        for (const auto& l : lines(*refs)) {
            if (l.starts_with(storeDir)) r.references.push_back(l.substr(storeDir.size()));
        }
        std::sort(r.references.begin(), r.references.end());
        // The NAR's BLAKE3 digest, its NAR hash and size, in one pass.
        {
            std::ifstream in(nar, std::ios::binary);
            ident::Hasher blake;
            ident::NarHasher sha;
            std::string buf(std::size_t(1) << 20, '\0');
            while (in) {
                in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
                auto n = static_cast<std::size_t>(in.gcount());
                if (n == 0) break;
                blake.Update(std::string_view(buf.data(), n));
                sha.Write(std::string_view(buf.data(), n));
                r.nar_size += n;
            }
            if (in.bad()) {
                warn("its NAR can't be read back");
                continue;
            }
            r.nar_object = blake.Final();
            r.nar_hash = sha.Final();
        }
        // The NAR, as an object of the object store, unless it holds it.
        auto missing = o.cache->FindMissing(o.build, {r.nar_object});
        if (auto* e = std::get_if<cache::CallError>(&missing)) {
            warn(e->String());
            continue;
        }
        if (!std::get<std::vector<cache::Digest>>(missing).empty()) {
            cache::CallError err;
            if (r.nar_size <= cache::MaxChunk) {
                std::ifstream in(nar, std::ios::binary);
                std::stringstream ss;
                ss << in.rdbuf();
                err = o.cache->PutObjects(o.build, {cache::Object{r.nar_object, cache::ObjectKind::file, ss.str()}});
            } else {
                std::ifstream in(nar, std::ios::binary);
                auto w = o.cache->WriteObject(o.build, r.nar_object, r.nar_size, [&]() -> std::variant<std::string, std::string> {
                    std::string chunk(cache::MaxChunk, '\0');
                    in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
                    chunk.resize(static_cast<std::size_t>(in.gcount()));
                    if (in.bad()) return std::variant<std::string, std::string>(std::in_place_index<1>, "can't read " + nar.string());
                    return std::variant<std::string, std::string>(std::in_place_index<0>, std::move(chunk));
                });
                if (auto* e = std::get_if<cache::CallError>(&w)) err = *e;
            }
            if (err) {
                warn(err.String());
                continue;
            }
        }
        if (o.debug) o.debug(std::format("uploaded the NAR of the Nix store path /nix/store/{} ({} bytes)", name, r.nar_size));
        records.push_back(std::move(r));
    }
    if (records.empty()) return;
    if (auto err = o.cache->PutNixPaths(records)) {
        if (o.warn) o.warn(std::format("the Nix store paths of the build's Nix environment can't be uploaded to the shared cache: {}", err.String()));
        return;
    }
    for (const auto& r : records) uploaded.push_back(r.name);
}

}  // namespace

std::vector<std::string> NixSubstitutersOf(const ident::EnvVars& client) {
    auto out = runNix(client, "nix", {"--extra-experimental-features", "nix-command", "config", "show", "substituters"});
    if (!out) out = runNix(client, "nix", {"--extra-experimental-features", "nix-command", "show-config", "substituters"});
    std::vector<std::string> subs;
    if (!out) return subs;
    std::stringstream ss(*out);
    for (std::string s; ss >> s;) subs.push_back(s);
    return subs;
}

std::set<std::string> OfferedBySubstituters(const std::vector<std::string>& substituters, const std::vector<std::string>& names,
                                            const ident::EnvVars& client, const download::Options& http) {
    std::set<std::string> offered;
    if (names.empty()) return offered;
    gopp::ptr<gopp::http::RoundTripper> rt = http.transport;
    if (!rt) {
        auto t = gopp::make_ptr<gopp::http::Transport>();
        t->DisableCompression = true;
        rt = t;
    }
    gopp::sync::Mutex mu;
    gopp::sync::WaitGroup wg;
    // At most 32 questions at a time, over every substituter.
    auto slots = gopp::make_chan<bool>(32);
    auto add = [&](const std::string& n) {
        std::lock_guard g(mu);
        offered.insert(n);
    };
    // A narinfo, asked for directly.
    auto narinfo = [&](const std::string& base, bool web, const std::string& n) {
        std::string url = base + "/" + n.substr(0, 32) + ".narinfo";
        bool has = false;
        if (web) has = httpExists(url, *rt).value_or(false);
        else {
            std::error_code ec;
            has = fs::is_regular_file(url.substr(std::string_view("file://").size()), ec);
        }
        if (has) add(n);
    };
    for (const auto& s : substituters) {
        // The local store, or anything else that isn't a store URL, would
        // offer every store path the client holds: not asked.
        if (s.find("://") == std::string::npos) continue;
        std::string base = baseUrl(s);
        bool web = base.starts_with("http://") || base.starts_with("https://");
        bool file = base.starts_with("file://");
        // nix path-info, which keeps what it learned in Nix's own cache of
        // narinfos, in batches of 256 store paths; an http(s) or file
        // binary cache's narinfos asked for directly if it can't be run.
        for (std::size_t off = 0; off < names.size(); off += 256) {
            std::vector<std::string> batch(names.begin() + static_cast<std::ptrdiff_t>(off),
                                           names.begin() + static_cast<std::ptrdiff_t>(std::min(names.size(), off + 256)));
            slots.send(true);
            wg.Add(1);
            gopp::go([&, s, base, web, file, batch] {
                if (auto got = pathInfo(s, batch, client)) {
                    for (const auto& n : *got) add(n);
                } else if (web || file) {
                    for (const auto& n : batch) narinfo(base, web, n);
                }
                slots.recv();
                wg.Done();
            });
        }
    }
    wg.Wait();
    return offered;
}

std::size_t ExportedSize(const ident::NixEnvironment& env) {
    pb::NixEnvironment p = ToWire(env);
    return static_cast<std::size_t>(gopp::proto::Size(p));
}

std::variant<NixExport, std::string> ExportNixEnvironment(const ident::NixEnvironment& env, const NixExportOptions& o) {
    NixExport out;
    out.environment = env;
    out.environment.derivations.clear();
    std::vector<std::string> names;
    for (auto& p : out.environment.closure) {
        p.local = false;
        p.deriver.clear();
        names.push_back(p.name);
    }
    // Those the shared cache holds, from an earlier upload.
    std::set<std::string> held;
    if (o.cache) {
        auto got = o.cache->GetNixPaths(names);
        if (auto* e = std::get_if<cache::CallError>(&got)) {
            if (o.debug) o.debug(std::format("the shared cache can't say which Nix store paths it holds: {}", e->String()));
        } else {
            for (const auto& r : std::get<std::vector<cache::NixPathRecord>>(got)) held.insert(r.name);
        }
    }
    std::vector<std::string> rest;
    for (const auto& n : names) {
        if (!held.contains(n)) rest.push_back(n);
    }
    // Those a substituter of the client's Nix configuration offers.
    std::set<std::string> offered;
    if (!rest.empty()) {
        if (o.substituted) offered = o.substituted(rest);
        else offered = OfferedBySubstituters(NixSubstitutersOf(o.client), rest, o.client, o.http);
    }
    for (auto& p : out.environment.closure) {
        if (held.contains(p.name) || offered.contains(p.name)) continue;
        p.local = true;
        out.local.push_back(p.name);
    }
    if (o.debug) {
        o.debug(std::format("the build's Nix environment has {} local store paths of {}; the shared cache holds {}", out.local.size(),
                            names.size(), held.size()));
    }
    if (out.local.empty()) return out;

    // A ci or worker token uploads them.
    if (o.cache && o.may_write) upload(o, out.local, out.uploaded);
    std::set<std::string> uploaded(out.uploaded.begin(), out.uploaded.end());

    // The others get their derivations, with those they need.
    std::map<std::string, std::string> drvs;
    for (auto& p : out.environment.closure) {
        if (!p.local || uploaded.contains(p.name)) continue;
        std::string failed;
        auto deriver = runNix(o.client, "nix-store", {"--query", "--deriver", std::string(storeDir) + p.name}, &failed);
        std::string drv = deriver ? firstLine(*deriver) : std::string();
        std::error_code ec;
        if (!drv.starts_with(storeDir) || !drv.ends_with(".drv") || !fs::is_regular_file(drv, ec)) {
            if (o.warn) {
                o.warn(std::format("the Nix store path /nix/store/{} is in neither the shared cache nor a substituter, and its derivation{} isn't in "
                                   "this machine's store, so workers can't build it",
                                   p.name, drv.starts_with(storeDir) ? " " + drv : std::string()));
            }
            continue;
        }
        p.deriver = drv.substr(storeDir.size());
        if (drvs.contains(p.deriver)) continue;
        auto reqs = runNix(o.client, "nix-store", {"--query", "--requisites", drv}, &failed);
        if (!reqs) return std::format("nix-store --query --requisites {} failed: {}", drv, failed);
        for (const auto& l : lines(*reqs)) {
            if (!l.starts_with(storeDir) || !l.ends_with(".drv")) continue;
            std::string name = l.substr(storeDir.size());
            if (drvs.contains(name)) continue;
            std::ifstream in(l, std::ios::binary);
            std::stringstream ss;
            ss << in.rdbuf();
            if (!in) return std::format("the derivation {} can't be read", l);
            drvs[name] = ss.str();
        }
    }
    for (auto& [n, c] : drvs) out.environment.derivations.push_back(ident::NixDerivation{n, std::move(c)});
    // In OpenBuild, below DIST-004's limit, with room for its other fields.
    std::size_t size = ExportedSize(out.environment);
    if (size + 64 * 1024 > MaxMessageBytes) {
        return std::format("the derivations of the build's Nix environment ({} of them) make its export {} bytes, over the message limit of {} bytes",
                           out.environment.derivations.size(), size, MaxMessageBytes);
    }
    if (o.debug && !drvs.empty()) o.debug(std::format("exported {} derivations of the build's Nix environment ({} bytes)", drvs.size(), size));
    return out;
}

}  // namespace jolt::dist
