#include "k8s/k8s.hpp"

#include "k8s/helm.hpp"
#include "k8s/manifests.hpp"
#include "oci/oci.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <map>
#include <set>

namespace jolt::k8s {

using cxx::Command;
using cxx::Context;
using cxx::FieldDecl;
using cxx::FieldValues;
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

namespace {

ValueType str() { return ValueType::Of(ValueType::Kind::string); }
ValueType strs() { return ValueType::ListOf(str()); }
ValueType path() { return ValueType::Of(ValueType::Kind::path); }
ValueType paths() { return ValueType::ListOf(path()); }
ValueType boolean() { return ValueType::Of(ValueType::Kind::boolean); }
ValueType strMap() { return ValueType::MapOf(str()); }

FieldDecl field(std::string name, ValueType type, bool required = false, bool directory = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    d.directory = directory;
    return d;
}

const std::vector<FieldDecl> manifestsFields = {field("files", paths(), true)};
const std::vector<FieldDecl> imagesFields = {field("manifests", paths(), true), field("repositories", strMap()), field("strict", boolean())};
const std::vector<FieldDecl> validateFields = {field("manifests", paths(), true), field("schemas", path(), true, true), field("crds", paths()),
                                               field("strict", boolean()), field("allow_unknown", strs())};
const std::vector<FieldDecl> templateFields = {field("chart", path(), true, true), field("release", str()),        field("namespace", str()),
                                               field("values", paths()),               field("set", strMap()),         field("kube_version", str(), true),
                                               field("api_versions", strs()),          field("include_crds", boolean()), field("hooks", boolean()),
                                               field("args", strs())};
const std::vector<FieldDecl> kustomizeFields = {field("dir", path(), true, true), field("inputs", paths()), field("args", strs())};
const std::vector<FieldDecl> pullFields = {field("chart", str(), true), field("version", str(), true), field("digest", str(), true)};
const std::vector<FieldDecl> noFields;

const Value* get(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    return it == f.end() || it->second.IsNone() ? nullptr : &it->second;
}
std::vector<Value> getList(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    if (!v) return {};
    if (v->kind == Value::Kind::list) return std::vector<Value>(v->items.begin(), v->items.end());
    return {*v};
}
std::string getString(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    return v ? v->Plain() : std::string();
}
bool getBool(const FieldValues& f, const std::string& name, bool otherwise) {
    const Value* v = get(f, name);
    return v ? v->b : otherwise;
}

Value text(std::string s) { return Value::String(std::move(s)); }

struct arg {
    Value v = Value::String("");
    arg& text(std::string s) {
        if (!s.empty()) v.segments.push_back(Segment{Segment::Kind::text, std::move(s)});
        return *this;
    }
    arg& placeholder(std::string name) {
        v.segments.push_back(Segment{Segment::Kind::placeholder, std::move(name)});
        return *this;
    }
    arg& path(const Value& p) {
        v.segments.push_back(Segment{Segment::Kind::path, p.text, p.producer});
        return *this;
    }
};

// The files of a path: a workspace directory's files, or the path itself.
void addTree(Command& c, const Value& dir, const Context& ctx) {
    if (dir.producer.empty() && ctx.files_below) {
        for (const auto& p : ctx.files_below(dir.text)) c.inputs.push_back(Value::Path(p));
    } else {
        c.inputs.push_back(dir);
    }
}

std::vector<std::string> streamOutputs(const std::string& task) {
    return {ManifestsFile(task), ManifestsFile(task) + std::string(SourcesSuffix)};
}

std::string flagName(const std::string& a) { return a.substr(0, a.find('=')); }

bool kubeVersion(const std::string& v) {
    int parts = 0;
    for (std::size_t at = 0; at <= v.size();) {
        std::size_t dot = v.find('.', at);
        std::string p = v.substr(at, dot == std::string::npos ? std::string::npos : dot - at);
        if (p.empty() || !std::all_of(p.begin(), p.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) return false;
        ++parts;
        if (dot == std::string::npos) break;
        at = dot + 1;
    }
    return parts == 2 || parts == 3;
}

}  // namespace

bool IsPrimitive(const std::string& kind) { return RunsNoCommand(kind) || RunsHost(kind); }

bool RunsNoCommand(const std::string& kind) { return kind == "k8s.manifests" || kind == "k8s.images" || kind == "k8s.validate" || kind == "helm.pull"; }

bool RunsHost(const std::string& kind) { return kind == "helm.template" || kind == "kustomize.build"; }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "k8s.manifests") return manifestsFields;
    if (kind == "k8s.images") return imagesFields;
    if (kind == "k8s.validate") return validateFields;
    if (kind == "helm.template") return templateFields;
    if (kind == "kustomize.build") return kustomizeFields;
    if (kind == "helm.pull") return pullFields;
    return noFields;
}

std::string ManifestsFile(const std::string& task) { return task + ".yaml"; }

cxx::FieldValues PullFields(const std::string& chart, const std::string& version, const std::string& digest) {
    return {{"chart", Value::String(chart)}, {"version", Value::String(version)}, {"digest", Value::String(digest)}};
}

std::vector<std::string> PullOutputs(const std::string& chart, const std::string& version) { return {ChartName(chart) + "-" + version + ".tgz", "chart/"}; }

bool HasKustomization(const std::vector<std::string>& entries) {
    for (const char* n : {"kustomization.yaml", "kustomization.yml", "Kustomization"}) {
        if (std::find(entries.begin(), entries.end(), n) != entries.end()) return true;
    }
    return false;
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& f, const Context& ctx) {
    Command c;
    if (kind == "k8s.manifests") {
        for (const auto& p : getList(f, "files")) c.inputs.push_back(p);
        c.outputs = streamOutputs(ctx.task_name);
        return c;
    }
    if (kind == "k8s.images") {
        for (const auto& p : getList(f, "manifests")) c.inputs.push_back(p);
        for (const auto& img : getList(f, ImagesField)) {
            for (const auto& [k, v] : img.entries) {
                if (k == "digest" && v.kind == Value::Kind::path) c.inputs.push_back(v);
            }
        }
        c.outputs = streamOutputs(ctx.task_name);
        return c;
    }
    if (kind == "k8s.validate") {
        for (const auto& p : getList(f, "manifests")) c.inputs.push_back(p);
        if (const Value* s = get(f, "schemas")) addTree(c, *s, ctx);
        for (const auto& p : getList(f, "crds")) c.inputs.push_back(p);
        c.outputs = {ctx.task_name + ".validated"};
        return c;
    }
    if (kind == "helm.pull") {
        c.outputs = PullOutputs(getString(f, "chart"), getString(f, "version"));
        return c;
    }
    if (kind == "helm.template") {
        const Value* chart = get(f, "chart");
        if (!chart) return std::format("the task \"{}\": a helm.template job needs chart", ctx.task_name);
        addTree(c, *chart, ctx);
        const std::vector<Value> values = getList(f, "values");
        for (const auto& v : values) c.inputs.push_back(v);
        const Value* staged = get(f, StagedField);
        if (staged) {
            for (const auto& [at, v] : staged->entries) {
                if (v.kind == Value::Kind::list) {
                    for (const auto& x : v.items) c.inputs.push_back(x);
                } else {
                    c.inputs.push_back(v);
                }
            }
        }
        std::string release = getString(f, "release");
        if (release.empty()) release = ctx.task_name;
        std::string ns = getString(f, "namespace");
        if (ns.empty()) ns = "default";
        c.hosts = {"helm"};
        c.run.push_back(arg().placeholder("host.helm").v);
        c.run.push_back(text("template"));
        c.run.push_back(text(release));
        if (staged && !staged->entries.empty()) c.run.push_back(arg().placeholder("tmp").text(std::string("/") + ChartCopy).v);
        else c.run.push_back(arg().path(*chart).v);
        c.run.push_back(text("--namespace"));
        c.run.push_back(text(ns));
        c.run.push_back(text("--kube-version"));
        c.run.push_back(text(getString(f, "kube_version")));
        for (const auto& v : getList(f, "api_versions")) {
            c.run.push_back(text("--api-versions"));
            c.run.push_back(text(v.Plain()));
        }
        if (getBool(f, "include_crds", true)) c.run.push_back(text("--include-crds"));
        if (!getBool(f, "hooks", true)) c.run.push_back(text("--no-hooks"));
        for (const auto& v : values) {
            c.run.push_back(text("-f"));
            c.run.push_back(arg().path(v).v);
        }
        if (const Value* set = get(f, "set")) {
            std::vector<std::pair<std::string, std::string>> sorted;
            for (const auto& [k, v] : set->entries) sorted.emplace_back(k, v.Plain());
            std::sort(sorted.begin(), sorted.end());
            for (const auto& [k, v] : sorted) {
                c.run.push_back(text("--set-string"));
                c.run.push_back(text(k + "=" + v));
            }
        }
        for (const auto& a : getList(f, "args")) c.run.push_back(a);
        c.outputs = {ManifestsFile(ctx.task_name)};
        return c;
    }
    if (kind == "kustomize.build") {
        const Value* dir = get(f, "dir");
        if (!dir) return std::format("the task \"{}\": a kustomize.build job needs dir", ctx.task_name);
        const std::vector<Value> inputs = getList(f, "inputs");
        if (inputs.empty()) addTree(c, *dir, ctx);
        for (const auto& p : inputs) c.inputs.push_back(p);
        c.hosts = {"kustomize"};
        c.run.push_back(arg().placeholder("host.kustomize").v);
        c.run.push_back(text("build"));
        c.run.push_back(arg().path(*dir).v);
        for (const auto& a : getList(f, "args")) c.run.push_back(a);
        c.outputs = {ManifestsFile(ctx.task_name)};
        return c;
    }
    return std::format("there is no primitive named \"{}\"", kind);
}

std::optional<FieldError> Check(const std::string& kind, const FieldValues& f, const std::string& task,
                                const std::function<std::string(const std::string&)>& names, const Workspace& ws) {
    auto name = [&](const std::string& n) { return names ? names(n) : n; };
    auto err = [&](const std::string& field, std::string message) { return std::optional<FieldError>(FieldError{field, std::move(message)}); };
    auto noManifests = [&](const std::string& rule) {
        return err("manifests", std::format("the task \"{}\" uses rule.{}, but no use line and no dependency provides manifests: use rule.k8s.manifests, "
                                            "rule.helm.template or rule.kustomize.build before it, require a task that publishes a manifests "
                                            "artifact, or set {}",
                                            task, rule, name("manifests")));
    };
    auto existing = [&](const std::string& field, bool dirs) -> std::optional<FieldError> {
        for (const auto& p : getList(f, field)) {
            if (!p.producer.empty()) continue;
            if (!(dirs ? ws.is_dir(p.text) : ws.is_file(p.text))) {
                return err(field, std::format("the task \"{}\": {} lists \"{}\", which doesn't exist", task, name(field), p.text.empty() ? "." : p.text));
            }
        }
        return std::nullopt;
    };
    if (kind == "k8s.manifests") {
        if (getList(f, "files").empty()) return err("files", std::format("the task \"{}\": {} is empty: it lists the YAML files to publish", task, name("files")));
        return existing("files", false);
    }
    if (kind == "k8s.images") {
        if (getList(f, "manifests").empty()) return noManifests("k8s.images");
        const std::vector<Value> images = getList(f, ImagesField);
        if (images.empty()) {
            return err(ImagesField, std::format("the task \"{}\" uses rule.k8s.images, but no direct dependency has an image artifact: require the "
                                                "tasks that build or pull its images (rule.oci.build, rule.oci.pull)",
                                                task));
        }
        std::map<std::string, std::string> owners;  // ref -> task
        for (const auto& img : images) {
            std::string owner;
            std::vector<std::string> refs;
            for (const auto& [k, v] : img.entries) {
                if (k == "task") owner = v.Plain();
                if (k == "refs") {
                    for (const auto& r : v.items) refs.push_back(r.Plain());
                }
            }
            for (const auto& r : refs) {
                auto [it, first] = owners.emplace(r, owner);
                if (!first && it->second != owner) {
                    return err(ImagesField, std::format("the task \"{}\": the direct dependencies \"{}\" and \"{}\" both publish an image under the "
                                                        "reference \"{}\"",
                                                        task, it->second, owner, r));
                }
            }
        }
        if (const Value* repos = get(f, "repositories")) {
            for (const auto& [k, v] : repos->entries) {
                if (!owners.contains(k)) {
                    std::string refs;
                    for (const auto& [r, o] : owners) refs += (refs.empty() ? "" : ", ") + std::format("\"{}\"", r);
                    return err("repositories", std::format("the task \"{}\": {} has the key \"{}\", which is no reference of a dependency's image; "
                                                           "they are {}",
                                                           task, name("repositories"), k, refs));
                }
                auto ref = oci::ParseReference(v.Plain());
                if (!ref || !ref->tag.empty() || !ref->digest.empty()) {
                    return err("repositories", std::format("the task \"{}\": {} gives \"{}\" the repository \"{}\", which isn't "
                                                           "<registry>/<repository>, as registry.example/team/app",
                                                           task, name("repositories"), k, v.Plain()));
                }
            }
        }
        return std::nullopt;
    }
    if (kind == "k8s.validate") {
        if (getList(f, "manifests").empty()) return noManifests("k8s.validate");
        if (const Value* s = get(f, "schemas"); s && s->producer.empty()) {
            if (!ws.is_dir(s->text)) {
                return err("schemas", std::format("the task \"{}\": {} \"{}\" isn't a directory", task, name("schemas"), s->text.empty() ? "." : s->text));
            }
            auto entries = ws.entries(s->text);
            if (std::none_of(entries.begin(), entries.end(), [](const std::string& e) { return e.ends_with("_openapi.json"); })) {
                return err("schemas", std::format("the task \"{}\": {} \"{}\" holds no *_openapi.json document: it is a directory of the OpenAPI v3 "
                                                  "documents of a Kubernetes version, as api/openapi-spec/v3 of the Kubernetes repository",
                                                  task, name("schemas"), s->text.empty() ? "." : s->text));
            }
        }
        if (auto e = existing("crds", false)) return e;
        for (const auto& a : getList(f, "allow_unknown")) {
            if (!IsAllowEntry(a.Plain())) {
                return err("allow_unknown", std::format("the task \"{}\": {} lists \"{}\", which isn't <apiVersion>/<kind> or <apiVersion>/*, as "
                                                        "apps/v1/Deployment or monitoring.coreos.com/v1/*",
                                                        task, name("allow_unknown"), a.Plain()));
            }
        }
        return std::nullopt;
    }
    if (kind == "helm.template") {
        if (const Value* chart = get(f, "chart"); chart && chart->producer.empty()) {
            const std::string shown = chart->text.empty() ? "." : chart->text;
            if (!ws.is_dir(chart->text)) return err("chart", std::format("the task \"{}\": {} \"{}\" isn't a directory", task, name("chart"), shown));
            const std::string file = chart->text.empty() ? std::string("Chart.yaml") : chart->text + "/Chart.yaml";
            if (!ws.is_file(file)) return err("chart", std::format("the task \"{}\": {} \"{}\" holds no Chart.yaml", task, name("chart"), shown));
        }
        if (auto e = existing("values", false)) return e;
        const std::string kv = getString(f, "kube_version");
        if (!kubeVersion(kv)) {
            return err("kube_version", std::format("the task \"{}\": {} \"{}\" isn't a Kubernetes version, <major>.<minor> or <major>.<minor>.<patch>, "
                                                   "as \"1.31\"",
                                                   task, name("kube_version"), kv));
        }
        static const std::map<std::string, std::string> replaced = {
            {"--repo", "charts are pinned in jolt.helm.lock (jolt generate helm.lock) or fetched with rule.helm.pull"},
            {"--dependency-update", "Jolt stages the chart's dependencies from its jolt.helm.lock"},
            {"--output-dir", "the manifests are the task's manifests artifact"},
            {"--post-renderer", "rules of the task's later use lines change the manifests"},
            {"--namespace", "set the param namespace"},
            {"--kube-version", "set the param kube_version"},
            {"--values", "set the param values"},
            {"-f", "set the param values"},
        };
        for (const auto& a : getList(f, "args")) {
            auto it = replaced.find(flagName(a.Plain()));
            if (it == replaced.end()) continue;
            return err("args", std::format("the task \"{}\": {} holds \"{}\", which rule.helm.template doesn't allow: {}", task, name("args"), a.Plain(), it->second));
        }
        return std::nullopt;
    }
    if (kind == "kustomize.build") {
        if (const Value* dir = get(f, "dir"); dir && dir->producer.empty()) {
            const std::string shown = dir->text.empty() ? "." : dir->text;
            if (!ws.is_dir(dir->text)) return err("dir", std::format("the task \"{}\": {} \"{}\" isn't a directory of the workspace", task, name("dir"), shown));
            if (!HasKustomization(ws.entries(dir->text))) {
                return err("dir", std::format("the task \"{}\": {} \"{}\" holds no kustomization.yaml, kustomization.yml or Kustomization", task,
                                              name("dir"), shown));
            }
        }
        if (auto e = existing("inputs", false)) return e;
        for (const auto& a : getList(f, "args")) {
            const std::string flag = flagName(a.Plain());
            if (flag == "--enable-helm" || flag == "--enable-alpha-plugins" || flag == "--enable-exec" || flag == "--output" || flag == "-o") {
                return err("args", std::format("the task \"{}\": {} holds \"{}\", which rule.kustomize.build doesn't allow: the build runs no plugin "
                                               "and no helm, and its standard output is the manifests",
                                               task, name("args"), a.Plain()));
            }
        }
        return std::nullopt;
    }
    if (kind == "helm.pull") {
        for (const char* n : {"chart", "version", "digest"}) {
            if (getString(f, n).empty()) return err(n, std::format("the task \"{}\" uses rule.helm.pull without {}", task, name(n)));
        }
        if (!IsChartLocation(getString(f, "chart"))) {
            return err("chart", std::format("the task \"{}\": {} \"{}\" is neither oci://<registry>/<repository> nor an http or https URL of a chart, "
                                            "<repository URL>/<name>",
                                            task, name("chart"), getString(f, "chart")));
        }
        if (!IsDigest(getString(f, "digest"))) {
            return err("digest", std::format("the task \"{}\": {} \"{}\" isn't sha256: followed by 64 lower-case hexadecimal characters", task,
                                             name("digest"), getString(f, "digest")));
        }
    }
    return std::nullopt;
}

}  // namespace jolt::k8s
