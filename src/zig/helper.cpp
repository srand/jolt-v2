// Jolt's Zig helper (ZIG-001, ZIG-002): this executable started as
// jolt-zig in a zig.build or zig.test job's sandbox. It runs the job's zig
// with its caches in the job's temp directory and, for a test, writes the
// JUnit XML report of the tests zig's test binary ran.
//
//   jolt-zig build|test --zig=<zig> --tmp=<dir> [--suite=<name>]
//            [--report=<file>] -- <zig arguments>
#include "zig/primitives.hpp"
#include "files/paths.hpp"

#include "ident/run.hpp"

#include <gopp/fmt.hpp>
#include <gopp/os.hpp>
#include <gopp/syscall.hpp>
#include <gopp/path/filepath.hpp>

#include <cctype>
#include <format>


namespace jolt::zig {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

std::string escape(std::string_view s) {
    std::string out;
    for (char c : s) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\n': out += "&#10;"; break;
        case '\r': out += "&#13;"; break;
        case '\t': out += "&#9;"; break;
        default:
            // XML 1.0 has no other control characters.
            if (static_cast<unsigned char>(c) < 0x20) continue;
            out += c;
        }
    }
    return out;
}

std::vector<std::string> linesOf(const std::string& s) {
    std::vector<std::string> out;
    for (std::size_t k = 0; k < s.size();) {
        std::size_t nl = s.find('\n', k);
        std::string l = s.substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? s.size() : nl + 1;
        if (!l.empty() && l.back() == '\r') l.pop_back();
        out.push_back(l);
    }
    return out;
}

// A line "<n>/<total> <name>...<rest>" of the test binary: n, total, the
// name and the rest of the line.
struct Marker {
    std::size_t n = 0, total = 0;
    std::string name, rest;
};
std::optional<Marker> marker(const std::string& line) {
    Marker m;
    std::size_t k = 0;
    auto number = [&](std::size_t& to) {
        std::size_t start = k;
        while (k < line.size() && std::isdigit(static_cast<unsigned char>(line[k]))) to = to * 10 + static_cast<std::size_t>(line[k++] - '0');
        return k > start && k - start < 10;
    };
    if (!number(m.n) || k >= line.size() || line[k] != '/') return std::nullopt;
    ++k;
    if (!number(m.total) || k >= line.size() || line[k] != ' ') return std::nullopt;
    ++k;
    std::size_t dots = line.find("...", k);
    if (dots == std::string::npos || dots == k) return std::nullopt;
    m.name = line.substr(k, dots - k);
    m.rest = line.substr(dots + 3);
    return m;
}

// The lines that end the last test's output: the test binary's summary,
// and zig's own report of the command that failed.
bool summary(const std::string& line) {
    if (line.starts_with("All ") && line.ends_with(" passed.")) return true;
    if (line.find(" passed; ") != std::string::npos && line.find(" skipped; ") != std::string::npos) return true;
    if (line.starts_with("error: the following test command")) return true;
    return false;
}

int exitCode(int status) {
    if (status == -1) return 127;
    const gopp::syscall::WaitStatus ws(static_cast<gopp::uint32>(status));
    if (ws.Exited()) return ws.ExitStatus();
    return 128 + (ws.Signaled() ? static_cast<int>(ws.Signal().value) : 0);
}

struct Options {
    std::string mode, zig, tmp, suite, report;
    std::vector<std::string> args;
};

int run(const Options& o) {
    const std::string cache = filepath::Join(o.tmp, "zig-cache").str();
    const std::string global = filepath::Join(o.tmp, "zig-global-cache").str();
    for (const auto& d : {cache, global}) (void)gos::MkdirAll(d, 0777);
    std::vector<std::string> argv = {o.zig};
    argv.insert(argv.end(), o.args.begin(), o.args.end());
    ident::OutputOptions opts;
    // No cache is shared between jobs or read from the user's home
    // directory (ZIG-001 rule 4).
    opts.env = {{"ZIG_LOCAL_CACHE_DIR", cache}, {"ZIG_GLOBAL_CACHE_DIR", global}};
    // zig's output, and the test binary's, on the streams they wrote it
    // to (ENGINE-006 rules 7 and 28), and read together for the report.
    opts.with_stderr = true;
    opts.pass_stdout = true;
    opts.pass_stderr = true;
    int status = -1;
    std::string failed;
    opts.wait_status = &status;
    opts.failed_output = &failed;
    auto out = ident::Output(argv, opts);
    const std::string output = out ? *out : failed;
    const int code = exitCode(status);
    if (o.mode == "test" && !o.report.empty()) {
        auto tests = ParseTestOutput(output);
        // The report of the tests that ran; none if they didn't, as when
        // the compile failed (ZIG-002 rules 3 and 4).
        if (!tests.empty() || code == 0) {
            (void)gos::MkdirAll(filepath::Dir(o.report), 0777);
            (void)gos::WriteFile(o.report, JUnit(o.suite, tests), 0666);
        }
    }
    return code;
}

}  // namespace

std::vector<TestResult> ParseTestOutput(const std::string& output) {
    std::vector<TestResult> out;
    auto lines = linesOf(output);
    std::size_t k = 0;
    // The first test's line.
    std::optional<Marker> at;
    for (; k < lines.size(); ++k) {
        if (auto m = marker(lines[k]); m && m->n == 1 && m->total >= 1) {
            at = m;
            break;
        }
    }
    while (at) {
        // What followed the test's line up to the next test's or the
        // summary: the rest of its line, then whole lines.
        std::vector<std::string> segment = {at->rest};
        std::optional<Marker> next;
        for (++k; k < lines.size(); ++k) {
            if (auto m = marker(lines[k]); m && m->n == at->n + 1 && m->total == at->total) {
                next = m;
                break;
            }
            if (summary(lines[k])) break;
            segment.push_back(lines[k]);
        }
        TestResult t;
        t.name = at->name;
        // Its outcome: the last line that is OK, SKIP or FAIL (<error>), or
        // that ends with one, after what the test printed without a newline.
        std::optional<std::size_t> found;
        for (std::size_t j = segment.size(); j-- > 0 && !found;) {
            const std::string& l = segment[j];
            if (l == "OK" || l == "SKIP" || l.starts_with("FAIL (")) found = j;
        }
        for (std::size_t j = segment.size(); j-- > 0 && !found;) {
            const std::string& l = segment[j];
            if (l.ends_with("OK") || l.ends_with("SKIP") || (l.find("FAIL (") != std::string::npos && l.ends_with(")"))) found = j;
        }
        if (!found) {
            t.status = TestResult::Status::failed;
            t.error = "the test didn't finish";
            for (const auto& l : segment) t.output += l + "\n";
        } else {
            const std::string& l = segment[*found];
            if (auto f = l.rfind("FAIL ("); f != std::string::npos && l.ends_with(")")) {
                t.status = TestResult::Status::failed;
                t.error = l.substr(f + 6, l.size() - f - 7);
                for (std::size_t j = *found + 1; j < segment.size(); ++j) t.output += segment[j] + "\n";
            } else if (l.ends_with("SKIP")) {
                t.status = TestResult::Status::skipped;
            }
        }
        out.push_back(std::move(t));
        at = next;
    }
    return out;
}

std::string JUnit(const std::string& suite, const std::vector<TestResult>& tests) {
    std::size_t failures = 0, skipped = 0;
    std::string cases;
    for (const auto& t : tests) {
        std::string head = std::format("<testcase name=\"{}\" classname=\"{}\" time=\"0.000\"", escape(t.name), escape(suite));
        if (t.status == TestResult::Status::failed) {
            ++failures;
            cases += std::format("    {}>\n      <failure message=\"{}\" type=\"\">{}</failure>\n    </testcase>\n", head, escape(t.error),
                                 escape(t.error + "\n" + t.output));
        } else if (t.status == TestResult::Status::skipped) {
            ++skipped;
            cases += std::format("    {}>\n      <skipped message=\"SkipZigTest\"/>\n    </testcase>\n", head);
        } else {
            cases += std::format("    {}/>\n", head);
        }
    }
    std::string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    out += std::format("<testsuites tests=\"{}\" failures=\"{}\" disabled=\"0\" errors=\"0\" time=\"0.000\" name=\"AllTests\">\n", tests.size(), failures);
    out += std::format("  <testsuite name=\"{}\" tests=\"{}\" failures=\"{}\" disabled=\"0\" skipped=\"{}\" errors=\"0\" time=\"0.000\">\n", escape(suite),
                       tests.size(), failures, skipped);
    out += cases;
    out += "  </testsuite>\n";
    out += "</testsuites>\n";
    return out;
}

std::optional<int> ProgramMain(int argc, char** argv) {
    if (argc < 2 || filepath::Base(argv[0]) != "jolt-zig") return std::nullopt;
    Options o;
    o.mode = argv[1];
    bool args = false;
    for (int k = 2; k < argc; ++k) {
        std::string a = argv[k];
        if (args) {
            o.args.push_back(a);
            continue;
        }
        if (a == "--") {
            args = true;
            continue;
        }
        auto eq = a.find('=');
        std::string key = a.substr(0, eq), value = eq == std::string::npos ? std::string() : a.substr(eq + 1);
        if (key == "--zig") o.zig = value;
        else if (key == "--tmp") o.tmp = value;
        else if (key == "--suite") o.suite = value;
        else if (key == "--report") o.report = value;
        else {
            (void)gopp::fmt::Print(gos::Stderr, "jolt-zig: unknown option {}\n", a);
            return 2;
        }
    }
    if (o.mode != "build" && o.mode != "test") {
        (void)gopp::fmt::Print(gos::Stderr, "jolt-zig: unknown mode \"{}\"\n", o.mode);
        return 2;
    }
    return run(o);
}

}  // namespace jolt::zig
