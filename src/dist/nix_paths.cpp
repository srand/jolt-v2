#include "dist/nix_paths.hpp"
#include "files/paths.hpp"

#include "dist/nix_store.hpp"
#include "dist/wire.hpp"
#include "ident/hash.hpp"
#include "ident/run.hpp"

#include <gopp/chan.hpp>
#include <gopp/context.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/proto.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <format>
#include <map>
#include <mutex>
#include <sstream>

namespace jolt::dist {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

// Whether path is a regular file, following a symbolic link.
bool isRegularFile(const std::string& path) {
    auto [fi, err] = os::Stat(path);
    return !err && fi->Mode().IsRegular();
}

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
                                  std::string* failed = nullptr, const std::string& out = {}) {
    auto store = ident::FindOnPath("nix-store", ident::EnvValue(client, "PATH").value_or(""));
    if (!store) {
        if (failed) *failed = "nix-store wasn't found on PATH";
        return std::nullopt;
    }
    std::string exe;
    if (program == "nix-store") {
        exe = *store;
    } else {
        // Next to the file nix-store resolves to; on the PATH if it can't
        // be resolved.
        auto [abs, aerr] = filepath::Abs(*store);
        auto [resolved, rerr] = aerr ? std::pair<gopp::string, gopp::error>{} : filepath::EvalSymlinks(abs);
        exe = rerr || aerr ? program : filepath::Join(filepath::Dir(resolved), program).str();
    }
    args.insert(args.begin(), exe);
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

// Pushes the NAR of a store path, as nix-store --dump writes it, to the
// object store under the build id, unless it holds it: its record, or why
// it can't be pushed.
std::variant<cache::NixPathRecord, std::string> pushNar(const NixExportOptions& o, const std::string& name) {
    using R = std::variant<cache::NixPathRecord, std::string>;
    auto fail = [](std::string why) { return R(std::in_place_index<1>, std::move(why)); };
    if (!o.cache) return fail("the shared cache can't be used");
    os::MkdirAll(o.tmp, 0777);
    std::string nar = filepath::Join(o.tmp, name + ".nar").str();
    struct Remove {
        std::string p;
        ~Remove() { os::Remove(p); }
    } remove{nar};
    std::string failed;
    if (!runNix(o.client, "nix-store", {"--dump", std::string(storeDir) + name}, &failed, nar)) return fail("nix-store --dump failed: " + failed);
    auto refs = runNix(o.client, "nix-store", {"--query", "--references", std::string(storeDir) + name}, &failed);
    if (!refs) return fail("nix-store --query --references failed: " + failed);
    cache::NixPathRecord r;
    r.name = name;
    for (const auto& l : lines(*refs)) {
        if (l.starts_with(storeDir)) r.references.push_back(l.substr(storeDir.size()));
    }
    std::sort(r.references.begin(), r.references.end());
    // The NAR's BLAKE3 digest, its NAR hash and size, in one pass.
    {
        auto [in, oerr] = os::Open(nar);
        if (oerr) return fail("its NAR can't be read back");
        ident::Hasher blake;
        ident::NarHasher sha;
        std::string buf(std::size_t(1) << 20, '\0');
        for (;;) {
            auto [n, rerr] = in->Read(std::span<gopp::byte>(reinterpret_cast<gopp::byte*>(buf.data()), buf.size()));
            if (n > 0) {
                blake.Update(std::string_view(buf.data(), static_cast<std::size_t>(n)));
                sha.Write(std::string_view(buf.data(), static_cast<std::size_t>(n)));
                r.nar_size += static_cast<std::uint64_t>(n);
            }
            if (rerr == gopp::io::EOF_) break;
            if (rerr) return fail("its NAR can't be read back");
        }
        r.nar_object = blake.Final();
        r.nar_hash = sha.Final();
    }
    // The NAR, as an object of the object store, unless it holds it.
    auto missing = o.cache->FindMissing(o.build, {r.nar_object});
    if (auto* e = std::get_if<cache::CallError>(&missing)) return fail(e->String());
    if (!std::get<std::vector<cache::Digest>>(missing).empty()) {
        cache::CallError err;
        if (r.nar_size <= cache::MaxChunk) {
            auto [data, rerr] = os::ReadFile(nar);
            err = o.cache->PutObjects(o.build, {cache::Object{r.nar_object, cache::ObjectKind::file, std::string(gopp::asStringView(data))}});
        } else {
            auto [in, oerr] = os::Open(nar);
            auto w = o.cache->WriteObject(o.build, r.nar_object, r.nar_size, [&]() -> std::variant<std::string, std::string> {
                if (oerr) return std::variant<std::string, std::string>(std::in_place_index<1>, "can't read " + nar);
                std::string chunk(cache::MaxChunk, '\0');
                auto [n, rerr] = gopp::io::ReadFull(*in, std::span<gopp::byte>(reinterpret_cast<gopp::byte*>(chunk.data()), chunk.size()));
                chunk.resize(static_cast<std::size_t>(n));
                if (rerr && rerr != gopp::io::EOF_ && rerr != gopp::io::ErrUnexpectedEOF) {
                    return std::variant<std::string, std::string>(std::in_place_index<1>, "can't read " + nar);
                }
                return std::variant<std::string, std::string>(std::in_place_index<0>, std::move(chunk));
            });
            if (auto* e = std::get_if<cache::CallError>(&w)) err = *e;
        }
        if (err) return fail(err.String());
    }
    if (o.debug) o.debug(std::format("pushed the NAR of the Nix store path /nix/store/{} ({} bytes)", name, r.nar_size));
    return r;
}

// Uploads store paths to the shared cache (PutNixPaths): those uploaded.
std::vector<std::string> upload(const NixExportOptions& o, const std::vector<std::string>& names) {
    std::vector<std::string> uploaded;
    std::vector<cache::NixPathRecord> records;
    for (const auto& name : names) {
        auto r = pushNar(o, name);
        if (auto* why = std::get_if<std::string>(&r)) {
            if (o.warn) o.warn(std::format("the Nix store path /nix/store/{} can't be uploaded to the shared cache: {}", name, *why));
            continue;
        }
        records.push_back(std::get<cache::NixPathRecord>(std::move(r)));
    }
    if (records.empty()) return uploaded;
    if (auto err = o.cache->PutNixPaths(records)) {
        if (o.warn) o.warn(std::format("the Nix store paths of the build's Nix environment can't be uploaded to the shared cache: {}", err.String()));
        return uploaded;
    }
    for (const auto& r : records) uploaded.push_back(r.name);
    return uploaded;
}

// Of names, those that neither the shared cache holds nor a substituter of
// the client's Nix configuration offers: the local ones (DIST-005), in
// their order; held counts those the shared cache holds.
std::vector<std::string> localOf(const NixExportOptions& o, const std::vector<std::string>& names, std::size_t* heldCount = nullptr) {
    std::set<std::string> held;
    if (o.cache && !names.empty()) {
        auto got = o.cache->GetNixPaths(names);
        if (auto* e = std::get_if<cache::CallError>(&got)) {
            if (o.debug) o.debug(std::format("the shared cache can't say which Nix store paths it holds: {}", e->String()));
        } else {
            for (const auto& r : std::get<std::vector<cache::NixPathRecord>>(got)) held.insert(r.name);
        }
    }
    if (heldCount) *heldCount = held.size();
    std::vector<std::string> rest;
    for (const auto& n : names) {
        if (!held.contains(n)) rest.push_back(n);
    }
    std::set<std::string> offered;
    if (!rest.empty()) {
        if (o.substituted) offered = o.substituted(rest);
        else offered = OfferedBySubstituters(NixSubstitutersOf(o.client), rest, o.client, o.http);
    }
    std::vector<std::string> out;
    for (const auto& n : rest) {
        if (!offered.contains(n)) out.push_back(n);
    }
    return out;
}

// The derivation of a store path, by name, if this machine's store has it;
// found is what nix-store --query --deriver printed.
std::optional<std::string> deriverOf(const NixExportOptions& o, const std::string& name, std::string* found = nullptr) {
    std::string failed;
    auto deriver = runNix(o.client, "nix-store", {"--query", "--deriver", std::string(storeDir) + name}, &failed);
    std::string drv = deriver ? firstLine(*deriver) : std::string();
    if (found) *found = drv;
    if (!drv.starts_with(storeDir) || !drv.ends_with(".drv") || !isRegularFile(drv)) return std::nullopt;
    return drv.substr(storeDir.size());
}

// Adds a derivation, by name, and the closure of derivations it needs to
// drvs, with their contents; an error.
std::optional<std::string> addDerivations(const NixExportOptions& o, const std::string& drv, std::map<std::string, std::string>& drvs) {
    if (drvs.contains(drv)) return std::nullopt;
    std::string failed;
    std::string path = std::string(storeDir) + drv;
    auto reqs = runNix(o.client, "nix-store", {"--query", "--requisites", path}, &failed);
    if (!reqs) return std::format("nix-store --query --requisites {} failed: {}", path, failed);
    for (const auto& l : lines(*reqs)) {
        if (!l.starts_with(storeDir) || !l.ends_with(".drv")) continue;
        std::string name = l.substr(storeDir.size());
        if (drvs.contains(name)) continue;
        auto [data, rerr] = os::ReadFile(l);
        if (rerr) return std::format("the derivation {} can't be read", l);
        drvs[name] = std::string(gopp::asStringView(data));
    }
    return std::nullopt;
}

// The input sources the derivations name, sorted.
std::vector<std::string> inputSources(const std::map<std::string, std::string>& drvs) {
    std::set<std::string> out;
    for (const auto& [n, c] : drvs) {
        if (auto srcs = DerivationInputSources(c)) out.insert(srcs->begin(), srcs->end());
    }
    return {out.begin(), out.end()};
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
    // Through the proxy of HTTPS_PROXY, HTTP_PROXY and NO_PROXY, as every
    // request Jolt makes (DOWNLOAD-001 rule 18).
    if (!rt) rt = download::NewTransport();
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
            has = isRegularFile(url.substr(std::string_view("file://").size()));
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
    out.environment.sources.clear();
    std::vector<std::string> names;
    for (auto& p : out.environment.closure) {
        p.local = false;
        p.deriver.clear();
        names.push_back(p.name);
    }
    // Those neither the shared cache holds, from an earlier upload, nor a
    // substituter of the client's Nix configuration offers.
    std::size_t held = 0;
    out.local = localOf(o, names, &held);
    std::set<std::string> local(out.local.begin(), out.local.end());
    for (auto& p : out.environment.closure) p.local = local.contains(p.name);
    if (o.debug) {
        o.debug(std::format("the build's Nix environment has {} local store paths of {}; the shared cache holds {}", out.local.size(), names.size(),
                            held));
    }
    if (out.local.empty()) return out;

    // A ci or worker token uploads them.
    if (o.cache && o.may_write) out.uploaded = upload(o, out.local);
    std::set<std::string> uploaded(out.uploaded.begin(), out.uploaded.end());

    // The others get their derivations, with those they need. With a ci
    // or worker token, the derivations of those uploaded are read too, for
    // their input sources, which it uploads for later builds (rule 24).
    std::map<std::string, std::string> exported, all;
    for (auto& p : out.environment.closure) {
        if (!p.local) continue;
        std::string found;
        auto drv = deriverOf(o, p.name, &found);
        if (uploaded.contains(p.name)) {
            if (drv) {
                if (auto e = addDerivations(o, *drv, all)) return *e;
            }
            continue;
        }
        if (!drv) {
            if (o.warn) {
                o.warn(std::format("the Nix store path /nix/store/{} is in neither the shared cache nor a substituter, and its derivation{} isn't in "
                                   "this machine's store, so workers can't build it",
                                   p.name, found.starts_with(storeDir) ? " " + found : std::string()));
            }
            continue;
        }
        p.deriver = *drv;
        if (auto e = addDerivations(o, *drv, exported)) return *e;
    }
    for (const auto& [n, c] : exported) all.emplace(n, c);

    // Their input sources that neither cache has are local too (rule 24):
    // uploaded with a ci or worker token; those the exported derivations
    // need and that weren't uploaded are pushed to the object store under
    // the build id, and their records sent with the build.
    std::set<std::string> closure(names.begin(), names.end());
    std::vector<std::string> candidates;
    for (const auto& n : inputSources(all)) {
        // One of the closure was found local or not above.
        if (!closure.contains(n) || (local.contains(n) && !uploaded.contains(n))) candidates.push_back(n);
    }
    for (const auto& n : localOf(o, candidates)) {
        if (!uploaded.contains(n)) out.local_sources.push_back(n);
    }
    if (o.cache && o.may_write && !out.local_sources.empty()) out.sources_uploaded = upload(o, out.local_sources);
    std::set<std::string> sourcesUploaded(out.sources_uploaded.begin(), out.sources_uploaded.end());
    auto neededList = inputSources(exported);
    std::set<std::string> needed(neededList.begin(), neededList.end());
    for (const auto& n : out.local_sources) {
        if (!needed.contains(n) || sourcesUploaded.contains(n)) continue;
        auto r = pushNar(o, n);
        if (auto* why = std::get_if<std::string>(&r)) {
            if (o.warn) {
                o.warn(std::format("the Nix store path /nix/store/{}, an input source of the build's exported derivations, can't be pushed to the "
                                   "object store, so workers can't build what needs it: {}",
                                   n, *why));
            }
            continue;
        }
        auto& rec = std::get<cache::NixPathRecord>(r);
        out.environment.sources.push_back(ident::NixSource{rec.name, rec.nar_object, rec.nar_hash, rec.nar_size, rec.references});
        out.pushed.push_back(n);
    }
    for (auto& [n, c] : exported) out.environment.derivations.push_back(ident::NixDerivation{n, std::move(c)});
    if (o.debug && !out.environment.derivations.empty()) {
        o.debug(std::format("exported {} derivations of the build's Nix environment and {} input sources ({} bytes)",
                            out.environment.derivations.size(), out.environment.sources.size(), ExportedSize(out.environment)));
    }
    return out;
}

}  // namespace jolt::dist
