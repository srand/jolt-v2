#include "cxx/googletest.hpp"

#include "coverage/helper.hpp"

#include <algorithm>
#include <charconv>
#include <gopp/syscall.hpp>

#include <csignal>
#include <format>
#include <map>

namespace jolt::cxx::googletest {

using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

namespace {

ValueType str() { return ValueType::Of(ValueType::Kind::string); }
ValueType boolean() { return ValueType::Of(ValueType::Kind::boolean); }
ValueType integer() { return ValueType::Of(ValueType::Kind::integer); }
ValueType path() { return ValueType::Of(ValueType::Kind::path); }

FieldDecl field(std::string name, ValueType type, bool required = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    return d;
}

// googletest.run: googletest's options, as rule.googletest.run's params
// name them (CXX-007).
const std::vector<FieldDecl> runFields = {
    field("program", path(), true), field("filter", str()),  field("repeat", integer()),   field("shuffle", boolean()),
    field("seed", integer()),       field("brief", boolean()), field("disabled", boolean()), field("fail_fast", boolean()),
    // Coverage (COVERAGE-001 rule 4): collected and converted with the
    // notes files of gcc's instrumented compiles.
    field("coverage", boolean()), field("notes", ValueType::ListOf(path())),
    // The program's sanitizers, from its bin artifact (CXX-011 rule 5).
    field("sanitizers", ValueType::ListOf(str())),
};

// googletest.list: the options of its listing, those of the suite jobs it
// creates, and shuffle, seed and fail_fast, which it checks aren't set
// (CXX-008).
const std::vector<FieldDecl> listFields = {
    field("program", path(), true), field("filter", str()),     field("disabled", boolean()), field("repeat", integer()),
    field("brief", boolean()),      field("shuffle", boolean()), field("seed", integer()),     field("fail_fast", boolean()),
    field("coverage", boolean()),   field("notes", ValueType::ListOf(path())),
    field("sanitizers", ValueType::ListOf(str())),  // CXX-011
};

// googletest.suite: the listed test cases of one test suite of the program
// of the task task, by their full names (CXX-008).
const std::vector<FieldDecl> suiteFields = {
    field("program", path(), true), field("task", str(), true),  field("suite", str(), true),
    field("tests", ValueType::ListOf(str()), true),               field("repeat", integer()),
    field("brief", boolean()),      field("disabled", boolean()),
    field("coverage", boolean()),   field("notes", ValueType::ListOf(path())),
    field("sanitizers", ValueType::ListOf(str())),  // CXX-011
};

// googletest.report: the listings of the rule's googletest.list jobs, of
// which it reads its program's.
const std::vector<FieldDecl> reportFields = {
    field("program", path(), true),
    field("listings", ValueType::ListOf(path()), true),
};

const std::vector<FieldDecl> noFields;

constexpr const char* listingExt = ".list";

Value text(std::string s) { return Value::String(std::move(s)); }

Value withPlaceholder(std::string prefix, std::string name, std::string suffix = {}) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::placeholder, std::move(name)});
    if (!suffix.empty()) v.segments.push_back(Segment{Segment::Kind::text, std::move(suffix)});
    return v;
}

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

std::int64_t getInt(const FieldValues& f, const std::string& name, std::int64_t fallback) {
    const Value* v = get(f, name);
    return v ? v->i : fallback;
}

// A test suite's name in a file name: '%' and '/' percent-encoded.
std::string fileName(const std::string& s) {
    std::string out;
    for (char ch : s) {
        if (ch == '%' || ch == '/' || ch == '\\') out += std::format("%{:02X}", static_cast<unsigned char>(ch));
        else out += ch;
    }
    return out;
}

// The task whose program the job runs (CXX-007); nothing, with why in error,
// if it isn't the program of a task the task requires.
std::optional<std::string> programTask(const FieldValues& f, const Context& ctx, std::string& error) {
    const Value& program = f.at("program");
    std::optional<std::string> task;
    if (ctx.program_task) task = ctx.program_task(program);
    if (!task) error = std::format("{} isn't the program of the bin artifact of a task that \"{}\" requires", program.String(), ctx.task_name);
    return task;
}

// --gtest_output=xml: its report, or listing, in ${out}.
Value output(const std::string& file) { return withPlaceholder("--gtest_output=xml:", "out", "/" + file); }

// ---- reading reports

// Where the next tag named name starts at or after pos, skipping CDATA
// sections and comments, whose text isn't markup; npos if there is none.
// A name that ends with a space or ">" matches only that tag.
std::size_t findTag(const std::string& s, std::size_t pos, const std::string& name) {
    while (pos < s.size()) {
        std::size_t lt = s.find('<', pos);
        if (lt == std::string::npos) return lt;
        if (s.compare(lt, 9, "<![CDATA[") == 0) {
            std::size_t end = s.find("]]>", lt + 9);
            if (end == std::string::npos) return end;
            pos = end + 3;
            continue;
        }
        if (s.compare(lt, 4, "<!--") == 0) {
            std::size_t end = s.find("-->", lt + 4);
            if (end == std::string::npos) return end;
            pos = end + 3;
            continue;
        }
        if (s.compare(lt, name.size(), name) == 0) return lt;
        pos = lt + 1;
    }
    return std::string::npos;
}

std::string unescape(const std::string& s) {
    std::string out;
    for (std::size_t k = 0; k < s.size(); ++k) {
        if (s[k] != '&') {
            out += s[k];
            continue;
        }
        std::size_t semi = s.find(';', k);
        if (semi == std::string::npos) {
            out += s.substr(k);
            break;
        }
        std::string ent = s.substr(k + 1, semi - k - 1);
        if (ent == "lt") out += '<';
        else if (ent == "gt") out += '>';
        else if (ent == "amp") out += '&';
        else if (ent == "quot") out += '"';
        else if (ent == "apos") out += '\'';
        else if (ent.starts_with("#")) {
            unsigned long cp = 0;
            bool hex = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X');
            const char* b = ent.data() + (hex ? 2 : 1);
            std::from_chars(b, ent.data() + ent.size(), cp, hex ? 16 : 10);
            // UTF-8.
            if (cp < 0x80) {
                out += static_cast<char>(cp);
            } else if (cp < 0x800) {
                out += static_cast<char>(0xC0 | (cp >> 6));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            } else if (cp < 0x10000) {
                out += static_cast<char>(0xE0 | (cp >> 12));
                out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            } else {
                out += static_cast<char>(0xF0 | (cp >> 18));
                out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
                out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            }
        } else {
            out += s.substr(k, semi - k + 1);
        }
        k = semi;
    }
    return out;
}

std::string escape(const std::string& s) {
    std::string out;
    for (char ch : s) {
        switch (ch) {
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '&': out += "&amp;"; break;
        case '"': out += "&quot;"; break;
        default: out += ch;
        }
    }
    return out;
}

// The attributes of the start tag s[from, to).
std::map<std::string, std::string> attributes(const std::string& s, std::size_t from, std::size_t to) {
    std::map<std::string, std::string> out;
    std::size_t k = s.find_first_of(" \t\r\n", from);
    while (k < to) {
        std::size_t eq = s.find('=', k);
        if (eq == std::string::npos || eq >= to) break;
        std::size_t nameStart = s.find_first_not_of(" \t\r\n", k);
        std::string name = s.substr(nameStart, eq - nameStart);
        while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.pop_back();
        std::size_t q = s.find_first_of("\"'", eq);
        if (q == std::string::npos || q >= to) break;
        std::size_t end = s.find(s[q], q + 1);
        if (end == std::string::npos || end >= to) break;
        out[name] = unescape(s.substr(q + 1, end - q - 1));
        k = end + 1;
    }
    return out;
}

// The end of the start tag that starts at lt: the position after its ">",
// and whether it closes itself with "/>".
std::optional<std::pair<std::size_t, bool>> startTagEnd(const std::string& s, std::size_t lt) {
    char quote = 0;
    for (std::size_t k = lt + 1; k < s.size(); ++k) {
        char ch = s[k];
        if (quote) {
            if (ch == quote) quote = 0;
            continue;
        }
        if (ch == '"' || ch == '\'') quote = ch;
        else if (ch == '>') return std::pair{k + 1, s[k - 1] == '/'};
    }
    return std::nullopt;
}

std::int64_t toInt(const std::map<std::string, std::string>& a, const char* name) {
    auto it = a.find(name);
    if (it == a.end()) return 0;
    std::int64_t v = 0;
    std::from_chars(it->second.data(), it->second.data() + it->second.size(), v);
    return v;
}

double toDouble(const std::map<std::string, std::string>& a, const char* name) {
    auto it = a.find(name);
    if (it == a.end()) return 0;
    double v = 0;
    std::from_chars(it->second.data(), it->second.data() + it->second.size(), v);
    return v;
}

// go++'s numbers, Linux's, which Go's Windows port uses too.
std::string signalName(int sig) {
    switch (sig) {
    case gopp::syscall::SIGSEGV_.value: return "SIGSEGV";
    case gopp::syscall::SIGABRT_.value: return "SIGABRT";
    case gopp::syscall::SIGBUS_.value: return "SIGBUS";
    case gopp::syscall::SIGFPE_.value: return "SIGFPE";
    case gopp::syscall::SIGILL_.value: return "SIGILL";
    case gopp::syscall::SIGKILL_.value: return "SIGKILL";
    case gopp::syscall::SIGTERM_.value: return "SIGTERM";
    case gopp::syscall::SIGINT_.value: return "SIGINT";
    case gopp::syscall::SIGPIPE_.value: return "SIGPIPE";
    case gopp::syscall::SIGTRAP_.value: return "SIGTRAP";
    case gopp::syscall::SIGQUIT_.value: return "SIGQUIT";
    case gopp::syscall::SIGALRM_.value: return "SIGALRM";
    case gopp::syscall::SIGHUP_.value: return "SIGHUP";
    default: return std::format("signal {}", sig);
    }
}

// The task of the job that produces a generated path: its job ids are
// <instance>/<rule>#<n>, and an instance is
// <task>[:<param>=<value>[,...]]@<config>.
std::string producerTask(const std::string& producer) {
    std::string inst = producer.substr(0, producer.rfind('/'));
    return inst.substr(0, inst.find_first_of(":@"));
}

// With coverage = true, the command runs the program through Jolt's
// coverage helper, which writes the job's coverage data, out, from what
// the program writes below <stem>.raw/ (COVERAGE-001 rule 4); the
// configuration's toolchain says which tools convert them.
void withCoverage(Command& c, const FieldValues& f, const std::string& stem, const std::string& task) {
    if (!getBool(f, "coverage")) return;
    std::vector<Value> run;
    run.push_back(withPlaceholder("", coverage::HelperPlaceholder));
    run.push_back(withPlaceholder("", "coverage.mode"));
    run.push_back(withPlaceholder("--data=", "out", "/" + stem + ".cov"));
    run.push_back(withPlaceholder("--raw=", "out", "/" + stem + ".raw"));
    run.push_back(withPlaceholder("--tmp=", "tmp", "/coverage"));
    run.push_back(withPlaceholder("--error=", "out", "/" + stem + ".coverage-error"));
    run.push_back(text("--task=" + task));
    run.push_back(withPlaceholder("--gcov=", coverage::GcovPlaceholder));
    run.push_back(withPlaceholder("--profdata=", coverage::ProfdataPlaceholder));
    run.push_back(withPlaceholder("--cov=", coverage::LlvmCovPlaceholder));
    if (const Value* notes = get(f, "notes")) {
        for (const auto& n : notes->items) {
            if (n.kind != Value::Kind::path || n.producer.empty()) continue;
            // clang's instrumented archives and shared libraries.
            if (!n.text.ends_with(".gcno")) {
                Value a = Value::String("--object=");
                a.segments.push_back(Segment{Segment::Kind::path, n.text, n.producer});
                run.push_back(std::move(a));
                c.inputs.push_back(n);
                continue;
            }
            // <task key>/<object without .o>, as the compile names its data
            // file, then the workspace of the compile, then the file.
            Value a = Value::String("--note=" + coverage::TaskKey(producerTask(n.producer)) + "/" + n.text.substr(0, n.text.size() - 5) + "=");
            a.segments.push_back(Segment{Segment::Kind::placeholder, "coverage.workspace:" + n.producer});
            a.segments.push_back(Segment{Segment::Kind::text, "="});
            a.segments.push_back(Segment{Segment::Kind::path, n.text, n.producer});
            run.push_back(std::move(a));
            c.inputs.push_back(n);
        }
    }
    run.push_back(text("--"));
    for (auto& a : c.run) run.push_back(std::move(a));
    c.run = std::move(run);
    c.outputs.push_back(stem + ".cov");
}

// How the program ended: "was killed by SIGSEGV" or "exited with status 1".
std::string ended(int exit_code) {
    if (exit_code > 128 && exit_code < 128 + 65) return "was killed by " + signalName(exit_code - 128);
    return std::format("exited with status {}", exit_code);
}

}  // namespace

bool IsPrimitive(const std::string& kind) {
    return kind == "googletest.run" || kind == "googletest.list" || kind == "googletest.suite" || kind == "googletest.report";
}

bool RunsProgram(const std::string& kind) { return kind == "googletest.run" || kind == "googletest.list" || kind == "googletest.suite"; }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "googletest.run") return runFields;
    if (kind == "googletest.list") return listFields;
    if (kind == "googletest.suite") return suiteFields;
    if (kind == "googletest.report") return reportFields;
    return noFields;
}

std::optional<FieldError> Check(const std::string& kind, const FieldValues& fields, const std::function<std::string(const std::string&)>& names) {
    auto name = [&](const std::string& f) { return names ? names(f) : f; };
    // googletest's own ranges (CXX-007).
    if (const Value* v = get(fields, "repeat"); v && v->i < 1) {
        return FieldError{"repeat", std::format("{} is {}, outside googletest's range: at least 1", name("repeat"), v->i)};
    }
    if (const Value* v = get(fields, "seed"); v && (v->i < 0 || v->i > 99999)) {
        return FieldError{"seed", std::format("{} is {}, outside googletest's range: between 0 and 99999", name("seed"), v->i)};
    }
    // The suites run as separate jobs in no fixed order (CXX-008).
    if (kind == "googletest.list") {
        if (getBool(fields, "shuffle")) {
            return FieldError{"shuffle", std::format("{} = true can't be set where googletest.parallel = true: the suites run as separate "
                                                     "jobs in no fixed order",
                                                     name("shuffle"))};
        }
        if (getInt(fields, "seed", 0) != 0) {
            return FieldError{"seed", std::format("{} = {} can't be set where googletest.parallel = true: the suites run as separate "
                                                  "jobs in no fixed order",
                                                  name("seed"), getInt(fields, "seed", 0))};
        }
        if (getBool(fields, "fail_fast")) {
            return FieldError{"fail_fast", std::format("{} = true can't be set where googletest.parallel = true: the build failure policy "
                                                       "already stops at the first failed job (ENGINE-003)",
                                                       name("fail_fast"))};
        }
    }
    return std::nullopt;
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& f, const Context& ctx) {
    Command c;
    const Value program = withPlaceholder("", std::string("tool:") + ProgramTool);
    if (kind == "googletest.suite") {
        // Exactly the suite's listed test cases, by full name (CXX-008).
        std::string filter;
        if (const Value* tests = get(f, "tests")) {
            for (const auto& t : tests->items) filter += (filter.empty() ? "" : ":") + t.Plain();
        }
        if (filter.empty()) return std::format("the googletest.suite job of the suite \"{}\" has no test case to run", getString(f, "suite"));
        std::string out = fileName(getString(f, "suite")) + ".xml";
        c.outputs.push_back(out);
        c.run.push_back(program);
        c.run.push_back(text("--gtest_filter=" + filter));
        if (std::int64_t n = getInt(f, "repeat", 1); n != 1) c.run.push_back(text(std::format("--gtest_repeat={}", n)));
        if (getBool(f, "brief")) c.run.push_back(text("--gtest_brief=1"));
        if (getBool(f, "disabled")) c.run.push_back(text("--gtest_also_run_disabled_tests"));
        c.run.push_back(output(out));
        withCoverage(c, f, fileName(getString(f, "suite")), getString(f, "task"));
        return c;
    }
    std::string error;
    auto task = programTask(f, ctx, error);
    if (!task) return error;
    const std::string& t = *task;
    if (kind == "googletest.run") {
        std::string out = t + ".xml";
        c.outputs.push_back(out);
        c.run.push_back(program);
        c.run.push_back(text("--gtest_filter=" + getString(f, "filter", "*")));
        if (std::int64_t n = getInt(f, "repeat", 1); n != 1) c.run.push_back(text(std::format("--gtest_repeat={}", n)));
        if (getBool(f, "shuffle")) c.run.push_back(text("--gtest_shuffle"));
        if (std::int64_t n = getInt(f, "seed", 0); n != 0) c.run.push_back(text(std::format("--gtest_random_seed={}", n)));
        if (getBool(f, "brief")) c.run.push_back(text("--gtest_brief=1"));
        if (getBool(f, "disabled")) c.run.push_back(text("--gtest_also_run_disabled_tests"));
        if (getBool(f, "fail_fast")) c.run.push_back(text("--gtest_fail_fast"));
        c.run.push_back(output(out));
        withCoverage(c, f, t, t);
        return c;
    }
    if (kind == "googletest.list") {
        std::string out = t + listingExt;
        c.outputs.push_back(out);
        c.run.push_back(program);
        c.run.push_back(text("--gtest_list_tests"));
        c.run.push_back(text("--gtest_filter=" + getString(f, "filter", "*")));
        if (getBool(f, "disabled")) c.run.push_back(text("--gtest_also_run_disabled_tests"));
        c.run.push_back(output(out));
        return c;
    }
    if (kind == "googletest.report") {
        // Its program's listing, which Jolt replaces with the reports of the
        // suite jobs the listing creates (ADR-0004).
        for (const auto& l : f.at("listings").items) {
            if (l.text == t + listingExt) c.inputs.push_back(l);
        }
        if (c.inputs.size() != 1) {
            return std::format("googletest.report needs the listing of the googletest.list job of {}, among its listings", f.at("program").String());
        }
        c.outputs.push_back(t + ".xml");
        return c;
    }
    return std::format("there is no primitive named \"{}\"", kind);
}

std::string ProgramTask(const dsl::DeclaredJob& job) {
    if (job.kind == "googletest.suite") {
        auto it = job.fields.find("task");
        return it == job.fields.end() ? std::string() : it->second.Plain();
    }
    if (job.outputs.empty()) return {};
    const std::string& o = job.outputs.front();
    for (const char* ext : {".xml", listingExt}) {
        if (o.ends_with(ext)) return o.substr(0, o.size() - std::string(ext).size());
    }
    return o;
}

std::variant<std::vector<Suite>, std::string> ParseReport(const std::string& xml) {
    std::vector<Suite> out;
    if (findTag(xml, 0, "<testsuites") == std::string::npos) return std::string("it has no testsuites element");
    std::size_t pos = 0;
    while (true) {
        std::size_t lt = findTag(xml, pos, "<testsuite ");
        if (lt == std::string::npos) break;
        auto end = startTagEnd(xml, lt);
        if (!end) return std::string("a testsuite element isn't closed");
        auto a = attributes(xml, lt, end->first - 1);
        Suite s;
        s.name = a["name"];
        s.failures = toInt(a, "failures");
        s.disabled = toInt(a, "disabled");
        s.skipped = toInt(a, "skipped");
        s.errors = toInt(a, "errors");
        s.time = toDouble(a, "time");
        pos = end->first;
        if (!end->second) {
            std::size_t close = findTag(xml, pos, "</testsuite>");
            if (close == std::string::npos) return std::format("the testsuite \"{}\" isn't closed", s.name);
            while (true) {
                std::size_t tc = findTag(xml, pos, "<testcase");
                if (tc == std::string::npos || tc > close) break;
                auto tend = startTagEnd(xml, tc);
                if (!tend) return std::format("a testcase of \"{}\" isn't closed", s.name);
                auto ta = attributes(xml, tc, tend->first - 1);
                TestCase c;
                c.suite = s.name;
                c.name = ta["name"];
                std::size_t stop = tend->first;
                if (!tend->second) {
                    std::size_t tclose = findTag(xml, tend->first, "</testcase>");
                    if (tclose == std::string::npos || tclose > close) return std::format("the testcase \"{}.{}\" isn't closed", s.name, c.name);
                    std::size_t f = findTag(xml, tend->first, "<failure");
                    std::size_t e = findTag(xml, tend->first, "<error");
                    c.failed = (f != std::string::npos && f < tclose) || (e != std::string::npos && e < tclose);
                    stop = tclose + std::string("</testcase>").size();
                }
                c.xml = xml.substr(tc, stop - tc);
                s.cases.push_back(std::move(c));
                pos = stop;
            }
            pos = close + std::string("</testsuite>").size();
        }
        out.push_back(std::move(s));
    }
    return out;
}

std::string FullName(const TestCase& c) { return c.suite + "." + c.name; }

std::string CoverageErrorFile(const dsl::DeclaredJob& job) {
    if (job.kind == "googletest.suite") {
        auto it = job.fields.find("suite");
        return fileName(it == job.fields.end() ? std::string() : it->second.Plain()) + ".coverage-error";
    }
    return ProgramTask(job) + ".coverage-error";
}

bool Disabled(const TestCase& c) {
    auto disabled = [](const std::string& n) { return n.starts_with("DISABLED_") || n.find("/DISABLED_") != std::string::npos; };
    return disabled(c.suite) || disabled(c.name);
}

std::optional<std::string> MergeReports(const std::vector<std::string>& reports, std::string& merged, const std::string& job) {
    std::vector<Suite> suites;
    for (std::size_t k = 0; k < reports.size(); ++k) {
        auto parsed = ParseReport(reports[k]);
        if (auto* e = std::get_if<std::string>(&parsed)) return std::format("the report of the {} {} can't be read: {}", job, k + 1, *e);
        for (auto& s : std::get<std::vector<Suite>>(parsed)) {
            auto it = std::find_if(suites.begin(), suites.end(), [&](const Suite& x) { return x.name == s.name; });
            if (it == suites.end()) {
                suites.push_back(std::move(s));
                continue;
            }
            it->failures += s.failures;
            it->disabled += s.disabled;
            it->skipped += s.skipped;
            it->errors += s.errors;
            it->time += s.time;
            for (auto& c : s.cases) it->cases.push_back(std::move(c));
        }
    }
    std::int64_t failures = 0, disabled = 0, errors = 0;
    std::size_t tests = 0;
    double time = 0;
    std::string body;
    for (const auto& s : suites) {
        tests += s.cases.size();
        failures += s.failures;
        disabled += s.disabled;
        errors += s.errors;
        time += s.time;
        body += std::format("  <testsuite name=\"{}\" tests=\"{}\" failures=\"{}\" disabled=\"{}\" skipped=\"{}\" errors=\"{}\" time=\"{:.3f}\">\n",
                            escape(s.name), s.cases.size(), s.failures, s.disabled, s.skipped, s.errors, s.time);
        for (const auto& c : s.cases) body += "    " + c.xml + "\n";
        body += "  </testsuite>\n";
    }
    std::string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    out += std::format("<testsuites tests=\"{}\" failures=\"{}\" disabled=\"{}\" errors=\"{}\" time=\"{:.3f}\" name=\"AllTests\">\n", tests,
                       failures, disabled, errors, time);
    out += body;
    out += "</testsuites>\n";
    merged = std::move(out);
    return std::nullopt;
}

std::variant<std::vector<cmake::native::CreatedJob>, std::string> CreatedJobs(const dsl::DeclaredJob& list, const std::string& listing) {
    auto parsed = ParseReport(listing);
    if (auto* e = std::get_if<std::string>(&parsed)) return std::format("{}: its listing can't be read: {}", list.id, *e);
    auto programIt = list.fields.find("program");
    if (programIt == list.fields.end()) return std::format("{}: the list job has no program", list.id);
    const std::string task = ProgramTask(list);
    const bool disabled = getBool(list.fields, "disabled");
    // The listed test cases of each suite, by full name, in the listing's
    // order; a suite whose test cases are all left out gets no job.
    std::vector<std::pair<std::string, std::vector<std::string>>> suites;
    for (const auto& s : std::get<std::vector<Suite>>(parsed)) {
        for (const auto& c : s.cases) {
            if (Disabled(c) && !disabled) continue;
            auto it = std::find_if(suites.begin(), suites.end(), [&](const auto& x) { return x.first == s.name; });
            if (it == suites.end()) it = suites.insert(suites.end(), {s.name, {}});
            it->second.push_back(FullName(c));
        }
    }
    std::vector<cmake::native::CreatedJob> out;
    for (const auto& [suite, tests] : suites) {
        FieldValues f;
        f["program"] = programIt->second;
        f["task"] = Value::String(task);
        f["suite"] = Value::String(suite);
        std::vector<Value> names;
        for (const auto& t : tests) names.push_back(Value::String(t));
        f["tests"] = Value::List(std::move(names));
        for (const char* name : {"repeat", "brief", "disabled", "coverage", "notes", "sanitizers"}) {
            if (auto it = list.fields.find(name); it != list.fields.end()) f[name] = it->second;
        }
        auto cmd = googletest::Translate("googletest.suite", f, Context{});
        if (auto* e = std::get_if<std::string>(&cmd)) return std::format("{}: {}", list.id, *e);
        auto& command = std::get<Command>(cmd);
        cmake::native::CreatedJob cj;
        dsl::DeclaredJob& j = cj.job;
        j.id = std::format("{}.{}", list.id, out.size());
        j.kind = "googletest.suite";
        j.rule = list.rule;
        j.file = list.file;
        j.pos = list.pos;
        j.tools = list.tools;
        j.hosts = list.hosts;
        j.inputs = std::move(command.inputs);
        j.outputs = std::move(command.outputs);
        j.run = std::move(command.run);
        j.fields = std::move(f);
        // Named by the program's task and the suite (ENGINE-006).
        cj.label = task + " " + suite;
        out.push_back(std::move(cj));
    }
    return out;
}

std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report) {
    const std::string task = ProgramTask(job);
    if (job.kind == "googletest.list") return std::format("the program of \"{}\" {} when listing its tests", task, ended(exit_code));
    if (!report) return std::format("the program of \"{}\" wrote no report: it {}", task, ended(exit_code));
    auto parsed = ParseReport(*report);
    if (auto* e = std::get_if<std::string>(&parsed)) {
        return std::format("the program of \"{}\" {}, and its report can't be read: {}", task, ended(exit_code), *e);
    }
    std::string failed;
    std::size_t n = 0;
    for (const auto& s : std::get<std::vector<Suite>>(parsed)) {
        for (const auto& c : s.cases) {
            if (!c.failed) continue;
            failed += (failed.empty() ? "" : ", ") + FullName(c);
            ++n;
        }
    }
    if (n == 0) return std::format("the program of \"{}\" {}, and its report names no failed test", task, ended(exit_code));
    return std::format("{} of \"{}\" failed: {}", n == 1 ? "a test" : std::format("{} tests", n), task, failed);
}

std::vector<std::pair<std::string, std::string>> SanitizerEnvironment(const std::vector<std::string>& sanitizers, const std::string& os) {
    std::vector<std::pair<std::string, std::string>> out;
    auto has = [&](const char* s) { return std::find(sanitizers.begin(), sanitizers.end(), s) != sanitizers.end(); };
    if (has("address")) out.emplace_back("ASAN_OPTIONS", os == "macos" ? "halt_on_error=1:detect_leaks=0" : "halt_on_error=1:detect_leaks=1");
    if (has("undefined")) out.emplace_back("UBSAN_OPTIONS", "halt_on_error=1:print_stacktrace=1");
    if (has("thread")) out.emplace_back("TSAN_OPTIONS", "halt_on_error=1");
    return out;
}

std::vector<std::string> SanitizersOf(const dsl::DeclaredJob& job) {
    std::vector<std::string> out;
    if (job.kind != "googletest.run" && job.kind != "googletest.list" && job.kind != "googletest.suite") return out;
    auto it = job.fields.find("sanitizers");
    if (it == job.fields.end()) return out;
    for (const auto& v : it->second.items) out.push_back(v.Plain());
    return out;
}

}  // namespace jolt::cxx::googletest
