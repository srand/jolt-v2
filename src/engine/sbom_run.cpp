// The sbom.license and sbom jobs (SBOM-001), which Jolt performs itself,
// without a command or a sandbox, as it performs an http job (DOWNLOAD-001
// rule 19): they reach no network and take no CPUs of the limit.
#include "engine/execute.hpp"
#include "files/paths.hpp"
#include "download/download.hpp"
#include "download/git.hpp"
#include "golang/modules.hpp"
#include "oci/oci.hpp"
#include "python/packages.hpp"
#include "rust/cargo.hpp"
#include "rust/crates.hpp"
#include "sbom/sbom.hpp"

#include <gopp/archive/zip.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <map>
#include <random>
#include <set>
#include <tuple>

namespace jolt::engine {

namespace os = gopp::os;
namespace filepath = jolt::paths;

namespace {

std::string slash(const std::string& a, const std::string& b) {
    if (!b.empty() && (b.front() == '/' || filepath::IsAbs(b))) return b;
    if (a.empty()) return b;
    return a.back() == '/' ? a + b : a + "/" + b;
}

std::string randomSuffix() {
    static thread_local std::mt19937_64 rng(std::random_device{}());
    return std::format("{:016x}", rng());
}

// ENGINE-006: the job's line.
std::string report(const char* state, const std::string& name, std::chrono::steady_clock::duration d) {
    double s = std::chrono::duration<double>(d).count();
    return std::format("{} {} ({})\n", state, name, s < 10 ? std::format("{:.1f} s", s) : std::format("{:.0f} s", s));
}

std::optional<std::string> readFile(const std::string& p) {
    auto [data, err] = os::ReadFile(p);
    if (err) return std::nullopt;
    return std::string(gopp::asStringView(data));
}

std::optional<std::string> writeFile(const std::string& p, std::string_view data) {
    os::MkdirAll(filepath::Dir(p).str(), 0777);
    if (auto err = os::WriteFile(p, gopp::as_bytes(data), 0644)) return std::format("{}: {}", p, err.Error().str());
    return std::nullopt;
}

ident::Arg textArg(const std::vector<std::string>& parts) {
    ident::Arg arg;
    for (const auto& p : parts) arg.push_back({ident::ArgPart::Kind::text, p, {}});
    return arg;
}

// The last segment of a URL's or image's path, without .git.
std::string lastSegment(std::string s) {
    s = s.substr(0, s.find_first_of("?#"));
    while (s.ends_with("/")) s.pop_back();
    s = s.substr(s.rfind('/') + 1);
    if (s.ends_with(".git")) s.resize(s.size() - 4);
    return s;
}

// The files of a zip archive, by name, with their contents; only those
// keep says to keep.
std::variant<std::map<std::string, std::string>, std::string> readZip(const std::string& file, const std::function<bool(const std::string&)>& keep) {
    namespace zip = gopp::zip;
    auto [zr, err] = zip::OpenReader(file);
    if (err && err != zip::ErrInsecurePath) return std::format("can't be read as a zip archive: {}", err.Error().str());
    struct Close {
        gopp::ptr<zip::ReadCloser> r;
        ~Close() {
            if (r) r->Close();
        }
    } close{zr};
    std::map<std::string, std::string> out;
    for (const auto& f : zr->File) {
        std::string name = f->Name.str();
        if (name.ends_with("/") || !keep(name)) continue;
        auto [rc, oerr] = f->Open();
        if (oerr) return std::format("the entry \"{}\": {}", name, oerr.Error().str());
        auto [data, rerr] = gopp::io::ReadAll(*rc);
        rc->Close();
        if (rerr) return std::format("the entry \"{}\": {}", name, rerr.Error().str());
        out[name] = std::string(gopp::asStringView(data));
    }
    return out;
}

}  // namespace

RunResult Executor::runSbomLicense(const RunRequest& req, const std::string& root) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto checked = sbom::CheckLicense(job.fields, req.task);
    if (auto* e = std::get_if<sbom::FieldError>(&checked)) {
        res.error = e->message;
        return res;
    }
    const sbom::LicenseJob& lj = std::get<sbom::LicenseJob>(checked);

    // ---- its fingerprint: its kind, the names, paths and contents of its
    // files, sha256 and license (SBOM-001 rule 15, IDENT-INV-001).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    for (const auto& [name, v] : lj.files) {
        if (!v.producer.empty()) {
            auto it = req.producers.find(v.producer);
            if (it == req.producers.end()) {
                res.error = std::format("{}: {} isn't the output of another job", req.name, v.text);
                return res;
            }
            inf.generated.push_back(ident::GeneratedInput{it->second, v.text});
            inf.run.push_back(textArg({"file", name, ident::Hex(it->second), v.text}));
            continue;
        }
        auto id = ident::IdentifyFile(root, v.text, &index_);
        if (auto* e = std::get_if<std::string>(&id)) {
            res.error = std::format("{}: the license file \"{}\": the file {}", req.name, name, *e);
            return res;
        }
        inf.inputs.push_back(std::get<ident::FileId>(id));
        inf.run.push_back(textArg({"file", name, v.text}));
    }
    for (const auto& [name, pin] : lj.sha256) inf.run.push_back(textArg({"sha256", name, pin}));
    inf.run.push_back(lj.license ? textArg({"license", *lj.license}) : textArg({"license"}));
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;

    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    auto failed = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, std::chrono::steady_clock::now() - start));
        return res;
    };
    debug(std::format("run {}", req.name));
    const std::string out = slash(stage, "out");
    sbom::LicenseManifestData manifest;
    manifest.expression = lj.license;
    std::vector<std::string> outFiles{sbom::LicenseManifest};
    std::set<std::string> copied;
    for (std::size_t k = 0; k < lj.files.size(); ++k) {
        const auto& [name, v] = lj.files[k];
        std::optional<std::string> bytes;
        if (!v.producer.empty()) {
            const std::string at = slash(slash(stage, "tmp"), std::to_string(k));
            if (auto e = cache_.ExtractFile(ident::Hex(req.producers.at(v.producer)), v.text, at)) {
                return failed(std::format("the license file \"{}\" ({}): {}", name, v.text, *e));
            }
            bytes = readFile(at);
        } else {
            bytes = readFile(slash(root, v.text));
        }
        if (!bytes) return failed(std::format("the license file \"{}\" ({}) can't be read", name, v.text));
        const std::string sha256 = sbom::Sha256Hex(*bytes);
        // A file that differs from its pin publishes nothing (SBOM-001
        // rule 16, CACHE-INV-002).
        if (auto pin = lj.sha256.find(name); pin != lj.sha256.end() && pin->second != "sha256:" + sha256) {
            return failed(std::format("the task \"{}\": the license file \"{}\" ({}) has the SHA-256 sha256:{}, but sbom.sha256 pins {}", req.task, name,
                                      v.text, sha256, pin->second));
        }
        manifest.files.push_back(sbom::LicensedFile{name, sha256, sbom::Sha1Hex(*bytes)});
        if (copied.insert(sha256).second) {
            if (auto e = writeFile(slash(out, "sha256/" + sha256), *bytes)) return failed(*e);
            outFiles.push_back("sha256/" + sha256);
        }
    }
    if (copied.empty()) {
        os::MkdirAll(slash(out, "sha256"), 0777);
        outFiles.push_back("sha256");  // an empty sha256/ (CACHE-005)
    }
    if (auto e = writeFile(slash(out, sbom::LicenseManifest), sbom::EncodeLicenseManifest(manifest))) return failed(*e);
    std::sort(outFiles.begin(), outFiles.end());
    if (auto e = cache_.Store(fp, out, outFiles, "")) return failed(*e);
    print_(report("succeeded", req.name, std::chrono::steady_clock::now() - start));
    return res;
}

RunResult Executor::runSbom(const RunRequest& req) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    if (!req.sbom) {
        res.error = std::format("{}: the closure of its task instance isn't known", req.name);
        return res;
    }
    const sbom::Plan& plan = *req.sbom;
    auto fpOf = [&](const std::string& id) -> std::optional<ident::Digest> {
        auto it = req.producers.find(id);
        if (it == req.producers.end()) return std::nullopt;
        return it->second;
    };

    // ---- the system libraries, resolved on this machine as for a link
    // job (SBOM-001 rule 6): by their identities, which the fingerprint
    // covers (DSL-018 rule 8, PKGCONFIG-002 rule 5).
    struct LibFile {
        std::string lib, file;
        std::optional<ident::Digest> hash;
        std::string store_path;
    };
    struct ResolvedSyslib {
        std::string version;
        std::vector<LibFile> files;
    };
    std::map<std::string, ResolvedSyslib> syslibs;  // by ref
    for (const auto& t : plan.tasks) {
        for (const auto& l : t.syslibs) {
            if (syslibs.contains(l.ref) || !t.cfg) continue;
            auto tc = toolchain(*t.cfg);
            if (auto* e = std::get_if<std::string>(&tc)) {
                res.error = std::format("{}: the system library \"{}\": {}", req.name, l.name, *e);
                return res;
            }
            const Toolchain& tool = std::get<Toolchain>(tc);
            ResolvedSyslib r;
            if (!l.pkgconfig.empty()) {
                auto m = syslibModule(tool, l.pkgconfig);
                if (auto* e = std::get_if<std::string>(&m)) {
                    res.error = std::format("{}: the system library \"{}\": {}", req.name, l.name, *e);
                    return res;
                }
                r.version = std::get<std::shared_ptr<const SyslibModule>>(m)->resolved.version;
            } else {
                for (const auto& lib : l.libs) {
                    auto file = syslibFile(tool, lib);
                    if (!file) {
                        auto [hostName, herr] = os::Hostname();
                        const std::string host = herr ? std::string("this machine") : hostName.str();
                        res.error = std::format("{}: the system library \"{}\" needs lib{}, which isn't installed on {}", req.name, l.name, lib, host);
                        return res;
                    }
                    auto id = identify(*file);
                    if (!id) {
                        res.error = std::format("{}: can't read {}", req.name, *file);
                        return res;
                    }
                    LibFile f{lib, *file, std::nullopt, {}};
                    if (auto* d = std::get_if<ident::Digest>(&*id)) f.hash = *d;
                    else f.store_path = std::get<ident::StorePathFile>(*id).store_path;
                    r.files.push_back(std::move(f));
                }
            }
            syslibs.emplace(l.ref, std::move(r));
        }
    }

    // ---- its fingerprint (SBOM-001 rule 14): its kind, format, the task
    // instances of the closure, the fields of the jobs it records, the
    // fingerprints of the jobs whose artifacts it reads, the toolchains,
    // the system libraries' identities and the remote includes.
    ident::JobInfluences inf;
    inf.kind = job.kind;
    inf.run.push_back(textArg({"format", plan.format}));
    inf.run.push_back(textArg({"subject", plan.subject}));
    auto readArtifact = [&](const std::string& id, const std::string& path) -> bool {
        auto fp = fpOf(id);
        if (!fp) return false;
        inf.generated.push_back(ident::GeneratedInput{*fp, path});
        return true;
    };
    for (const auto& t : plan.tasks) {
        inf.run.push_back(textArg({"task", t.instance, t.config, t.version, t.subject ? "subject" : "", t.tool ? "tool" : ""}));
        if (!t.include_url.empty()) inf.run.push_back(textArg({"include", t.include_url, t.include_sha256}));
        for (const auto& [to, build] : t.edges) inf.run.push_back(textArg({"edge", to, build ? "build" : "runtime"}));
        for (const auto& h : t.http) {
            auto j = download::Check(h.fields, t.task);
            if (auto* e = std::get_if<download::FieldError>(&j)) {
                res.error = e->message;
                return res;
            }
            for (auto& f : download::Influences(std::get<download::Job>(j))) {
                f.insert(f.begin(), "http");
                inf.run.push_back(textArg(f));
            }
        }
        for (const auto& g : t.git) {
            auto j = git::Check(g.fields, t.task);
            if (auto* e = std::get_if<git::FieldError>(&j)) {
                res.error = e->message;
                return res;
            }
            inf.run.push_back(textArg({"git", std::get<git::Job>(j).url, std::get<git::Job>(j).rev}));
        }
        for (const auto& o : t.oci) {
            auto j = oci::CheckPull(o.fields, t.task, t.os + "/" + t.arch);
            if (auto* e = std::get_if<oci::FieldError>(&j)) {
                res.error = e->message;
                return res;
            }
            const auto& pj = std::get<oci::PullJob>(j);
            std::vector<std::string> a{"oci", pj.image, pj.digest, pj.platform};
            a.insert(a.end(), pj.platforms.begin(), pj.platforms.end());
            inf.run.push_back(textArg(a));
        }
        for (const auto& m : t.go_modules) {
            if (!readArtifact(m.id, "modcache/")) {
                res.error = std::format("{}: the go.modules job of \"{}\" has no fingerprint", req.name, t.instance);
                return res;
            }
        }
        for (const auto& c : t.rust_crates) {
            if (!readArtifact(c.id, "crates/")) {
                res.error = std::format("{}: the rust.crates job of \"{}\" has no fingerprint", req.name, t.instance);
                return res;
            }
        }
        if (!t.license.empty() && !readArtifact(t.license, sbom::LicenseManifest)) {
            res.error = std::format("{}: the sbom.license job of \"{}\" has no fingerprint", req.name, t.instance);
            return res;
        }
        for (const auto& u : t.toolchains) {
            std::vector<std::string> a{"toolchain", u.kind, u.version, u.task_instance};
            a.insert(a.end(), u.store_paths.begin(), u.store_paths.end());
            inf.run.push_back(textArg(a));
            if (!u.wheels.empty() && !readArtifact(u.wheels, "wheels/")) {
                res.error = std::format("{}: the python.wheels job of the toolchain of \"{}\" has no fingerprint", req.name, t.instance);
                return res;
            }
        }
        for (const auto& l : t.syslibs) {
            std::vector<std::string> a{"syslib", l.ref, l.name, l.pkgconfig};
            if (auto it = syslibs.find(l.ref); it != syslibs.end()) {
                a.push_back(it->second.version);
                for (const auto& f : it->second.files) {
                    a.push_back(f.lib);
                    a.push_back(filepath::Base(f.file).str());
                    a.push_back(f.hash ? ident::Hex(*f.hash) : f.store_path);
                }
            }
            inf.run.push_back(textArg(a));
        }
    }
    inf.outputs = job.outputs;
    inf.salt = req.salt;
    inf.taint = req.taint;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);
    if (req.inspect || req.describe) res.influences = inf;
    if (req.describe) return res;
    if (req.inspect ? cache_.Contains(fp) : cache_.Has(fp)) {
        res.hit = true;
        if (!req.inspect) debug(std::format("lookup {}: fingerprint {}: hit", req.name, fp));
        return res;
    }
    if (!req.inspect && req.lookup_only) debug(std::format("lookup {}: fingerprint {}: miss", req.name, fp));
    if (req.lookup_only) return res;

    const std::string stage = slash(slash(cache_.Dir(), "jobs"), std::format("{}-{}", fp.substr(0, 16), randomSuffix()));
    auto stageMade = cache_.NewStage(stage, {"out", "tmp"});
    if (auto* e = std::get_if<std::string>(&stageMade)) {
        res.error = std::format("{}: can't stage the job: {}", stage, *e);
        return res;
    }
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    if (req.started) req.started();
    auto start = std::chrono::steady_clock::now();
    auto failed = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        print_(report("failed", req.name, std::chrono::steady_clock::now() - start));
        return res;
    };
    debug(std::format("run {}", req.name));
    const std::string out = slash(stage, "out");
    const std::string tmp = slash(stage, "tmp");
    std::size_t tmpCount = 0;
    // A file of a job's artifact, read through a copy in tmp.
    auto artifactFile = [&](const std::string& id, const std::string& path) -> std::variant<std::string, std::string> {
        const std::string at = slash(tmp, std::to_string(tmpCount++));
        if (auto e = cache_.ExtractFile(ident::Hex(*fpOf(id)), path, at)) return std::variant<std::string, std::string>(std::in_place_index<1>, *e);
        auto bytes = readFile(at);
        os::Remove(at);
        if (!bytes) return std::variant<std::string, std::string>(std::in_place_index<1>, std::format("{} can't be read", path));
        return std::variant<std::string, std::string>(std::in_place_index<0>, std::move(*bytes));
    };
    auto artifactPaths = [&](const std::string& id) -> std::variant<std::vector<std::string>, std::string> {
        auto a = cache_.Read(ident::Hex(*fpOf(id)));
        if (auto* e = std::get_if<std::string>(&a)) return *e;
        std::vector<std::string> paths;
        for (const auto& f : std::get<cache::Artifact>(a).files) {
            if (f.IsFile()) paths.push_back(f.path);
        }
        return paths;
    };
    // The copies of the license files, one per content (SBOM-001 rule 9).
    std::set<std::string> copied;
    std::vector<std::string> outFiles;
    auto keepLicense = [&](sbom::Component& c, const std::string& name, const std::string& bytes) -> std::optional<std::string> {
        sbom::LicensedFile f{name, sbom::Sha256Hex(bytes), sbom::Sha1Hex(bytes)};
        if (copied.insert(f.sha256).second) {
            if (auto e = writeFile(slash(out, "licenses/sha256/" + f.sha256), bytes)) return e;
            outFiles.push_back("licenses/sha256/" + f.sha256);
        }
        if (std::none_of(c.files.begin(), c.files.end(), [&](const auto& x) { return x.name == f.name; })) c.files.push_back(std::move(f));
        return std::nullopt;
    };

    // ---- the graph (SBOM-001 rules 2 to 9)
    sbom::Graph g;
    std::map<std::string, sbom::Component> comps;  // the others, by bom-ref
    std::set<std::tuple<std::string, std::string, int>> edges;
    auto edge = [&](const std::string& from, const std::string& to, sbom::Edge::Kind k) { edges.emplace(from, to, static_cast<int>(k)); };
    auto add = [&](sbom::Component c) -> sbom::Component& {
        auto [it, added] = comps.emplace(c.ref, std::move(c));
        return it->second;
    };
    auto nixComponent = [&](const std::string& storePath) {
        const std::string base = filepath::Base(storePath).str();
        const auto dash = base.find('-');
        sbom::Component c;
        c.ref = "nix:" + base;
        c.type = "library";
        c.name = dash == std::string::npos ? base : base.substr(dash + 1);
        c.version = dash == std::string::npos ? std::string() : base.substr(0, dash);
        c.purl = sbom::Purl("generic", "", c.name, c.version);
        c.properties = {{"jolt:nix.store_path", "/nix/store/" + base}};
        add(std::move(c));
        return "nix:" + base;
    };
    for (const auto& t : plan.tasks) {
        const std::string ref = "task:" + t.instance;
        sbom::Component tc;
        tc.ref = ref;
        tc.type = t.subject || t.tool ? "application" : "library";
        tc.name = t.task;
        tc.version = t.version;
        tc.properties = {{"jolt:config", t.config}};
        tc.download = t.include_url;
        tc.distribution_url = t.include_url;
        tc.distribution_sha256 = t.include_sha256;
        // Its license and license files (SBOM-001 rules 8 and 9).
        std::optional<std::string> declared;
        if (!t.license.empty()) {
            auto text = artifactFile(t.license, sbom::LicenseManifest);
            if (auto* e = std::get_if<1>(&text)) return failed(*e);
            auto m = sbom::DecodeLicenseManifest(std::get<0>(text));
            if (auto* e = std::get_if<std::string>(&m)) return failed(std::format("the license of \"{}\": {}", t.instance, *e));
            const auto& manifest = std::get<sbom::LicenseManifestData>(m);
            declared = manifest.expression;
            for (const auto& f : manifest.files) {
                if (copied.insert(f.sha256).second) {
                    const std::string to = "licenses/sha256/" + f.sha256;
                    os::MkdirAll(slash(out, "licenses/sha256"), 0777);
                    if (auto e = cache_.ExtractFile(ident::Hex(*fpOf(t.license)), "sha256/" + f.sha256, slash(out, to))) return failed(*e);
                    outFiles.push_back(to);
                }
                tc.files.push_back(f);
            }
        }
        tc.license = declared;
        if (t.subject) g.subject = tc;
        else add(tc);
        for (const auto& [to, build] : t.edges) edge(ref, "task:" + to, build ? sbom::Edge::Kind::tool : sbom::Edge::Kind::runtime);
        for (const auto& h : t.http) {
            const auto j = std::get<download::Job>(download::Check(h.fields, t.task));
            sbom::Component c;
            c.type = "library";
            c.name = j.filename;
            c.purl = sbom::Purl("generic", "", j.filename, "", {{"checksum", "sha256:" + j.sha256}, {"download_url", j.url}});
            c.ref = c.purl;
            c.hashes = {sbom::Hash{"SHA-256", j.sha256}};
            c.download = j.url;
            c.license = declared;
            edge(ref, c.ref, sbom::Edge::Kind::runtime);
            add(std::move(c));
        }
        for (const auto& gj : t.git) {
            const auto j = std::get<git::Job>(git::Check(gj.fields, t.task));
            sbom::Component c;
            c.type = "library";
            c.name = lastSegment(j.url);
            c.version = j.rev;
            c.purl = sbom::Purl("generic", "", c.name, j.rev, {{"vcs_url", "git+" + j.url + "@" + j.rev}});
            c.ref = c.purl;
            c.download = "git+" + j.url + "@" + j.rev;
            c.license = declared;
            edge(ref, c.ref, sbom::Edge::Kind::runtime);
            add(std::move(c));
        }
        for (const auto& o : t.oci) {
            const auto pj = std::get<oci::PullJob>(oci::CheckPull(o.fields, t.task, t.os + "/" + t.arch));
            std::vector<std::string> platforms = pj.platforms.empty() ? std::vector<std::string>{pj.platform} : pj.platforms;
            for (const auto& p : platforms) {
                auto slashAt = p.find('/');
                std::string arch = slashAt == std::string::npos ? p : p.substr(slashAt + 1);
                arch = arch.substr(0, arch.find('/'));
                sbom::Component c;
                c.type = "library";
                c.name = lastSegment(pj.image);
                c.version = pj.digest;
                c.purl = sbom::Purl("oci", "", c.name, pj.digest, {{"arch", arch}, {"repository_url", pj.image}});
                c.ref = c.purl;
                if (pj.digest.starts_with("sha256:")) c.hashes = {sbom::Hash{"SHA-256", pj.digest.substr(7)}};
                edge(ref, c.ref, sbom::Edge::Kind::runtime);
                add(std::move(c));
            }
        }
        // The Go modules whose .zip a go.modules job fetches (rule 5): no
        // license metadata, their license files (rule 8).
        for (const auto& m : t.go_modules) {
            auto mj = golang::CheckModules(m.fields, t.task);
            if (auto* e = std::get_if<golang::FieldError>(&mj)) return failed(e->message);
            const std::string sumPath = slash(slash(root_, m.workspace), slash(std::get<golang::ModulesJob>(mj).module, "go.sum"));
            auto text = readFile(sumPath);
            if (!text) return failed(std::format("{} can't be read", sumPath));
            auto sum = golang::ParseGoSum(*text);
            if (auto* e = std::get_if<golang::ParseError>(&sum)) return failed(std::format("{}:{}: {}", sumPath, e->line, e->message));
            auto paths = artifactPaths(m.id);
            if (auto* e = std::get_if<std::string>(&paths)) return failed(*e);
            for (const auto& l : std::get<std::vector<golang::SumLine>>(sum)) {
                if (l.mod) continue;
                sbom::Component c;
                c.type = "library";
                c.name = l.path;
                c.version = l.version;
                const auto cut = l.path.rfind('/');
                c.purl = sbom::Purl("golang", cut == std::string::npos ? std::string() : l.path.substr(0, cut),
                                    cut == std::string::npos ? l.path : l.path.substr(cut + 1), l.version);
                c.ref = c.purl;
                c.properties = {{"jolt:go.sum", l.hash}};
                const std::string dir = "modcache/" + golang::Escape(l.path) + "@" + golang::Escape(l.version) + "/";
                for (const auto& p : std::get<std::vector<std::string>>(paths)) {
                    if (!p.starts_with(dir) || p.find('/', dir.size()) != std::string::npos || !sbom::IsLicenseFileName(p.substr(dir.size()))) continue;
                    auto bytes = artifactFile(m.id, p);
                    if (auto* e = std::get_if<1>(&bytes)) return failed(*e);
                    if (auto e = keepLicense(c, p.substr(dir.size()), std::get<0>(bytes))) return failed(*e);
                }
                edge(ref, c.ref, sbom::Edge::Kind::runtime);
                add(std::move(c));
            }
        }
        // The crates of a rust.crates job (rule 5), with the license of
        // their Cargo.toml (rule 8).
        for (const auto& cj : t.rust_crates) {
            auto checkedCrates = rust::CheckCrates(cj.fields, t.task);
            if (auto* e = std::get_if<rust::FieldError>(&checkedCrates)) return failed(e->message);
            const std::string lockPath = slash(slash(root_, cj.workspace), rust::CratesInput(std::get<rust::CratesJob>(checkedCrates)));
            auto text = readFile(lockPath);
            if (!text) return failed(std::format("{} can't be read", lockPath));
            auto locked = rust::ParseCargoLock(*text);
            if (auto* e = std::get_if<rust::TomlError>(&locked)) return failed(std::format("{}:{}: {}", lockPath, e->line, e->message));
            auto crates = rust::Plan(std::get<std::vector<rust::LockedPackage>>(locked), lockPath);
            if (auto* e = std::get_if<std::string>(&crates)) return failed(*e);
            auto paths = artifactPaths(cj.id);
            if (auto* e = std::get_if<std::string>(&paths)) return failed(*e);
            for (const auto& cr : std::get<std::vector<rust::Crate>>(crates)) {
                sbom::Component c;
                c.type = "library";
                c.name = cr.name;
                c.version = cr.version;
                c.purl = sbom::Purl("cargo", "", cr.name, cr.version);
                c.ref = c.purl;
                c.hashes = {sbom::Hash{"SHA-256", cr.checksum}};
                const std::string dir = "crates/" + rust::VendorDir(cr) + "/";
                std::set<std::string> licenseFiles;
                auto toml = artifactFile(cj.id, dir + "Cargo.toml");
                if (auto* bytes = std::get_if<0>(&toml)) {
                    if (auto parsed = rust::ParseToml(*bytes); auto* m = std::get_if<rust::Toml>(&parsed)) {
                        if (const auto* l = m->Path({"package", "license"}); l && l->kind == rust::Toml::Kind::string) c.license = sbom::CrateLicense(l->text);
                        if (const auto* f = m->Path({"package", "license-file"}); f && f->kind == rust::Toml::Kind::string) licenseFiles.insert(f->text);
                    }
                }
                for (const auto& p : std::get<std::vector<std::string>>(paths)) {
                    if (!p.starts_with(dir)) continue;
                    const std::string rel = p.substr(dir.size());
                    if (licenseFiles.contains(rel) || (rel.find('/') == std::string::npos && sbom::IsLicenseFileName(rel))) {
                        auto bytes = artifactFile(cj.id, p);
                        if (auto* e = std::get_if<1>(&bytes)) return failed(*e);
                        if (auto e = keepLicense(c, rel, std::get<0>(bytes))) return failed(*e);
                    }
                }
                edge(ref, c.ref, sbom::Edge::Kind::runtime);
                add(std::move(c));
            }
        }
        // The system libraries it requires (rule 6).
        for (const auto& l : t.syslibs) {
            sbom::Component c;
            c.ref = l.ref;
            c.type = "library";
            const ResolvedSyslib& r = syslibs.at(l.ref);
            if (!l.pkgconfig.empty()) {
                c.name = l.pkgconfig;
                c.version = r.version;
                c.purl = sbom::Purl("generic", "", l.pkgconfig, r.version);
            } else {
                c.name = l.name;
                for (const auto& f : r.files) {
                    if (f.hash) {
                        auto bytes = readFile(f.file);
                        if (!bytes) return failed(std::format("{} can't be read", f.file));
                        c.properties.emplace_back("jolt:syslib.file", std::format("{} sha256:{}", filepath::Base(f.file).str(), sbom::Sha256Hex(*bytes)));
                    } else {
                        edge(l.ref, nixComponent(f.store_path), sbom::Edge::Kind::runtime);
                    }
                }
                std::sort(c.properties.begin(), c.properties.end());
            }
            edge(ref, l.ref, sbom::Edge::Kind::runtime);
            add(std::move(c));
        }
        // The toolchains its jobs run (rule 7), build-time.
        for (const auto& u : t.toolchains) {
            sbom::Component c;
            c.ref = std::format("toolchain:{}@{}", u.name.empty() ? u.kind : u.name, t.config);
            c.type = "application";
            c.name = u.kind;
            c.version = u.version;
            const std::string tref = c.ref;
            add(std::move(c));
            edge(ref, tref, sbom::Edge::Kind::tool);
            if (!u.task_instance.empty()) edge(tref, "task:" + u.task_instance, sbom::Edge::Kind::runtime);
            for (const auto& sp : u.store_paths) edge(tref, nixComponent(sp), sbom::Edge::Kind::runtime);
            // A python toolchain's packages: the wheels its python.wheels
            // job fetches.
            if (u.wheels.empty()) continue;
            auto paths = artifactPaths(u.wheels);
            if (auto* e = std::get_if<std::string>(&paths)) return failed(*e);
            for (const auto& p : std::get<std::vector<std::string>>(paths)) {
                if (!p.starts_with("wheels/") || !p.ends_with(".whl")) continue;
                const std::string file = p.substr(p.rfind('/') + 1);
                auto wn = python::ParseWheelName(file);
                if (!wn) continue;
                const std::string at = slash(tmp, std::to_string(tmpCount++) + ".whl");
                if (auto e = cache_.ExtractFile(ident::Hex(*fpOf(u.wheels)), p, at)) return failed(*e);
                auto bytes = readFile(at);
                if (!bytes) return failed(std::format("{} can't be read", p));
                sbom::Component w;
                w.type = "library";
                w.name = wn->name;
                w.version = wn->version;
                w.purl = sbom::Purl("pypi", "", python::Normalize(wn->name), wn->version, {{"file_name", file}});
                w.ref = w.purl;
                w.hashes = {sbom::Hash{"SHA-256", sbom::Sha256Hex(*bytes)}};
                // Its METADATA, and its license files: those it names,
                // those of .dist-info/licenses/ and those at its root.
                std::string distInfo;
                auto entries = readZip(at, [&](const std::string& name) {
                    const auto slashAt = name.find('/');
                    if (slashAt == std::string::npos) return sbom::IsLicenseFileName(name);
                    const std::string top = name.substr(0, slashAt);
                    return top.ends_with(".dist-info");
                });
                os::Remove(at);
                if (auto* e = std::get_if<std::string>(&entries)) return failed(std::format("{}: {}", p, *e));
                const auto& files = std::get<std::map<std::string, std::string>>(entries);
                sbom::WheelMetadata md;
                for (const auto& [name, content] : files) {
                    if (name.ends_with(".dist-info/METADATA") && std::count(name.begin(), name.end(), '/') == 1) {
                        distInfo = name.substr(0, name.find('/'));
                        md = sbom::ParseWheelMetadata(content);
                    }
                }
                if (!md.name.empty()) w.name = md.name;
                w.license = md.license;
                for (const auto& [name, content] : files) {
                    std::string as;
                    if (name.find('/') == std::string::npos) {
                        as = name;
                    } else if (!distInfo.empty() && name.starts_with(distInfo + "/licenses/")) {
                        as = name.substr(distInfo.size() + 10);
                    } else if (!distInfo.empty() && name.starts_with(distInfo + "/")) {
                        const std::string rel = name.substr(distInfo.size() + 1);
                        if (std::find(md.license_files.begin(), md.license_files.end(), rel) != md.license_files.end()) as = rel;
                    }
                    if (as.empty()) continue;
                    if (auto e = keepLicense(w, as, content)) return failed(*e);
                }
                edge(tref, w.ref, sbom::Edge::Kind::runtime);
                add(std::move(w));
            }
        }
    }
    for (auto& [ref, c] : comps) g.components.push_back(std::move(c));
    for (const auto& [from, to, k] : edges) g.edges.push_back(sbom::Edge{from, to, static_cast<sbom::Edge::Kind>(k)});

    // ---- the document and its licenses/ (rules 9 to 11)
    const std::string doc = sbom::DocumentName(req.task, plan.format);
    const std::string text = plan.format == "spdx" ? sbom::SPDX(g, plan.subject) : sbom::CycloneDX(g);
    if (auto e = writeFile(slash(out, doc), text)) return failed(*e);
    outFiles.push_back(doc);
    if (copied.empty()) {
        os::MkdirAll(slash(out, "licenses"), 0777);
        outFiles.push_back("licenses");  // an empty licenses/ (CACHE-005)
    }
    std::sort(outFiles.begin(), outFiles.end());
    if (auto e = cache_.Store(fp, out, outFiles, "")) return failed(*e);
    print_(report("succeeded", req.name, std::chrono::steady_clock::now() - start));
    return res;
}

}  // namespace jolt::engine
