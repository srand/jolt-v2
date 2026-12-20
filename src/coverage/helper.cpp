// Jolt's coverage helper (COVERAGE-001 rule 4): this executable started as
// jolt-coverage in a test job's sandbox, in front of the test program. It
// runs the program with the coverage runtime's data written into a
// directory of the job's own output, and, when the program succeeds,
// converts the data into Jolt's coverage data with the toolchain's tools.
//
//   jolt-coverage gcc|clang [options] -- <program> [arguments]
//
// Options: --data=<file> --raw=<dir> --tmp=<dir> --root=<ws root as the
// compiles saw it> --error=<file> --task=<the program's task>
// --gcov=<gcov> --note=<key>=<prefix>=<notes file>... (gcc)
// --profdata=<llvm-profdata> --cov=<llvm-cov> (clang).
#include "coverage/helper.hpp"

#include "coverage/coverage.hpp"
#include "files/paths.hpp"
#include "ident/run.hpp"

#include <gopp/fmt.hpp>
#include <gopp/os.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <set>

namespace jolt::coverage {

namespace filepath = jolt::paths;
namespace gos = gopp::os;

namespace {

struct Options {
    std::string mode, data, raw, tmp, root = "/jolt/ws", error, task, gcov, profdata, cov;
    // gcc's notes files: the key and path of their data files below raw
    // (<key>/<object without .o>), the workspace directory their compiles'
    // paths are relative to (DSL-022), and where the notes file is.
    struct Note {
        std::string key, prefix, path;
    };
    std::vector<Note> notes;
    // clang's instrumented archives and shared libraries the program
    // links, whose coverage mappings name the sources of the objects the
    // link didn't take, too.
    std::vector<std::string> objects;
    std::vector<std::string> program;
};

// The helper's own errors, on its stderr.
void printErr(const std::string& s) { (void)gos::Stderr.WriteString(s); }

int exitCode(int status) {
    if (status == -1) return 127;
    const gopp::syscall::WaitStatus ws(static_cast<gopp::uint32>(status));
    if (ws.Exited()) return ws.ExitStatus();
    return 128 + (ws.Signaled() ? static_cast<int>(ws.Signal().value) : 0);
}

// The regular files below dir whose names end with ext, relative to dir, sorted.
std::vector<std::string> filesBelow(const std::string& dir, const std::string& ext) {
    std::vector<std::string> out;
    (void)filepath::WalkDir(dir, [&](std::string_view p, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (err) return nullptr;
        if (d->IsDir() || !std::string_view(p).ends_with(ext)) return nullptr;
        auto [rel, rerr] = filepath::Rel(dir, p);
        if (!rerr) out.push_back(rel.str());
        return nullptr;
    });
    std::sort(out.begin(), out.end());
    return out;
}

class Helper {
public:
    explicit Helper(Options o) : o_(std::move(o)) {}

    int Run() {
        (void)gos::MkdirAll(o_.raw, 0777);
        (void)gos::MkdirAll(o_.tmp, 0777);
        if (o_.program.empty()) return fail("no program to run");
        // The program, with its coverage data written below raw: gcc's at
        // the path its objects name (/jolt/coverage/<key>/<object>.gcda)
        // with /jolt/coverage replaced, clang's one file per process.
        ident::OutputOptions opts;
        if (o_.mode == "gcc") {
            opts.env = {{"GCOV_PREFIX", o_.raw}, {"GCOV_PREFIX_STRIP", "2"}};
        } else if (o_.mode == "clang") {
            opts.env = {{"LLVM_PROFILE_FILE", filepath::Join(o_.raw, "%p-%m.profraw").str()}};
        } else {
            return fail(std::format("unknown mode \"{}\"", o_.mode));
        }
        // What the program prints goes to the helper's stdout and stderr,
        // each to the stream it printed it to, directly (ENGINE-006 rules 7
        // and 28): the helper reads none of it.
        opts.pass_stdout = true;
        opts.pass_stderr = true;
        opts.pass_only = true;
        int status = -1;
        opts.wait_status = &status;
        (void)ident::Output(o_.program, opts);
        // A test that fails publishes no coverage data (rule 16).
        if (int code = exitCode(status); code != 0) return code;
        return o_.mode == "gcc" ? gcc() : clang();
    }

private:
    Options o_;

    int fail(const std::string& why) {
        (void)gos::WriteFile(o_.error, why, 0666);
        printErr("jolt-coverage: " + why + "\n");
        return 1;
    }

    int uninstrumented() {
        return fail(std::format("the program of \"{}\" wrote no coverage data: it isn't instrumented, as \"{}\" builds it with cxx.coverage = false "
                                "and links nothing built with cxx.coverage = true",
                                o_.task, o_.task));
    }

    int write(const Data& d) {
        if (auto err = gos::WriteFile(o_.data, Encode(d), 0666)) return fail(std::format("can't write {}", o_.data));
        return 0;
    }

    int gcc() {
        const auto gcdas = filesBelow(o_.raw, ".gcda");
        if (gcdas.empty()) return uninstrumented();
        std::map<std::string, const Options::Note*> notes;  // by <key>/<object>
        for (const auto& n : o_.notes) notes[n.key] = &n;
        // Each data file beside its notes file, as gcov reads them, grouped
        // by the workspace their paths are relative to.
        std::map<std::string, std::vector<std::string>> byPrefix;
        auto place = [&](const Options::Note& n) -> std::optional<int> {
            const std::string at = filepath::Join(o_.raw, n.key + ".gcno").str();
            (void)gos::MkdirAll(filepath::Dir(at).str(), 0777);
            auto [data, rerr] = gos::ReadFile(n.path);
            if (rerr || gos::WriteFile(at, std::string_view(reinterpret_cast<const char*>(data.data()), data.size()), 0666)) {
                return fail(std::format("can't read the notes file {}", n.path));
            }
            return std::nullopt;
        };
        std::set<std::string> seen;
        for (const auto& g : gcdas) {
            const std::string key = g.substr(0, g.size() - 5);
            auto it = notes.find(key);
            if (it == notes.end()) return fail(std::format("the coverage data {} have no notes file among the program's", g));
            if (auto e = place(*it->second)) return *e;
            byPrefix[it->second->prefix].push_back(g);
            seen.insert(key);
        }
        // The objects of a linked library that the link didn't take, or
        // that never ran: gcov reads their notes alone, with no counts.
        for (const auto& [key, n] : notes) {
            if (seen.contains(key)) continue;
            if (auto e = place(*n)) return *e;
            byPrefix[n->prefix].push_back(key + ".gcno");
        }
        Data all;
        for (const auto& [prefix, files] : byPrefix) {
            std::vector<std::string> args = {o_.gcov, "-b", "--json-format", "--stdout"};
            args.insert(args.end(), files.begin(), files.end());
            ident::OutputOptions opts;
            opts.dir = o_.raw;
            opts.with_stderr = false;
            std::string err, failed;
            opts.stderr_text = &err;
            opts.failed_output = &failed;
            auto out = ident::Output(args, opts);
            if (!out) return fail(std::format("{} failed: {}{}", o_.gcov, failed, err));
            auto d = FromGcovJson(*out, o_.root, prefix);
            if (auto* e = std::get_if<std::string>(&d)) return fail(*e);
            Merge(all, std::get<Data>(d));
        }
        return write(all);
    }

    int clang() {
        const auto raws = filesBelow(o_.raw, ".profraw");
        if (raws.empty()) return uninstrumented();
        const std::string profdata = filepath::Join(o_.tmp, "coverage.profdata").str();
        std::vector<std::string> merge = {o_.profdata, "merge", "-sparse", "-o", profdata};
        for (const auto& r : raws) merge.push_back(filepath::Join(o_.raw, r).str());
        std::string failed;
        ident::OutputOptions opts;
        opts.failed_output = &failed;
        if (!ident::Output(merge, opts)) return fail(std::format("{} merge failed: {}", o_.profdata, failed));
        // The program and the shared libraries beside it, whose coverage
        // mappings name their sources.
        std::vector<std::string> args = {o_.cov, "export", "-format=lcov", "-instr-profile=" + profdata, o_.program.front()};
        const std::string dir = filepath::Dir(o_.program.front()).str();
        auto [entries, rerr] = gos::ReadDir(dir);
        if (!rerr) {
            std::vector<std::string> libs;
            for (const auto& e : entries) {
                std::string name = e->Name().str();
                if (!e->IsDir() && (name.ends_with(".so") || name.find(".so.") != std::string::npos || name.ends_with(".dylib"))) {
                    libs.push_back(filepath::Join(dir, name).str());
                }
            }
            std::sort(libs.begin(), libs.end());
            for (const auto& l : libs) args.push_back("-object=" + l);
        }
        for (const auto& l : o_.objects) args.push_back("-object=" + l);
        auto out = ident::Output(args, opts);
        if (!out) return fail(std::format("{} export failed: {}", o_.cov, failed));
        auto d = FromLcov(*out, o_.root);
        if (auto* e = std::get_if<std::string>(&d)) return fail(*e);
        return write(std::get<Data>(d));
    }
};

}  // namespace

std::string TaskKey(const std::string& task) {
    std::string out;
    for (unsigned char c : task) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') out += static_cast<char>(c);
        else out += std::format("%{:02X}", c);
    }
    return out;
}

std::optional<int> ProgramMain(int argc, char** argv) {
    if (argc < 2 || filepath::Base(argv[0]) != "jolt-coverage") return std::nullopt;
    Options o;
    o.mode = argv[1];
    bool program = false;
    for (int k = 2; k < argc; ++k) {
        std::string a = argv[k];
        if (program) {
            o.program.push_back(a);
            continue;
        }
        if (a == "--") {
            program = true;
            continue;
        }
        auto eq = a.find('=');
        std::string key = a.substr(0, eq), value = eq == std::string::npos ? std::string() : a.substr(eq + 1);
        if (key == "--data") o.data = value;
        else if (key == "--raw") o.raw = value;
        else if (key == "--tmp") o.tmp = value;
        else if (key == "--root") o.root = value;
        else if (key == "--error") o.error = value;
        else if (key == "--task") o.task = value;
        else if (key == "--gcov") o.gcov = value;
        else if (key == "--profdata") o.profdata = value;
        else if (key == "--cov") o.cov = value;
        else if (key == "--object") o.objects.push_back(value);
        else if (key == "--note") {
            // <key>=<prefix>=<path>: the key and prefix hold no "=".
            auto a1 = value.find('='), a2 = a1 == std::string::npos ? a1 : value.find('=', a1 + 1);
            if (a2 == std::string::npos) {
                (void)gopp::fmt::Print(gos::Stderr, "jolt-coverage: bad option {}\n", a);
                return 2;
            }
            o.notes.push_back({value.substr(0, a1), value.substr(a1 + 1, a2 - a1 - 1), value.substr(a2 + 1)});
        } else {
            (void)gopp::fmt::Print(gos::Stderr, "jolt-coverage: unknown option {}\n", a);
            return 2;
        }
    }
    return Helper(std::move(o)).Run();
}

}  // namespace jolt::coverage
