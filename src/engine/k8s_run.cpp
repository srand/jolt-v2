// The k8s.manifests, k8s.images, k8s.validate and helm.pull jobs (K8S-001,
// K8S-004, K8S-005, K8S-006), which Jolt performs itself, without a command
// or a sandbox, as it performs an http job (DOWNLOAD-001 rule 19): no job
// gets network access, and they take no CPUs of the limit.
#include "engine/execute.hpp"
#include "files/paths.hpp"
#include "k8s/helm.hpp"
#include "k8s/k8s.hpp"
#include "k8s/manifests.hpp"

#include <gopp/os.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <map>
#include <random>
#include <set>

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

// ENGINE-006: the job's line, then its output if there is any.
std::string report(const char* state, const std::string& name, std::chrono::steady_clock::duration d, const std::string& output = {}) {
    double s = std::chrono::duration<double>(d).count();
    std::string line = std::format("{} {} ({})\n", state, name, s < 10 ? std::format("{:.1f} s", s) : std::format("{:.0f} s", s));
    if (!output.empty()) line += output.ends_with('\n') ? output : output + "\n";
    return line;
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

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    std::size_t k = 0;
    while (k < s.size() && s[k] == ' ') ++k;
    return s.substr(k);
}

const dsl::Value* field(const dsl::DeclaredJob& job, const std::string& name) {
    auto it = job.fields.find(name);
    return it == job.fields.end() || it->second.IsNone() ? nullptr : &it->second;
}

std::vector<dsl::Value> listField(const dsl::DeclaredJob& job, const std::string& name) {
    const dsl::Value* v = field(job, name);
    if (!v) return {};
    if (v->kind == dsl::Value::Kind::list) return std::vector<dsl::Value>(v->items.begin(), v->items.end());
    return {*v};
}

// Where the CustomResourceDefinitions and objects are, for errors.
std::string shown(const dsl::Value& p) { return p.text; }

}  // namespace

RunResult Executor::runK8s(const RunRequest& req, const std::string& root) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto failNow = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        return res;
    };
    auto fpOf = [&](const std::string& id) -> std::optional<ident::Digest> {
        auto it = req.producers.find(id);
        if (it == req.producers.end()) return std::nullopt;
        return it->second;
    };

    // ---- the fingerprint: its kind, its fields (a path by its workspace
    // path, or by its producer's fingerprint and its path), the content of
    // its workspace inputs and the fingerprints of the jobs whose outputs it
    // reads, and its outputs (K8S-001 rule 5, K8S-004 rule 8, K8S-005 rule
    // 3, K8S-006 rule 7, IDENT-INV-001). The dependency tasks' names aren't
    // part of it.
    ident::JobInfluences inf;
    inf.kind = job.kind;
    std::function<std::optional<std::string>(const dsl::Value&)> describe = [&](const dsl::Value& v) -> std::optional<std::string> {
        switch (v.kind) {
        case dsl::Value::Kind::list: {
            std::string s = "[";
            for (const auto& x : v.items) {
                auto d = describe(x);
                if (!d) return std::nullopt;
                s += *d + ",";
            }
            return s + "]";
        }
        case dsl::Value::Kind::map: {
            std::string s = "{";
            for (const auto& [k, x] : v.entries) {
                if (k == "task") continue;
                auto d = describe(x);
                if (!d) return std::nullopt;
                s += k + "=" + *d + ",";
            }
            return s + "}";
        }
        default:
            break;
        }
        if (!v.producer.empty()) {
            auto fp = fpOf(v.producer);
            if (!fp) return std::nullopt;
            return std::format("@{}:{}", ident::Hex(*fp), v.text);
        }
        return v.String();
    };
    for (const auto& [name, v] : job.fields) {
        if (name == k8s::StagedField || name == k8s::StagedDirsField) continue;
        auto d = describe(v);
        if (!d) return failNow(std::format("the field {} reads the output of a job that has no fingerprint", name));
        ident::Arg arg;
        arg.push_back({ident::ArgPart::Kind::text, name, {}});
        arg.push_back({ident::ArgPart::Kind::text, *d, {}});
        inf.run.push_back(std::move(arg));
    }
    for (const auto& in : job.inputs) {
        if (!in.producer.empty()) {
            auto fp = fpOf(in.producer);
            if (!fp) return failNow(std::format("the input {} isn't another job's output", in.text));
            inf.generated.push_back(ident::GeneratedInput{*fp, in.text});
            continue;
        }
        auto id = ident::IdentifyFile(root, in.text, &index_);
        if (auto* err = std::get_if<std::string>(&id)) return failNow(std::format("the input {}", *err));
        inf.inputs.push_back(std::get<ident::FileId>(id));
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

    // ---- the job, outside any sandbox and without a command or CPUs,
    // below its own stage.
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

    // A file: of the workspace, or of a job's output, read through a copy
    // in tmp. absent is set when a job's output doesn't hold it.
    auto readInput = [&](const dsl::Value& v, bool* absent = nullptr) -> std::variant<std::string, std::string> {
        using R = std::variant<std::string, std::string>;
        if (v.producer.empty()) {
            auto text = readFile(slash(root, v.text));
            if (!text) return R(std::in_place_index<1>, std::format("{} can't be read", v.text));
            return R(std::in_place_index<0>, std::move(*text));
        }
        auto f = fpOf(v.producer);
        const std::string at = slash(tmp, std::to_string(tmpCount++));
        if (!f) return R(std::in_place_index<1>, std::format("{} isn't another job's output", v.text));
        if (auto e = cache_.ExtractFile(ident::Hex(*f), v.text, at)) {
            if (absent) *absent = true;
            return R(std::in_place_index<1>, *e);
        }
        auto bytes = readFile(at);
        os::Remove(at);
        if (!bytes) return R(std::in_place_index<1>, std::format("{} can't be read", v.text));
        return R(std::in_place_index<0>, std::move(*bytes));
    };
    // The objects of a manifests file, each named after the file it came
    // from: a stream that a k8s.manifests or k8s.images job published has
    // beside it where each of its documents came from (K8S-006 rule 5).
    auto readManifests = [&](const dsl::Value& v, std::vector<k8s::Object>& into) -> std::optional<std::string> {
        auto text = readInput(v);
        if (auto* e = std::get_if<1>(&text)) return *e;
        auto objects = k8s::ReadObjects(std::get<0>(text), shown(v));
        if (auto* e = std::get_if<std::string>(&objects)) return *e;
        auto& objs = std::get<std::vector<k8s::Object>>(objects);
        if (!v.producer.empty()) {
            dsl::Value side = v;
            side.text = v.text + std::string(k8s::SourcesSuffix);
            bool absent = false;
            auto sources = readInput(side, &absent);
            if (auto* t = std::get_if<0>(&sources)) {
                auto lines = k8s::ReadSources(*t);
                if (lines.size() == objs.size()) {
                    for (std::size_t k = 0; k < objs.size(); ++k) {
                        objs[k].source = lines[k].first;
                        objs[k].position = lines[k].second;
                    }
                }
            }
        }
        for (auto& o : objs) into.push_back(std::move(o));
        return std::nullopt;
    };
    std::vector<std::string> outFiles;
    auto publishStream = [&](const std::vector<k8s::Object>& objects) -> std::optional<std::string> {
        const std::string file = k8s::ManifestsFile(req.task);
        const std::string name = std::find(job.outputs.begin(), job.outputs.end(), file) != job.outputs.end() ? file : job.outputs.front();
        if (auto e = writeFile(slash(out, name), k8s::WriteStream(objects))) return e;
        if (auto e = writeFile(slash(out, name + std::string(k8s::SourcesSuffix)), k8s::WriteSources(objects))) return e;
        outFiles.push_back(name);
        outFiles.push_back(name + std::string(k8s::SourcesSuffix));
        return std::nullopt;
    };
    std::string shownOutput;

    if (job.kind == "k8s.manifests") {
        // ---- K8S-001 rules 3 and 4
        std::vector<k8s::Object> objects;
        for (const auto& f : listField(job, "files")) {
            if (auto e = readManifests(f, objects)) return failed(*e);
        }
        if (auto e = publishStream(objects)) return failed(*e);
    } else if (job.kind == "k8s.images") {
        // ---- K8S-004
        std::vector<k8s::Object> objects;
        for (const auto& f : listField(job, "manifests")) {
            if (auto e = readManifests(f, objects)) return failed(*e);
        }
        std::vector<k8s::Image> images;
        for (const auto& img : listField(job, k8s::ImagesField)) {
            k8s::Image i;
            for (const auto& [k, v] : img.entries) {
                if (k == "task") i.task = v.Plain();
                else if (k == "refs") {
                    for (const auto& r : v.items) i.refs.push_back(r.Plain());
                } else if (k == "pulled") i.pulled = v.b;
                else if (k == "image") i.image = v.Plain();
                else if (k == "digest") {
                    auto text = readInput(v);
                    if (auto* e = std::get_if<1>(&text)) return failed(std::format("the digest of the image of \"{}\": {}", i.task, *e));
                    i.digest = trim(std::get<0>(text));
                }
            }
            images.push_back(std::move(i));
        }
        std::map<std::string, std::string> repositories;
        if (const dsl::Value* r = field(job, "repositories")) {
            for (const auto& [k, v] : r->entries) repositories[k] = v.Plain();
        }
        auto pinned = k8s::PinImages(objects, images, repositories);
        if (auto* e = std::get_if<std::string>(&pinned)) return failed(*e);
        const k8s::Pinned& p = std::get<k8s::Pinned>(pinned);
        const dsl::Value* strictField = field(job, "strict");
        const bool strict = strictField && strictField->b;
        std::string lines;
        for (const auto& u : p.unpinned) {
            lines += std::format("{}: the image \"{}\" of {} at {} matches no image of a direct dependency and holds no digest\n", strict ? "error" : "warning",
                                 u.ref, u.object, u.path);
        }
        if (strict && !p.unpinned.empty()) {
            res.error = std::format("{}: {}", req.name, trim(lines));
            print_(report("failed", req.name, std::chrono::steady_clock::now() - start));
            return res;
        }
        shownOutput = lines;
        if (auto e = publishStream(p.objects)) return failed(*e);
    } else if (job.kind == "k8s.validate") {
        // ---- K8S-006
        std::vector<k8s::Object> objects;
        for (const auto& f : listField(job, "manifests")) {
            if (auto e = readManifests(f, objects)) return failed(*e);
        }
        k8s::Schemas schemas;
        // The OpenAPI documents below schemas: of the workspace, or of a
        // job's output, copied into tmp.
        const dsl::Value* s = field(job, "schemas");
        if (!s) return failed("it has no schemas");
        std::string dir = slash(root, s->text);
        if (!s->producer.empty()) {
            dir = slash(tmp, "schemas");
            // A directory of a job's output, or its whole output: the
            // root of a laid-out artifact, as rule.tree's tree.dir is
            // (DSL-037), is the empty path.
            std::string path = s->text;
            while (path.ends_with('/')) path.pop_back();
            auto f = fpOf(s->producer);
            if (!f) return failed(std::format("{} isn't another job's output", s->text));
            os::MkdirAll(dir, 0777);
            auto e = path.empty() ? cache_.Extract(ident::Hex(*f), dir) : cache_.ExtractFile(ident::Hex(*f), path + "/", dir);
            if (e) return failed(std::format("schemas {}: {}", s->text, *e));
        }
        auto [entries, derr] = os::ReadDir(dir);
        if (derr) return failed(std::format("schemas {} can't be read: {}", s->text, derr.Error().str()));
        std::vector<std::string> names;
        for (const auto& e : entries) {
            std::string n = e->Name().str();
            if (n.ends_with("_openapi.json") && !e->IsDir()) names.push_back(n);
        }
        std::sort(names.begin(), names.end());
        if (names.empty()) return failed(std::format("schemas {} holds no *_openapi.json document", s->text));
        for (const auto& n : names) {
            auto text = readFile(slash(dir, n));
            if (!text) return failed(std::format("{}/{} can't be read", s->text, n));
            if (auto e = schemas.AddOpenApi(*text)) return failed(std::format("{}/{}: {}", s->text, n, *e));
        }
        for (const auto& c : listField(job, "crds")) {
            std::vector<k8s::Object> crds;
            if (auto e = readManifests(c, crds)) return failed(*e);
            for (const auto& o : crds) {
                if (!k8s::Schemas::IsCrd(o)) {
                    return failed(std::format("{}: document {} ({}) isn't a CustomResourceDefinition", o.source, o.position, o.Label()));
                }
                if (auto e = schemas.AddCrd(o.root.get())) return failed(std::format("{}: document {} ({}): {}", o.source, o.position, o.Label(), *e));
            }
        }
        for (const auto& o : objects) {
            if (!k8s::Schemas::IsCrd(o)) continue;
            if (auto e = schemas.AddCrd(o.root.get())) return failed(std::format("{}: document {} ({}): {}", o.source, o.position, o.Label(), *e));
        }
        const dsl::Value* strictField = field(job, "strict");
        const bool strict = !strictField || strictField->b;
        std::vector<std::string> allow;
        for (const auto& a : listField(job, "allow_unknown")) allow.push_back(a.Plain());
        auto errors = k8s::Validate(objects, schemas, strict, allow);
        if (!errors.empty()) {
            std::string all;
            for (const auto& e : errors) all += (all.empty() ? "" : "\n") + e;
            return failed(std::format("{} error{} in the manifests:\n{}", errors.size(), errors.size() == 1 ? "" : "s", all));
        }
        const std::string file = job.outputs.front();
        if (auto e = writeFile(slash(out, file), "")) return failed(*e);
        outFiles.push_back(file);
    } else if (job.kind == "helm.pull") {
        // ---- K8S-005 rules 2 and 3
        const dsl::Value* chart = field(job, "chart");
        const dsl::Value* version = field(job, "version");
        const dsl::Value* digest = field(job, "digest");
        if (!chart || !version || !digest || job.outputs.size() != 2) return failed("it needs chart, version and digest");
        k8s::LockEntry entry{chart->Plain(), version->Plain(), digest->Plain()};
        const std::string archive = slash(out, job.outputs[0]);
        std::optional<std::string> e;
        {
            TransferScope transfer(transfers_, req.name, false);  // ENGINE-006 rule 26
            download::Options o = http_;
            o.progress = transfer.Progress();
            o.credentials = credentials();  // K8S-005 rule 7
            e = k8s::PullChart(entry, archive, tmp, o);
            if (e && o.credentials) e = o.credentials->Redact(*e);
        }
        if (e) return failed(*e);
        std::string dir = job.outputs[1];
        if (dir.ends_with("/")) dir.pop_back();
        if (auto ue = k8s::UnpackChart(archive, slash(out, dir))) return failed(std::format("{}: {}", job.outputs[0], *ue));
        outFiles.push_back(job.outputs[0]);
        // The chart's files, and its empty directories (CACHE-005).
        std::vector<std::string> below;
        if (auto werr = filepath::WalkDir(slash(out, dir), [&](std::string_view p, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
                if (err) return err;
                if (p == slash(out, dir)) return nullptr;
                if (d->Type().IsRegular()) below.push_back(std::string(p).substr(out.size() + 1));
                return nullptr;
            })) {
            return failed(std::format("{}: {}", dir, werr.Error().str()));
        }
        if (below.empty()) return failed(std::format("{} holds no files", job.outputs[0]));
        outFiles.insert(outFiles.end(), below.begin(), below.end());
    } else {
        return failed(std::format("there is no primitive named \"{}\"", job.kind));
    }
    std::sort(outFiles.begin(), outFiles.end());
    if (auto e = cache_.Store(fp, out, outFiles, shownOutput)) return failed(*e);
    print_(report("succeeded", req.name, std::chrono::steady_clock::now() - start, shownOutput));
    return res;
}

}  // namespace jolt::engine
