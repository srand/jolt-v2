#include "golang/report.hpp"

#include "cxx/googletest.hpp"

#include <gopp/encoding/json.hpp>

#include <algorithm>
#include <format>

namespace jolt::golang {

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

std::string str(const gopp::json::Value& v, std::string_view key) {
    const auto& x = v[key];
    return x.IsString() ? x.AsString().str() : std::string();
}

}  // namespace

std::variant<std::vector<PackageResult>, std::string> ParseTestEvents(std::string_view text) {
    std::vector<PackageResult> out;
    auto package = [&](const std::string& name) -> PackageResult& {
        auto it = std::find_if(out.begin(), out.end(), [&](const PackageResult& p) { return p.name == name; });
        if (it != out.end()) return *it;
        out.push_back(PackageResult{name, "", 0, "", {}});
        return out.back();
    };
    int line = 0;
    std::size_t k = 0;
    while (k < text.size()) {
        std::size_t nl = text.find('\n', k);
        std::string_view l = text.substr(k, nl == std::string_view::npos ? std::string_view::npos : nl - k);
        k = nl == std::string_view::npos ? text.size() : nl + 1;
        ++line;
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.remove_suffix(1);
        if (!l.starts_with("{")) continue;
        gopp::json::Value v;
        if (auto err = gopp::json::Unmarshal(l, &v); err || !v.IsObject()) continue;
        if (!v["Action"].IsString()) return std::format("line {}: the event has no Action", line);
        const std::string action = str(v, "Action");
        // go 1.24 and later report a package's build output by its import
        // path, as "p [p.test]".
        if (action == "build-output" || action == "build-fail") {
            std::string ip = str(v, "ImportPath");
            ip = ip.substr(0, ip.find(' '));
            if (!ip.empty()) package(ip).output += str(v, "Output");
            continue;
        }
        const std::string pkg = str(v, "Package");
        if (pkg.empty()) continue;
        PackageResult& p = package(pkg);
        const std::string test = str(v, "Test");
        double elapsed = v["Elapsed"].IsNumber() ? v["Elapsed"].AsNumber() : 0;
        if (test.empty()) {
            if (action == "output") p.output += str(v, "Output");
            if (action == "pass" || action == "fail" || action == "skip") {
                p.action = action;
                p.elapsed = elapsed;
            }
            continue;
        }
        auto it = std::find_if(p.tests.begin(), p.tests.end(), [&](const TestResult& t) { return t.name == test; });
        if (it == p.tests.end()) {
            p.tests.push_back(TestResult{test, "", 0, ""});
            it = p.tests.end() - 1;
        }
        if (action == "output") it->output += str(v, "Output");
        if (action == "pass" || action == "fail" || action == "skip") {
            it->action = action;
            it->elapsed = elapsed;
        }
    }
    return out;
}

std::string JUnit(const std::vector<PackageResult>& packages) {
    std::size_t tests = 0;
    std::int64_t failures = 0;
    double time = 0;
    std::string body;
    for (const auto& p : packages) {
        std::string cases;
        std::int64_t pf = 0, ps = 0;
        std::size_t n = 0;
        bool testFailed = false;
        for (const auto& t : p.tests) {
            ++n;
            std::string head = std::format("<testcase name=\"{}\" classname=\"{}\" time=\"{:.3f}\"", escape(t.name), escape(p.name), t.elapsed);
            if (t.action == "fail" || t.action.empty()) {
                ++pf;
                testFailed = true;
                cases += std::format("    {}>\n      <failure message=\"{}\" type=\"\">{}</failure>\n    </testcase>\n", head,
                                     t.action.empty() ? "Did not finish" : "Failed", escape(t.output));
            } else if (t.action == "skip") {
                ++ps;
                cases += std::format("    {}>\n      <skipped message=\"{}\"/>\n    </testcase>\n", head, escape(t.output));
            } else {
                cases += std::format("    {}/>\n", head);
            }
        }
        if ((p.action == "fail" || p.action.empty()) && !testFailed) {
            ++n;
            ++pf;
            cases += std::format("    <testcase name=\"{}\" classname=\"{}\" time=\"{:.3f}\">\n      <failure message=\"Failed\" type=\"\">{}</failure>\n    </testcase>\n",
                                 escape(p.name), escape(p.name), p.elapsed, escape(p.output));
        }
        body += std::format("  <testsuite name=\"{}\" tests=\"{}\" failures=\"{}\" disabled=\"0\" skipped=\"{}\" errors=\"0\" time=\"{:.3f}\">\n", escape(p.name), n,
                            pf, ps, p.elapsed);
        body += cases;
        body += "  </testsuite>\n";
        tests += n;
        failures += pf;
        time += p.elapsed;
    }
    std::string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    out += std::format("<testsuites tests=\"{}\" failures=\"{}\" disabled=\"0\" errors=\"0\" time=\"{:.3f}\" name=\"AllTests\">\n", tests, failures, time);
    out += body;
    out += "</testsuites>\n";
    return out;
}

std::optional<std::string> MergeReports(const std::vector<std::string>& reports, std::string& merged) {
    return cxx::googletest::MergeReports(reports, merged, "go.test job");
}

std::vector<std::pair<std::string, std::string>> FailedTests(const std::vector<PackageResult>& packages) {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& p : packages) {
        bool any = false;
        for (const auto& t : p.tests) {
            if (t.action != "fail" && !t.action.empty()) continue;
            any = true;
            bool inner = std::any_of(p.tests.begin(), p.tests.end(), [&](const TestResult& s) {
                return (s.action == "fail" || s.action.empty()) && s.name.starts_with(t.name + "/");
            });
            if (!inner) out.emplace_back(p.name, t.name);
        }
        if (!any && (p.action == "fail" || p.action.empty())) out.emplace_back(p.name, "");
    }
    return out;
}

}  // namespace jolt::golang
