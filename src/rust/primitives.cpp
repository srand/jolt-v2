#include "rust/primitives.hpp"
#include "files/paths.hpp"

#include "golang/primitives.hpp"
#include "rust/cargo.hpp"

#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <set>

namespace jolt::rust {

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

// The fields of rust.build, rust.test and rust.list: the workspace, its
// crates (RUST-003), generated sources (PROTO-003), and cc's: the headers,
// incpaths and defines of the dependencies' headers artifacts, and their
// archives, shared libraries and libs (RUST-001 rule 5).
std::vector<FieldDecl> common() {
    return {field("workspace", path(), true, true), field("crates", path(), true), field("package", str()),   field("features", strings()),
            field("profile", str()),                field("generated", paths()),     field("cc", boolean()),     field("headers", paths()),
            field("incpaths", paths()),             field("defines", strings()),     field("archives", paths()), field("shared_libs", paths()),
            field("libs", strings())};
}

const std::vector<FieldDecl> buildFields = [] {
    auto f = common();
    f.push_back(field("bin", str()));
    return f;
}();

const std::vector<FieldDecl> testFields = [] {
    auto f = common();
    f.push_back(field("filter", str()));
    // rust.coverage (COVERAGE-001 rule 6).
    f.push_back(field("coverage", boolean()));
    return f;
}();

const std::vector<FieldDecl> reportFields = {field("reports", paths(), true)};
const std::vector<FieldDecl> cratesFields = {field("workspace", path(), true, true)};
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
    if (v->kind != Value::Kind::list) return {*v};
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

// The options of the helper that make a rust.test job's coverage data
// stem.cov from the profiles its test binaries write below stem.raw/
// (COVERAGE-001 rule 6).
std::vector<Value> coverageOptions(const std::string& stem) {
    return {withPlaceholder("--coverage=", "out", "/" + stem + ".cov"), withPlaceholder("--raw=", "out", "/" + stem + ".raw")};
}

// The workspace path of a workspace directory: "" for the root.
std::string workspaceDir(const Value& v) {
    std::string m = v.text == "." ? std::string() : v.text;
    while (m.ends_with("/")) m.pop_back();
    return m;
}

// The path of a Cargo workspace's .cargo/config.toml in the workspace,
// for the Cargo workspace directory ws ("" for the root).
std::string CargoConfig(const std::string& ws) { return ws.empty() ? std::string(".cargo/config.toml") : ws + "/.cargo/config.toml"; }

// The first part of an argument, as text.
std::string first(const Value& a) { return a.segments.empty() ? std::string() : a.segments.front().text; }

}  // namespace

bool IsPrimitive(const std::string& kind) { return kind == "rust.crates" || kind == "rust.report" || RunsCargo(kind); }

bool RunsCargo(const std::string& kind) { return kind == "rust.build" || kind == "rust.test" || kind == "rust.list"; }

bool UsesCc(const dsl::DeclaredJob& job) { return RunsCargo(job.kind) && getBool(job.fields, "cc"); }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "rust.build") return buildFields;
    if (kind == "rust.test" || kind == "rust.list") return testFields;
    if (kind == "rust.report") return reportFields;
    if (kind == "rust.crates") return cratesFields;
    return noFields;
}

std::optional<std::string> DefaultTarget(const std::string& os, const std::string& arch) {
    const std::string cpu = arch == "amd64" ? "x86_64" : arch == "arm64" ? "aarch64" : std::string();
    if (cpu.empty()) return std::nullopt;
    if (os == "linux") return cpu + "-unknown-linux-gnu";
    if (os == "macos") return cpu + "-apple-darwin";
    if (os == "windows") return cpu + "-pc-windows-msvc";
    return std::nullopt;
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& f, const Context& ctx) {
    Command c;
    if (kind == "rust.report") {
        // The reports of the task's rust.test jobs: the listing of its
        // rust.list job, which Jolt replaces with the reports of the jobs it
        // creates (ADR-0004), or the one rust.test job's report.
        c.inputs = getList(f, "reports");
        c.outputs.push_back(ctx.task_name + ".xml");
        return c;
    }
    if (!RunsCargo(kind)) return std::format("there is no primitive named \"{}\"", kind);
    std::string target = ctx.rust_target;
    if (target.empty()) {
        auto t = DefaultTarget(ctx.target_os, ctx.target_arch);
        if (!t) {
            return std::format("the configuration \"{}\" has os \"{}\" and arch \"{}\", for which Rust has no default target; define a rust toolchain "
                               "with target",
                               ctx.config_name, ctx.target_os, ctx.target_arch);
        }
        target = *t;
    }
    auto wsField = getPath(f, "workspace");
    if (!wsField || !wsField->producer.empty()) return std::string("the workspace is a directory of the workspace that holds Cargo.toml and Cargo.lock");
    const std::string ws = workspaceDir(*wsField);
    auto crates = getPath(f, "crates");
    if (!crates) return std::string("the job needs the crates of a rust.crates job, in crates");

    // Its declared inputs: Cargo.toml and Cargo.lock, every file below the
    // directories of the workspace's packages (RUST-001 rule 3), the
    // crates, generated sources, and with cc the dependencies' headers and
    // libraries.
    Files files{ctx.read_file, ctx.files_below};
    auto read = ReadWorkspace(ws, files);
    if (auto* e = std::get_if<std::string>(&read)) return *e;
    const Workspace& w = std::get<Workspace>(read);
    const std::vector<std::string> below = ctx.files_below ? ctx.files_below(ws.empty() ? std::string(".") : ws) : std::vector<std::string>{};
    const std::string lock = ws.empty() ? std::string("Cargo.lock") : ws + "/Cargo.lock";
    if (std::find(below.begin(), below.end(), lock) == below.end()) {
        return std::format("the Cargo workspace directory \"{}\" has no Cargo.lock, which locks the crates its jobs build with", ws.empty() ? "." : ws);
    }
    for (const auto& p : InputFiles(w, below)) c.inputs.push_back(Value::Path(p));
    // The workspace's .cargo/config.toml, if there is one: a declared
    // input, passed with --config (RUST-001 rule 3).
    const std::string cargoConfig = CargoConfig(ws);
    const bool hasConfig = std::find(below.begin(), below.end(), cargoConfig) != below.end();
    if (hasConfig && std::none_of(c.inputs.begin(), c.inputs.end(), [&](const Value& v) { return v.producer.empty() && v.text == cargoConfig; })) {
        c.inputs.push_back(Value::Path(cargoConfig));
    }
    c.inputs.push_back(*crates);
    const std::vector<Value> generated = getList(f, "generated");
    if (generated.size() > 1) return std::format("generated names {} directories, but at most one", generated.size());
    // A directory a job produces is an input as a whole; a directory of the
    // workspace by the files below it, so that they count in the
    // fingerprint by their contents (PROTO-003).
    for (const auto& g : generated) {
        if (!g.producer.empty() || !ctx.files_below) {
            c.inputs.push_back(g);
            continue;
        }
        std::set<std::string> have;
        for (const auto& in : c.inputs) {
            if (in.producer.empty()) have.insert(in.text);
        }
        std::string dir = g.text;
        while (dir.ends_with("/")) dir.pop_back();
        for (const auto& file : ctx.files_below(dir.empty() ? std::string(".") : dir)) {
            if (have.insert(file).second) c.inputs.push_back(Value::Path(file));
        }
    }
    const bool cc = getBool(f, "cc");
    if (cc) {
        for (const char* list : {"headers", "archives", "shared_libs"}) {
            for (const auto& p : getList(f, list)) c.inputs.push_back(p);
        }
    }

    // Which package and binary: a binary of a rust.build job is named by
    // bin, or is its package's single binary (RUST-001 rule 2).
    const std::string package = getString(f, "package");
    if (!package.empty() && std::none_of(w.packages.begin(), w.packages.end(), [&](const Package& p) { return p.name == package; })) {
        std::string names;
        for (const auto& p : w.packages) names += (names.empty() ? "\"" : ", \"") + p.name + "\"";
        return std::format("the Cargo workspace \"{}\" has no package \"{}\"; its packages are {}", ws.empty() ? "." : ws, package, names);
    }
    std::string bin = kind == "rust.build" ? getString(f, "bin") : std::string();
    if (kind == "rust.build" && bin.empty()) {
        std::vector<std::string> bins;
        for (const auto& p : w.packages) {
            if (!package.empty() && p.name != package) continue;
            for (const auto& b : p.bins) bins.push_back(b);
        }
        const std::string of = package.empty() ? std::format("the Cargo workspace \"{}\"", ws.empty() ? "." : ws) : std::format("the package \"{}\"", package);
        if (bins.empty()) return std::format("{} has no binary to build", of);
        if (bins.size() > 1) {
            std::string names;
            for (const auto& b : bins) names += (names.empty() ? "\"" : ", \"") + b + "\"";
            return std::format("{} has the binaries {}; set bin to the one to build", of, names);
        }
        bin = bins.front();
    }

    const std::string mode = kind.substr(5);  // build, test or list
    c.run.push_back(withPlaceholder("", HelperPlaceholder));
    c.run.push_back(text(mode));
    c.run.push_back(withPlaceholder("--cargo=", CargoPlaceholder));
    c.run.push_back(withPlaceholder("--rustc=", RustcPlaceholder));
    c.run.push_back(withPath("--workspace=", Value::Path(ws)));
    c.run.push_back(text("--workspace-ws=" + (ws.empty() ? std::string(".") : ws)));
    if (hasConfig) c.run.push_back(withPath("--cargo-config=", Value::Path(cargoConfig)));
    c.run.push_back(withPath("--crates=", *crates));
    c.run.push_back(withPlaceholder("--tmp=", "tmp"));
    c.run.push_back(text("--target=" + target));
    // The configuration's C/C++ toolchain links the program; with cc it is
    // also the build scripts' CC, CXX and AR (RUST-001 rule 5).
    if (!ctx.toolchain.empty()) c.run.push_back(withPlaceholder("--linker=", "toolchain.cc"));
    if (cc) {
        c.run.push_back(withPlaceholder("--cc=", "toolchain.cc"));
        c.run.push_back(withPlaceholder("--cxx=", "toolchain.cxx"));
        c.run.push_back(withPlaceholder("--ar=", "toolchain.ar"));
        for (const auto& p : getList(f, "incpaths")) c.run.push_back(withPath("--cflag=-I", p));
        for (const auto& d : getList(f, "defines")) c.run.push_back(text("--cflag=-D" + d.Plain()));
        for (const auto& p : getList(f, "archives")) c.run.push_back(withPath("--archive=", p));
        for (const auto& p : getList(f, "shared_libs")) c.run.push_back(withPath("--shared=", p));
        // A program finds the shared libraries it links in its lib
        // artifact, ../lib (DSL-037 rule 12).
        if (!getList(f, "shared_libs").empty() && ctx.target_os != "windows") {
            c.run.push_back(text("--link-arg=" + std::string(ctx.target_os == "macos" ? "-Wl,-rpath,@loader_path/../lib" : "-Wl,-rpath,$ORIGIN/../lib")));
        }
        for (const auto& l : getList(f, "libs")) c.run.push_back(text("--lib=" + l.Plain()));
    }
    for (const auto& g : generated) c.run.push_back(withPath("--generated=", g));
    // With coverage, the rust toolchain's llvm-tools convert the test
    // binaries' profiles (COVERAGE-001 rule 6); a rust.list job passes them
    // to the jobs it creates.
    const bool coverage = kind != "rust.build" && getBool(f, "coverage");
    if (coverage) {
        c.run.push_back(withPlaceholder("--profdata=", LlvmProfdataPlaceholder));
        c.run.push_back(withPlaceholder("--llvm-cov=", LlvmCovPlaceholder));
    }

    std::vector<Value> cargo;
    cargo.push_back(text(kind == "rust.build" ? "build" : "test"));
    for (const char* a : {"--offline", "--locked"}) cargo.push_back(text(a));
    const std::string profile = getString(f, "profile", kind == "rust.build" ? "release" : "test");
    if (profile == "release") {
        cargo.push_back(text("--release"));
    } else {
        cargo.push_back(text("--profile"));
        cargo.push_back(text(profile));
    }
    cargo.push_back(text("--target"));
    cargo.push_back(text(target));
    if (!package.empty()) {
        cargo.push_back(text("-p"));
        cargo.push_back(text(package));
    } else if (kind != "rust.build") {
        cargo.push_back(text("--workspace"));
    }
    if (kind == "rust.build") {
        cargo.push_back(text("--bin"));
        cargo.push_back(text(bin));
    }
    std::string features;
    for (const auto& x : getList(f, "features")) features += (features.empty() ? "" : ",") + x.Plain();
    if (!features.empty()) {
        cargo.push_back(text("--features"));
        cargo.push_back(text(features));
    }

    if (kind == "rust.build") {
        std::string name = bin;
        if (target.find("-windows-") != std::string::npos) name += ".exe";
        c.outputs.push_back(name);
        c.run.push_back(text("--bin=" + bin));
        c.run.push_back(withPlaceholder("--out=", "out", "/" + name));
    } else if (kind == "rust.list") {
        c.outputs.push_back("rust.list");
        c.run.push_back(withPlaceholder("--listing=", "out", "/rust.list"));
    } else {
        const std::string stem = "rust.test/" + (package.empty() ? std::string("all") : package);
        c.outputs.push_back(stem + ".report");
        c.run.push_back(withPlaceholder("--report=", "out", "/" + stem + ".report"));
        if (coverage) {
            c.outputs.push_back(stem + ".cov");
            for (auto& o : coverageOptions(stem)) c.run.push_back(std::move(o));
        }
    }
    c.run.push_back(text("--"));
    for (auto& a : cargo) c.run.push_back(std::move(a));
    if (kind != "rust.build") {
        // Every test binary runs, so that the report names every failed test.
        c.run.push_back(text("--no-fail-fast"));
        if (std::string filter = getString(f, "filter"); !filter.empty()) {
            c.run.push_back(text("--"));
            c.run.push_back(text(filter));
        }
    }
    return c;
}

std::string EncodeListing(const std::vector<ListedPackage>& packages) {
    std::string out;
    for (const auto& p : packages) {
        out += std::format("package {} {} {}\n", p.tests ? "tests" : "notests", p.dir.empty() ? "." : p.dir, p.name);
        for (const auto& d : p.deps) out += "dep " + (d.empty() ? std::string(".") : d) + "\n";
    }
    return out;
}

std::variant<std::vector<ListedPackage>, std::string> DecodeListing(const std::string& text) {
    std::vector<ListedPackage> out;
    std::size_t k = 0;
    while (k < text.size()) {
        std::size_t nl = text.find('\n', k);
        std::string l = text.substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? text.size() : nl + 1;
        if (l.empty()) continue;
        if (l.starts_with("package ")) {
            std::string rest = l.substr(8);
            auto a = rest.find(' ');
            auto b = a == std::string::npos ? std::string::npos : rest.find(' ', a + 1);
            if (b == std::string::npos) return std::format("the listing has the line \"{}\"", l);
            ListedPackage p;
            p.tests = rest.substr(0, a) == "tests";
            p.dir = rest.substr(a + 1, b - a - 1);
            if (p.dir == ".") p.dir.clear();
            p.name = rest.substr(b + 1);
            out.push_back(std::move(p));
        } else if (l.starts_with("dep ") && !out.empty()) {
            std::string d = l.substr(4);
            out.back().deps.push_back(d == "." ? std::string() : d);
        } else {
            return std::format("the listing has the line \"{}\"", l);
        }
    }
    return out;
}

std::variant<std::vector<cmake::native::CreatedJob>, std::string> CreatedJobs(const dsl::DeclaredJob& list, const std::string& listing) {
    using R = std::variant<std::vector<cmake::native::CreatedJob>, std::string>;
    auto decoded = DecodeListing(listing);
    if (auto* e = std::get_if<std::string>(&decoded)) return R(std::in_place_index<1>, std::format("{}: {}", list.id, *e));
    const auto& packages = std::get<std::vector<ListedPackage>>(decoded);
    // The package directory a workspace file belongs to: the longest that
    // holds it.
    auto owner = [&](const std::string& file) -> std::optional<std::string> {
        std::optional<std::string> best;
        for (const auto& p : packages) {
            bool in = p.dir.empty() || file.starts_with(p.dir + "/");
            if (in && (!best || p.dir.size() > best->size())) best = p.dir;
        }
        return best;
    };
    std::string cargoConfig;
    if (auto it = list.fields.find("workspace"); it != list.fields.end()) cargoConfig = CargoConfig(workspaceDir(it->second));
    // Whether a workspace file is below the generated directory, which every
    // package may include (PROTO-003).
    std::vector<std::string> generatedDirs;
    if (auto it = list.fields.find("generated"); it != list.fields.end()) {
        for (const auto& g : it->second.items) {
            if (!g.producer.empty()) continue;
            std::string dir = g.text;
            while (dir.ends_with("/")) dir.pop_back();
            generatedDirs.push_back(dir == "." ? std::string() : dir);
        }
    }
    auto belowGenerated = [&](const std::string& file) {
        return std::any_of(generatedDirs.begin(), generatedDirs.end(), [&](const std::string& d) { return d.empty() || file.starts_with(d + "/"); });
    };
    std::vector<cmake::native::CreatedJob> out;
    for (const auto& p : packages) {
        if (!p.tests) continue;
        cmake::native::CreatedJob cj;
        dsl::DeclaredJob& j = cj.job;
        j.id = std::format("{}.{}", list.id, out.size());
        j.kind = "rust.test";
        j.rule = list.rule;
        j.file = list.file;
        j.pos = list.pos;
        j.tools = list.tools;
        j.hosts = list.hosts;
        j.caps = list.caps;
        j.fields = list.fields;
        j.fields["package"] = Value::String(p.name);
        std::set<std::string> mine(p.deps.begin(), p.deps.end());
        mine.insert(p.dir);
        // The crates, generated sources and cc's libraries; every
        // Cargo.toml and Cargo.lock, and the workspace's .cargo/config.toml
        // (RUST-001 rule 3); the files of the package and of those it
        // depends on. The others are candidates.
        for (const auto& in : list.inputs) {
            const std::string base = filepath::Base(in.text).str();
            if (!in.producer.empty() || base == "Cargo.toml" || base == "Cargo.lock" || in.text == cargoConfig || belowGenerated(in.text)) {
                j.inputs.push_back(in);
                continue;
            }
            auto o = owner(in.text);
            if (o && mine.contains(*o)) j.inputs.push_back(in);
            else j.candidates.push_back(in);
        }
        j.depfile = "rust.d";
        const std::string report = "rust.test/" + p.name + ".report";
        j.outputs = {report};
        // With coverage, its coverage data (COVERAGE-001 rule 6).
        const bool coverage = list.fields.contains("coverage") && list.fields.at("coverage").b;
        if (coverage) j.outputs.push_back("rust.test/" + p.name + ".cov");
        // The list job's command, testing the package and writing its report.
        bool afterDashes = false;
        for (std::size_t k = 0; k < list.run.size(); ++k) {
            const auto& a = list.run[k];
            const std::string head = first(a);
            if (!afterDashes && a.IsPlainString() && a.Plain() == "list" && j.run.size() == 1) {
                j.run.push_back(text("test"));
                continue;
            }
            if (!afterDashes && head.starts_with("--listing=")) {
                j.run.push_back(withPlaceholder("--report=", "out", "/" + report));
                j.run.push_back(withPlaceholder("--depfile=", "out", "/" + j.depfile));
                if (coverage) {
                    for (auto& o : coverageOptions("rust.test/" + p.name)) j.run.push_back(std::move(o));
                }
                continue;
            }
            if (!afterDashes && a.IsPlainString() && a.Plain() == "--") {
                afterDashes = true;
                j.run.push_back(a);
                continue;
            }
            if (afterDashes && a.IsPlainString() && a.Plain() == "--workspace") {
                j.run.push_back(text("-p"));
                j.run.push_back(text(p.name));
                continue;
            }
            j.run.push_back(a);
        }
        cj.label = p.name;
        out.push_back(std::move(cj));
    }
    return out;
}

std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report) {
    const std::string what = job.kind == "rust.build" ? "cargo build" : job.kind == "rust.list" ? "cargo metadata" : "cargo test";
    if (job.kind != "rust.test") return std::format("{} exited with code {}", what, exit_code);
    return golang::TestFailure("cargo test", exit_code, report);
}

}  // namespace jolt::rust
