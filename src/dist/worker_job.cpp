#include "dist/worker_job.hpp"

#include "golang/primitives.hpp"
#include "ident/rust.hpp"
#include "rust/primitives.hpp"

#include <format>
#include <functional>
#include <map>
#include <set>

namespace jolt::dist {

namespace {

constexpr std::string_view systemPrefix = "system:";
constexpr std::string_view syslibPrefix = "syslib.";

// The pseudo-arguments after a job's arguments in its influences
// (engine::Executor): where each step starts, and files written before it
// runs.
bool stepMarker(const ident::Arg& a) {
    return a.size() == 1 && a[0].kind == ident::ArgPart::Kind::text && a[0].text.starts_with(engine::StepMarker);
}
// A check job's function, language and arguments (CXX-019 rule 14): the
// job's fields carry them, and the executor adds the pseudo-argument from
// those again.
bool checkMarker(const ident::Arg& a) {
    return !a.empty() && a[0].kind == ident::ArgPart::Kind::text && a[0].text.starts_with(engine::CheckMarker);
}
bool fileMarker(const ident::Arg& a, std::string& name, std::size_t& lines) {
    const std::string& marker = engine::FileMarker;
    if (a.size() != 1 || a[0].kind != ident::ArgPart::Kind::text || !a[0].text.starts_with(marker)) return false;
    std::string rest = a[0].text.substr(marker.size());
    auto space = rest.rfind(' ');
    if (space == std::string::npos) return false;
    name = rest.substr(0, space);
    try {
        lines = static_cast<std::size_t>(std::stoull(rest.substr(space + 1)));
    } catch (...) {
        return false;
    }
    return true;
}
// Whether a job of the kind may declare a depfile and its candidates
// (IDENT-002): a plain job, and a go.build, go.test or go.list job or a
// rust.build, rust.test or rust.list job, which the executor
// fingerprints the same way (GO-001, GO-002, RUST-002).
bool depfileKind(const std::string& kind) { return kind == "job" || golang::RunsGo(kind) || rust::RunsCargo(kind); }

// A plain job's depfile (IDENT-002).
bool depfileMarker(const ident::Arg& a, std::string& depfile) {
    if (a.size() != 1 || a[0].kind != ident::ArgPart::Kind::text || !a[0].text.starts_with(engine::DepfileMarker)) return false;
    depfile = a[0].text.substr(engine::DepfileMarker.size());
    return true;
}

}  // namespace

CxxRoles CxxToolchainRoles(const Description& d, const std::vector<ident::Digest>& cxx, const std::optional<ident::Digest>& rust,
                           bool config_listed) {
    CxxRoles r;
    if (cxx.empty()) return r;
    if (!config_listed) {
        r.host = 0;
        return r;
    }
    // The rust job's target, as its command names it.
    std::string target;
    for (const auto& a : d.influences.run) {
        std::string text;
        bool plain = true;
        for (const auto& p : a) {
            plain = plain && p.kind == ident::ArgPart::Kind::text;
            text += p.text;
        }
        if (plain && text.starts_with("--target=")) target = text.substr(9);
    }
    if (rust && !target.empty()) {
        using Role = std::optional<std::size_t>;
        std::vector<std::pair<Role, Role>> candidates;
        if (cxx.size() >= 2) candidates = {{0, 1}, {1, 0}};
        else candidates = {{0, std::nullopt}, {0, 0}, {std::nullopt, 0}};
        for (const auto& [config, host] : candidates) {
            auto id = [&](const Role& k) { return k ? std::optional<ident::Digest>(cxx[*k]) : std::nullopt; };
            if (ident::RustJobIdentity(*rust, target, id(config), id(host)) == d.influences.toolchain) return CxxRoles{config, host};
        }
    }
    r.config = 0;
    if (cxx.size() >= 2) r.host = 1;
    return r;
}

std::variant<std::unique_ptr<WorkerJob>, std::string> PrepareJob(const Description& d, const std::string& toolchain_kind) {
    auto w = std::make_unique<WorkerJob>();
    const ident::JobInfluences& inf = d.influences;
    engine::RunRequest& req = w->req;
    dsl::DeclaredJob& job = w->job;
    // Checked for sandbox violations exactly when its build audits
    // (SANDBOX-011 rule 6): the worker has no say.
    req.audit = d.audit;

    // Producers: by the client's job id where the description maps it to
    // the producer's fingerprint (JobDescription.producers), as the
    // client's influences name them (IDENT-002, CMAKE-002); otherwise by
    // the hex of their fingerprints.
    std::map<std::string, std::vector<std::string>> ids;  // by the hex of their fingerprints
    for (const auto& [id, fp] : d.producers) {
        req.producers.emplace(id, fp);
        ids[ident::Hex(fp)].push_back(id);
    }
    for (const auto& [hex, named] : ids) {
        if (named.size() == 1) w->names.emplace(hex, named.front());
    }
    auto producer = [&](const ident::Digest& fp) { return w->Producer(fp); };
    for (const auto& g : inf.generated) producer(g.producer);
    for (const auto& a : inf.run) {
        for (const auto& p : a) {
            if (p.kind == ident::ArgPart::Kind::generated) producer(p.producer);
        }
    }
    for (const auto& t : inf.tools) {
        for (const auto& g : t.generated) producer(g.producer);
    }
    for (const auto& dep : d.execution.dependencies) producer(dep.producer);
    // The image it runs in (SANDBOX-008): its artifact, staged as a
    // dependency, and the digest the description gives.
    if (d.root) {
        engine::RootImage root;
        root.archive = dsl::Value::Generated(producer(d.root->producer), "");
        root.known_digest = d.root_digest;
        // The image of the job's platform, when the archive is an index
        // (DOCKER-006); the digest is that image's.
        root.platform = d.os + "/" + d.arch;
        req.root = std::move(root);
        // Its C/C++ toolchain: the drivers the client found in the image,
        // or none (JobDescription.root_toolchain).
        req.root_toolchain = d.root_toolchain;
        req.root_toolchain_given = true;
    }

    // The configuration: its execution platform, its target, the
    // toolchain's kind and the attributes the job read (DSL-005).
    w->config.name = d.configuration;
    w->config.exec_os = d.os;
    w->config.exec_arch = d.arch;
    for (const auto& [name, v] : inf.config_reads) w->config.attrs[name] = v;
    w->config.attrs["os"] = dsl::Value::String(inf.target_os);
    w->config.attrs["arch"] = dsl::Value::String(inf.target_arch);
    // In an image, the kind the job read, if it did (SANDBOX-008): its
    // toolchain is found inside the image, not among the worker's.
    if (!d.root || !w->config.attrs.contains("toolchain")) {
        w->config.attrs["toolchain"] = dsl::Value::String(toolchain_kind.empty() ? std::string("gcc") : toolchain_kind);
    }

    job.id = "worker#1";
    job.kind = inf.kind;
    job.file = d.task_instance;
    job.outputs = inf.outputs;
    job.caps = inf.caps;  // SANDBOX-004
    ApplyExecution(d.execution, job, req);

    // Values of the execution name producers by fingerprint: by job id
    // where the description maps one to it.
    std::function<void(dsl::Value&)> rename = [&](dsl::Value& v) {
        auto byId = [&](std::string& p) {
            if (auto it = w->names.find(p); it != w->names.end()) p = it->second;
        };
        if (!v.producer.empty()) byId(v.producer);
        if (!v.segments.empty()) {
            for (auto& s : v.segments.Mut()) {
                if (!s.producer.empty()) byId(s.producer);
            }
        }
        for (auto& i : v.items.Mut()) rename(i);
        for (auto& [_, e] : v.entries.Mut()) rename(e);
    };
    auto renameEnv = [&](std::vector<engine::ExportedEnv>& env) {
        for (auto& x : env) {
            for (auto& v : x.values) rename(v);
            for (auto& v : x.root_files) rename(v);
        }
    };
    for (auto& [_, tf] : req.tools) {
        if (tf.program) rename(*tf.program);
        for (auto& [__, v] : tf.programs) rename(v);
        for (auto& v : tf.files) rename(v);
    }
    renameEnv(req.exported_env);
    if (req.task_toolchain) {
        rename(req.task_toolchain->cc);
        rename(req.task_toolchain->cxx);
        rename(req.task_toolchain->ar);
        if (req.task_toolchain->sysroot) rename(*req.task_toolchain->sysroot);
        if (req.task_toolchain->clang_tidy) rename(*req.task_toolchain->clang_tidy);  // CXX-010
        for (auto* v : {&req.task_toolchain->objcopy, &req.task_toolchain->dsymutil, &req.task_toolchain->strip}) {
            if (*v) rename(**v);  // CXX-015
        }
        // An msvc toolchain's link and directories (DSL-016 rule 12).
        if (req.task_toolchain->link) rename(*req.task_toolchain->link);
        if (req.task_toolchain->rc) rename(*req.task_toolchain->rc);  // CXX-017
        for (auto& v : req.task_toolchain->incpaths) rename(v);
        for (auto& v : req.task_toolchain->libpaths) rename(v);
        for (auto& v : req.task_toolchain->runtime_libpaths) rename(v);  // DSL-034
        renameEnv(req.task_toolchain->env);
    }
    // The toolchains of the executables it starts (DSL-034).
    {
        std::map<std::string, engine::RunToolchain> renamed;
        for (auto& [exe, rt] : req.run_toolchains) {
            rename(rt.cxx);
            if (rt.sysroot) rename(*rt.sysroot);
            for (auto& v : rt.runtime_libpaths) rename(v);
            std::string id = exe;
            if (auto it = w->names.find(id); it != w->names.end()) id = it->second;
            renamed.insert_or_assign(std::move(id), std::move(rt));
        }
        req.run_toolchains = std::move(renamed);
    }
    for (auto& [_, v] : job.fields) rename(v);

    // Every producer a value of the execution names must be one the worker
    // knows.
    std::optional<std::string> unknown;
    std::function<void(const dsl::Value&)> check = [&](const dsl::Value& v) {
        if (!v.producer.empty() && !req.producers.contains(v.producer)) unknown = v.producer;
        for (const auto& s : v.segments) {
            if (!s.producer.empty() && !req.producers.contains(s.producer)) unknown = s.producer;
        }
        for (const auto& i : v.items) check(i);
        for (const auto& [_, e] : v.entries) check(e);
    };
    for (const auto& [_, tf] : req.tools) {
        if (tf.program) check(*tf.program);
        for (const auto& [__, v] : tf.programs) check(v);
        for (const auto& v : tf.files) check(v);
    }
    auto checkEnv = [&](const std::vector<engine::ExportedEnv>& env) {
        for (const auto& x : env) {
            for (const auto& v : x.values) check(v);
            for (const auto& v : x.root_files) check(v);
        }
    };
    checkEnv(req.exported_env);
    if (req.task_toolchain) {
        check(req.task_toolchain->cc);
        check(req.task_toolchain->cxx);
        check(req.task_toolchain->ar);
        if (req.task_toolchain->sysroot) check(*req.task_toolchain->sysroot);
        if (req.task_toolchain->clang_tidy) check(*req.task_toolchain->clang_tidy);
        for (const auto* v : {&req.task_toolchain->objcopy, &req.task_toolchain->dsymutil, &req.task_toolchain->strip}) {
            if (*v) check(**v);  // CXX-015
        }
        if (req.task_toolchain->link) check(*req.task_toolchain->link);
        if (req.task_toolchain->rc) check(*req.task_toolchain->rc);  // CXX-017
        for (const auto& v : req.task_toolchain->incpaths) check(v);
        for (const auto& v : req.task_toolchain->libpaths) check(v);
        for (const auto& v : req.task_toolchain->runtime_libpaths) check(v);
        checkEnv(req.task_toolchain->env);
    }
    for (const auto& [exe, rt] : req.run_toolchains) {  // DSL-034
        if (!req.producers.contains(exe)) unknown = exe;
        check(rt.cxx);
        if (rt.sysroot) check(*rt.sysroot);
        for (const auto& v : rt.runtime_libpaths) check(v);
    }
    for (const auto& [_, v] : job.fields) check(v);
    if (unknown) {
        return std::format("{}: the description names the producing job \"{}\", which the worker can't map to a fingerprint", d.name, *unknown);
    }

    // Inputs: for a compile, its source and then its candidate headers
    // (IDENT-002); otherwise its workspace files and generated files,
    // without those of the exported environment, which the executor adds.
    std::multiset<std::pair<std::string, std::string>> exported;
    for (const auto& x : req.exported_env) {
        for (const auto& f : x.root_files) exported.insert({f.producer, f.text});
    }
    auto addGenerated = [&](const ident::GeneratedInput& g) {
        std::string id = producer(g.producer);
        if (auto it = exported.find({id, g.path}); it != exported.end()) {
            exported.erase(it);
            return;
        }
        job.inputs.push_back(dsl::Value::Generated(id, g.path));
    };
    if (inf.kind == "cxx.compile" || inf.kind == "cxx.tidy" || inf.kind == "cxx.pch") {  // CXX-010, CXX-016: read as a compile
        // Its source field names it: an assembly source's inputs and
        // generated inputs also hold its candidates, by content (IDENT-002
        // rule 15).
        auto source = job.fields.find("source");
        if (source != job.fields.end() && source->second.kind == dsl::Value::Kind::path) job.inputs.push_back(source->second);
        else if (!inf.inputs.empty()) job.inputs.push_back(dsl::Value::Path(inf.inputs.front().path));
        else if (!inf.generated.empty()) job.inputs.push_back(dsl::Value::Generated(producer(inf.generated.front().producer), inf.generated.front().path));
        for (const auto& key : inf.candidate_headers) {
            auto colon = key.find(':');
            if (colon != std::string::npos && d.producers.contains(key.substr(0, colon))) {
                job.inputs.push_back(dsl::Value::Generated(key.substr(0, colon), key.substr(colon + 1)));
            } else if (colon != std::string::npos) {
                return std::format("{}: the candidate header \"{}\" names a producing job the worker can't map to a fingerprint", d.name, key);
            } else {
                job.inputs.push_back(dsl::Value::Path(key));
            }
        }
    } else {
        // A cmake.edge job's files of the configure job's artifact are
        // inputs "<job id>:<path>" (CMAKE-002).
        for (const auto& f : inf.inputs) {
            auto colon = f.path.find(':');
            if (colon != std::string::npos && d.producers.contains(f.path.substr(0, colon))) {
                job.inputs.push_back(dsl::Value::Generated(f.path.substr(0, colon), f.path.substr(colon + 1)));
            } else {
                job.inputs.push_back(dsl::Value::Path(f.path));
            }
        }
        for (const auto& g : inf.generated) addGenerated(g);
    }

    // A plain job's candidates, which its depfile names (IDENT-002); a go
    // or rust job's too.
    std::vector<dsl::Value> candidates;
    if (depfileKind(inf.kind)) {
        for (const auto& key : inf.candidate_headers) {
            auto colon = key.find(':');
            if (colon != std::string::npos && d.producers.contains(key.substr(0, colon))) {
                candidates.push_back(dsl::Value::Generated(key.substr(0, colon), key.substr(colon + 1)));
            } else if (colon != std::string::npos) {
                return std::format("{}: the candidate \"{}\" names a producing job the worker can't map to a fingerprint", d.name, key);
            } else {
                candidates.push_back(dsl::Value::Path(key));
            }
        }
    }

    // Arguments, then the steps' and files' pseudo-arguments.
    std::size_t k = 0;
    auto toValue = [&](const ident::Arg& a) {
        dsl::Value v = dsl::Value::String("");
        v.segments.clear();
        for (const auto& p : a) {
            switch (p.kind) {
            case ident::ArgPart::Kind::text: v.segments.emplace_back(dsl::Segment::Kind::text, p.text); break;
            case ident::ArgPart::Kind::placeholder: v.segments.emplace_back(dsl::Segment::Kind::placeholder, p.text); break;
            case ident::ArgPart::Kind::path: v.segments.emplace_back(dsl::Segment::Kind::path, p.text); break;
            case ident::ArgPart::Kind::generated: v.segments.emplace_back(dsl::Segment::Kind::path, p.text, producer(p.producer)); break;
            }
        }
        return v;
    };
    for (; k < inf.run.size(); ++k) {
        std::string name;
        std::size_t lines = 0;
        if (checkMarker(inf.run[k]) || stepMarker(inf.run[k]) || fileMarker(inf.run[k], name, lines) || depfileMarker(inf.run[k], name)) break;
        job.run.push_back(toValue(inf.run[k]));
    }
    for (; k < inf.run.size(); ++k) {
        std::string name;
        std::size_t lines = 0;
        if (stepMarker(inf.run[k]) || checkMarker(inf.run[k])) continue;
        if (depfileKind(inf.kind) && depfileMarker(inf.run[k], job.depfile)) {
            job.candidates = std::move(candidates);
            continue;
        }
        if (!fileMarker(inf.run[k], name, lines)) return std::format("{}: the description's command has an argument after its steps", d.name);
        std::vector<dsl::Value> text;
        for (std::size_t l = 0; l < lines && k + 1 < inf.run.size(); ++l) text.push_back(toValue(inf.run[++k]));
        job.files.emplace_back(name, std::move(text));
    }

    // Programs at fixed paths; host programs and system libraries come
    // from the execution (DSL-015, CMAKE-001, DSL-018).
    for (const auto& [name, _] : inf.hosts) {
        if (name.starts_with(systemPrefix)) job.system_programs.push_back(name.substr(systemPrefix.size()));
    }
    for (const auto& [name, _] : inf.store_hosts) {
        if (name.starts_with(systemPrefix)) job.system_programs.push_back(name.substr(systemPrefix.size()));
    }
    (void)syslibPrefix;

    req.job = &job;
    req.config = &w->config;
    req.name = d.name;
    req.task = inf.task;
    req.params = inf.params;
    req.config_reads = inf.config_reads;
    std::map<std::string, std::string> values;
    for (const auto& [name, value] : inf.env) {
        if (name.starts_with("export ")) continue;  // the exported environment's (DSL-016)
        req.env.push_back(name);
        values[name] = value;
    }
    req.env_values = std::move(values);
    req.salt = inf.salt;
    req.taint = inf.taint;
    return w;
}

std::string WorkerJob::Producer(const ident::Digest& fp) {
    std::string hex = ident::Hex(fp);
    if (auto it = names.find(hex); it != names.end()) return it->second;
    req.producers.emplace(hex, fp);
    return hex;
}

void StageDependency(WorkerJob& w, const DependencyArtifact& dep, const std::vector<std::string>& files) {
    std::string id = w.Producer(dep.producer);
    // At deps/<fingerprint>, where the executor stages a producer's files
    // unless they are staged by name (the client's convention, src/engine/session.cpp).
    if (dep.staged_at == ident::Hex(dep.producer)) return;
    for (const auto& f : files) {
        w.req.staged[engine::StagedKey(id, f)] = dep.staged_at + "/" + f;
        // And its directories, as "gen/" of an output directory or an
        // incpath (CXX-001).
        for (auto slash = f.find('/'); slash != std::string::npos; slash = f.find('/', slash + 1)) {
            std::string dir = f.substr(0, slash + 1);
            w.req.staged[engine::StagedKey(id, dir)] = dep.staged_at + "/" + dir;
        }
    }
}

}  // namespace jolt::dist
