#include "rust/report.hpp"

#include <algorithm>
#include <cctype>
#include <optional>

namespace jolt::rust {

namespace {

std::string_view trimLeft(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    return s;
}

std::string_view trimRight(std::string_view s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

std::string baseName(std::string_view p) {
    auto slash = p.find_last_of("/\\");
    return std::string(slash == std::string_view::npos ? p : p.substr(slash + 1));
}

}  // namespace

std::string CrateOfExecutable(const std::string& file_name) {
    std::string n = file_name;
    if (n.ends_with(".exe")) n.resize(n.size() - 4);
    auto dash = n.rfind('-');
    if (dash == std::string::npos) return n;
    std::string_view hash = std::string_view(n).substr(dash + 1);
    bool hex = !hash.empty() && std::all_of(hash.begin(), hash.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)); });
    return hex ? n.substr(0, dash) : n;
}

std::vector<golang::PackageResult> ParseCargoTest(std::string_view output, const TestBinaries& binaries) {
    std::vector<golang::PackageResult> packages;
    auto packageOf = [&](const std::string& name) -> golang::PackageResult& {
        for (auto& p : packages) {
            if (p.name == name) return p;
        }
        golang::PackageResult p;
        p.name = name;
        p.action = "pass";
        packages.push_back(std::move(p));
        return packages.back();
    };
    // The binary being read.
    struct Run {
        std::string package;
        std::string crate;
        bool doc = false;
        bool harness = false;  // it printed "running <n> tests"
        bool failed = false;   // cargo said it failed
        std::string output;
        std::vector<std::size_t> cases;  // its test cases, in its package's tests
    };
    std::optional<Run> run;
    // The test whose "---- <name> stdout ----" section is being read.
    std::optional<std::pair<std::string, std::size_t>> section;  // package, index
    auto endRun = [&]() {
        if (!run) return;
        if (!run->harness) {
            // A custom harness: one test case named after the binary.
            golang::TestResult t;
            t.name = run->crate;
            t.action = run->failed ? "fail" : "pass";
            t.output = run->output;
            auto& p = packageOf(run->package);
            p.tests.push_back(std::move(t));
            if (run->failed) p.action = "fail";
        }
        run.reset();
        section.reset();
    };
    std::size_t k = 0;
    while (k < output.size()) {
        std::size_t nl = output.find('\n', k);
        std::string_view raw = output.substr(k, nl == std::string_view::npos ? std::string_view::npos : nl - k);
        k = nl == std::string_view::npos ? output.size() : nl + 1;
        std::string_view line = trimRight(raw);
        std::string_view t = trimLeft(line);
        if (t.starts_with("Running ") && t.ends_with(")") && t.find(" (") != std::string_view::npos) {
            endRun();
            std::string exe = baseName(t.substr(t.rfind(" (") + 2, t.size() - t.rfind(" (") - 3));
            Run r;
            r.crate = CrateOfExecutable(exe);
            auto it = binaries.executables.find(exe);
            r.package = it != binaries.executables.end() ? it->second : r.crate;
            run = std::move(r);
            continue;
        }
        if (t.starts_with("Doc-tests ")) {
            endRun();
            Run r;
            r.crate = std::string(trimLeft(t.substr(10)));
            r.doc = true;
            auto it = binaries.libraries.find(r.crate);
            r.package = it != binaries.libraries.end() ? it->second : r.crate;
            run = std::move(r);
            continue;
        }
        if (!run) continue;
        if (t.starts_with("error: test failed, to rerun pass")) {
            run->failed = true;
            continue;
        }
        if (line.starts_with("running ") && (line.ends_with(" tests") || line.ends_with(" test"))) {
            run->harness = true;
            section.reset();
            continue;
        }
        if (run->harness && line.starts_with("test ") && line.find(" ... ") != std::string_view::npos) {
            std::size_t dots = line.rfind(" ... ");
            std::string name(line.substr(5, dots - 5));
            std::string_view result = line.substr(dots + 5);
            std::string action;
            if (result == "ok") action = "pass";
            else if (result.starts_with("FAILED")) action = "fail";
            else if (result.starts_with("ignored")) action = "skip";
            else continue;  // a benchmark's line
            golang::TestResult tr;
            tr.name = run->doc ? name : run->crate + "::" + name;
            tr.action = action;
            if (action == "skip" && result.size() > 9) tr.output = std::string(result.substr(9));  // ignored, <reason>
            auto& p = packageOf(run->package);
            p.tests.push_back(std::move(tr));
            run->cases.push_back(p.tests.size() - 1);
            if (action == "fail") p.action = "fail";
            continue;
        }
        if (run->harness && line.starts_with("---- ") && line.ends_with(" stdout ----")) {
            std::string name(line.substr(5, line.size() - 5 - 12));
            const std::string full = run->doc ? name : run->crate + "::" + name;
            section.reset();
            auto& p = packageOf(run->package);
            for (auto c : run->cases) {
                if (p.tests[c].name == full) section = std::pair{run->package, c};
            }
            continue;
        }
        if (run->harness && (line == "failures:" || line.starts_with("test result: "))) {
            section.reset();
            continue;
        }
        if (section) {
            packageOf(section->first).tests[section->second].output += std::string(raw) + "\n";
            continue;
        }
        if (!run->harness) run->output += std::string(raw) + "\n";
    }
    endRun();
    return packages;
}

}  // namespace jolt::rust
