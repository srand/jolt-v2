#include "node/primitives.hpp"
#include "node/npm.hpp"
#include "files/paths.hpp"

#include "cxx/googletest.hpp"

#include <algorithm>
#include <format>
#include <set>

namespace jolt::node {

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

const std::vector<FieldDecl> packagesFields = {field("dir", path(), true, true), field(RegistryField, str())};
const std::vector<FieldDecl> installFields = {field("dir", path(), true, true), field("packages", paths(), false, true), field("install_scripts", boolean())};
const std::vector<FieldDecl> runFields = {
    field("dir", path(), true, true), field("script", str(), true), field("args", strings()),       field("env", ValueType::MapOf(str())),
    field("workspace", str()),        field("outputs", strings()),  field("sources", paths()),      field("modules", paths(), false, true),
};
const std::vector<FieldDecl> testFields = {
    field("dir", path(), true, true), field("script", str()),  field("test_args", strings()), field("test_env", ValueType::MapOf(str())),
    field("workspace", str()),        field("sources", paths()), field("modules", paths(), false, true),
};
const std::vector<FieldDecl> reportFields = {field("reports", paths(), true)};
const std::vector<FieldDecl> noFields;

const Value* get(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    return it == f.end() ? nullptr : &it->second;
}
std::string getString(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    return v && v->kind != Value::Kind::none ? v->Plain() : std::string();
}
bool getBool(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    return v && v->b;
}
std::vector<Value> getList(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    if (!v || v->kind == Value::Kind::none) return {};
    if (v->kind != Value::Kind::list) return {*v};
    return {v->items.begin(), v->items.end()};
}

Value text(std::string s) { return Value::String(std::move(s)); }
Value withPath(std::string prefix, const Value& p, std::string suffix = {}) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::path, p.text, p.producer});
    if (!suffix.empty()) v.segments.push_back(Segment{Segment::Kind::text, std::move(suffix)});
    return v;
}
Value withPlaceholder(std::string prefix, std::string name, std::string suffix = {}) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::placeholder, std::move(name)});
    if (!suffix.empty()) v.segments.push_back(Segment{Segment::Kind::text, std::move(suffix)});
    return v;
}

// text with each ${junit} replaced by the report's path in ${out}, as one
// argument after prefix (NODE-003 rule 3).
Value withJunit(const std::string& prefix, const std::string& s, const std::string& report) {
    Value v = Value::String(prefix);
    std::size_t k = 0;
    while (true) {
        std::size_t at = s.find(JunitText, k);
        std::string part = s.substr(k, at == std::string::npos ? std::string::npos : at - k);
        if (!part.empty()) v.segments.push_back(Segment{Segment::Kind::text, part});
        if (at == std::string::npos) break;
        v.segments.push_back(Segment{Segment::Kind::placeholder, "out"});
        v.segments.push_back(Segment{Segment::Kind::text, "/" + report});
        k = at + std::string_view(JunitText).size();
    }
    if (v.segments.empty()) v.segments.push_back(Segment{Segment::Kind::text, ""});
    return v;
}

// A workspace path relative to dir ("" for the workspace's root), or
// nothing if it isn't below it.
std::optional<std::string> relativeTo(const std::string& p, const std::string& dir) {
    if (dir.empty() || dir == ".") return p;
    if (p == dir) return std::string(".");
    if (p.starts_with(dir + "/")) return p.substr(dir.size() + 1);
    return std::nullopt;
}

std::string joined(const std::string& dir, const std::string& rel) {
    if (dir.empty() || dir == ".") return rel;
    return rel.empty() || rel == "." ? dir : dir + "/" + rel;
}

// Whether a relative path stays below its directory, without "..".
bool plainRelative(const std::string& p) {
    if (p.empty() || p.starts_with("/") || p.starts_with("\\") || (p.size() > 1 && p[1] == ':')) return false;
    for (std::size_t k = 0; k <= p.size();) {
        std::size_t s = p.find('/', k);
        if (s == std::string::npos) s = p.size();
        if (p.substr(k, s - k) == "..") return false;
        k = s + 1;
    }
    return true;
}

bool inNodeModules(const std::string& rel) { return rel == "node_modules" || rel.starts_with("node_modules/") || rel.find("/node_modules/") != std::string::npos; }

// Whether a path segment matches a workspace pattern's segment, with *.
bool segmentMatches(std::string_view pat, std::string_view s) {
    if (pat == "*") return !s.empty();
    std::size_t star = pat.find('*');
    if (star == std::string_view::npos) return pat == s;
    std::string_view before = pat.substr(0, star), after = pat.substr(star + 1);
    return s.size() >= before.size() + after.size() && s.starts_with(before) && s.ends_with(after);
}

std::vector<std::string> split(const std::string& p) {
    std::vector<std::string> out;
    for (std::size_t k = 0; k <= p.size();) {
        std::size_t s = p.find('/', k);
        if (s == std::string::npos) s = p.size();
        if (s > k && p.substr(k, s - k) != ".") out.push_back(p.substr(k, s - k));
        k = s + 1;
    }
    return out;
}

bool patternMatches(const std::vector<std::string>& pat, std::size_t i, const std::vector<std::string>& parts, std::size_t j) {
    if (i == pat.size()) return j == parts.size();
    if (pat[i] == "**") {
        for (std::size_t k = j; k <= parts.size(); ++k) {
            if (patternMatches(pat, i + 1, parts, k)) return true;
        }
        return false;
    }
    return j < parts.size() && segmentMatches(pat[i], parts[j]) && patternMatches(pat, i + 1, parts, j + 1);
}

// The directories of the npm workspaces that dir's package.json names,
// relative to dir, sorted: a pattern with * matches the directories below
// dir that hold a package.json, outside node_modules (NODE-001 rule 7).
std::variant<std::vector<std::string>, std::string> workspaceDirs(const std::string& dir, const Context& ctx) {
    std::vector<std::string> out;
    if (!ctx.read_file) return out;
    const std::string pj = joined(dir, "package.json");
    auto text = ctx.read_file(pj);
    if (!text) return out;  // the job fails without it
    auto ws = Workspaces(*text);
    if (auto* e = std::get_if<std::string>(&ws)) return std::format("the task \"{}\": {}: {}", ctx.task_name, pj, *e);
    std::vector<std::string> below;
    bool listed = false;
    for (const auto& w : std::get<std::vector<std::string>>(ws)) {
        std::string p = w;
        while (p.starts_with("./")) p = p.substr(2);
        while (p.size() > 1 && p.ends_with("/")) p.pop_back();
        if (!plainRelative(p)) {
            return std::format("the task \"{}\": {} names the workspace \"{}\", which isn't below its directory {}", ctx.task_name, pj, w,
                               dir.empty() ? std::string(".") : dir);
        }
        if (p.find('*') == std::string::npos) {
            out.push_back(p);
            continue;
        }
        if (!listed && ctx.files_below) {
            for (const auto& f : ctx.files_below(dir.empty() ? "." : dir)) {
                auto rel = relativeTo(f, dir);
                if (rel && rel->ends_with("/package.json") && !inNodeModules(*rel)) below.push_back(rel->substr(0, rel->size() - 13));
            }
            listed = true;
        }
        const auto pat = split(p);
        for (const auto& d : below) {
            if (patternMatches(pat, 0, split(d), 0)) out.push_back(d);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// The helper's start: its mode, node, npm and the directories of the job.
void start(Command& c, const std::string& mode) {
    c.run.push_back(withPlaceholder("", HelperPlaceholder));
    c.run.push_back(text(mode));
    c.run.push_back(withPlaceholder("--node=", NodePlaceholder));
    c.run.push_back(withPlaceholder("--npm=", NpmPlaceholder));
    c.run.push_back(withPlaceholder("--out=", "out"));
    c.run.push_back(withPlaceholder("--tmp=", "tmp"));
    c.run.push_back(withPlaceholder("--files=", "tmp", std::string("/") + FilesFile));
}

// The list of the files the helper copies, relative to dir: each workspace
// path and the path to it.
std::vector<Value> fileLines(const std::vector<std::pair<std::string, Value>>& files) {
    std::vector<Value> out;
    for (const auto& [rel, p] : files) out.push_back(withPath(rel + "\t", p));
    return out;
}

std::variant<Command, std::string> install(const FieldValues& f, const Context& ctx) {
    const Value* dirValue = get(f, "dir");
    const std::string dir = dirValue ? dirValue->text : ctx.task_dir;
    auto wss = workspaceDirs(dir, ctx);
    if (auto* e = std::get_if<std::string>(&wss)) return *e;
    Command c;
    // Its inputs: package.json and package-lock.json of dir and the
    // package.json of each workspace (NODE-001 rule 7).
    std::vector<std::pair<std::string, Value>> files = {{"package.json", Value::Path(joined(dir, "package.json"))},
                                                        {"package-lock.json", Value::Path(joined(dir, "package-lock.json"))}};
    c.outputs.push_back("node_modules/");
    for (const auto& w : std::get<std::vector<std::string>>(wss)) {
        files.emplace_back(w + "/package.json", Value::Path(joined(dir, w + "/package.json")));
        c.outputs.push_back(w + "/node_modules/");
    }
    for (const auto& [rel, p] : files) c.inputs.push_back(p);
    start(c, "install");
    for (const auto& p : getList(f, "packages")) {
        c.inputs.push_back(p);
        c.run.push_back(withPath("--cache=", p));
    }
    for (const auto& o : c.outputs) c.run.push_back(text("--modules=" + o.substr(0, o.size() - 1)));
    // Install scripts, still without network, with the C/C++ toolchain and
    // node's headers, which the executor sets in the job's environment
    // (NODE-001 rule 8): they run through /bin/sh.
    if (getBool(f, "install_scripts")) {
        c.run.push_back(text("--scripts"));
        c.system_programs.push_back("/bin/sh");
    }
    c.files.emplace_back(FilesFile, fileLines(files));
    return c;
}

// npm.run's and npm.test's common part: the copy of dir with its sources
// and node_modules directories (NODE-002 rule 2).
std::variant<Command, std::string> runOrTest(const std::string& kind, const FieldValues& f, const Context& ctx) {
    const bool test = kind == "npm.test";
    const Value* dirValue = get(f, "dir");
    const std::string dir = dirValue ? dirValue->text : ctx.task_dir;
    const std::string shownDir = dir.empty() ? std::string(".") : dir;
    std::string script = getString(f, "script");
    if (test && script.empty()) script = "test";
    if (script.empty()) return std::format("the task \"{}\" uses rule.npm.run without npm.script, the script of package.json to run", ctx.task_name);
    const std::string workspace = getString(f, "workspace");
    if (!workspace.empty() && !plainRelative(workspace)) {
        return std::format("the task \"{}\" names the workspace \"{}\", which isn't below {}", ctx.task_name, workspace, shownDir);
    }
    Command c;
    // The outputs, relative to dir or to the workspace's directory.
    std::vector<std::string> outputs;
    if (!test) {
        for (const auto& o : getList(f, "outputs")) {
            std::string p = o.Plain();
            while (p.starts_with("./")) p = p.substr(2);
            if (!plainRelative(p)) {
                return std::format("the task \"{}\" has the output \"{}\" in npm.outputs, which isn't a path below {}", ctx.task_name, o.Plain(),
                                   workspace.empty() ? shownDir : joined(dir, workspace));
            }
            outputs.push_back(p);
        }
        if (outputs.empty()) {
            return std::format("the task \"{}\" uses rule.npm.run with no npm.outputs: list the files and directories the script \"{}\" writes, a "
                               "directory ending with \"/\", as [\"dist/\"]",
                               ctx.task_name, script);
        }
        c.outputs = outputs;
    } else {
        c.outputs.push_back("npm/" + (workspace.empty() ? std::string("all") : workspace) + ".report");
    }
    // The sources: every file below dir but its node_modules directories
    // and the outputs, unless sources lists them (NODE-002 rule 1).
    std::vector<Value> sources = getList(f, "sources");
    if (sources.empty() && ctx.files_below) {
        const std::string outBase = workspace.empty() ? std::string() : workspace + "/";
        for (const auto& p : ctx.files_below(shownDir)) {
            auto rel = relativeTo(p, dir);
            if (!rel || inNodeModules(*rel)) continue;
            bool output = false;
            for (const auto& o : outputs) {
                const std::string at = outBase + o;
                if (at.ends_with("/") ? rel->starts_with(at) : (*rel == at || rel->starts_with(at + "/"))) output = true;
            }
            if (!output) sources.push_back(Value::Path(p));
        }
    }
    std::vector<std::pair<std::string, Value>> files;
    for (const auto& s : sources) {
        if (!s.producer.empty()) {
            return std::format("the task \"{}\" lists {} in npm.sources, an output of another job; it lists files of the workspace below {}", ctx.task_name,
                               s.text, shownDir);
        }
        auto rel = relativeTo(s.text, dir);
        if (!rel || *rel == ".") {
            return std::format("the task \"{}\" lists \"{}\" in npm.sources, which isn't below its npm.dir {}", ctx.task_name, s.text, shownDir);
        }
        c.inputs.push_back(s);
        files.emplace_back(*rel, s);
    }
    start(c, test ? "test" : "run");
    for (const auto& m : getList(f, "modules")) {
        c.inputs.push_back(m);
        std::string rel = m.text;
        while (rel.ends_with("/")) rel.pop_back();
        c.run.push_back(withPath("--module=" + rel + "=", m));
    }
    c.run.push_back(text("--script=" + script));
    if (!workspace.empty()) c.run.push_back(text("--workspace=" + workspace));
    if (test) {
        const std::string report = c.outputs.front();
        c.run.push_back(withPlaceholder("--report=", "out", "/" + report));
        c.run.push_back(text("--suite=" + (workspace.empty() ? ctx.task_name : workspace)));
        if (const Value* env = get(f, "test_env"); env && env->kind == Value::Kind::map) {
            for (const auto& [k, v] : env->entries) c.run.push_back(withJunit("--env=" + k + "=", v.Plain(), report));
        }
        c.run.push_back(text("--"));
        for (const auto& a : getList(f, "test_args")) c.run.push_back(withJunit("", a.Plain(), report));
    } else {
        for (const auto& o : outputs) c.run.push_back(text("--output=" + o));
        if (const Value* env = get(f, "env"); env && env->kind == Value::Kind::map) {
            for (const auto& [k, v] : env->entries) c.run.push_back(text("--env=" + k + "=" + v.Plain()));
        }
        c.run.push_back(text("--"));
        for (const auto& a : getList(f, "args")) c.run.push_back(text(a.Plain()));
    }
    // npm runs scripts with sh (NODE-002 rule 2).
    c.system_programs.push_back("/bin/sh");
    c.files.emplace_back(FilesFile, fileLines(files));
    return c;
}

std::string escapeAttr(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '"') out += "&quot;";
        else out += c;
    }
    return out;
}

}  // namespace

bool IsPrimitive(const std::string& kind) {
    return kind == "npm.packages" || kind == "npm.install" || kind == "npm.run" || kind == "npm.test" || kind == "npm.report";
}

bool RunsNode(const std::string& kind) { return kind == "npm.install" || kind == "npm.run" || kind == "npm.test"; }

bool RunsInstallScripts(const dsl::DeclaredJob& job) {
    if (job.kind != "npm.install") return false;
    auto it = job.fields.find("install_scripts");
    return it != job.fields.end() && it->second.b;
}

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "npm.packages") return packagesFields;
    if (kind == "npm.install") return installFields;
    if (kind == "npm.run") return runFields;
    if (kind == "npm.test") return testFields;
    if (kind == "npm.report") return reportFields;
    return noFields;
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& f, const Context& ctx) {
    if (kind == "npm.packages") {
        // Executes no command: Jolt fetches the tarballs package-lock.json
        // pins (NODE-001 rule 3).
        const Value* dirValue = get(f, "dir");
        const std::string dir = dirValue ? dirValue->text : ctx.task_dir;
        if (dirValue && !dirValue->producer.empty()) {
            return std::format("the task \"{}\": npm.dir names {}, an output of another job; it names a directory of the workspace", ctx.task_name,
                               dirValue->text);
        }
        Command c;
        c.inputs.push_back(Value::Path(joined(dir, "package-lock.json")));
        c.outputs.push_back(std::string(CacheDir) + "/");
        return c;
    }
    if (kind == "npm.install") return install(f, ctx);
    if (kind == "npm.run" || kind == "npm.test") return runOrTest(kind, f, ctx);
    if (kind == "npm.report") {
        Command c;
        for (const auto& r : getList(f, "reports")) c.inputs.push_back(r);
        c.outputs.push_back(ctx.task_name + ".xml");
        return c;
    }
    return std::format("there is no primitive named \"{}\"", kind);
}

std::string NormalizeReport(const std::string& xml, const std::string& suite) {
    // The testcases outside any testsuite element, in their order.
    std::vector<std::pair<std::size_t, std::size_t>> loose;  // [start, end)
    int depth = 0;
    std::size_t k = 0;
    while (true) {
        std::size_t lt = xml.find('<', k);
        if (lt == std::string::npos) break;
        if (xml.compare(lt, 4, "<!--") == 0) {
            std::size_t e = xml.find("-->", lt);
            k = e == std::string::npos ? xml.size() : e + 3;
            continue;
        }
        if (xml.compare(lt, 9, "<![CDATA[") == 0) {
            std::size_t e = xml.find("]]>", lt);
            k = e == std::string::npos ? xml.size() : e + 3;
            continue;
        }
        std::size_t gt = xml.find('>', lt);
        if (gt == std::string::npos) break;
        const bool selfClosing = xml[gt - 1] == '/';
        if (xml.compare(lt, 11, "<testsuite ") == 0 || xml.compare(lt, 11, "<testsuite>") == 0 || xml.compare(lt, 11, "<testsuite\t") == 0 ||
            xml.compare(lt, 12, "<testsuite\n") == 0) {
            if (!selfClosing) ++depth;
        } else if (xml.compare(lt, 12, "</testsuite>") == 0) {
            --depth;
        } else if (depth == 0 && (xml.compare(lt, 10, "<testcase ") == 0 || xml.compare(lt, 10, "<testcase>") == 0 || xml.compare(lt, 10, "<testcase\t") == 0 ||
                                  xml.compare(lt, 10, "<testcase\n") == 0)) {
            std::size_t end = gt + 1;
            if (!selfClosing) {
                std::size_t close = xml.find("</testcase>", gt);
                end = close == std::string::npos ? xml.size() : close + 11;
            }
            loose.emplace_back(lt, end);
            k = end;
            continue;
        }
        k = gt + 1;
    }
    if (loose.empty()) return xml;
    std::string cases;
    std::size_t failures = 0, skipped = 0;
    for (const auto& [b, e] : loose) {
        std::string c = xml.substr(b, e - b);
        if (c.find("<failure") != std::string::npos || c.find("<error") != std::string::npos) ++failures;
        if (c.find("<skipped") != std::string::npos) ++skipped;
        cases += "    " + c + "\n";
    }
    std::string out;
    std::size_t at = 0;
    for (const auto& [b, e] : loose) {
        out += xml.substr(at, b - at);
        at = e;
    }
    out += xml.substr(at);
    const std::string wrapped = std::format("  <testsuite name=\"{}\" tests=\"{}\" failures=\"{}\" skipped=\"{}\">\n{}  </testsuite>\n", escapeAttr(suite),
                                            loose.size(), failures, skipped, cases);
    std::size_t close = out.rfind("</testsuites>");
    if (close == std::string::npos) return out + wrapped;
    return out.substr(0, close) + wrapped + out.substr(close);
}

std::string MissingReport(const dsl::DeclaredJob& job) {
    std::string args;
    if (auto it = job.fields.find("test_args"); it != job.fields.end()) {
        for (const auto& a : it->second.items) args += (args.empty() ? "" : ", ") + std::format("\"{}\"", a.Plain());
    }
    const std::string report = job.outputs.empty() ? std::string() : job.outputs.front();
    return std::format("the test script exited with 0 but wrote no JUnit report to ${{out}}/{} (npm.test_args [{}]): the test framework must be told to "
                       "write its JUnit report there, the path in the environment variable JOLT_JUNIT; use a preset such as preset.npm.node_test or "
                       "preset.npm.vitest, or write \\${{junit}} in npm.test_args or npm.test_env",
                       report, args);
}

std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report, const std::string& output) {
    std::string out = output;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    // The helper's own error: its last line, after "jolt-npm: ".
    if (auto at = out.rfind("jolt-npm: "); at != std::string::npos && (at == 0 || out[at - 1] == '\n')) {
        std::string line = out.substr(at + 10);
        return line.substr(0, line.find('\n'));
    }
    auto withOutput = [&](std::string head) { return out.empty() ? head : head + ":\n" + out; };
    std::string workspace;
    if (auto it = job.fields.find("workspace"); it != job.fields.end() && !it->second.IsNone()) workspace = it->second.Plain();
    const std::string in = workspace.empty() ? std::string() : std::format(" in the workspace {}", workspace);
    if (job.kind == "npm.install") return withOutput(std::format("npm ci exited with code {}", exit_code));
    std::string script;
    if (auto it = job.fields.find("script"); it != job.fields.end() && !it->second.IsNone()) script = it->second.Plain();
    if (job.kind == "npm.test" && script.empty()) script = "test";
    if (job.kind == "npm.run") return std::format("the script \"{}\"{} exited with code {}", script, in, exit_code);
    if (!report) return std::format("the test script \"{}\"{} exited with code {} and wrote no JUnit report", script, in, exit_code);
    auto parsed = cxx::googletest::ParseReport(NormalizeReport(*report, workspace.empty() ? std::string("tests") : workspace));
    if (auto* e = std::get_if<std::string>(&parsed)) {
        return std::format("the test script \"{}\"{} exited with code {}, and its report can't be read: {}", script, in, exit_code, *e);
    }
    std::string failed;
    for (const auto& s : std::get<std::vector<cxx::googletest::Suite>>(parsed)) {
        for (const auto& t : s.cases) {
            if (t.failed) failed += (failed.empty() ? "" : ", ") + cxx::googletest::FullName(t);
        }
    }
    if (failed.empty()) return std::format("the test script \"{}\"{} exited with code {}, and its report names no failed test", script, in, exit_code);
    return std::format("tests failed{}: {}", in, failed);
}

}  // namespace jolt::node
