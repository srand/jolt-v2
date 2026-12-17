#include "python/pytest.hpp"
#include "files/paths.hpp"

#include "cxx/googletest.hpp"
#include "python/packages.hpp"

#include <gopp/path/filepath.hpp>

#include <cctype>
#include <algorithm>
#include <format>
#include <map>
#include <set>

namespace jolt::python {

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
ValueType paths() { return ValueType::ListOf(ValueType::Of(ValueType::Kind::path)); }

FieldDecl field(std::string name, ValueType type, bool required = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    return d;
}

const std::vector<FieldDecl> runFields = {field("sources", paths()), field("data", paths()), field("paths", paths()), field("filter", str()),
                                          field("markers", str()), field("file", str())};
const std::vector<FieldDecl> reportFields = {field("reports", paths(), true)};
const std::vector<FieldDecl> noFields;

constexpr std::string_view runner = R"py(# Jolt runs pytest with this script (PYTHON-002), as python -m pytest
# does: the working directory, the task's recipe directory, first on
# sys.path. With a listing, it writes the node ids of the tests pytest
# collects. pytest's exit status 5, no tests collected, isn't a failure.
#   jolt-pytest.py <listing or -> <pytest's arguments>...
import os
import sys

sys.path.insert(0, os.getcwd())
listing = sys.argv[1]
args = sys.argv[2:]

import pytest

plugins = []
if listing != "-":

    class Lister:
        def pytest_collection_finish(self, session):
            with open(listing, "w", encoding="utf-8") as f:
                for item in session.items:
                    f.write(item.nodeid + "\n")

    plugins.append(Lister())
    with open(listing, "w", encoding="utf-8"):
        pass
code = int(pytest.main(args, plugins=plugins))
sys.exit(0 if code == 5 else code)
)py";

const Value* get(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    return it == f.end() ? nullptr : &it->second;
}
std::string getString(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    return v ? v->Plain() : std::string();
}
std::vector<Value> getList(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    if (!v) return {};
    if (v->kind == Value::Kind::list) return std::vector<Value>(v->items.begin(), v->items.end());
    return {*v};
}

Value text(std::string s) { return Value::String(std::move(s)); }

// before${name}after, as one argument.
Value withPlaceholder(const std::string& before, const std::string& name, const std::string& after = {}) {
    Value v = Value::String("");
    if (!before.empty()) v.segments.push_back(Segment{Segment::Kind::text, before});
    v.segments.push_back(Segment{Segment::Kind::placeholder, name});
    if (!after.empty()) v.segments.push_back(Segment{Segment::Kind::text, after});
    return v;
}

std::vector<Value> linesOf(std::string_view s) {
    std::vector<Value> out;
    for (std::size_t at = 0; at < s.size();) {
        std::size_t nl = s.find('\n', at);
        if (nl == std::string_view::npos) nl = s.size();
        out.push_back(text(std::string(s.substr(at, nl - at))));
        at = nl + 1;
    }
    return out;
}

// The arguments of every pytest job: the interpreter, the runner and
// pytest's options.
void start(Command& c, const std::string& listing) {
    c.run.push_back(withPlaceholder("", InterpreterPlaceholder));
    c.run.push_back(text("-I"));
    c.run.push_back(text("-B"));
    c.run.push_back(withPlaceholder("", "tmp", std::string("/") + RunnerFile));
    c.run.push_back(listing.empty() ? text("-") : withPlaceholder("", "out", "/" + listing));
    for (const char* a : {"-p", "no:cacheprovider", "--rootdir=.", "-o", "junit_family=xunit1"}) c.run.push_back(text(a));
    c.files.emplace_back(RunnerFile, linesOf(runner));
}

void selection(Command& c, const FieldValues& f) {
    if (std::string k = getString(f, "filter"); !k.empty()) {
        c.run.push_back(text("-k"));
        c.run.push_back(text(k));
    }
    if (std::string m = getString(f, "markers"); !m.empty()) {
        c.run.push_back(text("-m"));
        c.run.push_back(text(m));
    }
}

// A report's name for the file it tests, or for the whole run.
std::string reportOf(const std::string& file) { return "pytest/" + (file.empty() ? std::string("all") : file) + ".report"; }

// The attributes of the start tag at the start of xml.
std::map<std::string, std::string> attributesOf(std::string_view xml) {
    std::map<std::string, std::string> out;
    std::size_t end = xml.find('>');
    std::string_view tag = xml.substr(0, end);
    std::size_t k = tag.find_first_of(" \t\r\n");
    while (k != std::string_view::npos && k < tag.size()) {
        while (k < tag.size() && std::isspace(static_cast<unsigned char>(tag[k]))) ++k;
        std::size_t eq = tag.find('=', k);
        if (eq == std::string_view::npos) break;
        std::string name(tag.substr(k, eq - k));
        while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.pop_back();
        std::size_t q = eq + 1;
        while (q < tag.size() && std::isspace(static_cast<unsigned char>(tag[q]))) ++q;
        if (q >= tag.size() || (tag[q] != '"' && tag[q] != '\'')) break;
        std::size_t close = tag.find(tag[q], q + 1);
        if (close == std::string_view::npos) break;
        std::string value(tag.substr(q + 1, close - q - 1));
        // The XML entities pytest writes in attributes.
        std::string unescaped;
        for (std::size_t i = 0; i < value.size(); ++i) {
            if (value[i] == '&') {
                std::size_t semi = value.find(';', i);
                std::string ent = semi == std::string::npos ? std::string() : value.substr(i + 1, semi - i - 1);
                const char* rep = ent == "amp" ? "&" : ent == "lt" ? "<" : ent == "gt" ? ">" : ent == "quot" ? "\"" : ent == "apos" ? "'" : nullptr;
                if (rep) {
                    unescaped += rep;
                    i = semi;
                    continue;
                }
            }
            unescaped += value[i];
        }
        out[name] = unescaped;
        k = close + 1;
    }
    return out;
}

}  // namespace

bool IsPytest(const std::string& kind) { return kind == "pytest.list" || kind == "pytest.test" || kind == "pytest.report"; }

bool RunsPytest(const std::string& kind) { return kind == "pytest.list" || kind == "pytest.test"; }

const std::vector<FieldDecl>& PytestFields(const std::string& kind) {
    if (RunsPytest(kind)) return runFields;
    if (kind == "pytest.report") return reportFields;
    return noFields;
}

std::string_view RunnerScript() { return runner; }

std::variant<Command, std::string> TranslatePytest(const std::string& kind, const FieldValues& f, const Context& ctx) {
    Command c;
    if (kind == "pytest.report") {
        for (const auto& r : getList(f, "reports")) c.inputs.push_back(r);
        c.outputs.push_back(ctx.task_name + ".xml");
        return c;
    }
    if (!RunsPytest(kind)) return std::format("there is no primitive named \"{}\"", kind);
    // The files of sources and data are its inputs (PYTHON-002 rule 2).
    auto sources = getList(f, "sources");
    if (sources.empty()) {
        return std::format("the task \"{}\" uses rule.pytest with no sources: set pytest.sources to its Python files, as glob(\"**/*.py\")", ctx.task_name);
    }
    for (const auto& s : sources) c.inputs.push_back(s);
    for (const auto& d : getList(f, "data")) c.inputs.push_back(d);
    const std::string file = getString(f, "file");
    if (kind == "pytest.list") {
        c.outputs.push_back("pytest.list");
        start(c, "pytest.list");
        c.run.push_back(text("--collect-only"));
        c.run.push_back(text("-q"));
    } else {
        const std::string report = reportOf(file);
        c.outputs.push_back(report);
        start(c, std::string());
        c.run.push_back(withPlaceholder("--junitxml=", "out", "/" + report));
    }
    selection(c, f);
    if (!file.empty()) {
        c.run.push_back(text(file));
        return c;
    }
    // paths, relative to the recipe directory, where pytest runs.
    auto targets = getList(f, "paths");
    if (!get(f, "paths")) targets = {Value::Path(ctx.task_dir.empty() ? std::string(".") : ctx.task_dir)};
    for (const auto& p : targets) {
        if (!p.producer.empty()) {
            return std::format("the task \"{}\": pytest.paths names {}, an output of another job; it names directories or files of the workspace", ctx.task_name,
                               p.text);
        }
        std::string rel = p.text.empty() ? std::string(".") : p.text;
        if (!ctx.task_dir.empty()) {
            auto [r, err] = filepath::Rel(ctx.task_dir, rel);
            if (!err) rel = r.str();
        }
        c.run.push_back(text(rel));
    }
    return c;
}

std::variant<std::vector<cmake::native::CreatedJob>, std::string> CreatedPytestJobs(const dsl::DeclaredJob& list, const std::string& listing) {
    // The test files, in the order of their first test.
    std::vector<std::string> files;
    std::set<std::string> seen;
    std::size_t k = 0;
    while (k < listing.size()) {
        std::size_t nl = listing.find('\n', k);
        std::string l = listing.substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? listing.size() : nl + 1;
        if (l.empty()) continue;
        std::string file = l.substr(0, l.find("::"));
        if (seen.insert(file).second) files.push_back(file);
    }
    std::vector<cmake::native::CreatedJob> out;
    for (const auto& file : files) {
        FieldValues f = list.fields;
        f["file"] = Value::String(file);
        auto cmd = TranslatePytest("pytest.test", f, Context{});
        if (auto* e = std::get_if<std::string>(&cmd)) return std::format("{}: {}", list.id, *e);
        auto& command = std::get<Command>(cmd);
        cmake::native::CreatedJob cj;
        dsl::DeclaredJob& j = cj.job;
        j.id = std::format("{}.{}", list.id, out.size());
        j.kind = "pytest.test";
        j.rule = list.rule;
        j.file = list.file;
        j.pos = list.pos;
        j.tools = list.tools;
        j.hosts = list.hosts;
        j.caps = list.caps;
        // Its inputs are the list job's: sources and data, and the
        // toolchain's environment (PYTHON-001 rule 9).
        j.inputs = list.inputs;
        j.outputs = std::move(command.outputs);
        j.run = std::move(command.run);
        j.files = std::move(command.files);
        j.fields = std::move(f);
        j.resources = list.resources;
        cj.label = file;
        out.push_back(std::move(cj));
    }
    return out;
}

std::vector<std::string> FailedNodeIds(const std::string& report) {
    std::vector<std::string> out;
    auto parsed = cxx::googletest::ParseReport(report);
    if (std::holds_alternative<std::string>(parsed)) return out;
    for (const auto& s : std::get<std::vector<cxx::googletest::Suite>>(parsed)) {
        for (const auto& c : s.cases) {
            if (!c.failed) continue;
            auto a = attributesOf(c.xml);
            std::string file = a["file"];
            std::string cls = a["classname"];
            std::string id;
            if (!file.empty()) {
                // The classes after the module, as pytest's node id has them.
                std::string module = file.ends_with(".py") ? file.substr(0, file.size() - 3) : file;
                std::replace(module.begin(), module.end(), '/', '.');
                id = file;
                if (cls.starts_with(module + ".")) {
                    std::string classes = cls.substr(module.size() + 1);
                    std::size_t at = 0;
                    while (at <= classes.size()) {
                        std::size_t dot = classes.find('.', at);
                        id += "::" + classes.substr(at, dot == std::string::npos ? std::string::npos : dot - at);
                        if (dot == std::string::npos) break;
                        at = dot + 1;
                    }
                }
            } else {
                id = cls;
            }
            id += "::" + a["name"];
            out.push_back(id);
        }
    }
    return out;
}

std::string PytestFailure(const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report, const std::string& output) {
    if (job.kind == "pytest.list") {
        std::string text = output;
        while (!text.empty() && (text.back() == '\n' || text.back() == ' ')) text.pop_back();
        return std::format("pytest --collect-only exited with status {}{}", exit_code, text.empty() ? std::string() : ":\n" + text);
    }
    const std::string file = [&] {
        auto it = job.fields.find("file");
        return it == job.fields.end() ? std::string() : it->second.Plain();
    }();
    const std::string where = file.empty() ? std::string() : " on " + file;
    if (!report) return std::format("pytest{} exited with status {} and wrote no report", where, exit_code);
    auto failed = FailedNodeIds(*report);
    if (failed.empty()) return std::format("pytest{} exited with status {}, and its report names no failed test", where, exit_code);
    std::string names;
    for (const auto& n : failed) names += (names.empty() ? "" : ", ") + n;
    return std::format("pytest{} failed: {}", where, names);
}

}  // namespace jolt::python
