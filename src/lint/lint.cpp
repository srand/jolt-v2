#include "lint/lint.hpp"
#include "files/paths.hpp"

#include "cxx/googletest.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <set>

namespace jolt::lint {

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

FieldDecl field(std::string name, ValueType type, bool required = false, std::vector<std::string> allowed = {}) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    d.allowed = std::move(allowed);
    return d;
}

const std::vector<FieldDecl> runFields = {
    field("files", paths(), true),
    field("program", str(), true),
    field("args", ValueType::ListOf(str())),
    field("mode", ValueType::EnumOf({"check", "format"})),
    field("stdin", ValueType::Of(ValueType::Kind::boolean)),
    field("config", paths()),
    field("config_names", ValueType::ListOf(str())),
    field("batch", ValueType::Of(ValueType::Kind::integer)),
};
const std::vector<FieldDecl> reportFields = {field("reports", paths(), true)};
const std::vector<FieldDecl> noFields;

const Value* get(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    return it == f.end() ? nullptr : &it->second;
}
std::string getString(const FieldValues& f, const std::string& name, const std::string& def = {}) {
    const Value* v = get(f, name);
    return v && v->kind != Value::Kind::none ? v->Plain() : def;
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
Value withPath(std::string prefix, const Value& p) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::path, p.text, p.producer});
    return v;
}
Value withPlaceholder(std::string prefix, std::string name) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::placeholder, std::move(name)});
    return v;
}

// The task a job's id names: ids are <instance>/<rule>#<n>, and an instance
// is <task>[:<param>=<value>[,...]]@<config>.
std::string producerTask(const std::string& producer) {
    std::string inst = producer.substr(0, producer.rfind('/'));
    return inst.substr(0, inst.find_first_of(":@"));
}

// A file as rule 7 describes it, for errors: "the file x of the workspace"
// or "y of the task t".
std::string described(const Value& f) {
    if (f.producer.empty()) return std::format("the workspace file {}", f.text);
    return std::format("{} of the task \"{}\"", f.text, producerTask(f.producer));
}

// The lines of a text, each with its newline if it has one.
std::vector<std::string> lines(const std::string& s) {
    std::vector<std::string> out;
    std::size_t k = 0;
    while (k < s.size()) {
        std::size_t nl = s.find('\n', k);
        if (nl == std::string::npos) {
            out.push_back(s.substr(k));
            break;
        }
        out.push_back(s.substr(k, nl + 1 - k));
        k = nl + 1;
    }
    return out;
}

enum class Op { equal, del, ins };

// The edit script that turns a into b: Myers's greedy algorithm on the
// lines between their common prefix and suffix, or, past a bound on the
// edit distance, every line of that middle deleted and then inserted.
std::vector<Op> editScript(const std::vector<std::string>& a, const std::vector<std::string>& b) {
    std::size_t pre = 0;
    while (pre < a.size() && pre < b.size() && a[pre] == b[pre]) ++pre;
    std::size_t suf = 0;
    while (suf < a.size() - pre && suf < b.size() - pre && a[a.size() - 1 - suf] == b[b.size() - 1 - suf]) ++suf;
    const long n = static_cast<long>(a.size() - pre - suf), m = static_cast<long>(b.size() - pre - suf);
    std::vector<Op> middle;
    auto A = [&](long i) -> const std::string& { return a[pre + static_cast<std::size_t>(i)]; };
    auto B = [&](long j) -> const std::string& { return b[pre + static_cast<std::size_t>(j)]; };
    const long maxD = std::min<long>(n + m, 2000);
    // v[k] for diagonals -d..d, kept for each d to walk back.
    std::vector<std::vector<long>> trace;
    std::vector<long> v(static_cast<std::size_t>(2 * maxD + 3), 0);
    const long off = maxD + 1;
    long found = -1;
    if (n == 0 && m == 0) found = 0;
    for (long d = 0; found < 0 && d <= maxD; ++d) {
        for (long k = -d; k <= d; k += 2) {
            long x;
            if (k == -d || (k != d && v[static_cast<std::size_t>(off + k - 1)] < v[static_cast<std::size_t>(off + k + 1)])) {
                x = v[static_cast<std::size_t>(off + k + 1)];
            } else {
                x = v[static_cast<std::size_t>(off + k - 1)] + 1;
            }
            long y = x - k;
            while (x < n && y < m && A(x) == B(y)) {
                ++x;
                ++y;
            }
            v[static_cast<std::size_t>(off + k)] = x;
            if (x >= n && y >= m) {
                found = d;
                break;
            }
        }
        trace.push_back(v);
    }
    if (found < 0) {
        middle.assign(static_cast<std::size_t>(n), Op::del);
        middle.insert(middle.end(), static_cast<std::size_t>(m), Op::ins);
    } else if (n > 0 || m > 0) {
        // Back from (n, m): trace[d - 1] is v before step d.
        long x = n, y = m;
        std::vector<Op> rev;
        auto at = [&](const std::vector<long>& pv, long k) { return pv[static_cast<std::size_t>(off + k)]; };
        for (long d = found; d > 0; --d) {
            const std::vector<long>& pv = trace[static_cast<std::size_t>(d - 1)];
            const long k = x - y;
            const long prevK = (k == -d || (k != d && at(pv, k - 1) < at(pv, k + 1))) ? k + 1 : k - 1;
            const long prevX = at(pv, prevK);
            const long prevY = prevX - prevK;
            while (x > prevX && y > prevY) {
                rev.push_back(Op::equal);
                --x;
                --y;
            }
            if (x == prevX) {
                rev.push_back(Op::ins);
                --y;
            } else {
                rev.push_back(Op::del);
                --x;
            }
        }
        // Step 0's diagonal from (0, 0).
        while (x > 0 && y > 0) {
            rev.push_back(Op::equal);
            --x;
            --y;
        }
        middle.assign(rev.rbegin(), rev.rend());
    }
    std::vector<Op> out(pre, Op::equal);
    out.insert(out.end(), middle.begin(), middle.end());
    out.insert(out.end(), suf, Op::equal);
    return out;
}

}  // namespace

bool IsPrimitive(const std::string& kind) { return kind == "lint.run" || kind == "lint.report"; }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "lint.run") return runFields;
    if (kind == "lint.report") return reportFields;
    return noFields;
}

std::string Name(const Value& file) {
    if (file.producer.empty()) return file.text;
    return producerTask(file.producer) + "/" + file.text;
}

std::vector<std::vector<Value>> Batches(const std::vector<Value>& files, std::size_t n) {
    std::vector<std::vector<Value>> out;
    if (n == 0) n = 1;
    for (std::size_t k = 0; k < files.size(); k += n) {
        out.emplace_back(files.begin() + static_cast<std::ptrdiff_t>(k), files.begin() + static_cast<std::ptrdiff_t>(std::min(files.size(), k + n)));
    }
    return out;
}

std::string Label(const dsl::DeclaredJob& job) {
    auto files = getList(job.fields, "files");
    if (files.empty()) return std::string();
    std::string label = Name(files.front());
    if (files.size() > 1) label += std::format(" +{}", files.size() - 1);
    return label;
}

std::optional<FieldError> Check(const FieldValues& f, const std::string& task, const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& name) { return names ? names(name) : name; };
    const auto files = getList(f, "files");
    if (files.empty()) {
        return FieldError{"files", std::format("the task \"{}\" sets {} to an empty list: rule.lint checks at least one file", task, n("files"))};
    }
    const Value* batch = get(f, "batch");
    const std::int64_t size = batch && batch->kind == Value::Kind::integer ? batch->i : 1;
    if (size < 1) {
        return FieldError{"batch", std::format("the task \"{}\" sets {} to {}: a batch holds at least 1 file", task, n("batch"), size)};
    }
    // ${file} inside a longer element names the one file a run checks
    // (rule 3): with batches of files, a run in mode check that doesn't read
    // its standard input checks several.
    if (getString(f, "mode", "check") == "check" && !getBool(f, "stdin") && size > 1) {
        for (const auto& a : getList(f, "args")) {
            const std::string s = a.Plain();
            if (s == FileText || s.find(FileText) == std::string::npos) continue;
            return FieldError{"args", std::format("the task \"{}\": the element \"{}\" of {} holds {} inside a longer element, which names the one "
                                                  "file a run checks, but with {} = {} a run checks up to {} files; give {} as an element of its "
                                                  "own, or set {} = 1",
                                                  task, s, n("args"), FileText, n("batch"), size, size, FileText, n("batch"))};
        }
    }
    std::map<std::string, Value> seen;
    for (const auto& file : files) {
        auto [it, added] = seen.emplace(Name(file), file);
        if (added) continue;
        return FieldError{"files", std::format("the task \"{}\": {} holds two files named \"{}\" in the lint artifact: {} and {}", task, n("files"),
                                               it->first, described(it->second), described(file))};
    }
    return std::nullopt;
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& f, const Context& ctx) {
    Command c;
    if (kind == "lint.report") {
        for (const auto& r : getList(f, "reports")) c.inputs.push_back(r);
        c.outputs.push_back(ctx.task_name + ".xml");
        return c;
    }
    if (kind != "lint.run") return std::format("there is no primitive named \"{}\"", kind);
    if (auto e = Check(f, ctx.task_name)) return e->message;
    const auto files = getList(f, "files");
    const std::string mode = getString(f, "mode", "check");
    const bool stdinMode = getBool(f, "stdin");

    // Its inputs: its files, the files of config, and the configuration
    // files of config_names in the directories of its workspace files and
    // their parents, up to the workspace's root (rules 2 and 4).
    std::set<std::pair<std::string, std::string>> added;
    auto input = [&](const Value& p) {
        if (added.emplace(p.producer, p.text).second) c.inputs.push_back(p);
    };
    for (const auto& file : files) input(file);
    for (const auto& file : getList(f, "config")) input(file);
    std::map<std::string, bool> exists;
    auto found = [&](const std::string& p) {
        auto it = exists.find(p);
        if (it != exists.end()) return it->second;
        const bool is = ctx.read_file && ctx.read_file(p).has_value();
        exists.emplace(p, is);
        return is;
    };
    for (const auto& name : getList(f, "config_names")) {
        for (const auto& file : files) {
            if (!file.producer.empty()) continue;
            std::string dir = filepath::Dir(file.text).str();
            if (dir == ".") dir.clear();
            while (true) {
                const std::string candidate = dir.empty() ? name.Plain() : dir + "/" + name.Plain();
                if (found(candidate)) input(Value::Path(candidate));
                if (dir.empty()) break;
                std::string up = filepath::Dir(dir).str();
                dir = up == "." ? std::string() : up;
            }
        }
    }

    // Its outputs: for each file, an empty <name>.lint in mode check or its
    // formatted content at <name> in mode format (rule 7), then its report
    // (rule 8).
    std::vector<std::string> names;
    for (const auto& file : files) names.push_back(Name(file));
    for (const auto& name : names) c.outputs.push_back(mode == "format" ? name : name + ".lint");
    const std::string report = names.front() + ReportSuffix;
    c.outputs.push_back(report);

    c.run.push_back(withPlaceholder("", HelperPlaceholder));
    c.run.push_back(text("--mode=" + mode));
    if (stdinMode) c.run.push_back(text("--stdin"));
    c.run.push_back(text("--suite=" + ctx.task_name));
    c.run.push_back(withPlaceholder("--out=", "out"));
    c.run.push_back(text("--report=" + report));
    for (std::size_t k = 0; k < files.size(); ++k) {
        // A workspace file by its path relative to the workspace's root,
        // where the job runs; another by the path it is staged at (rule 3).
        c.run.push_back(files[k].producer.empty() ? text("--file=" + files[k].text) : withPath("--file=", files[k]));
        c.run.push_back(text("--name=" + names[k]));
    }
    c.run.push_back(text("--"));
    c.run.push_back(*get(f, "program"));
    for (const auto& a : getList(f, "args")) c.run.push_back(a);
    return c;
}

std::string ProgramName(const dsl::DeclaredJob& job) {
    auto it = job.fields.find("program");
    if (it == job.fields.end()) return "the program";
    for (const auto& s : it->second.segments) {
        if (s.kind != Segment::Kind::placeholder) continue;
        if (s.text.starts_with("host.")) return s.text.substr(5);
        if (s.text.starts_with("tool:")) {
            const std::string t = s.text.substr(5);
            const std::size_t dot = t.find('.');
            return dot == std::string::npos ? t : t.substr(dot + 1);
        }
        return s.text;
    }
    return filepath::Base(it->second.Plain()).str();
}

std::vector<std::string> FailedFiles(const std::string& report) {
    std::vector<std::string> out;
    auto parsed = cxx::googletest::ParseReport(report);
    if (!std::holds_alternative<std::vector<cxx::googletest::Suite>>(parsed)) return out;
    for (const auto& s : std::get<std::vector<cxx::googletest::Suite>>(parsed)) {
        for (const auto& c : s.cases) {
            if (c.failed && std::find(out.begin(), out.end(), c.name) == out.end()) out.push_back(c.name);
        }
    }
    return out;
}

std::string Failure(const std::string& instance, const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report,
                    const std::string& output) {
    const std::string program = ProgramName(job);
    const bool format = job.fields.contains("mode") && job.fields.at("mode").Plain() == "format";
    std::vector<std::string> failed;
    if (report) failed = FailedFiles(*report);
    if (failed.empty()) {
        std::string out = output;
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
        if (out.empty()) return std::format("{}: the lint job exited with status {}", instance, exit_code);
        return std::format("{}: the lint job exited with status {}:\n{}", instance, exit_code, out);
    }
    std::string files;
    for (const auto& f : failed) files += (files.empty() ? "" : ", ") + f;
    const std::string count = failed.size() == 1 ? std::string("1 file") : std::format("{} files", failed.size());
    if (format) return std::format("{}: {} failed the format check with {}: {}", instance, count, program, files);
    return std::format("{}: {} failed the check with {}: {}", instance, count, program, files);
}

std::string UnifiedDiff(const std::string& path, const std::string& before, const std::string& after) {
    if (before == after) return std::string();
    const auto a = lines(before), b = lines(after);
    const auto ops = editScript(a, b);
    constexpr std::size_t context = 3;
    // The positions in ops of the changes, grouped into hunks: two changes
    // whose context touches share one, as diff -u's.
    std::vector<std::pair<std::size_t, std::size_t>> hunks;  // [first, last] op indexes of changes
    std::optional<std::size_t> lastChange;
    for (std::size_t k = 0; k < ops.size(); ++k) {
        if (ops[k] == Op::equal) continue;
        if (lastChange && k - *lastChange - 1 <= 2 * context) {
            hunks.back().second = k;
        } else {
            hunks.emplace_back(k, k);
        }
        lastChange = k;
    }
    // The line numbers at each op: of a and of b before it.
    std::vector<std::size_t> ai(ops.size() + 1), bi(ops.size() + 1);
    for (std::size_t k = 0; k < ops.size(); ++k) {
        ai[k + 1] = ai[k] + (ops[k] != Op::ins ? 1 : 0);
        bi[k + 1] = bi[k] + (ops[k] != Op::del ? 1 : 0);
    }
    auto line = [](std::string& out, char mark, const std::string& l) {
        out += mark;
        out += l;
        if (!l.ends_with("\n")) out += "\n\\ No newline at end of file\n";
    };
    std::string out = std::format("--- a/{}\n+++ b/{}\n", path, path);
    for (const auto& [first, last] : hunks) {
        const std::size_t from = first >= context ? first - context : 0;
        const std::size_t to = std::min(ops.size(), last + 1 + context);
        const std::size_t aCount = ai[to] - ai[from], bCount = bi[to] - bi[from];
        // A hunk without lines of one side starts at the line before it.
        const std::size_t aStart = aCount == 0 ? ai[from] : ai[from] + 1;
        const std::size_t bStart = bCount == 0 ? bi[from] : bi[from] + 1;
        // As diff -u writes a range: a count of 1 left out with its comma.
        auto range = [](std::size_t start, std::size_t count) {
            return count == 1 ? std::format("{}", start) : std::format("{},{}", start, count);
        };
        out += std::format("@@ -{} +{} @@\n", range(aStart, aCount), range(bStart, bCount));
        for (std::size_t k = from; k < to; ++k) {
            if (ops[k] == Op::equal) line(out, ' ', a[ai[k]]);
            else if (ops[k] == Op::del) line(out, '-', a[ai[k]]);
            else line(out, '+', b[bi[k]]);
        }
    }
    return out;
}

std::optional<dsl::HostDef> FallbackHost(const std::string& name) {
    if (name != "clang-format" && name != "shellcheck" && name != "ruff" && name != "gofmt" && name != "rustfmt") return std::nullopt;
    dsl::HostDef h;
    h.name = name;
    h.file = "<lint>";
    h.evaluated_dirs = std::vector<std::string>{};
    return h;
}

}  // namespace jolt::lint
