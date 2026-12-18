#include "docs/docs.hpp"

#include "python/packages.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <set>

namespace jolt::docs {

using cxx::Command;
using cxx::Context;
using cxx::FieldDecl;
using cxx::FieldValues;
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

namespace {

ValueType str() { return ValueType::Of(ValueType::Kind::string); }
ValueType path() { return ValueType::Of(ValueType::Kind::path); }
ValueType paths() { return ValueType::ListOf(path()); }
ValueType boolean() { return ValueType::Of(ValueType::Kind::boolean); }

FieldDecl field(std::string name, ValueType type, bool required = false, bool directory = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    d.directory = directory;
    return d;
}

const std::vector<FieldDecl> mkdocsFields = {field("config", path(), true), field("docs", path(), true, true), field("data", paths())};
const std::vector<FieldDecl> doxygenFields = {field("doxyfile", path(), true),
                                              field("inputs", paths(), true),
                                              field("data", paths()),
                                              field("overrides", ValueType::MapOf(str())),
                                              field("warnings_as_errors", boolean()),
                                              field("xml", boolean())};
const std::vector<FieldDecl> noFields;

constexpr std::string_view mkdocsRunner = R"py(# Jolt runs MkDocs with this script (DOCS-001), as python -m mkdocs
# build does, in the directory of the configuration file, with docs_dir
# set to the task's documentation directory in place of the
# configuration's.
#   jolt-mkdocs.py <docs> build --strict --config-file <config> --site-dir <site>
import os
import sys

docs = sys.argv[1]
args = sys.argv[2:]
os.chdir(os.path.dirname(args[args.index("--config-file") + 1]))

from mkdocs import config

load_config = config.load_config


def load_with_docs(*a, **kw):
    kw["docs_dir"] = docs
    return load_config(*a, **kw)


config.load_config = load_with_docs

from mkdocs.__main__ import cli

cli(args=args, prog_name="mkdocs")
)py";

const Value* get(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    return it == f.end() ? nullptr : &it->second;
}
std::vector<Value> getList(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    if (!v) return {};
    if (v->kind == Value::Kind::list) return std::vector<Value>(v->items.begin(), v->items.end());
    return {*v};
}
bool getBool(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    return v && v->b;
}

Value text(std::string s) { return Value::String(std::move(s)); }

// An argument or line built from text, placeholders and paths.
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

// The tags rule.doxygen sets (DOCS-002 rule 3), but HAVE_DOT.
const std::set<std::string>& joltTags() {
    static const std::set<std::string> tags = {"INPUT",          "RECURSIVE",       "OUTPUT_DIRECTORY", "GENERATE_HTML", "HTML_OUTPUT",
                                               "GENERATE_XML",   "XML_OUTPUT",      "GENERATE_LATEX",   "GENERATE_RTF",  "GENERATE_MAN",
                                               "GENERATE_DOCBOOK", "WARN_LOGFILE",  "WARN_AS_ERROR",    "FULL_PATH_NAMES", "STRIP_FROM_PATH",
                                               "NUM_PROC_THREADS", "TIMESTAMP",     "HTML_TIMESTAMP",   "DOT_PATH"};
    return tags;
}

bool tagName(const std::string& key) {
    if (key.empty()) return false;
    return std::all_of(key.begin(), key.end(), [](char ch) { return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_'; });
}

// A path in a Doxyfile, quoted: the expanded path may hold spaces.
Value quotedPath(const std::string& tag, const std::string& op, const Value& p) {
    return arg().text(tag + " " + op + " \"").path(p).text("\"").v;
}

std::variant<Command, std::string> mkdocs(const FieldValues& f, const Context& ctx) {
    Command c;
    const Value* config = get(f, "config");
    const Value* docs = get(f, "docs");
    if (!config || !docs) return std::format("the task \"{}\": a mkdocs.build job needs config and docs", ctx.task_name);
    // Its inputs: config, every file below docs and data (DOCS-001 rule 2).
    c.inputs.push_back(*config);
    if (docs->producer.empty() && ctx.files_below) {
        for (const auto& p : ctx.files_below(docs->text)) c.inputs.push_back(Value::Path(p));
    } else {
        c.inputs.push_back(*docs);
    }
    for (const auto& d : getList(f, "data")) c.inputs.push_back(d);
    c.outputs.push_back("html/");
    // The toolchain's interpreter, without the user's site directory and
    // without writing bytecode, but with the environment's PYTHONHASHSEED
    // (rule 5), which -I would ignore.
    c.run.push_back(arg().placeholder(python::InterpreterPlaceholder).v);
    c.run.push_back(text("-s"));
    c.run.push_back(text("-B"));
    c.run.push_back(arg().placeholder("tmp").text(std::string("/") + MkdocsRunnerFile).v);
    c.run.push_back(arg().path(*docs).v);
    for (const char* a : {"build", "--strict", "--config-file"}) c.run.push_back(text(a));
    c.run.push_back(arg().path(*config).v);
    c.run.push_back(text("--site-dir"));
    c.run.push_back(arg().placeholder("out").text("/html").v);
    c.files.emplace_back(MkdocsRunnerFile, linesOf(mkdocsRunner));
    return c;
}

std::variant<Command, std::string> doxygen(const FieldValues& f, const Context& ctx) {
    Command c;
    const Value* doxyfile = get(f, "doxyfile");
    if (!doxyfile) return std::format("the task \"{}\": a doxygen job needs doxyfile", ctx.task_name);
    const auto inputs = getList(f, "inputs");
    if (inputs.empty()) return std::format("the task \"{}\" uses rule.doxygen with no inputs: set doxygen.inputs to the files doxygen documents", ctx.task_name);
    // Its inputs: doxyfile, inputs and data (DOCS-002 rule 2).
    c.inputs.push_back(*doxyfile);
    for (const auto& p : inputs) c.inputs.push_back(p);
    for (const auto& d : getList(f, "data")) c.inputs.push_back(d);
    const bool xml = getBool(f, "xml");
    c.outputs.push_back("html/");
    if (xml) c.outputs.push_back("xml/");
    c.hosts = {"doxygen"};
    c.run = {arg().placeholder("host.doxygen").v, arg().placeholder("tmp").text(std::string("/") + DoxyfileName).v};
    // The Doxyfile, its overrides, then the tags Jolt sets, which take
    // precedence (rule 3).
    std::vector<Value> lines;
    lines.push_back(text("# Written by Jolt for rule.doxygen (DOCS-002): the task's Doxyfile, its overrides, then the tags Jolt sets."));
    lines.push_back(quotedPath("@INCLUDE", "=", *doxyfile));
    if (const Value* o = get(f, "overrides")) {
        for (const auto& [k, v] : o->entries) lines.push_back(text(std::format("{} = {}", k, v.Plain())));
    }
    for (std::size_t k = 0; k < inputs.size(); ++k) lines.push_back(quotedPath("INPUT", k == 0 ? "=" : "+=", inputs[k]));
    auto set = [&](const std::string& tag, const std::string& value) { lines.push_back(text(value.empty() ? tag + " =" : tag + " = " + value)); };
    set("RECURSIVE", "NO");
    lines.push_back(arg().text("OUTPUT_DIRECTORY = \"").placeholder("out").text("\"").v);
    set("GENERATE_HTML", "YES");
    set("HTML_OUTPUT", "html");
    set("GENERATE_XML", xml ? "YES" : "NO");
    set("XML_OUTPUT", "xml");
    for (const char* t : {"GENERATE_LATEX", "GENERATE_RTF", "GENERATE_MAN", "GENERATE_DOCBOOK"}) set(t, "NO");
    set("WARN_LOGFILE", "");
    set("WARN_AS_ERROR", getBool(f, "warnings_as_errors") ? "FAIL_ON_WARNINGS" : "NO");
    set("FULL_PATH_NAMES", "YES");
    // The root of the task's workspace as the job sees it (CXX-001 rule 2).
    lines.push_back(arg().text("STRIP_FROM_PATH = \"").placeholder("ws").text(ctx.workspace_dir.empty() ? std::string() : "/" + ctx.workspace_dir).text("\"").v);
    set("NUM_PROC_THREADS", "1");
    lines.push_back(arg().placeholder(TimestampPlaceholder).text(" = NO").v);
    if (getBool(f, DotField)) {
        lines.push_back(arg().text("DOT_PATH = \"").placeholder("host.dot").text("\"").v);
        // doxygen runs dot through /bin/sh.
        c.system_programs = {"/bin/sh"};
    } else {
        set("HAVE_DOT", "NO");
    }
    c.files.emplace_back(DoxyfileName, std::move(lines));
    return c;
}

// The leading release numbers of a version: 1.9.8 of "1.9.8 (c2fe5c...)".
std::vector<int> releaseOf(const std::string& version) {
    std::vector<int> out;
    std::size_t k = 0;
    while (k < version.size() && !std::isdigit(static_cast<unsigned char>(version[k]))) ++k;
    while (k < version.size() && std::isdigit(static_cast<unsigned char>(version[k]))) {
        int n = 0;
        while (k < version.size() && std::isdigit(static_cast<unsigned char>(version[k]))) n = n * 10 + (version[k++] - '0');
        out.push_back(n);
        if (k < version.size() && version[k] == '.') ++k;
        else break;
    }
    return out;
}

std::string trimmed(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
}

}  // namespace

bool IsPrimitive(const std::string& kind) { return kind == "mkdocs.build" || kind == "doxygen"; }

bool IsMkdocs(const std::string& kind) { return kind == "mkdocs.build"; }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "mkdocs.build") return mkdocsFields;
    if (kind == "doxygen") return doxygenFields;
    return noFields;
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& fields, const Context& ctx) {
    if (kind == "mkdocs.build") return mkdocs(fields, ctx);
    if (kind == "doxygen") return doxygen(fields, ctx);
    return std::format("there is no primitive named \"{}\"", kind);
}

std::string_view MkdocsRunner() { return mkdocsRunner; }

std::string TimestampTag(const std::string& version_output) {
    auto v = releaseOf(version_output);
    while (v.size() < 3) v.push_back(0);
    const bool newer = v[0] > 1 || (v[0] == 1 && (v[1] > 9 || (v[1] == 9 && v[2] >= 8)));
    return newer ? "TIMESTAMP" : "HTML_TIMESTAMP";
}

bool SetsTag(const std::string& tag, bool dot) { return joltTags().contains(tag) || (tag == "HAVE_DOT" && !dot); }

std::optional<FieldError> CheckDoxygen(const FieldValues& fields, const std::string& task, const std::function<std::string(const std::string&)>& names) {
    auto name = [&](const std::string& f) { return names ? names(f) : f; };
    const bool dot = getBool(fields, DotField);
    if (const Value* o = get(fields, "overrides")) {
        for (const auto& [k, v] : o->entries) {
            if (!tagName(k)) {
                return FieldError{"overrides",
                                  std::format("the task \"{}\": {} sets \"{}\", which isn't a Doxyfile tag: a tag's name is upper-case letters, digits "
                                              "and _, as PROJECT_NUMBER",
                                              task, name("overrides"), k),
                                  k};
            }
            if (SetsTag(k, dot)) {
                return FieldError{"overrides",
                                  std::format("the task \"{}\": {} sets {}, which rule.doxygen sets itself", task, name("overrides"), k), k};
            }
        }
    }
    return std::nullopt;
}

std::size_t DoxygenWarnings(const std::string& output) {
    std::size_t n = 0;
    for (std::size_t at = 0; at < output.size();) {
        std::size_t nl = output.find('\n', at);
        if (nl == std::string::npos) nl = output.size();
        std::string_view line(output.data() + at, nl - at);
        // With WARN_AS_ERROR, doxygen reports its warnings as errors.
        if (line.find("warning:") != std::string_view::npos || line.find("error:") != std::string_view::npos) ++n;
        at = nl + 1;
    }
    return n;
}

std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::string& output) {
    if (job.kind == "mkdocs.build") {
        // MkDocs's warnings and errors, as it printed them (DOCS-001 rule 4).
        std::string said;
        for (std::size_t at = 0; at < output.size();) {
            std::size_t nl = output.find('\n', at);
            if (nl == std::string::npos) nl = output.size();
            std::string line = output.substr(at, nl - at);
            if (line.starts_with("WARNING") || line.starts_with("ERROR") || line.starts_with("Aborted")) said += "\n" + line;
            at = nl + 1;
        }
        if (said.empty()) said = output.empty() ? std::string() : ":\n" + trimmed(output);
        else said = ":" + said;
        return std::format("mkdocs build --strict exited with status {}{}", exit_code, said);
    }
    const auto it = job.fields.find("warnings_as_errors");
    const bool strict = it != job.fields.end() && it->second.b;
    if (const std::size_t n = DoxygenWarnings(output); strict && n > 0) {
        return std::format("doxygen reported {} warning{}, which fail{} the job with warnings_as_errors = true", n, n == 1 ? "" : "s", n == 1 ? "s" : "");
    }
    return std::format("doxygen exited with status {}{}", exit_code, output.empty() ? std::string() : ":\n" + trimmed(output));
}

std::string WithFixedWorkspace(std::string text, const std::string& root) {
    const std::string fixed = "/jolt/ws";
    if (root.empty() || root == fixed) return text;
    for (std::size_t at = 0; (at = text.find(root, at)) != std::string::npos;) {
        // Only the root itself, or a path below it.
        const std::size_t end = at + root.size();
        const char next = end < text.size() ? text[end] : '\0';
        if (next == '/' || next == ']' || next == '"' || next == '<' || next == '\0' || next == '\'') {
            text.replace(at, root.size(), fixed);
            at += fixed.size();
        } else {
            at = end;
        }
    }
    return text;
}

bool RootedArtifact(const std::string& kind, const std::string& art) {
    if (kind == "mkdocs.build") return art == "html";
    if (kind == "doxygen") return art == "html" || art == "xml";
    return false;
}

std::string RootedPath(const std::string& art, const std::string& rel) {
    const std::string prefix = art + "/";
    if (rel == art || rel == prefix) return "";
    if (rel.starts_with(prefix)) return rel.substr(prefix.size());
    return rel;
}

std::optional<dsl::HostDef> FallbackHost(const std::string& name) {
    if (name != "doxygen" && name != "dot") return std::nullopt;
    dsl::HostDef h;
    h.name = name;
    h.file = "<docs>";
    // dot reads its plugins and their configuration from the lib directory
    // of its installation.
    h.evaluated_dirs = name == "dot" ? std::vector<std::string>{"../lib"} : std::vector<std::string>{};
    return h;
}

}  // namespace jolt::docs
