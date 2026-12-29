#include "cmake/testrun.hpp"

#include "cmake/native.hpp"
#include "cmake/ninja.hpp"
#include "cxx/fields.hpp"

#include <gopp/encoding/json.hpp>
#include <gopp/regexp.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <format>
#include <set>

namespace jolt::cmake::testrun {

using namespace rulefields;  // cxx/fields.hpp
using rulefields::paths;       // not the namespace jolt::paths

using cxx::Command;
using cxx::Context;
using cxx::FieldDecl;
using cxx::FieldValues;
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;
namespace json = gopp::json;

namespace {

// The fields the list and test_all jobs share: the build of the earlier use
// line (CMAKE-003 rule 1) and the params of rule 2.
std::vector<FieldDecl> common() {
    return {field("configured", paths(), true), field("imported", paths(), true), field("srcdir", path(), true, true), field("prefix_path", paths()),
            field("data", paths()),             field("build_files", strings())};
}
std::vector<FieldDecl> cmakeFields() {
    auto f = common();
    for (const char* n : {"regex", "exclude_regex", "labels", "exclude_labels"}) f.push_back(field(n, str()));
    return f;
}
std::vector<FieldDecl> mesonFields() {
    auto f = common();
    f.push_back(field("suites", strings()));
    f.push_back(field("exclude_suites", strings()));
    f.push_back(field("timeout_multiplier", ValueType::Of(ValueType::Kind::integer)));
    return f;
}
const std::vector<FieldDecl> cmakeListFields = cmakeFields();
const std::vector<FieldDecl> mesonListFields = mesonFields();
const std::vector<FieldDecl> reportFields = {field("reports", paths(), true)};
const std::vector<FieldDecl> noFields;

std::int64_t getInt(const FieldValues& f, const std::string& name, std::int64_t def) {
    const Value* v = get(f, name);
    return v && v->kind == Value::Kind::integer ? v->i : def;
}

// before${name}after, as one argument.
Value withPlaceholder(const std::string& before, const std::string& name, const std::string& after = {}) {
    Value v = Value::String("");
    if (!before.empty()) v.segments.push_back(Segment{Segment::Kind::text, before});
    v.segments.push_back(Segment{Segment::Kind::placeholder, name});
    if (!after.empty()) v.segments.push_back(Segment{Segment::Kind::text, after});
    return v;
}

// Whether a value names srcdir or a file or directory below it.
bool below(const Value& v, const Value& srcdir) {
    if (v.producer != srcdir.producer) return false;
    std::string base = srcdir.text;
    while (base.ends_with("/")) base.pop_back();
    if (base.empty() || base == ".") return true;
    std::string t = v.text;
    while (t.ends_with("/")) t.pop_back();
    return t == base || t.starts_with(base + "/");
}

// A path relative to the build directory that a test may name: not
// absolute, no '..' segment.
bool badBuildPath(const std::string& p) {
    if (p.empty() || p.starts_with("/") || (p.size() > 1 && p[1] == ':')) return true;
    std::size_t k = 0;
    while (k <= p.size()) {
        std::size_t slash = p.find('/', k);
        if (slash == std::string::npos) slash = p.size();
        if (p.substr(k, slash - k) == "..") return true;
        k = slash + 1;
    }
    return false;
}

std::string jsonText(const json::Value& v) {
    auto [b, err] = json::Marshal(v);
    return std::string(gopp::asStringView(b));
}
std::string jsonString(const json::Value& v) { return v.IsString() ? std::string(v.AsString()) : std::string(); }
std::vector<std::string> strs(const json::Value& v) {
    std::vector<std::string> out;
    if (v.IsString()) out.push_back(std::string(v.AsString()));
    if (v.IsArray()) {
        for (const auto& x : v.AsArray()) {
            if (x.IsString()) out.push_back(std::string(x.AsString()));
        }
    }
    return out;
}
json::Value jsonStrings(const std::vector<std::string>& v) {
    json::Value::array a;
    for (const auto& s : v) a.emplace_back(std::string_view(s));
    return json::Value(std::move(a));
}

std::string escape(std::string_view s) {
    std::string out;
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            default:
                // Control characters other than tab and newlines aren't XML.
                if (static_cast<unsigned char>(c) < 0x20 && c != '\n' && c != '\t' && c != '\r') out += '?';
                else out += c;
        }
    }
    return out;
}

// A report's file name for a test name.
std::string fileName(const std::string& name) {
    std::string out;
    for (char c : name) out += std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_' ? c : '_';
    if (out.empty() || out.starts_with(".")) out = "_" + out;
    return out;
}

bool matches(const std::string& expr, const std::string& s) {
    auto [re, err] = gopp::regexp::Compile(expr);
    if (err) return false;
    return re->MatchString(s);
}

// ---- reading a listing

// A test as Jolt runs it, read from ctest's or meson's listing.
struct Listed {
    std::string name;
    std::string label;  // how its job is named
    bool has_command = false;
    std::vector<std::string> command;
    Step step;
    std::vector<std::string> required_files;  // ctest's REQUIRED_FILES
    std::vector<std::string> fixtures_required, fixtures_setup, fixtures_cleanup;
    std::vector<std::string> depends_files;  // meson's depends, as file names
    bool disabled = false;
    double timeout = 0;  // 0: none
    std::int64_t processors = 0;
    bool serial = false;
    std::vector<std::string> locks;
    std::vector<std::string> suites;  // meson's, as project:suite
};

std::variant<std::vector<Listed>, std::string> readCtest(const std::string& text) {
    json::Value v;
    if (auto err = json::Unmarshal(text, &v)) return std::format("it isn't JSON: {}", std::string(err.Error()));
    if (!v.IsObject() || !v["tests"].IsArray()) return std::string("it has no tests");
    std::vector<Listed> out;
    for (const auto& t : v["tests"].AsArray()) {
        Listed l;
        l.name = jsonString(t["name"]);
        l.label = l.name;
        l.step.name = l.name;
        if (t["command"].IsArray()) {
            l.has_command = true;
            l.command = strs(t["command"]);
        }
        if (t["properties"].IsArray()) {
            for (const auto& p : t["properties"].AsArray()) {
                const std::string n = jsonString(p["name"]);
                const json::Value& val = p["value"];
                auto truthy = [&] {
                    if (val.IsBool()) return val.AsBool();
                    if (val.IsNumber()) return val.AsNumber() != 0;
                    std::string s = jsonString(val);
                    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                    return s == "1" || s == "ON" || s == "YES" || s == "TRUE" || s == "Y";
                };
                auto number = [&]() -> double {
                    if (val.IsNumber()) return val.AsNumber();
                    try {
                        return std::stod(jsonString(val));
                    } catch (...) {
                        return 0;
                    }
                };
                if (n == "WORKING_DIRECTORY") l.step.cwd = jsonString(val);
                else if (n == "ENVIRONMENT") l.step.env = strs(val);
                else if (n == "ENVIRONMENT_MODIFICATION") l.step.env_mod = strs(val);
                else if (n == "WILL_FAIL") l.step.will_fail = truthy();
                else if (n == "PASS_REGULAR_EXPRESSION") l.step.pass_regex = strs(val);
                else if (n == "FAIL_REGULAR_EXPRESSION") l.step.fail_regex = strs(val);
                else if (n == "SKIP_REGULAR_EXPRESSION") l.step.skip_regex = strs(val);
                else if (n == "SKIP_RETURN_CODE") l.step.skip_code = static_cast<int>(number());
                else if (n == "TIMEOUT") l.timeout = number();
                else if (n == "PROCESSORS") l.processors = static_cast<std::int64_t>(number());
                else if (n == "RUN_SERIAL") l.serial = truthy();
                else if (n == "RESOURCE_LOCK") l.locks = strs(val);
                else if (n == "DISABLED") l.disabled = truthy();
                else if (n == "REQUIRED_FILES") l.required_files = strs(val);
                else if (n == "FIXTURES_REQUIRED") l.fixtures_required = strs(val);
                else if (n == "FIXTURES_SETUP") l.fixtures_setup = strs(val);
                else if (n == "FIXTURES_CLEANUP") l.fixtures_cleanup = strs(val);
            }
        }
        out.push_back(std::move(l));
    }
    return out;
}

// Whether a suite name the params give selects a test's suite,
// project:suite (MESON-003 rule 2).
bool suiteMatches(const std::string& given, const std::string& full) {
    if (given == full) return true;
    auto colon = full.find(':');
    return colon != std::string::npos && given == full.substr(colon + 1);
}

std::variant<std::vector<Listed>, std::string> readMeson(const std::string& text, const std::string& targets) {
    json::Value v;
    if (auto err = json::Unmarshal(text, &v)) return std::format("it isn't JSON: {}", std::string(err.Error()));
    if (!v.IsArray()) return std::string("it isn't a list of tests");
    // Target ids to their files, for depends (MESON-003 rule 7).
    std::map<std::string, std::vector<std::string>> files;
    // The targets, then a line with each test's should_fail.
    std::string_view targetsText = targets, failsText;
    {
        std::string_view all = targets;
        while (!all.empty() && (all.back() == '\n' || all.back() == '\r')) all.remove_suffix(1);
        if (auto nl = all.rfind('\n'); nl != std::string_view::npos) {
            targetsText = all.substr(0, nl);
            failsText = all.substr(nl + 1);
        }
    }
    json::Value t;
    if (!targetsText.empty() && !json::Unmarshal(targetsText, &t) && t.IsArray()) {
        for (const auto& x : t.AsArray()) files[jsonString(x["id"])] = strs(x["filename"]);
    }
    json::Value fails;
    if (failsText.empty() || json::Unmarshal(failsText, &fails) || !fails.IsArray()) fails = json::Value();
    std::vector<Listed> out;
    for (const auto& x : v.AsArray()) {
        Listed l;
        l.name = jsonString(x["name"]);
        l.label = l.name;
        l.step.name = l.name;
        l.has_command = x["cmd"].IsArray() && x["cmd"].size() > 0;
        l.command = strs(x["cmd"]);
        if (x["env"].IsObject()) {
            for (const auto& [k, val] : x["env"].AsObject()) l.step.env.push_back(std::string(k) + "=" + jsonString(val));
        }
        l.step.cwd = jsonString(x["workdir"]);
        l.step.protocol = x["protocol"].IsString() ? jsonString(x["protocol"]) : std::string("exitcode");
        l.step.should_fail = x["should_fail"].IsBool() && x["should_fail"].AsBool();
        if (fails.IsArray() && out.size() < fails.size() && fails[out.size()].IsBool()) l.step.should_fail = fails[out.size()].AsBool();
        l.timeout = x["timeout"].IsNumber() ? x["timeout"].AsNumber() : 30;
        l.serial = x["is_parallel"].IsBool() && !x["is_parallel"].AsBool();
        l.suites = strs(x["suite"]);
        for (const auto& id : strs(x["depends"])) {
            if (auto it = files.find(id); it != files.end()) l.depends_files.insert(l.depends_files.end(), it->second.begin(), it->second.end());
        }
        out.push_back(std::move(l));
    }
    return out;
}

// The absolute paths below the fixed directories that a string names.
std::vector<std::string> namedPaths(const std::string& s) {
    std::vector<std::string> out;
    for (const char* dir : {native::SourceDir, native::BuildDir, native::DepsDir}) {
        const std::string d = dir;
        for (std::size_t at = s.find(d); at != std::string::npos; at = s.find(d, at + 1)) {
            // At the start of a token.
            if (at > 0 && std::string_view(" \t\"'=:;,").find(s[at - 1]) == std::string_view::npos) continue;
            std::size_t end = s.find_first_of(" \t\"':;,", at);
            std::string p = s.substr(at, end == std::string::npos ? std::string::npos : end - at);
            if (p != d && !p.starts_with(d + "/")) continue;
            // Clean: no trailing /, no . segments.
            while (p.ends_with("/")) p.pop_back();
            out.push_back(p);
        }
    }
    return out;
}

// A string of a listing made on Windows, with the paths of the job's drive
// at the fixed ones they stand for: J:\jolt\build\t.exe is
// /jolt/build/t.exe, which the job sees at J:/jolt/build/t.exe.
std::string offDrive(const std::string& s) {
    std::string out;
    for (std::size_t k = 0; k < s.size();) {
        auto sep = [&](std::size_t at) { return at < s.size() && (s[at] == '/' || s[at] == '\\'); };
        const bool starts = k == 0 || !std::isalnum(static_cast<unsigned char>(s[k - 1]));
        if (!starts || (s[k] != 'J' && s[k] != 'j') || k + 1 >= s.size() || s[k + 1] != ':' || !sep(k + 2) || s.compare(k + 3, 4, "jolt") != 0 || !sep(k + 7)) {
            out += s[k++];
            continue;
        }
        for (k += 2; k < s.size() && std::string_view(" \t\"';,").find(s[k]) == std::string_view::npos; ++k) out += s[k] == '\\' ? '/' : s[k];
    }
    return out;
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string forwardSlashes(std::string s) {
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

std::string relTo(const std::string& p, const std::string& dir) {
    if (p == dir) return "";
    return p.substr(dir.size() + 1);
}

}  // namespace

bool IsList(const std::string& kind) { return kind == "cmake.test_list" || kind == "meson.test_list"; }
bool IsTest(const std::string& kind) { return kind == "cmake.test" || kind == "meson.test"; }
bool IsAll(const std::string& kind) { return kind == "cmake.test_all" || kind == "meson.test_all"; }
bool IsReport(const std::string& kind) { return kind == "cmake.test_report" || kind == "meson.test_report"; }
bool IsPrimitive(const std::string& kind) { return IsList(kind) || IsTest(kind) || IsAll(kind) || IsReport(kind); }
std::string ToolOf(const std::string& kind) { return kind.substr(0, kind.find('.')); }

std::string ListingFile(const std::string& kind) { return ToolOf(kind) + ".list"; }
std::string KeptListingFile(const std::string& kind) { return ToolOf(kind) + KeptListingExt; }
std::string AllReportFile(const std::string& kind) { return ToolOf(kind) + ".report"; }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "cmake.test_list" || kind == "cmake.test_all") return cmakeListFields;
    if (kind == "meson.test_list" || kind == "meson.test_all") return mesonListFields;
    if (IsReport(kind)) return reportFields;
    return noFields;
}

std::optional<native::FieldError> Check(const std::string& kind, const FieldValues& f, const std::string& task,
                                        const std::function<std::string(const std::string&)>& names) {
    if (!IsList(kind) && !IsAll(kind)) return std::nullopt;
    auto name = [&](const std::string& n) { return names ? names(n) : n; };
    const std::string tool = ToolOf(kind);
    if (const Value* srcdir = get(f, "srcdir")) {
        for (const auto& d : getList(f, "data")) {
            if (below(d, *srcdir)) continue;
            return native::FieldError{"data", std::format("the task \"{}\": {} names {}, which isn't {}.srcdir ({}) or below it: the tests may read only "
                                                          "files of the project's source directory",
                                                          task, name("data"), d.String(), tool, srcdir->String())};
        }
    }
    for (const auto& b : getList(f, "build_files")) {
        if (!badBuildPath(b.Plain())) continue;
        return native::FieldError{"build_files", std::format("the task \"{}\": {} names \"{}\", which is {}: an entry is a path relative to the build "
                                                             "directory, without '..'",
                                                             task, name("build_files"), b.Plain(),
                                                             b.Plain().starts_with("/") || b.Plain().empty() ? "absolute or empty" : "outside it")};
    }
    if (const Value* m = get(f, "timeout_multiplier"); m && m->kind == Value::Kind::integer && m->i < 1) {
        return native::FieldError{"timeout_multiplier", std::format("the task \"{}\": {} is {}, less than 1", task, name("timeout_multiplier"), m->i)};
    }
    return std::nullopt;
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& f, const Context& ctx) {
    Command c;
    const std::string tool = ToolOf(kind);
    if (IsReport(kind)) {
        for (const auto& r : getList(f, "reports")) c.inputs.push_back(r);
        c.outputs.push_back(ctx.task_name + ".xml");
        return c;
    }
    if (IsTest(kind)) return std::format("{} jobs are created by the {}.test_list job", kind, tool);
    if (!IsList(kind) && !IsAll(kind)) return std::format("there is no primitive named \"{}\"", kind);
    for (const auto& v : getList(f, "configured")) c.inputs.push_back(v);
    if (c.inputs.empty()) return std::format("{} needs the configure job's build directory in configured", kind);
    for (const auto& v : getList(f, "imported")) c.inputs.push_back(v);
    c.system_programs = {"/bin/sh"};
    c.hosts = tool == "cmake" ? std::vector<std::string>{"cmake", "ctest"} : std::vector<std::string>{"meson", "ninja"};
    if (IsList(kind)) {
        // The listing, twice: one stands for the reports of the jobs it
        // creates, the other is kept for the report job (rule 9). On
        // Windows, which has no /bin/sh, one command line of cmd.exe, whose
        // /S takes the first and the last quote away and nothing else.
        const bool windows = ctx.exec_os == "windows";
        Value script = Value::String("");
        auto add = [&](const std::string& t) { script.segments.push_back(Segment{Segment::Kind::text, t}); };
        auto out = [&](const std::string& file) {
            add(" > \"");
            script.segments.push_back(Segment{Segment::Kind::placeholder, "out"});
            add("/" + file + "\"");
        };
        if (windows) {
            auto host = [&](const std::string& name) {
                add("\"");
                script.segments.push_back(Segment{Segment::Kind::placeholder, name});
                add("\"");
            };
            add("cmd.exe /D /S /C \"");
            if (tool == "cmake") {
                std::string filters;
                for (auto [name, opt] : {std::pair{"regex", "-R"}, std::pair{"exclude_regex", "-E"}, std::pair{"labels", "-L"}, std::pair{"exclude_labels", "-LE"}}) {
                    const std::string v = getString(f, name);
                    if (v.empty()) continue;
                    if (v.find_first_of("\"%\r\n") != std::string::npos) {
                        return std::format("the task \"{}\": {} has a character that a command line of cmd.exe can't pass on (\", % or a line break)", ctx.task_name, name);
                    }
                    // A backslash before the closing quote would escape it.
                    std::string tail;
                    for (std::size_t k = v.size(); k > 0 && v[k - 1] == '\\'; --k) tail += '\\';
                    filters += std::format(" {} \"{}{}\"", opt, v, tail);
                }
                for (const std::string& file : {ListingFile(kind), KeptListingFile(kind)}) {
                    if (file == KeptListingFile(kind)) add(" && ");
                    host("host.ctest");
                    add(" --show-only=json-v1" + filters);
                    out(file);
                }
            } else {
                host("host.meson");
                add(" introspect --tests");
                out(ListingFile(kind));
                add(" && ");
                host("host.meson");
                add(" introspect --tests");
                out(KeptListingFile(kind));
                add(" && ");
                host("host.meson");
                add(" introspect --targets");
                out(MesonTargetsFile);
                add(" && ");
                host("host.meson");
                add(" runpython -c \"import json, pickle; print(); print(json.dumps([bool(getattr(t, 'expected_fail', "
                    "getattr(t, 'should_fail', False))) for t in pickle.load(open('meson-private/meson_test_setup.dat', 'rb'))]))\"");
                add(" >> \"");
                script.segments.push_back(Segment{Segment::Kind::placeholder, "out"});
                add(std::string("/") + MesonTargetsFile + "\"");
            }
            add("\"");
            c.run = {std::move(script)};
        } else if (tool == "cmake") {
            add("\"$0\" --show-only=json-v1 \"$@\"");
            out(ListingFile(kind));
            add(" && \"$0\" --show-only=json-v1 \"$@\"");
            out(KeptListingFile(kind));
            c.run = {text("/bin/sh"), text("-c"), std::move(script), withPlaceholder("", "host.ctest")};
            // ctest's filters (CMAKE-003 rule 2).
            for (auto [name, opt] : {std::pair{"regex", "-R"}, std::pair{"exclude_regex", "-E"}, std::pair{"labels", "-L"}, std::pair{"exclude_labels", "-LE"}}) {
                if (std::string v = getString(f, name); !v.empty()) {
                    c.run.push_back(text(opt));
                    c.run.push_back(text(v));
                }
            }
        } else {
            add("\"$0\" introspect --tests");
            out(ListingFile(kind));
            add(" && \"$0\" introspect --tests");
            out(KeptListingFile(kind));
            add(" && \"$0\" introspect --targets");
            out(MesonTargetsFile);
            // Each test's should_fail, which introspect leaves out, from
            // the tests meson test runs, on a line of its own after the
            // targets (MESON-003 rule 5); expected_fail since Meson 1.11.
            add(" && \"$0\" runpython -c 'import json, pickle; print(); print(json.dumps([bool(getattr(t, \"expected_fail\", "
                "getattr(t, \"should_fail\", False))) for t in pickle.load(open(\"meson-private/meson_test_setup.dat\", \"rb\"))]))'");
            add(" >> \"");
            script.segments.push_back(Segment{Segment::Kind::placeholder, "out"});
            add(std::string("/") + MesonTargetsFile + "\"");
            c.run = {text("/bin/sh"), text("-c"), std::move(script), withPlaceholder("", "host.meson")};
        }
        if (tool == "meson") {
            // The suites it keeps, which its fingerprint covers (MESON-003
            // rule 10).
            std::vector<Value> lines;
            for (const auto& s : getList(f, "suites")) lines.push_back(text("suite " + s.Plain()));
            for (const auto& s : getList(f, "exclude_suites")) lines.push_back(text("no-suite " + s.Plain()));
            c.files.emplace_back("jolt-suites", std::move(lines));
            c.outputs.push_back(MesonTargetsFile);
        }
        c.outputs.insert(c.outputs.begin(), {ListingFile(kind), KeptListingFile(kind)});
        return c;
    }
    // test_all: the sources (all of srcdir or test_data) and the
    // dependencies' artifacts (CMAKE-003 rule 8, MESON-003 rule 8).
    const Value& srcdir = f.at("srcdir");
    if (!srcdir.producer.empty()) c.inputs.push_back(srcdir);
    for (const auto& d : getList(f, "data")) c.inputs.push_back(d);
    for (const auto& d : getList(f, "prefix_path")) c.inputs.push_back(d);
    c.outputs = {AllReportFile(kind)};
    if (tool == "cmake") {
        c.run = {withPlaceholder("", "host.ctest"), text("--test-dir"),    text(native::BuildDir),      text("-j"), withPlaceholder("", "cpus"),
                 text("--output-on-failure"),        text("--no-tests=ignore"), text("--output-junit"), withPlaceholder("", "out", "/" + AllReportFile(kind))};
        for (auto [name, opt] : {std::pair{"regex", "-R"}, std::pair{"exclude_regex", "-E"}, std::pair{"labels", "-L"}, std::pair{"exclude_labels", "-LE"}}) {
            if (std::string v = getString(f, name); !v.empty()) {
                c.run.push_back(text(opt));
                c.run.push_back(text(v));
            }
        }
    } else {
        c.run = {withPlaceholder("", "host.meson"), text("test"), text("--no-rebuild"), text("--num-processes"), withPlaceholder("", "cpus"),
                 text("--timeout-multiplier"), text(std::to_string(getInt(f, "timeout_multiplier", 1)))};
        for (const auto& s : getList(f, "suites")) {
            c.run.push_back(text("--suite"));
            c.run.push_back(text(s.Plain()));
        }
        for (const auto& s : getList(f, "exclude_suites")) {
            c.run.push_back(text("--no-suite"));
            c.run.push_back(text(s.Plain()));
        }
    }
    return c;
}

// ---- the jobs a listing creates

std::variant<std::vector<native::CreatedJob>, std::string> CreatedJobs(const dsl::DeclaredJob& list, const Listing& l) {
    const std::string tool = ToolOf(list.kind);
    auto parsed = tool == "cmake" ? readCtest(l.tests) : readMeson(l.tests, l.targets);
    if (auto* e = std::get_if<std::string>(&parsed)) return std::format("{}: its listing can't be read: {}", list.id, *e);
    std::vector<Listed> tests = std::get<std::vector<Listed>>(std::move(parsed));
    if (l.windows) {
        for (auto& t : tests) {
            for (auto* v : {&t.command, &t.step.env, &t.step.env_mod, &t.required_files, &t.depends_files}) {
                for (auto& s : *v) s = offDrive(s);
            }
            t.step.cwd = offDrive(t.step.cwd);
        }
    }
    auto srcIt = list.fields.find("srcdir");
    auto cfgIt = list.fields.find("configured");
    if (srcIt == list.fields.end() || cfgIt == list.fields.end() || cfgIt->second.items.empty()) return std::format("{}: the list job has no srcdir or configured", list.id);
    const Value srcdir = srcIt->second;
    const Value configured = cfgIt->second.items.front();
    const std::vector<Value> deps = getList(list.fields, "prefix_path");
    const std::vector<Value> data = getList(list.fields, "data");
    std::vector<std::string> buildFiles;
    for (const auto& b : getList(list.fields, "build_files")) buildFiles.push_back(b.Plain());

    // meson's suite params select its tests (MESON-003 rule 3).
    if (tool == "meson") {
        std::vector<std::string> suites, excluded;
        for (const auto& s : getList(list.fields, "suites")) suites.push_back(s.Plain());
        for (const auto& s : getList(list.fields, "exclude_suites")) excluded.push_back(s.Plain());
        std::erase_if(tests, [&](const Listed& t) {
            auto any = [&](const std::vector<std::string>& given) {
                return std::any_of(given.begin(), given.end(), [&](const std::string& g) {
                    return std::any_of(t.suites.begin(), t.suites.end(), [&](const std::string& s) { return suiteMatches(g, s); });
                });
            };
            return (!suites.empty() && !any(suites)) || any(excluded);
        });
        // Two tests of one name are named by their first suite too.
        std::map<std::string, int> count;
        for (const auto& t : tests) ++count[t.name];
        for (auto& t : tests) {
            if (count[t.name] > 1) t.label = (t.suites.empty() ? std::string() : t.suites.front()) + " / " + t.name;
        }
    }

    auto programOf = [&](const std::string& p) -> std::optional<std::string> {
        for (const auto& [path, placeholder] : l.programs) {
            if (path == p || (l.windows && lower(forwardSlashes(path)) == lower(forwardSlashes(p)))) return placeholder;
        }
        return std::nullopt;
    };
    // An absolute path, and one of the shell, which any test may run.
    auto isAbsolute = [&](const std::string& p) { return p.starts_with("/") || (l.windows && ninja::IsWindowsAbsolute(p)); };
    auto isShell = [&](const std::string& p) { return p == "/bin/sh" || (l.windows && lower(forwardSlashes(p)).ends_with("/system32/cmd.exe")); };
    const std::string shell = l.windows ? "cmd.exe" : "/bin/sh";
    // The value of a source path, relative to srcdir.
    auto sourceValue = [&](const std::string& rel) {
        if (!srcdir.producer.empty()) {
            std::string base = srcdir.text.empty() || srcdir.text.ends_with("/") ? srcdir.text : srcdir.text + "/";
            return Value::Generated(srcdir.producer, base + rel);
        }
        std::string base = srcdir.text == "." ? std::string() : srcdir.text;
        return Value::Path(base.empty() ? rel : rel.empty() ? base : base + "/" + rel);
    };

    std::vector<native::CreatedJob> out;
    std::set<std::string> fileNames;
    for (const auto& t : tests) {
        if (t.disabled) continue;
        native::CreatedJob cj;
        dsl::DeclaredJob& j = cj.job;
        j.id = std::format("{}.{}", list.id, out.size());
        j.kind = tool + ".test";
        j.rule = list.rule;
        j.file = list.file;
        j.pos = list.pos;
        j.hosts = list.hosts;
        j.caps = list.caps;
        j.system_programs = {"/bin/sh"};
        cj.label = t.label;
        Spec spec;
        spec.tool = tool;
        spec.test = t.label;
        // The setup tests of its fixtures, then it, then their cleanup tests
        // (CMAKE-003 rule 6).
        std::vector<const Listed*> runs;
        auto shares = [](const std::vector<std::string>& a, const std::vector<std::string>& b) {
            return std::any_of(a.begin(), a.end(), [&](const std::string& x) { return std::find(b.begin(), b.end(), x) != b.end(); });
        };
        if (tool == "cmake" && !t.fixtures_required.empty()) {
            for (const auto& o : tests) {
                if (&o != &t && !o.disabled && shares(o.fixtures_setup, t.fixtures_required)) runs.push_back(&o);
            }
        }
        const std::size_t main = runs.size();
        runs.push_back(&t);
        if (tool == "cmake" && !t.fixtures_required.empty()) {
            for (const auto& o : tests) {
                if (&o != &t && !o.disabled && shares(o.fixtures_cleanup, t.fixtures_required)) runs.push_back(&o);
            }
        }
        // What its commands name: source and build files and directories.
        std::set<std::string> sources, builds;
        std::vector<Value> depInputs;
        auto name = [&](const std::string& s) {
            for (const auto& p : namedPaths(s)) {
                if (p == native::SourceDir || p.starts_with(std::string(native::SourceDir) + "/")) sources.insert(relTo(p, native::SourceDir));
                else if (p == native::BuildDir || p.starts_with(std::string(native::BuildDir) + "/")) builds.insert(relTo(p, native::BuildDir));
            }
        };
        for (std::size_t k = 0; k < runs.size(); ++k) {
            const Listed& r = *runs[k];
            Step st = r.step;
            st.role = k < main ? "setup" : k == main ? "test" : "cleanup";
            if ((!r.has_command || r.command.empty()) && l.program) {
                if (std::string program = l.program(r.name); !program.empty()) {
                    spec.error = std::format("the test \"{}\" runs {}, a program that isn't in the build, isn't {} and isn't a host program the task "
                                             "grants to rule.{}.test (use host.<name> in its use block)",
                                             r.name, program, shell, tool);
                    continue;
                }
            }
            if (!r.has_command || r.command.empty()) {
                spec.error = std::format("the test \"{}\" has no command that {} could find: its program isn't in the build, the job's sandbox or on its PATH",
                                         r.name, tool == "cmake" ? "ctest" : "meson");
                continue;
            }
            // Its program (CMAKE-003 rule 4, MESON-003 rule 4).
            const std::string& program = r.command.front();
            std::vector<Value> args;
            if (auto ph = programOf(program)) {
                args.push_back(withPlaceholder("", *ph));
            } else if (isShell(program) || program.starts_with(std::string(native::SourceDir) + "/") ||
                       program.starts_with(std::string(native::DepsDir) + "/")) {
                args.push_back(text(program));
            } else if (program.starts_with(std::string(native::BuildDir) + "/")) {
                std::string rel = relTo(program, native::BuildDir);
                if (!l.outputs.contains(rel) && !(l.configured && l.configured(rel))) {
                    spec.error = std::format("the test \"{}\" runs {}, which no job of the build outputs: its target isn't among those {}.targets builds", r.name,
                                             program, tool);
                }
                args.push_back(text(program));
            } else if (isAbsolute(program)) {
                spec.error = std::format("the test \"{}\" runs {}, a program that isn't in the build, isn't {} and isn't a host program the task grants "
                                         "to rule.{}.test (use host.<name> in its use block)",
                                         r.name, program, shell, tool);
                args.push_back(text(program));
            } else {
                args.push_back(text(program));
            }
            for (std::size_t a = 1; a < r.command.size(); ++a) {
                if (auto ph = programOf(r.command[a])) args.push_back(withPlaceholder("", *ph));
                else args.push_back(text(r.command[a]));
            }
            for (const auto& a : r.command) name(a);
            for (const auto& e : st.env) name(e);
            for (const auto& e : st.env_mod) name(e);
            for (const auto& f : r.required_files) name(f);
            for (const auto& f : r.depends_files) name(f);
            if (!st.cwd.empty()) {
                // Its working directory: below srcdir, a directory whose files
                // it may read; below the build directory, only a place.
                for (const auto& p : namedPaths(st.cwd)) {
                    if (p == native::SourceDir || p.starts_with(std::string(native::SourceDir) + "/")) sources.insert(relTo(p, native::SourceDir));
                }
            } else {
                st.cwd = native::BuildDir;
            }
            if (!spec.error.empty()) break;
            j.steps.emplace_back(st.role + " " + r.name, args.size());
            for (auto& a : args) j.run.push_back(std::move(a));
            spec.steps.push_back(std::move(st));
        }
        if (!spec.error.empty()) {
            j.run.clear();
            j.steps.clear();
            spec.steps.clear();
        }
        // Its inputs (CMAKE-003 rule 7, MESON-003 rule 7): the source files,
        // all of srcdir without test_data; ...
        const bool whole = data.empty();
        if (whole) {
            j.inputs.push_back(srcdir.producer.empty() ? Value::Path(srcdir.text.empty() ? std::string(".") : srcdir.text) : srcdir);
        } else {
            for (const auto& d : data) j.inputs.push_back(d);
            for (const auto& rel : sources) {
                if (rel.empty() || !l.source || !l.source(rel)) continue;
                j.inputs.push_back(sourceValue(rel));
            }
        }
        // ... the build files it names, and those of test_build_files, each
        // file an imported job outputs, or a file of the configure job's
        // artifact; a directory stands for those below it. The session adds
        // what the jobs that output them read (rule 7).
        for (const auto& b : buildFiles) builds.insert(b);
        std::set<std::string> added;
        auto addBuild = [&](const std::string& rel) {
            if (!added.insert(rel).second) return;
            if (auto it = l.outputs.find(rel); it != l.outputs.end()) j.inputs.push_back(it->second);
            else j.inputs.push_back(Value::Generated(configured.producer, "build/" + rel));
        };
        for (const auto& rel : builds) {
            if (l.outputs.contains(rel) || (!rel.empty() && l.configured && l.configured(rel))) {
                addBuild(rel);
                continue;
            }
            const std::string dir = rel.empty() ? std::string() : rel + "/";
            for (const auto& [o, v] : l.outputs) {
                if (o.starts_with(dir)) addBuild(o);
            }
        }
        // ... and the dependencies' artifacts, at the configure job's fixed
        // paths.
        for (const auto& d : deps) j.inputs.push_back(d);
        (void)depInputs;
        j.outputs = {std::format("{}.test/{}.xml", tool, [&] {
            std::string n = fileName(t.label);
            std::string u = n;
            for (int k = 2; !fileNames.insert(u).second; ++k) u = std::format("{}-{}", n, k);
            return u;
        }())};
        j.files.emplace_back(SpecFile, std::vector<Value>{text(EncodeSpec(spec))});
        j.fields["srcdir"] = srcdir;
        j.fields["configured"] = configured;
        j.fields["whole_srcdir"] = Value::Bool(whole);
        if (!deps.empty()) j.fields["prefix_path"] = Value::List(deps);
        j.fields["test"] = Value::String(t.label);
        // Its resources (DSL-014): TIMEOUT or timeout (times the
        // multiplier), PROCESSORS; how it waits for the others.
        std::int64_t timeout = -1;
        if (tool == "cmake" && t.timeout > 0) timeout = static_cast<std::int64_t>(std::ceil(t.timeout));
        if (tool == "meson" && t.timeout > 0) timeout = static_cast<std::int64_t>(std::ceil(t.timeout)) * std::max<std::int64_t>(1, getInt(list.fields, "timeout_multiplier", 1));
        j.fields[TimeoutField] = Value::Int(timeout);
        j.fields[CpusField] = Value::Int(tool == "cmake" && t.processors > 0 ? t.processors : -1);
        j.resources = list.resources;
        j.resources.cpus = tool == "cmake" && t.processors > 0 ? t.processors : 1;
        if (timeout > 0) j.resources.timeout = timeout;
        j.fields["test_serial"] = Value::Bool(t.serial);
        std::vector<Value> locks;
        for (const auto& k : t.locks) locks.push_back(Value::String(k));
        j.fields["test_locks"] = Value::List(std::move(locks));
        out.push_back(std::move(cj));
    }
    return out;
}

// ---- a test job's commands

std::string EncodeSpec(const Spec& s) {
    json::Value v(json::Value::object{});
    v["tool"] = std::string_view(s.tool);
    v["test"] = std::string_view(s.test);
    if (!s.error.empty()) v["error"] = std::string_view(s.error);
    json::Value::array steps;
    for (const auto& st : s.steps) {
        json::Value x(json::Value::object{});
        x["name"] = std::string_view(st.name);
        x["role"] = std::string_view(st.role);
        x["cwd"] = std::string_view(st.cwd);
        x["env"] = jsonStrings(st.env);
        if (s.tool == "cmake") {
            x["env_mod"] = jsonStrings(st.env_mod);
            x["will_fail"] = st.will_fail;
            x["pass_regex"] = jsonStrings(st.pass_regex);
            x["fail_regex"] = jsonStrings(st.fail_regex);
            x["skip_regex"] = jsonStrings(st.skip_regex);
            if (st.skip_code) x["skip_code"] = *st.skip_code;
        } else {
            x["protocol"] = std::string_view(st.protocol);
            x["should_fail"] = st.should_fail;
        }
        steps.push_back(std::move(x));
    }
    v["steps"] = json::Value(std::move(steps));
    return jsonText(v);
}

std::variant<Spec, std::string> DecodeSpec(const std::string& text) {
    json::Value v;
    if (auto err = json::Unmarshal(text, &v)) return std::format("it isn't JSON: {}", std::string(err.Error()));
    if (!v.IsObject()) return std::string("it isn't an object");
    Spec s;
    s.tool = jsonString(v["tool"]);
    s.test = jsonString(v["test"]);
    s.error = jsonString(v["error"]);
    if (v["steps"].IsArray()) {
        for (const auto& x : v["steps"].AsArray()) {
            Step st;
            st.name = jsonString(x["name"]);
            st.role = jsonString(x["role"]);
            st.cwd = jsonString(x["cwd"]);
            st.env = strs(x["env"]);
            st.env_mod = strs(x["env_mod"]);
            st.will_fail = x["will_fail"].IsBool() && x["will_fail"].AsBool();
            st.pass_regex = strs(x["pass_regex"]);
            st.fail_regex = strs(x["fail_regex"]);
            st.skip_regex = strs(x["skip_regex"]);
            if (x["skip_code"].IsNumber()) st.skip_code = static_cast<int>(x["skip_code"].AsNumber());
            st.protocol = jsonString(x["protocol"]);
            st.should_fail = x["should_fail"].IsBool() && x["should_fail"].AsBool();
            s.steps.push_back(std::move(st));
        }
    }
    return s;
}

std::optional<Spec> SpecOf(const dsl::DeclaredJob& job) {
    for (const auto& [name, lines] : job.files) {
        if (name != SpecFile || lines.empty()) continue;
        auto s = DecodeSpec(lines.front().Plain());
        if (auto* spec = std::get_if<Spec>(&s)) return *spec;
    }
    return std::nullopt;
}

std::vector<std::pair<std::string, std::string>> Environment(std::vector<std::pair<std::string, std::string>> env, const std::string& tool, const Step& s,
                                                             bool windows) {
    auto same = [&](const std::string& a, const std::string& b) { return a == b || (windows && lower(a) == lower(b)); };
    const char listSep = windows ? ';' : ':';
    auto find = [&](const std::string& k) {
        return std::find_if(env.begin(), env.end(), [&](const auto& kv) { return same(kv.first, k); });
    };
    auto set = [&](const std::string& k, const std::string& v) {
        if (auto it = find(k); it != env.end()) it->second = v;
        else env.emplace_back(k, v);
    };
    for (const auto& e : s.env) {
        auto eq = e.find('=');
        if (eq == std::string::npos) continue;
        set(e.substr(0, eq), e.substr(eq + 1));
    }
    if (tool == "meson") {
        set("MESON_TEST_ITERATION", "1");
        return env;
    }
    // ENVIRONMENT_MODIFICATION: NAME=OP:VALUE, in order; reset returns to
    // the value after ENVIRONMENT.
    const auto afterEnvironment = env;
    for (const auto& m : s.env_mod) {
        auto eq = m.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = m.substr(0, eq);
        const std::string rest = m.substr(eq + 1);
        auto colon = rest.find(':');
        const std::string op = rest.substr(0, colon);
        const std::string v = colon == std::string::npos ? std::string() : rest.substr(colon + 1);
        auto cur = find(k);
        const bool has = cur != env.end();
        const std::string now = has ? cur->second : std::string();
        auto joined = [&](const std::string& a, const std::string& b, char sep) { return a.empty() ? b : b.empty() ? a : a + sep + b; };
        if (op == "reset") {
            auto it = std::find_if(afterEnvironment.begin(), afterEnvironment.end(), [&](const auto& kv) { return same(kv.first, k); });
            if (it != afterEnvironment.end()) set(k, it->second);
            else if (has) env.erase(cur);
        } else if (op == "set") {
            set(k, v);
        } else if (op == "unset") {
            if (has) env.erase(cur);
        } else if (op == "string_append") {
            set(k, now + v);
        } else if (op == "string_prepend") {
            set(k, v + now);
        } else if (op == "path_list_append") {
            set(k, joined(now, v, listSep));
        } else if (op == "path_list_prepend") {
            set(k, joined(v, now, listSep));
        } else if (op == "cmake_list_append") {
            set(k, joined(now, v, ';'));
        } else if (op == "cmake_list_prepend") {
            set(k, joined(v, now, ';'));
        }
    }
    return env;
}

namespace {

// A TAP stream's verdict (MESON-003 rule 5): failed, skipped, or passed.
Judged tap(const std::string& out, int exit_code) {
    int planned = -1, ran = 0;
    bool bail = false, notOk = false;
    std::size_t at = 0;
    while (at <= out.size()) {
        std::size_t nl = out.find('\n', at);
        std::string line = out.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
        at = nl == std::string::npos ? out.size() + 1 : nl + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.starts_with("Bail out!")) bail = true;
        auto upper = [](std::string s) {
            for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            return s;
        };
        if (line.starts_with("1..")) {
            try {
                planned = std::stoi(line.substr(3));
            } catch (...) {
            }
        } else if (line.starts_with("not ok")) {
            ++ran;
            auto hash = line.find('#');
            bool todo = hash != std::string::npos && upper(line.substr(hash + 1)).find("TODO") != std::string::npos;
            if (!todo) notOk = true;
        } else if (line.starts_with("ok")) {
            ++ran;
        }
    }
    if (bail) return {Result::failed, "its TAP output bailed out"};
    if (notOk) return {Result::failed, "its TAP output has a not ok line"};
    if (planned == 0) return {Result::skipped, ""};
    if (planned < 0) return {Result::failed, "its TAP output has no plan"};
    if (planned != ran) return {Result::failed, std::format("its TAP plan is 1..{}, but it ran {} tests", planned, ran)};
    if (exit_code != 0) return {Result::failed, std::format("it exited with status {}", exit_code)};
    return {Result::passed, ""};
}

}  // namespace

Judged Judge(const std::string& tool, const Step& s, int exit_code, const std::string& output, const std::string& out) {
    if (tool == "meson") {
        Judged j;
        if (s.protocol == "tap") {
            j = tap(out, exit_code);
        } else if (exit_code == 99) {
            return {Result::failed, "it exited with status 99, an error"};
        } else if (exit_code == 77) {
            j = {Result::skipped, ""};
        } else if (exit_code != 0) {
            j = {Result::failed, std::format("it exited with status {}", exit_code)};
        }
        if (s.should_fail && j.result == Result::passed) return {Result::failed, "it passed, but should_fail is true"};
        if (s.should_fail && j.result == Result::failed) return {Result::passed, ""};
        return j;
    }
    // As ctest judges a test (CMAKE-003 rule 5).
    auto any = [&](const std::vector<std::string>& exprs) {
        return std::any_of(exprs.begin(), exprs.end(), [&](const std::string& e) { return matches(e, output); });
    };
    if (any(s.skip_regex) || (s.skip_code && *s.skip_code == exit_code)) return {Result::skipped, ""};
    if (any(s.fail_regex)) return {Result::failed, "its output matches its FAIL_REGULAR_EXPRESSION"};
    bool success = s.pass_regex.empty() ? exit_code == 0 : any(s.pass_regex);
    std::string why = s.pass_regex.empty() ? std::format("it exited with status {}", exit_code) : std::string("its output doesn't match its PASS_REGULAR_EXPRESSION");
    if (s.will_fail) {
        success = !success;
        why = "it passed, but WILL_FAIL is true";
    }
    return success ? Judged{Result::passed, ""} : Judged{Result::failed, why};
}

std::string TestReport(const std::string& tool, const std::string& test, Result r, const std::string& message, const std::string& output, double seconds) {
    const std::string suite = tool == "cmake" ? "ctest" : "meson";
    std::string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    out += std::format("<testsuites tests=\"1\" failures=\"{}\" disabled=\"0\" errors=\"0\" time=\"{:.3f}\" name=\"AllTests\">\n", r == Result::failed ? 1 : 0, seconds);
    out += std::format("  <testsuite name=\"{}\" tests=\"1\" failures=\"{}\" disabled=\"0\" skipped=\"{}\" errors=\"0\" time=\"{:.3f}\">\n", suite,
                       r == Result::failed ? 1 : 0, r == Result::skipped ? 1 : 0, seconds);
    out += std::format("    <testcase name=\"{}\" classname=\"{}\" time=\"{:.3f}\">", escape(test), suite, seconds);
    if (r == Result::failed) out += std::format("<failure message=\"{}\"/>", escape(message));
    if (r == Result::skipped) out += "<skipped/>";
    if (!output.empty()) out += "<system-out>" + escape(output) + "</system-out>";
    out += "</testcase>\n  </testsuite>\n</testsuites>\n";
    return out;
}

std::vector<std::string> NotRun(const std::string& kind, const std::string& listing) {
    std::vector<std::string> out;
    if (ToolOf(kind) != "cmake") return out;
    auto parsed = readCtest(listing);
    if (auto* tests = std::get_if<std::vector<Listed>>(&parsed)) {
        for (const auto& t : *tests) {
            if (t.disabled) out.push_back(t.name);
        }
    }
    return out;
}

std::string SkippedReport(const std::string& tool, const std::vector<std::string>& tests) {
    const std::string suite = tool == "cmake" ? "ctest" : "meson";
    std::string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    out += std::format("<testsuites tests=\"{0}\" failures=\"0\" disabled=\"{0}\" errors=\"0\" time=\"0\" name=\"AllTests\">\n", tests.size());
    out += std::format("  <testsuite name=\"{0}\" tests=\"{1}\" failures=\"0\" disabled=\"{1}\" skipped=\"{1}\" errors=\"0\" time=\"0\">\n", suite, tests.size());
    for (const auto& t : tests) out += std::format("    <testcase name=\"{}\" classname=\"{}\" time=\"0\"><skipped message=\"Disabled\"/></testcase>\n", escape(t), suite);
    out += "  </testsuite>\n</testsuites>\n";
    return out;
}

std::vector<std::string> FailedTests(const std::string& report) {
    std::vector<std::string> out;
    // Each <testcase ...> with a <failure or <error before its end.
    std::size_t at = 0;
    while ((at = report.find("<testcase", at)) != std::string::npos) {
        std::size_t close = report.find('>', at);
        if (close == std::string::npos) break;
        std::string tag = report.substr(at, close - at);
        std::size_t end = tag.ends_with("/") ? close : report.find("</testcase>", close);
        std::string body = end == std::string::npos ? std::string() : report.substr(close, end - close);
        // ctest's status="fail" too.
        bool failed = body.find("<failure") != std::string::npos || body.find("<error") != std::string::npos || tag.find("status=\"fail\"") != std::string::npos;
        if (failed) {
            auto n = tag.find(" name=\"");
            if (n != std::string::npos) {
                std::size_t q = tag.find('"', n + 7);
                std::string name = tag.substr(n + 7, q - n - 7);
                // The XML entities.
                for (auto [e, c] : {std::pair{"&lt;", "<"}, std::pair{"&gt;", ">"}, std::pair{"&quot;", "\""}, std::pair{"&apos;", "'"}, std::pair{"&amp;", "&"}}) {
                    for (std::size_t k; (k = name.find(e)) != std::string::npos;) name.replace(k, std::strlen(e), c);
                }
                out.push_back(name);
            }
        }
        at = close;
    }
    return out;
}

Exclusion ExclusionOf(const dsl::DeclaredJob& job) {
    Exclusion e;
    if (auto it = job.fields.find("test_serial"); it != job.fields.end()) e.serial = it->second.b;
    if (auto it = job.fields.find("test_locks"); it != job.fields.end()) {
        for (const auto& v : it->second.items) e.locks.push_back(v.Plain());
    }
    std::sort(e.locks.begin(), e.locks.end());
    e.locks.erase(std::unique(e.locks.begin(), e.locks.end()), e.locks.end());
    return e;
}

}  // namespace jolt::cmake::testrun
