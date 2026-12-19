// Jolt's Go helper (GO-001, GO-002): this executable started as jolt-go in
// a go.build, go.test or go.list job's sandbox. It runs the job's go with
// the environment its options give, and writes the depfile, the report or
// the listing that Jolt reads.
//
//   jolt-go build|test|list [options] -- [go flags]
//
// Options: --go=<go> --module=<dir> --module-ws=<workspace path>
// --modcache=<dir> --tmp=<dir> --goos= --goarch= --cgo=0|1 --cc= --cxx=
// --cflag=<flag>... --ldflag=<flag>... --tags=<a,b> --overlay=<rel>=<file>...
// --depfile=<file> --report=<file> --listing=<file> --pkg=<pattern>...
// --coverage=<file>
#include "golang/primitives.hpp"
#include "coverage/coverage.hpp"
#include "golang/modules.hpp"
#include "files/paths.hpp"
#include "golang/report.hpp"

#include "ident/run.hpp"

#include <gopp/encoding/json.hpp>
#include <gopp/fmt.hpp>
#include <gopp/os.hpp>
#include <gopp/syscall.hpp>
#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <set>
#include <sstream>


namespace jolt::golang {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

struct Options {
    std::string mode;
    std::string go, module, modcache, tmp, depfile, report, listing, coverage;
    std::string module_ws, goos, goarch, tags, cc, cxx;
    bool cgo = false;
    std::vector<std::string> cflags, ldflags, pkgs, flags;
    std::vector<std::pair<std::string, std::string>> overlays;  // module-relative path, file
};

// The contents of the file; "" if it can't be read.
std::string readText(const std::string& p) {
    auto [data, err] = gos::ReadFile(p);
    if (err) return {};
    return std::string(reinterpret_cast<const char*>(data.data()), data.size());
}

// Writes the file, as well as it can.
void writeText(const std::string& p, const std::string& text) { (void)gos::WriteFile(p, text, 0666); }

std::string jsonString(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        if (static_cast<unsigned char>(c) < 0x20) {
            out += std::format("\\u{:04x}", static_cast<unsigned char>(c));
            continue;
        }
        out += c;
    }
    return out + "\"";
}

std::string quoted(const std::string& s) {
    if (!s.empty() && s.find_first_of(" \t'\"") == std::string::npos) return s;
    if (s.find('\'') == std::string::npos) return "'" + s + "'";
    return "\"" + s + "\"";
}

void print(const std::string& s) { (void)gos::Stdout.WriteString(s); }

int exitCode(int status) {
    if (status == -1) return 127;
    const gopp::syscall::WaitStatus ws(static_cast<gopp::uint32>(status));
    if (ws.Exited()) return ws.ExitStatus();
    return 128 + (ws.Signaled() ? static_cast<int>(ws.Signal().value) : 0);
}

class Helper {
public:
    explicit Helper(Options o) : o_(std::move(o)) {}

    int Run() {
        for (const char* d : {"gocache", "gopath"}) (void)gos::MkdirAll(filepath::Join(o_.tmp, d), 0777);
        // Generated sources, as if they were files of their packages (PROTO-002).
        if (!o_.overlays.empty()) {
            std::string json = "{\"Replace\":{";
            for (std::size_t k = 0; k < o_.overlays.size(); ++k) {
                const auto& [rel, file] = o_.overlays[k];
                std::string at = filepath::Join(o_.module, rel).str();
                overlaid_.insert(at);
                json += (k ? "," : "") + jsonString(at) + ":" + jsonString(file);
            }
            json += "}}";
            overlay_ = filepath::Join(o_.tmp, "overlay.json").str();
            writeText(overlay_, json);
        }
        if (o_.mode == "build") return build();
        if (o_.mode == "test") return test();
        if (o_.mode == "list") return list();
        print(std::format("jolt-go: unknown mode \"{}\"\n", o_.mode));
        return 2;
    }

private:
    Options o_;
    std::string overlay_;
    std::set<std::string> overlaid_;

    std::vector<std::pair<std::string, std::string>> env() const {
        std::vector<std::pair<std::string, std::string>> e = {
            {"GOOS", o_.goos},
            {"GOARCH", o_.goarch},
            {"CGO_ENABLED", o_.cgo ? "1" : "0"},
            {"GOCACHE", filepath::Join(o_.tmp, "gocache").str()},
            {"GOPATH", filepath::Join(o_.tmp, "gopath").str()},
            {"GOMODCACHE", o_.modcache},
            {"GOFLAGS", "-mod=mod"},
            {"GOPROXY", "off"},
            {"GOSUMDB", "off"},
            {"GOTOOLCHAIN", "local"},
            {"GOENV", "off"},
            {"GOWORK", "off"},
            {"GOTELEMETRY", "off"},
        };
        if (o_.cgo) {
            std::string cflags = "-O2 -g", ldflags = "-O2 -g";
            for (const auto& f : o_.cflags) cflags += " " + quoted(f);
            for (const auto& f : o_.ldflags) ldflags += " " + quoted(f);
            // The test programs it runs find the shared libraries they link
            // where the job has them staged (DSL-037 rule 12).
            if (o_.mode == "test") {
                std::vector<std::string> dirs;
                for (const auto& f : o_.ldflags) {
                    if (!f.starts_with("/") || !(f.ends_with(".so") || f.find(".so.") != std::string::npos || f.ends_with(".dylib"))) continue;
                    std::string d = f.substr(0, f.rfind('/'));
                    if (std::find(dirs.begin(), dirs.end(), d) != dirs.end()) continue;
                    dirs.push_back(d);
                    ldflags += " " + quoted("-Wl,-rpath," + d);
                }
            }
            e.insert(e.end(), {{"CC", o_.cc}, {"CXX", o_.cxx}, {"CGO_CFLAGS", cflags}, {"CGO_CXXFLAGS", cflags}, {"CGO_LDFLAGS", ldflags}});
        }
        return e;
    }

    // go with args in the module directory: its exit code and output.
    // With stdout_file, its stdout goes there and the output is stderr's.
    std::pair<int, std::string> go(std::vector<std::string> args, const std::string& stdout_file = {}, const std::string& goflags = {}) const {
        args.insert(args.begin(), o_.go);
        ident::OutputOptions opts;
        opts.dir = o_.module;
        opts.env = env();
        if (!goflags.empty()) {
            for (auto& [k, v] : opts.env) {
                if (k == "GOFLAGS") v += " " + goflags;
            }
        }
        opts.stdout_file = stdout_file;
        int status = -1;
        std::string failed;
        opts.wait_status = &status;
        opts.failed_output = &failed;
        auto out = ident::Output(args, opts);
        return {exitCode(status), out ? *out : failed};
    }

    std::vector<std::string> common() const {
        std::vector<std::string> a;
        if (!o_.tags.empty()) a.push_back("-tags=" + o_.tags);
        if (!overlay_.empty()) a.push_back("-overlay=" + overlay_);
        return a;
    }

    // The files of the module's packages that go list -deps reports for
    // pkgs, as absolute paths, without generated sources: an error says why
    // go list failed.
    std::variant<std::vector<std::string>, std::string> moduleFiles(const std::vector<std::string>& pkgs, bool tests) const {
        std::vector<std::string> args = {"list", "-e", "-deps"};
        if (tests) args.push_back("-test");
        for (auto& a : common()) args.push_back(a);
        args.push_back("-json=ImportPath,Dir,GoFiles,CgoFiles,CFiles,HFiles,SFiles,SysoFiles,EmbedFiles,IgnoredGoFiles,IgnoredOtherFiles,TestGoFiles,"
                       "XTestGoFiles,TestEmbedFiles,XTestEmbedFiles");
        args.insert(args.end(), pkgs.begin(), pkgs.end());
        std::string out = filepath::Join(o_.tmp, "golist.json").str();
        auto [code, output] = go(args, out);
        if (code != 0) return std::format("go list -deps failed:\n{}", output);
        auto listed = ParseGoList(readText(out), tests);
        if (auto* e = std::get_if<std::string>(&listed)) return *e;
        const std::string prefix = filepath::Clean(o_.module).str() + "/";
        std::set<std::string> files;
        for (const auto& p : std::get<std::vector<ListedPackage>>(listed)) {
            for (const auto& f : p.files) {
                if (f.starts_with(prefix) && !overlaid_.contains(f)) files.insert(f);
            }
        }
        return std::vector<std::string>(files.begin(), files.end());
    }

    int writeDepfile(bool tests) const {
        if (o_.depfile.empty()) return 0;
        auto files = moduleFiles(o_.pkgs, tests);
        if (auto* e = std::get_if<std::string>(&files)) {
            print(*e + "\n");
            return 1;
        }
        writeText(o_.depfile, Depfile(filepath::Base(o_.depfile).str(), std::get<std::vector<std::string>>(files)));
        return 0;
    }

    int build() const {
        std::vector<std::string> args = {"build"};
        for (auto& a : common()) args.push_back(a);
        args.insert(args.end(), o_.flags.begin(), o_.flags.end());
        args.insert(args.end(), o_.pkgs.begin(), o_.pkgs.end());
        auto [code, output] = go(args);
        print(output);
        if (code != 0) return code;
        return writeDepfile(false);
    }

    int test() const {
        std::vector<std::string> args = {"test", "-json"};
        for (auto& a : common()) args.push_back(a);
        args.insert(args.end(), o_.flags.begin(), o_.flags.end());
        // With coverage, the profile, which Jolt's coverage data are made
        // from once the tests pass (COVERAGE-001 rule 5).
        const std::string profile = filepath::Join(o_.tmp, "cover.out").str();
        if (!o_.coverage.empty()) args.push_back("-coverprofile=" + profile);
        args.insert(args.end(), o_.pkgs.begin(), o_.pkgs.end());
        std::string json = filepath::Join(o_.tmp, "test.json").str();
        auto [code, stderrText] = go(args, json);
        const std::string eventsJson = readText(json);
        // What go test prints without -json: the output of its events.
        std::string text;
        auto events = ParseTestEvents(eventsJson);
        std::vector<PackageResult> packages;
        if (auto* p = std::get_if<std::vector<PackageResult>>(&events)) packages = *p;
        std::string line;
        std::istringstream lines(eventsJson);
        while (std::getline(lines, line)) {
            gopp::json::Value v;
            if (line.starts_with("{") && !gopp::json::Unmarshal(std::string_view(line), &v) && v.IsObject() && v["Output"].IsString()) {
                text += v["Output"].AsString().str();
            } else if (!line.starts_with("{")) {
                text += line + "\n";
            }
        }
        print(stderrText + text);
        if (!o_.report.empty()) {
            (void)gos::MkdirAll(filepath::Dir(o_.report), 0777);
            writeText(o_.report, JUnit(packages));
        }
        if (code != 0) return code;
        if (int d = writeDepfile(true); d != 0) return d;
        return o_.coverage.empty() ? 0 : writeCoverage(profile);
    }

    // Jolt's coverage data of the module's files, from the profile go test
    // wrote and the functions go tool cover -func finds in it (COVERAGE-001
    // rules 5 and 7): not the files of other modules, nor generated sources.
    int writeCoverage(const std::string& profile) const {
        auto mod = ParseGoMod(readText(filepath::Join(o_.module, "go.mod").str()));
        if (auto* e = std::get_if<ParseError>(&mod)) {
            print(std::format("jolt-go: go.mod:{}: {}\n", e->line, e->message));
            return 1;
        }
        const std::string modulePath = std::get<GoMod>(mod).module;
        std::set<std::string> generated;
        for (const auto& [rel, file] : o_.overlays) generated.insert(filepath::Clean(rel).str());
        const std::string own = coverage::GoProfileOfModule(readText(profile), modulePath, generated);
        const std::string ownFile = filepath::Join(o_.tmp, "cover.module.out").str();
        writeText(ownFile, own);
        const std::string funcsFile = filepath::Join(o_.tmp, "cover.func").str();
        // The go list it runs would read the version control of the
        // directories above the module, outside the sandbox.
        auto [code, output] = go({"tool", "cover", "-func=" + ownFile}, funcsFile, "-buildvcs=false");
        if (code != 0) {
            print("jolt-go: go tool cover -func failed:\n" + output);
            return 1;
        }
        auto d = coverage::FromGoCoverProfile(own, readText(funcsFile), modulePath, o_.module_ws);
        if (auto* e = std::get_if<std::string>(&d)) {
            print("jolt-go: " + *e + "\n");
            return 1;
        }
        (void)gos::MkdirAll(filepath::Dir(o_.coverage), 0777);
        if (gos::WriteFile(o_.coverage, coverage::Encode(std::get<coverage::Data>(d)), 0666)) {
            print(std::format("jolt-go: can't write {}\n", o_.coverage));
            return 1;
        }
        return 0;
    }

    int list() const {
        std::vector<std::string> args = {"list"};
        for (auto& a : common()) args.push_back(a);
        args.push_back("-json=ImportPath,Dir,TestGoFiles,XTestGoFiles");
        args.insert(args.end(), o_.pkgs.begin(), o_.pkgs.end());
        std::string json = filepath::Join(o_.tmp, "packages.json").str();
        auto [code, output] = go(args, json);
        if (code != 0) {
            print(output);
            return code;
        }
        auto listed = ParseGoList(readText(json), true);
        if (auto* e = std::get_if<std::string>(&listed)) {
            print(*e + "\n");
            return 1;
        }
        // Each package with tests and the files of its test (GO-002 rule 6).
        std::string listing;
        const std::string module = filepath::Clean(o_.module).str();
        for (const auto& p : std::get<std::vector<ListedPackage>>(listed)) {
            if (!p.has_tests) continue;
            auto files = moduleFiles({p.import_path}, true);
            if (auto* e = std::get_if<std::string>(&files)) {
                print(*e + "\n");
                return 1;
            }
            listing += "package " + p.import_path + "\n";
            for (const auto& f : std::get<std::vector<std::string>>(files)) {
                std::string rel = filepath::Rel(module, f).first.str();
                listing += "file " + (o_.module_ws.empty() ? rel : o_.module_ws + "/" + rel) + "\n";
            }
        }
        writeText(o_.listing, listing);
        return writeDepfile(true);
    }
};

}  // namespace

std::optional<int> ProgramMain(int argc, char** argv) {
    if (argc < 2 || filepath::Base(argv[0]) != "jolt-go") return std::nullopt;
    Options o;
    o.mode = argv[1];
    bool flags = false;
    for (int k = 2; k < argc; ++k) {
        std::string a = argv[k];
        if (flags) {
            o.flags.push_back(a);
            continue;
        }
        if (a == "--") {
            flags = true;
            continue;
        }
        auto eq = a.find('=');
        std::string key = a.substr(0, eq), value = eq == std::string::npos ? std::string() : a.substr(eq + 1);
        if (key == "--go") o.go = value;
        else if (key == "--module") o.module = value;
        else if (key == "--module-ws") o.module_ws = value;
        else if (key == "--modcache") o.modcache = value;
        else if (key == "--tmp") o.tmp = value;
        else if (key == "--goos") o.goos = value;
        else if (key == "--goarch") o.goarch = value;
        else if (key == "--cgo") o.cgo = value == "1";
        else if (key == "--cc") o.cc = value;
        else if (key == "--cxx") o.cxx = value;
        else if (key == "--cflag") o.cflags.push_back(value);
        else if (key == "--ldflag") o.ldflags.push_back(value);
        else if (key == "--tags") o.tags = value;
        else if (key == "--depfile") o.depfile = value;
        else if (key == "--report") o.report = value;
        else if (key == "--listing") o.listing = value;
        else if (key == "--pkg") o.pkgs.push_back(value);
        else if (key == "--coverage") o.coverage = value;
        else if (key == "--overlay") {
            auto at = value.find('=');
            o.overlays.emplace_back(value.substr(0, at), at == std::string::npos ? std::string() : value.substr(at + 1));
        } else {
            (void)gopp::fmt::Print(gos::Stderr, "jolt-go: unknown option {}\n", a);
            return 2;
        }
    }
    return Helper(std::move(o)).Run();
}

}  // namespace jolt::golang
