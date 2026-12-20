#include "golang/primitives.hpp"
#include "files/paths.hpp"
#include "golang/modules.hpp"

#include "cxx/googletest.hpp"

#include <gopp/encoding/json.hpp>
#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <set>

namespace jolt::golang {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
using cxx::Command;
using cxx::Context;
using cxx::FieldDecl;
using cxx::FieldValues;
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

namespace {

ValueType str() { return ValueType::Of(ValueType::Kind::string); }
ValueType boolean() { return ValueType::Of(ValueType::Kind::boolean); }
ValueType integer() { return ValueType::Of(ValueType::Kind::integer); }
ValueType path() { return ValueType::Of(ValueType::Kind::path); }
ValueType strings() { return ValueType::ListOf(str()); }
ValueType paths() { return ValueType::ListOf(path()); }

FieldDecl field(std::string name, ValueType type, bool required = false, bool directory = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    d.directory = directory;
    return d;
}

// The fields of go.build, go.test and go.list: the module, its module
// cache (GO-003), generated sources (PROTO-002), and cgo's: the headers,
// incpaths and defines of the dependencies' headers artifacts, and their
// archives, shared libraries and libs (GO-001 rule 4).
std::vector<FieldDecl> common() {
    return {field("module", path(), true, true), field("modules", path(), true), field("tags", strings()),   field("sources", paths()),
            field("cgo", boolean()),             field("headers", paths()),      field("incpaths", paths()), field("defines", strings()),
            field("archives", paths()),          field("shared_libs", paths()),  field("libs", strings())};
}

const std::vector<FieldDecl> buildFields = [] {
    auto f = common();
    f.push_back(field("package", str()));
    f.push_back(field("name", str()));
    f.push_back(field("ldflags", strings()));
    f.push_back(field("race", boolean()));  // GO-001 rule 7
    return f;
}();

const std::vector<FieldDecl> testFields = [] {
    auto f = common();
    for (const char* s : {"packages", "run", "timeout", "package"}) f.push_back(field(s, str()));
    f.push_back(field("count", integer()));
    f.push_back(field("short", boolean()));
    // false: go test -vet=off (GO-002 rule 3).
    f.push_back(field("vet", boolean()));
    f.push_back(field("race", boolean()));
    // go.coverage (COVERAGE-001 rule 5).
    f.push_back(field("coverage", boolean()));
    return f;
}();

const std::vector<FieldDecl> reportFields = {field("reports", paths(), true)};
const std::vector<FieldDecl> noFields;

const Value* get(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    return it == f.end() ? nullptr : &it->second;
}
std::string getString(const FieldValues& f, const std::string& name, std::string fallback = {}) {
    const Value* v = get(f, name);
    return v ? v->Plain() : fallback;
}
bool getBool(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    return v && v->b;
}
std::vector<Value> getList(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    if (!v) return {};
    return v->items;
}
// A path field: a list of one path, or a path.
std::optional<Value> getPath(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    if (!v) return std::nullopt;
    if (v->kind == Value::Kind::list) return v->items.size() == 1 ? std::optional(v->items.front()) : std::nullopt;
    return *v;
}

Value text(std::string s) { return Value::String(std::move(s)); }
Value withPath(std::string prefix, const Value& p) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::path, p.text, p.producer});
    return v;
}
Value withPlaceholder(std::string prefix, std::string name, std::string suffix = {}) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::placeholder, std::move(name)});
    if (!suffix.empty()) v.segments.push_back(Segment{Segment::Kind::text, std::move(suffix)});
    return v;
}

// A word of go's flag lists, as go's quoted fields read it.
std::string quoted(const std::string& s) {
    if (!s.empty() && s.find_first_of(" \t'\"") == std::string::npos) return s;
    if (s.find('\'') == std::string::npos) return "'" + s + "'";
    return "\"" + s + "\"";
}

// GOOS and GOARCH of the configuration's os and arch (GO-001 rule 2).
std::variant<std::pair<std::string, std::string>, std::string> platform(const Context& ctx) {
    using R = std::variant<std::pair<std::string, std::string>, std::string>;
    std::string goos = ctx.target_os == "macos" ? "darwin" : ctx.target_os;
    if (goos != "linux" && goos != "darwin" && goos != "windows") {
        return R(std::in_place_index<1>, std::format("the Go rules build for the os linux, macos or windows, not \"{}\" of the configuration \"{}\"",
                                                     ctx.target_os, ctx.config_name));
    }
    if (ctx.target_arch != "amd64" && ctx.target_arch != "arm64") {
        return R(std::in_place_index<1>, std::format("the Go rules build for the arch amd64 or arm64, not \"{}\" of the configuration \"{}\"",
                                                     ctx.target_arch, ctx.config_name));
    }
    return std::pair{goos, ctx.target_arch};
}

// The workspace path of a module directory: "" for the root.
std::string moduleDir(const Value& v) {
    std::string m = v.text == "." ? std::string() : v.text;
    while (m.ends_with("/")) m.pop_back();
    return m;
}

std::string joined(const std::string& dir, const std::string& file) { return dir.empty() ? file : dir + "/" + file; }

}  // namespace

bool IsPrimitive(const std::string& kind) { return kind == "go.modules" || kind == "go.report" || RunsGo(kind); }

bool RunsGo(const std::string& kind) {
    return kind == "go.build" || kind == "go.test" || kind == "go.list" || kind == "go.stdcache" || kind == "go.depcache";
}

namespace {

// The first text of an argument of a command, "" for none.
std::string firstText(const Value& a) { return a.segments.empty() ? std::string() : a.segments.front().text; }

bool compiles(const std::string& kind) { return kind == "go.build" || kind == "go.test" || kind == "go.list"; }

// The arguments of a go job's helper before "--" whose first text starts
// with one of prefixes, in their order.
std::vector<Value> helperArgs(const dsl::DeclaredJob& job, std::initializer_list<const char*> prefixes) {
    std::vector<Value> out;
    for (const auto& a : job.run) {
        if (a.IsPlainString() && a.Plain() == "--") break;
        const std::string first = firstText(a);
        for (const char* p : prefixes) {
            if (first.starts_with(p)) {
                out.push_back(a);
                break;
            }
        }
    }
    return out;
}

bool hasRace(const dsl::DeclaredJob& job) {
    bool after = false;
    for (const auto& a : job.run) {
        if (a.IsPlainString() && a.Plain() == "--") after = true;
        else if (after && a.IsPlainString() && a.Plain() == "-race") return true;
    }
    return false;
}

// The job of kind and id that builds a cache for job: the helper in mode,
// with job's go, GOOS, GOARCH, cgo (and its C/C++ toolchain) and tags,
// with go test's vet, writing gocache/ (GO-001 rule 9).
dsl::DeclaredJob cacheJob(const std::string& kind, const std::string& id, const dsl::DeclaredJob& job, const char* mode, std::vector<Value> extra) {
    dsl::DeclaredJob c;
    c.id = id;
    c.kind = kind;
    c.rule = job.rule;
    c.file = job.file;
    c.pos = job.pos;
    auto& run = c.run.Mut();
    run.push_back(withPlaceholder("", HelperPlaceholder));
    run.push_back(text(mode));
    for (auto& a : helperArgs(job, {"--go=", "--tmp=", "--goos=", "--goarch=", "--cgo=", "--cc=", "--cxx=", "--tags="})) run.push_back(std::move(a));
    for (auto& a : extra) run.push_back(std::move(a));
    // And go test's vet of the packages it builds.
    run.push_back(text("--vet"));
    run.push_back(withPlaceholder("--out=", "out", "/gocache"));
    run.push_back(text("--"));
    run.push_back(text("-trimpath"));
    const bool race = hasRace(job);
    if (race) run.push_back(text("-race"));
    for (const char* f : {"cgo", "race", "tags"}) {
        if (auto it = job.fields.find(f); it != job.fields.end()) c.fields[f] = it->second;
    }
    c.fields["race"] = Value::Bool(race);
    c.outputs = {"gocache/"};
    return c;
}

}  // namespace

std::optional<std::string> CacheKey(const dsl::DeclaredJob& job) {
    if (!compiles(job.kind)) return std::nullopt;
    std::string key;
    for (const auto& a : helperArgs(job, {"--goos=", "--goarch=", "--cgo=", "--tags="})) key += a.Plain() + "\n";
    if (hasRace(job)) key += "-race\n";
    return key;
}

std::string CacheLabel(const dsl::DeclaredJob& job) {
    std::string label;
    if (hasRace(job)) label += " race";
    for (const auto& a : helperArgs(job, {"--tags="})) label += " tags=" + a.Plain().substr(7);
    return label;
}

dsl::DeclaredJob StdCacheJob(const std::string& id, const dsl::DeclaredJob& job, std::int64_t cpus) {
    auto c = cacheJob("go.stdcache", id, job, "stdcache", {});
    c.resources.cpus = cpus < 1 ? 1 : cpus;
    // go build compiles as many packages at once as the job was given CPUs.
    c.run.Mut().push_back(text("-p"));
    c.run.Mut().push_back(withPlaceholder("", "cpus"));
    return c;
}

std::string GoSumOf(const dsl::DeclaredJob& job) {
    for (const auto& in : job.inputs) {
        if (in.producer.empty() && (in.text == "go.sum" || in.text.ends_with("/go.sum"))) return in.text;
    }
    return {};
}

std::optional<dsl::DeclaredJob> DepCacheJob(const std::string& id, const dsl::DeclaredJob& job, const std::string& std) {
    auto modules = getPath(job.fields, "modules");
    const std::string sum = GoSumOf(job);
    if (!modules || sum.empty()) return std::nullopt;
    const Value stdCache = Value::Generated(std, "gocache/");
    auto c = cacheJob("go.depcache", id, job, "depcache", [&] {
        auto v = helperArgs(job, {"--module=", "--modcache="});
        v.push_back(withPath("--cache=", stdCache));
        return v;
    }());
    // Its inputs: the module's go.mod and go.sum, which select the
    // modules' versions, the module cache and the standard library's
    // cache; none of the module's own files.
    for (const auto& in : job.inputs) {
        if (in.producer.empty() && (in.text == "go.mod" || in.text.ends_with("/go.mod"))) c.inputs.push_back(in);
    }
    c.inputs.push_back(Value::Path(sum));
    c.inputs.push_back(*modules);
    c.inputs.push_back(stdCache);
    c.fields["modules"] = *modules;
    return c;
}

bool HasDependencyModules(const std::string& go_sum) {
    auto sum = ParseGoSum(go_sum);
    if (auto* lines = std::get_if<std::vector<SumLine>>(&sum)) {
        return std::any_of(lines->begin(), lines->end(), [](const SumLine& l) { return !l.mod; });
    }
    return false;
}

void WithCaches(dsl::DeclaredJob& job, const std::string& std, const std::string& dep) {
    std::vector<Value> caches = {Value::Generated(std, "gocache/")};
    if (!dep.empty()) caches.push_back(Value::Generated(dep, "gocache/"));
    auto& run = job.run.Mut();
    auto dashes = std::find_if(run.begin(), run.end(), [](const Value& a) { return a.IsPlainString() && a.Plain() == "--"; });
    std::vector<Value> args;
    for (const auto& c : caches) {
        job.inputs.push_back(c);
        args.push_back(withPath("--cache=", c));
    }
    run.insert(dashes, args.begin(), args.end());
}

bool UsesCgo(const dsl::DeclaredJob& job) { return RunsGo(job.kind) && (getBool(job.fields, "cgo") || getBool(job.fields, "race")); }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "go.build") return buildFields;
    if (kind == "go.test" || kind == "go.list") return testFields;
    if (kind == "go.report") return reportFields;
    return noFields;
}

bool RaceSupported(const std::string& os, const std::string& arch) {
    if (os == "linux" || os == "macos") return arch == "amd64" || arch == "arm64";
    return os == "windows" && arch == "amd64";
}

bool PositiveGoDuration(const std::string& s) {
    // time.ParseDuration: [-+]? ( digits [. digits] unit )+, or "0".
    std::size_t k = 0;
    if (s.empty()) return false;
    if (s[0] == '-') return false;
    if (s[0] == '+') ++k;
    if (k == s.size()) return false;
    bool positive = false;
    while (k < s.size()) {
        std::size_t start = k;
        bool nonzero = false;
        while (k < s.size() && std::isdigit(static_cast<unsigned char>(s[k]))) nonzero |= s[k++] != '0';
        bool whole = k > start;
        bool frac = false;
        if (k < s.size() && s[k] == '.') {
            ++k;
            std::size_t f = k;
            while (k < s.size() && std::isdigit(static_cast<unsigned char>(s[k]))) nonzero |= s[k++] != '0';
            frac = k > f;
        }
        if (!whole && !frac) return false;
        std::size_t u = k;
        while (k < s.size() && !std::isdigit(static_cast<unsigned char>(s[k])) && s[k] != '.') ++k;
        static const std::set<std::string> units = {"ns", "us", "\xC2\xB5s", "\xCE\xBCs", "ms", "s", "m", "h"};
        if (!units.contains(s.substr(u, k - u))) return false;
        positive |= nonzero;
    }
    return positive;
}

std::optional<CheckError> Check(const std::string& kind, const FieldValues& f, const std::function<std::string(const std::string&)>& names) {
    if (kind != "go.test" && kind != "go.list") return std::nullopt;
    auto n = [&](const std::string& name) { return names ? names(name) : name; };
    if (const Value* c = get(f, "count"); c && c->i < 1) {
        return CheckError{"count", std::format("{} is {}, but it must be at least 1", n("count"), c->i)};
    }
    if (const Value* t = get(f, "timeout"); t && !PositiveGoDuration(t->Plain())) {
        return CheckError{"timeout", std::format("{} is \"{}\", which isn't a positive Go duration, as \"10m\" or \"1h30m\"", n("timeout"), t->Plain())};
    }
    return std::nullopt;
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& f, const Context& ctx) {
    Command c;
    if (kind == "go.report") {
        // The reports of the task's go.test jobs: the listing of its go.list
        // job, which Jolt replaces with the reports of the jobs it creates
        // (ADR-0004), or the one go.test job's report.
        c.inputs = getList(f, "reports");
        c.outputs.push_back(ctx.task_name + ".xml");
        return c;
    }
    if (!RunsGo(kind)) return std::format("there is no primitive named \"{}\"", kind);
    auto plat = platform(ctx);
    if (auto* e = std::get_if<std::string>(&plat)) return *e;
    const auto& [goos, goarch] = std::get<std::pair<std::string, std::string>>(plat);
    auto moduleField = getPath(f, "module");
    if (!moduleField || !moduleField->producer.empty()) return std::string("the module is a directory of the workspace that holds go.mod");
    const std::string m = moduleDir(*moduleField);
    auto modules = getPath(f, "modules");
    if (!modules) return std::string("the job needs the module cache of a go.modules job, in modules");

    // Its declared inputs: go.mod and go.sum, the module cache, generated
    // sources, and with cgo the dependencies' headers and libraries; every
    // other file below the module is a candidate (GO-001 rule 2).
    std::vector<std::string> below = ctx.files_below ? ctx.files_below(m.empty() ? std::string(".") : m) : std::vector<std::string>{};
    std::set<std::string> belowSet(below.begin(), below.end());
    const std::string goMod = joined(m, "go.mod"), goSum = joined(m, "go.sum");
    if (ctx.files_below && !belowSet.contains(goMod)) return std::format("the module directory \"{}\" has no go.mod", m.empty() ? "." : m);
    c.inputs.push_back(Value::Path(goMod));
    if (belowSet.contains(goSum)) c.inputs.push_back(Value::Path(goSum));
    c.inputs.push_back(*modules);
    // The race detector needs cgo, whatever cgo is (GO-001 rule 7, GO-002
    // rule 3).
    const bool race = getBool(f, "race");
    const bool cgo = getBool(f, "cgo") || race;
    std::vector<Value> overlays;
    for (const auto& s : getList(f, "sources")) {
        if (s.producer.empty()) {
            return std::format("the source {} is a file of the workspace; sources lists generated Go files, which go reads through -overlay", s.text);
        }
        if (belowSet.contains(joined(m, s.text))) {
            return std::format("the generated source {} has the path of the workspace file {}", s.text, joined(m, s.text));
        }
        c.inputs.push_back(s);
        overlays.push_back(withPath("--overlay=" + s.text + "=", s));
    }
    if (cgo) {
        for (const char* list : {"headers", "archives", "shared_libs"}) {
            for (const auto& p : getList(f, list)) c.inputs.push_back(p);
        }
    }
    if (kind != "go.test" || !get(f, "package")) {
        for (const auto& b : below) {
            if (b != goMod && b != goSum) c.candidates.push_back(Value::Path(b));
        }
        c.depfile = "go.d";
    }

    c.run.push_back(withPlaceholder("", HelperPlaceholder));
    c.run.push_back(text(kind.substr(3)));  // build, test or list
    c.run.push_back(withPlaceholder("--go=", GoPlaceholder));
    c.run.push_back(withPath("--module=", Value::Path(m)));
    c.run.push_back(text("--module-ws=" + m));
    c.run.push_back(withPath("--modcache=", *modules));
    c.run.push_back(withPlaceholder("--tmp=", "tmp"));
    c.run.push_back(text("--goos=" + goos));
    c.run.push_back(text("--goarch=" + goarch));
    c.run.push_back(text(std::string("--cgo=") + (cgo ? "1" : "0")));
    if (cgo) {
        c.run.push_back(withPlaceholder("--cc=", "toolchain.cc"));
        c.run.push_back(withPlaceholder("--cxx=", "toolchain.cxx"));
        for (const auto& p : getList(f, "incpaths")) c.run.push_back(withPath("--cflag=-I", p));
        for (const auto& d : getList(f, "defines")) c.run.push_back(text("--cflag=-D" + d.Plain()));
        for (const char* list : {"archives", "shared_libs"}) {
            for (const auto& p : getList(f, list)) c.run.push_back(withPath("--ldflag=", p));
        }
        for (const auto& l : getList(f, "libs")) c.run.push_back(text("--ldflag=-l" + l.Plain()));
        // A program finds the shared libraries it links in its lib
        // artifact, ../lib (DSL-037 rule 12).
        if (!getList(f, "shared_libs").empty() && goos != "windows") {
            c.run.push_back(text(std::string("--ldflag=") + (goos == "darwin" ? "-Wl,-rpath,@loader_path/../lib" : "-Wl,-rpath,$ORIGIN/../lib")));
        }
    }
    std::string tags;
    for (const auto& t : getList(f, "tags")) tags += (tags.empty() ? "" : ",") + t.Plain();
    if (!tags.empty()) c.run.push_back(text("--tags=" + tags));
    for (auto& o : overlays) c.run.push_back(std::move(o));
    if (!c.depfile.empty()) c.run.push_back(withPlaceholder("--depfile=", "out", "/" + c.depfile));

    if (kind == "go.build") {
        // Its program: the name of the package's directory by default.
        std::string pkg = getString(f, "package", ".");
        std::string name = getString(f, "name");
        if (name.empty()) {
            std::string dir = filepath::Clean(joined(m, pkg)).str();
            name = dir == "." || dir == "/" ? ctx.task_name : filepath::Base(dir).str();
        }
        if (goos == "windows" && !name.ends_with(".exe")) name += ".exe";
        c.outputs.push_back(name);
        c.run.push_back(text("--pkg=" + pkg));
        c.run.push_back(text("--"));
        for (const char* a : {"-trimpath", "-buildvcs=false"}) c.run.push_back(text(a));
        if (race) c.run.push_back(text("-race"));  // GO-001 rule 7
        c.run.push_back(text("-o"));
        c.run.push_back(withPlaceholder("", "out", "/" + name));
        std::string ldflags;
        for (const auto& l : getList(f, "ldflags")) ldflags += (ldflags.empty() ? "" : " ") + quoted(l.Plain());
        if (!ldflags.empty()) {
            c.run.push_back(text("-ldflags"));
            c.run.push_back(text(ldflags));
        }
        return c;
    }
    const bool coverage = getBool(f, "coverage");
    if (kind == "go.list") {
        c.outputs.push_back("go.list");
        c.run.push_back(withPlaceholder("--listing=", "out", "/go.list"));
    } else {
        const std::string stem = "go.test/" + (get(f, "package") ? getString(f, "package") : std::string("all"));
        c.outputs.push_back(stem + ".report");
        c.run.push_back(withPlaceholder("--report=", "out", "/" + stem + ".report"));
        // With coverage, the job's coverage data (COVERAGE-001 rule 5).
        if (coverage) {
            c.outputs.push_back(stem + ".cov");
            c.run.push_back(withPlaceholder("--coverage=", "out", "/" + stem + ".cov"));
        }
    }
    c.run.push_back(text("--pkg=" + (get(f, "package") ? getString(f, "package") : getString(f, "packages", "./..."))));
    c.run.push_back(text("--"));
    // As go build runs (GO-002 rule 3): -trimpath, which also lets go test
    // reuse the go.stdcache and go.depcache caches, built with it (GO-001
    // rule 9); without it go test compiles the standard library again.
    c.run.push_back(text("-trimpath"));
    if (std::string r = getString(f, "run"); !r.empty()) {
        c.run.push_back(text("-run"));
        c.run.push_back(text(r));
    }
    c.run.push_back(text(std::format("-count={}", get(f, "count") ? get(f, "count")->i : 1)));
    if (getBool(f, "short")) c.run.push_back(text("-short"));
    // vet = false: no go vet (GO-002 rule 3); absent or true, go test vets
    // as it does by default.
    if (const Value* v = get(f, "vet"); v && !v->b) c.run.push_back(text("-vet=off"));
    c.run.push_back(text("-timeout=" + getString(f, "timeout", "10m")));
    if (getBool(f, "race")) c.run.push_back(text("-race"));
    // Coverage of every package of the module, whichever package's tests
    // run it (COVERAGE-001 rule 5); a go.list job passes these to the jobs
    // it creates.
    if (coverage) {
        c.run.push_back(text("-cover"));
        c.run.push_back(text(getBool(f, "race") ? "-covermode=atomic" : "-covermode=count"));
        c.run.push_back(text("-coverpkg=./..."));
    }
    return c;
}

std::variant<std::vector<cmake::native::CreatedJob>, std::string> CreatedJobs(const dsl::DeclaredJob& list, const std::string& listing) {
    using R = std::variant<std::vector<cmake::native::CreatedJob>, std::string>;
    // The listing: "package <import path>" lines, each followed by its
    // "file <workspace path>" lines.
    std::vector<std::pair<std::string, std::vector<std::string>>> packages;
    std::size_t k = 0;
    while (k < listing.size()) {
        std::size_t nl = listing.find('\n', k);
        std::string l = listing.substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? listing.size() : nl + 1;
        if (l.starts_with("package ")) {
            packages.emplace_back(l.substr(8), std::vector<std::string>{});
        } else if (l.starts_with("file ") && !packages.empty()) {
            packages.back().second.push_back(l.substr(5));
        } else if (!l.empty()) {
            return R(std::in_place_index<1>, std::format("{}: its listing has the line \"{}\"", list.id, l));
        }
    }
    // The list job's declared inputs that aren't workspace files: the
    // module cache, generated sources and cgo's libraries; and its go.mod
    // and go.sum.
    std::vector<Value> shared;
    for (const auto& in : list.inputs) {
        if (!in.producer.empty() || in.text.ends_with("go.mod") || in.text.ends_with("go.sum")) shared.push_back(in);
    }
    std::vector<cmake::native::CreatedJob> out;
    for (const auto& [pkg, files] : packages) {
        cmake::native::CreatedJob cj;
        dsl::DeclaredJob& j = cj.job;
        j.id = std::format("{}.{}", list.id, out.size());
        j.kind = "go.test";
        j.rule = list.rule;
        j.file = list.file;
        j.pos = list.pos;
        j.tools = list.tools;
        j.hosts = list.hosts;
        j.caps = list.caps;
        j.fields = list.fields;
        j.fields["package"] = Value::String(pkg);
        j.inputs = shared;
        std::set<std::string> seen;
        for (const auto& in : shared) seen.insert(in.producer + "\n" + in.text);
        for (const auto& file : files) {
            if (seen.insert("\n" + file).second) j.inputs.push_back(Value::Path(file));
        }
        const std::string report = "go.test/" + pkg + ".report";
        j.outputs = {report};
        // With coverage, its coverage data (COVERAGE-001 rule 5).
        const bool coverage = list.fields.contains("coverage") && list.fields.at("coverage").b;
        const std::string cov = "go.test/" + pkg + ".cov";
        if (coverage) j.outputs.push_back(cov);
        // The list job's command, testing the package and writing its report.
        bool afterDashes = false;
        for (const auto& a : list.run) {
            std::string first = a.segments.empty() ? std::string() : a.segments.front().text;
            if (!afterDashes && a.IsPlainString() && a.Plain() == "list" && j.run.size() == 1) {
                j.run.push_back(text("test"));
                continue;
            }
            if (!afterDashes && (first.starts_with("--listing=") || first.starts_with("--depfile="))) continue;
            if (!afterDashes && first.starts_with("--pkg=")) {
                j.run.push_back(withPlaceholder("--report=", "out", "/" + report));
                if (coverage) j.run.push_back(withPlaceholder("--coverage=", "out", "/" + cov));
                j.run.push_back(text("--pkg=" + pkg));
                continue;
            }
            if (a.IsPlainString() && a.Plain() == "--") afterDashes = true;
            j.run.push_back(a);
        }
        cj.label = pkg;
        out.push_back(std::move(cj));
    }
    return out;
}

std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report) {
    const std::string what = job.kind == "go.list"       ? "go list"
                             : job.kind == "go.build"    ? "go build"
                             : job.kind == "go.stdcache" ? "go build std"
                             : job.kind == "go.depcache" ? "go build of the modules' packages"
                                                         : "go test";
    if (job.kind != "go.test") return std::format("{} exited with code {}", what, exit_code);
    return TestFailure("go test", exit_code, report);
}

std::string TestFailure(const std::string& tool, int exit_code, const std::optional<std::string>& report) {
    if (!report) return std::format("{} exited with code {} and wrote no report", tool, exit_code);
    auto parsed = cxx::googletest::ParseReport(*report);
    if (auto* e = std::get_if<std::string>(&parsed)) return std::format("{} exited with code {}, and its report can't be read: {}", tool, exit_code, *e);
    std::string failed;
    for (const auto& s : std::get<std::vector<cxx::googletest::Suite>>(parsed)) {
        std::string tests;
        bool package = false;
        for (const auto& c : s.cases) {
            if (!c.failed) continue;
            if (c.name == s.name) package = true;
            else tests += (tests.empty() ? "" : ", ") + c.name;
        }
        if (tests.empty() && !package) continue;
        failed += (failed.empty() ? "" : "; ") + s.name + (tests.empty() ? " failed" : ": " + tests);
    }
    if (failed.empty()) return std::format("{} exited with code {}, and its report names no failed test", tool, exit_code);
    return tool + " failed: " + failed;
}

std::variant<std::vector<ListedPackage>, std::string> ParseGoList(const std::string& text, bool tests) {
    using R = std::variant<std::vector<ListedPackage>, std::string>;
    std::vector<ListedPackage> out;
    std::size_t k = 0;
    while (k < text.size()) {
        while (k < text.size() && std::isspace(static_cast<unsigned char>(text[k]))) ++k;
        if (k >= text.size()) break;
        if (text[k] != '{') return R(std::in_place_index<1>, std::string("go list printed something other than JSON objects"));
        // One object: to its matching brace, outside strings.
        std::size_t start = k;
        int depth = 0;
        bool inString = false;
        for (; k < text.size(); ++k) {
            char c = text[k];
            if (inString) {
                if (c == '\\') ++k;
                else if (c == '"') inString = false;
                continue;
            }
            if (c == '"') inString = true;
            else if (c == '{') ++depth;
            else if (c == '}' && --depth == 0) {
                ++k;
                break;
            }
        }
        gopp::json::Value v;
        if (auto err = gopp::json::Unmarshal(std::string_view(text).substr(start, k - start), &v); err || !v.IsObject()) {
            return R(std::in_place_index<1>, std::string("go list printed JSON that can't be read"));
        }
        ListedPackage p;
        p.import_path = v["ImportPath"].IsString() ? v["ImportPath"].AsString().str() : std::string();
        p.dir = v["Dir"].IsString() ? v["Dir"].AsString().str() : std::string();
        std::vector<const char*> lists = {"GoFiles", "CgoFiles", "CFiles", "HFiles", "SFiles", "SysoFiles", "EmbedFiles", "IgnoredGoFiles", "IgnoredOtherFiles"};
        if (tests) {
            for (const char* l : {"TestGoFiles", "XTestGoFiles", "TestEmbedFiles", "XTestEmbedFiles"}) lists.push_back(l);
        }
        for (const char* l : lists) {
            const auto& a = v[l];
            if (!a.IsArray()) continue;
            for (const auto& f : a.AsArray()) {
                if (!f.IsString()) continue;
                // A file go names by an absolute path (a cached one) is that path.
                std::string_view name = f.AsString().view();
                p.files.push_back((filepath::IsAbs(name) ? filepath::Clean(name) : filepath::Join(p.dir, name)).str());
            }
        }
        p.has_tests = (v["TestGoFiles"].IsArray() && v["TestGoFiles"].size() > 0) || (v["XTestGoFiles"].IsArray() && v["XTestGoFiles"].size() > 0);
        out.push_back(std::move(p));
    }
    return out;
}

std::string Depfile(const std::string& target, const std::vector<std::string>& files) {
    std::string out = target + ":";
    for (const auto& f : files) {
        std::string e;
        for (char c : f) {
            if (c == ' ') e += "\\ ";
            else e += c;
        }
        out += " \\\n  " + e;
    }
    return out + "\n";
}

std::vector<ListedName> ParseListedNames(const std::string& text) {
    std::vector<ListedName> out;
    std::size_t k = 0;
    while (k < text.size()) {
        std::size_t nl = text.find('\n', k);
        std::string l = text.substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? text.size() : nl + 1;
        if (!l.empty() && l.back() == '\r') l.pop_back();
        const std::size_t sp = l.find(' ');
        if (sp == std::string::npos || sp == 0 || sp + 1 == l.size()) continue;
        out.push_back({l.substr(0, sp), l.substr(sp + 1)});
    }
    return out;
}

bool Importable(const std::string& import_path, const std::string& name) {
    if (name == "main" || import_path.empty()) return false;
    std::size_t k = 0;
    while (k <= import_path.size()) {
        std::size_t slash = import_path.find('/', k);
        const std::string elem = import_path.substr(k, slash == std::string::npos ? std::string::npos : slash - k);
        if (elem == "internal" || elem == "vendor") return false;
        if (slash == std::string::npos) break;
        k = slash + 1;
    }
    return true;
}

std::string VetImports(const std::string& name, const std::vector<std::string>& imports) {
    std::string out = "// Generated by Jolt: go test's vet of the packages it imports (GO-001 rule 9).\n\npackage " + name + "\n";
    if (imports.empty()) return out;
    out += "\nimport (\n";
    for (const auto& i : imports) out += "\t_ \"" + i + "\"\n";
    return out + ")\n";
}

}  // namespace jolt::golang
