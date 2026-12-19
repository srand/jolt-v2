#include "java/primitives.hpp"
#include "files/paths.hpp"

#include "cxx/googletest.hpp"

#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <set>

namespace jolt::java {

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
ValueType integer() { return ValueType::Of(ValueType::Kind::integer); }
ValueType strings() { return ValueType::ListOf(str()); }
ValueType paths() { return ValueType::ListOf(path()); }

FieldDecl field(std::string name, ValueType type, bool required = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    return d;
}

// The params of rule.java.library (JAVA-003 rule 1), with the jars and Maven
// artifacts of the dependencies' java artifacts, and the class path the
// evaluation adds from the lock.
std::vector<FieldDecl> compileCommon() {
    return {field("sources", paths()),          field("resources", paths()),  field("resource_root", path()),
            field("maven", strings()),          field("processors", strings()), field("release", ValueType::Optional(integer())),
            field("javacopts", strings()),      field("name", str()),          field("jars", paths()),
            field("dep_maven", strings()),      field(MavenJarsField, strings()), field(ProcessorJarsField, strings())};
}

const std::vector<FieldDecl> compileFields = [] {
    auto f = compileCommon();
    f.push_back(field("main_class", str()));
    f.push_back(field("test", boolean()));
    return f;
}();

const std::vector<FieldDecl> binFields = {field("name", str()),         field("main_class", str(), true), field("jvm_flags", strings()),
                                          field("jar", paths()),        field("jars", paths()),           field("maven", strings()),
                                          field("dep_maven", strings()), field(MavenJarsField, strings())};

const std::vector<FieldDecl> testFields = {field("jar", paths()),      field("jars", paths()),     field("maven", strings()),
                                           field("dep_maven", strings()), field("jvm_flags", strings()), field("filter", str()),
                                           field("tags", str()),        field("class", str()),     field(MavenJarsField, strings()),
                                           field("console", str())};

const std::vector<FieldDecl> reportFields = {field("reports", paths())};

const std::vector<FieldDecl> noFields;

const Value* get(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    return it == f.end() ? nullptr : &it->second;
}
std::string getString(const FieldValues& f, const std::string& name, std::string fallback = {}) {
    const Value* v = get(f, name);
    return v && !v->IsNone() ? v->Plain() : fallback;
}
std::vector<Value> getList(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    if (!v) return {};
    if (v->kind == Value::Kind::list) return v->items;
    if (v->IsNone()) return {};
    return {*v};
}
std::vector<std::string> getStrings(const FieldValues& f, const std::string& name) {
    std::vector<std::string> out;
    for (const auto& v : getList(f, name)) out.push_back(v.Plain());
    return out;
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

// The jar's name without .jar: the param name, or the task's name with
// each / replaced by . (JAVA-003 rule 1).
std::string jarName(const FieldValues& f, const Context& ctx) {
    std::string n = getString(f, "name");
    if (n.empty()) {
        n = ctx.task_name;
        std::replace(n.begin(), n.end(), '/', '.');
    }
    return n;
}

// The jars of the class path for its keys: the Maven jars' paths.
std::vector<std::string> jarPaths(const std::vector<std::string>& keys) {
    std::vector<std::string> out;
    for (const auto& k : keys) {
        if (auto c = ParseKey(k)) out.push_back(c->JarPath());
    }
    return out;
}

// The task whose job produces a jar, by the job's id
// <instance>/<rule>#<n>, an instance being <task>[:...]@<config>.
std::string producerTask(const Value& jar) {
    if (jar.producer.empty()) return jar.text;
    std::string inst = jar.producer.substr(0, jar.producer.rfind('/'));
    return inst.substr(0, inst.find_first_of(":@"));
}

// The test jobs' and the list job's shared arguments: the console
// launcher, the class path and the selection.
void testArgs(Command& c, const FieldValues& f) {
    c.run.push_back(withPlaceholder("--java=", HomePlaceholder, "/bin/java"));
    c.run.push_back(withPlaceholder("--tmp=", "tmp"));
    c.run.push_back(withPlaceholder("--console=", RepositoryPlaceholder, "/" + getString(f, "console")));
    for (const auto& j : getStrings(f, "jvm_flags")) c.run.push_back(text("--flag=" + j));
    auto own = getList(f, "jar");
    for (const auto& j : own) {
        c.inputs.push_back(j);
        c.run.push_back(withPath("--scan=", j));
    }
    for (const auto& j : own) c.run.push_back(withPath("--cp=", j));
    for (const auto& j : getList(f, "jars")) {
        c.inputs.push_back(j);
        c.run.push_back(withPath("--cp=", j));
    }
    for (const auto& p : jarPaths(getStrings(f, MavenJarsField))) c.run.push_back(withPlaceholder("--cp=", RepositoryPlaceholder, "/" + p));
    if (std::string filter = getString(f, "filter"); !filter.empty()) c.run.push_back(text("--filter=" + filter));
    if (std::string tags = getString(f, "tags"); !tags.empty()) c.run.push_back(text("--tags=" + tags));
}

std::string reportOf(const std::string& cls) { return "java/" + (cls.empty() ? std::string("all") : cls) + ".report"; }

}  // namespace

bool IsPrimitive(const std::string& kind) {
    return kind == "java.compile" || kind == "java.bin" || kind == "java.list" || kind == "java.test" || kind == "java.report";
}

bool UsesJdk(const std::string& kind) { return kind == "java.compile" || kind == "java.list" || kind == "java.test"; }

bool ReadsArtifacts(const std::string& kind) { return UsesJdk(kind) || kind == "java.bin"; }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "java.compile") return compileFields;
    if (kind == "java.bin") return binFields;
    if (kind == "java.list" || kind == "java.test") return testFields;
    if (kind == "java.report") return reportFields;
    return noFields;
}

std::string LibName(const Coordinate& c) {
    return std::format("{}_{}-{}{}.jar", c.group, c.artifact, c.version, c.classifier.empty() ? std::string() : "-" + c.classifier);
}

std::variant<ClassPath, std::string> ResolveClassPath(const Lock* lock, const std::string& toolchain, const std::string& task,
                                                      const std::vector<std::string>& maven, const std::vector<std::string>& processors,
                                                      const std::vector<std::string>& dep_maven, bool test, bool console_on_path) {
    using R = std::variant<ClassPath, std::string>;
    auto missing = [&](const std::string& entry, const std::string& param) {
        return R(std::in_place_index<1>,
                 std::format("the task \"{}\" sets {} \"{}\", but the lock of the java toolchain \"{}\" has no entry for it; add it to the toolchain's "
                             "artifacts and run jolt generate maven.lock {}",
                             task, param, entry, toolchain, toolchain));
    };
    ClassPath cp;
    std::vector<std::string> keys, procKeys;
    for (const auto& m : maven) {
        if (!lock) return missing(m, "java.maven");
        const LockEntry* e = lock->Find(m);
        if (!e) return missing(m, "java.maven");
        keys.push_back(e->coordinate.Key());
        cp.maven_keys.push_back(e->coordinate.Key());
    }
    for (const auto& m : processors) {
        if (!lock) return missing(m, "java.processors");
        const LockEntry* e = lock->Find(m);
        if (!e) return missing(m, "java.processors");
        procKeys.push_back(e->coordinate.Key());
    }
    for (const auto& d : dep_maven) {
        // A dependency's artifact by its key, or by its groupId and
        // artifactId in a lock of another version.
        if (lock && lock->entries.contains(d)) {
            keys.push_back(d);
            continue;
        }
        const LockEntry* e = lock ? lock->Find(d) : nullptr;
        if (auto c = ParseKey(d); !e && lock && c) e = lock->Find(c->GA());
        if (!e) return missing(d, "a dependency's java artifact with the Maven artifact");
        keys.push_back(e->coordinate.Key());
    }
    if (test) {
        const LockEntry* e = lock ? lock->Find(ConsoleLauncher) : nullptr;
        if (!e) {
            return R(std::in_place_index<1>,
                     std::format("the task \"{}\" uses rule.java.test, but the lock of the java toolchain \"{}\" has no entry for {}; add "
                                 "junit-platform-console-standalone to the toolchain's artifacts and run jolt generate maven.lock {}",
                                 task, toolchain, ConsoleLauncher, toolchain));
        }
        if (CompareVersions(e->coordinate.version, "1.10") < 0) {
            return R(std::in_place_index<1>,
                     std::format("the task \"{}\" uses rule.java.test, but the lock of the java toolchain \"{}\" holds {} {}, which has no execute and "
                                 "discover commands; lock version 1.10 or later",
                                 task, toolchain, ConsoleLauncher, e->coordinate.version));
        }
        cp.console_jar = e->coordinate.JarPath();
        if (console_on_path) keys.push_back(e->coordinate.Key());
    }
    if (lock) {
        for (const auto& k : lock->Closure(keys)) {
            cp.maven_jars.push_back(k);
            cp.lib_names.push_back(LibName(lock->entries.at(k).coordinate));
        }
        cp.processor_jars = lock->Closure(procKeys);
    }
    return cp;
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& f, const Context& ctx) {
    Command c;
    if (kind == "java.report") {
        for (const auto& r : getList(f, "reports")) c.inputs.push_back(r);
        c.outputs.push_back(ctx.task_name + ".xml");
        return c;
    }
    if (kind == "java.compile") {
        auto sources = getList(f, "sources");
        if (sources.empty()) {
            return std::format("the task \"{}\" compiles no Java sources: set java.sources to its .java files, as glob(\"src/**/*.java\")", ctx.task_name);
        }
        const std::string name = jarName(f, ctx);
        c.outputs.push_back(name + ".jar");
        c.run.push_back(withPlaceholder("", HelperPlaceholder));
        c.run.push_back(text("compile"));
        c.run.push_back(withPlaceholder("--javac=", HomePlaceholder, "/bin/javac"));
        c.run.push_back(withPlaceholder("--tmp=", "tmp"));
        c.run.push_back(withPlaceholder("--jar=", "out", "/" + c.outputs.front()));
        if (std::string main = getString(f, "main_class"); !main.empty()) c.run.push_back(text("--main=" + main));
        for (const auto& s : sources) c.inputs.push_back(s);
        // The class path (JAVA-003 rule 4): the dependencies' jars, then
        // the Maven jars; for a test, the console launcher's among them.
        for (const auto& j : getList(f, "jars")) {
            c.inputs.push_back(j);
            c.run.push_back(withPath("--cp=", j));
        }
        for (const auto& p : jarPaths(getStrings(f, MavenJarsField))) c.run.push_back(withPlaceholder("--cp=", RepositoryPlaceholder, "/" + p));
        for (const auto& p : jarPaths(getStrings(f, ProcessorJarsField))) c.run.push_back(withPlaceholder("--pp=", RepositoryPlaceholder, "/" + p));
        // The resources, each at its path relative to resource_root.
        const Value* root = get(f, "resource_root");
        std::string rootText = root && !root->IsNone() ? root->text : ctx.task_dir;
        const std::string rootProducer = root && !root->IsNone() ? root->producer : std::string();
        for (const auto& r : getList(f, "resources")) {
            c.inputs.push_back(r);
            std::string entry = r.text;
            if (r.producer == rootProducer) {
                const std::string base = filepath::Clean(rootText.empty() ? std::string(".") : rootText).str();
                auto [rel, err] = filepath::Rel(base, filepath::Clean(r.text).str());
                if (err || rel.str() == ".." || rel.str().starts_with("../")) {
                    return std::format("the task \"{}\" has the resource \"{}\", which lies outside its resource_root \"{}\"", ctx.task_name, r.text,
                                       rootText.empty() ? std::string(".") : rootText);
                }
                entry = rel.str();
            }
            c.run.push_back(text("--resource=" + entry));
            c.run.push_back(withPath("", r));
        }
        c.run.push_back(text("--"));
        bool encoding = false;
        for (const auto& o : getStrings(f, "javacopts")) encoding = encoding || o == "-encoding" || o.starts_with("-encoding=");
        if (!encoding) {
            c.run.push_back(text("-encoding"));
            c.run.push_back(text("UTF-8"));
        }
        if (const Value* rel = get(f, "release"); rel && !rel->IsNone() && rel->kind == Value::Kind::integer) {
            c.run.push_back(text("--release"));
            c.run.push_back(text(std::to_string(rel->i)));
        }
        if (getStrings(f, ProcessorJarsField).empty()) c.run.push_back(text("-proc:none"));
        for (const auto& o : getStrings(f, "javacopts")) c.run.push_back(text(o));
        for (const auto& s : sources) c.run.push_back(withPath("", s));
        return c;
    }
    if (kind == "java.bin") {
        const std::string name = getString(f, "name").empty() ? jarName(f, ctx) : getString(f, "name");
        const bool windows = ctx.target_os == "windows";
        // The launcher and lib/<name>/ side by side at the top of ${out},
        // so that the bin artifact places the program at bin/<name> and
        // the lib artifact the jars at lib/<name>/ in .jolt/out (JAVA-003
        // S02, ENGINE-004, DSL-037 rule 10).
        c.outputs.push_back(name + (windows ? ".cmd" : ""));
        c.run.push_back(withPlaceholder("", HelperPlaceholder));
        c.run.push_back(text("bin"));
        c.run.push_back(withPlaceholder("--out=", "out"));
        c.run.push_back(text("--launcher=" + c.outputs.front()));
        c.run.push_back(text("--os=" + ctx.target_os));
        c.run.push_back(text("--main=" + getString(f, "main_class")));
        for (const auto& j : getStrings(f, "jvm_flags")) c.run.push_back(text("--flag=" + j));
        // Each jar of the class path under a file name of its own in
        // lib/<name>/ (JAVA-003 rule 5): the program's, the dependencies'
        // and the Maven jars.
        std::map<std::string, std::string> names;  // lib name -> what it is
        auto add = [&](const std::string& lib, const std::string& what) -> std::optional<std::string> {
            if (auto [it, added] = names.emplace(lib, what); !added) {
                return std::format("the task \"{}\" puts two jars named {} in its program's lib/{}/: {} and {}", ctx.task_name, lib, name, it->second, what);
            }
            return std::nullopt;
        };
        for (const auto& j : getList(f, "jar")) {
            c.inputs.push_back(j);
            const std::string lib = filepath::Base(j.text).str();
            if (auto e = add(lib, std::format("the jar of the task \"{}\"", ctx.task_name))) return *e;
            c.run.push_back(text("--lib=" + lib));
            c.run.push_back(withPath("", j));
        }
        for (const auto& j : getList(f, "jars")) {
            c.inputs.push_back(j);
            const std::string lib = filepath::Base(j.text).str();
            if (auto e = add(lib, std::format("the jar of the task \"{}\"", producerTask(j)))) return *e;
            c.run.push_back(text("--lib=" + lib));
            c.run.push_back(withPath("", j));
        }
        for (const auto& k : getStrings(f, MavenJarsField)) {
            auto coord = ParseKey(k);
            if (!coord) continue;
            const std::string lib = LibName(*coord);
            if (auto e = add(lib, std::format("the Maven artifact {}", k))) return *e;
            c.run.push_back(text("--lib=" + lib));
            c.run.push_back(withPlaceholder("", RepositoryPlaceholder, "/" + coord->JarPath()));
        }
        // Each jar of lib/<name>/ an output of its own, so that the lib
        // artifact and a tool's directory hold them (DSL-008).
        for (const auto& [lib, _] : names) c.outputs.push_back("lib/" + name + "/" + lib);
        return c;
    }
    if (kind == "java.list" || kind == "java.test") {
        c.run.push_back(withPlaceholder("", HelperPlaceholder));
        if (kind == "java.list") {
            c.outputs.push_back("java.list");
            c.run.push_back(text("list"));
            c.run.push_back(withPlaceholder("--listing=", "out", "/java.list"));
        } else {
            const std::string cls = getString(f, "class");
            c.outputs.push_back(reportOf(cls));
            c.run.push_back(text("test"));
            c.run.push_back(withPlaceholder("--report=", "out", "/" + c.outputs.front()));
            if (!cls.empty()) c.run.push_back(text("--class=" + cls));
        }
        testArgs(c, f);
        return c;
    }
    return std::format("there is no primitive named \"{}\"", kind);
}

std::variant<std::vector<cmake::native::CreatedJob>, std::string> CreatedJobs(const dsl::DeclaredJob& list, const std::string& listing) {
    std::vector<std::string> classes;
    std::set<std::string> seen;
    for (std::size_t k = 0; k < listing.size();) {
        std::size_t nl = listing.find('\n', k);
        std::string l = listing.substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? listing.size() : nl + 1;
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (!l.empty() && seen.insert(l).second) classes.push_back(l);
    }
    std::vector<cmake::native::CreatedJob> out;
    for (const auto& cls : classes) {
        FieldValues f = list.fields;
        f["class"] = Value::String(cls);
        // A class's tests: the filter and tags would select among them as
        // the listing did, so they stay.
        auto cmd = java::Translate("java.test", f, Context{});
        if (auto* e = std::get_if<std::string>(&cmd)) return std::format("{}: {}", list.id, *e);
        auto& command = std::get<Command>(cmd);
        cmake::native::CreatedJob cj;
        dsl::DeclaredJob& j = cj.job;
        j.id = std::format("{}.{}", list.id, out.size());
        j.kind = "java.test";
        j.rule = list.rule;
        j.file = list.file;
        j.pos = list.pos;
        j.tools = list.tools;
        j.hosts = list.hosts;
        j.caps = list.caps;
        j.keep_going = list.keep_going;
        // Its inputs are the list job's: the jars and the java.artifacts
        // job's directory.
        j.inputs = list.inputs;
        j.outputs = std::move(command.outputs);
        j.run = std::move(command.run);
        j.files = std::move(command.files);
        j.fields = std::move(f);
        j.resources = list.resources;
        cj.label = cls;
        out.push_back(std::move(cj));
    }
    return out;
}

std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report, const std::string& output) {
    auto withOutput = [&](std::string head) {
        std::string out = output;
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
        return out.empty() ? head : head + ":\n" + out;
    };
    if (job.kind == "java.compile") return withOutput(std::format("javac exited with code {}", exit_code));
    if (job.kind == "java.bin") return withOutput(std::format("the program's layout failed with code {}", exit_code));
    if (job.kind == "java.list") return withOutput(std::format("the JUnit console launcher's discover exited with code {}", exit_code));
    if (!report) return withOutput(std::format("the JUnit console launcher exited with code {} and wrote no report", exit_code));
    auto parsed = cxx::googletest::ParseReport(*report);
    if (auto* e = std::get_if<std::string>(&parsed)) return std::format("the JUnit console launcher exited with code {}, and its report can't be read: {}", exit_code, *e);
    std::string failed;
    for (const auto& s : std::get<std::vector<cxx::googletest::Suite>>(parsed)) {
        for (const auto& t : s.cases) {
            if (t.failed) failed += (failed.empty() ? "" : ", ") + cxx::googletest::FullName(t);
        }
    }
    if (failed.empty()) return withOutput(std::format("the JUnit console launcher exited with code {}, and its report names no failed test", exit_code));
    return "tests failed: " + failed;
}

}  // namespace jolt::java
