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
// --coverage=<file> --cache=<dir>... --out=<dir>
//
//   jolt-go stdcache|depcache [options] [--vet] -- [go flags]
//
// build the Go build caches of GO-001 rule 9 into --out: go build std, or
// go build of the packages of the modules go.sum lists, from --cache; and
// go test's vet of those packages.
//
//   jolt-go cacheprog --cache=<dir>... --dir=<dir>
//
// go's GOCACHEPROG in a go.build or go.test job (GO-001 rule 9,
// cacheprog.hpp).
#include "golang/primitives.hpp"
#include "golang/cacheprog.hpp"
#include "coverage/coverage.hpp"
#include "golang/modules.hpp"
#include "files/paths.hpp"
#include "golang/report.hpp"

#include "ident/run.hpp"

#include <gopp/encoding/json.hpp>
#include <gopp/fmt.hpp>
#include <gopp/os.hpp>
#include <gopp/syscall.hpp>
#include <gopp/io.hpp>
#include <gopp/path/filepath.hpp>
#if defined(__linux__)
#include <gopp/sys/unix.hpp>
#endif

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
    std::string self;  // this program, as it was started
    std::string dir;   // cacheprog: the job's own GOCACHE
    std::string go, module, modcache, tmp, depfile, report, listing, coverage;
    std::string module_ws, goos, goarch, tags, cc, cxx;
    bool cgo = false;
    bool vet = false;  // stdcache and depcache: with go test's vet of what they build
    std::vector<std::string> cflags, ldflags, pkgs, flags, caches;
    std::string out;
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

// The helper's own errors, and go's stderr when the helper prints it once
// go is done, on its stderr; what go test prints without -json on the
// stream it prints it to (ENGINE-006 rules 7 and 28).
void print(const std::string& s) { (void)gos::Stderr.WriteString(s); }
void printTo(bool toStderr, const std::string& s) { (void)(toStderr ? gos::Stderr : gos::Stdout).WriteString(s); }

int exitCode(int status) {
    if (status == -1) return 127;
    const gopp::syscall::WaitStatus ws(static_cast<gopp::uint32>(status));
    if (ws.Exited()) return ws.ExitStatus();
    return 128 + (ws.Signaled() ? static_cast<int>(ws.Signal().value) : 0);
}

std::string errText(const gopp::error& err) { return err ? std::string(err->Error().view()) : std::string(); }

// A copy of the file from at to, writable by its owner: a clone, sharing
// its blocks, where the file system can make one (ENGINE-004 rule 15),
// else a copy; never a hard link, since go writes to its cache.
gopp::error cloneOrCopy(const std::string& from, const std::string& to) {
    auto [in, err] = gos::Open(from);
    if (err) return err;
    auto [out, oerr] = gos::OpenFile(to, gos::O_WRONLY_ | gos::O_CREATE_ | gos::O_TRUNC_, 0666);
    if (oerr) {
        (void)in->Close();
        return oerr;
    }
    gopp::error e;
#if defined(__linux__)
    e = gopp::unix::IoctlFileClone(static_cast<int>(out->Fd()), static_cast<int>(in->Fd()));
    if (e) {
#endif
        auto [n, cerr] = gopp::io::Copy(*out, *in);
        (void)n;
        e = cerr;
#if defined(__linux__)
    }
#endif
    (void)in->Close();
    if (auto cerr = out->Close(); !e) e = cerr;
    return e;
}

// The files below dir, relative to it, with /.
std::vector<std::string> filesBelow(const std::string& dir) {
    std::vector<std::string> out;
    (void)filepath::WalkDir(dir, [&](std::string_view p, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (err) return nullptr;
        if (d->IsDir()) return nullptr;
        auto [rel, rerr] = filepath::Rel(dir, p);
        if (!rerr) out.push_back(rel.str());
        return nullptr;
    });
    return out;
}

// Copies the files rels below from into to; an error says which can't be.
std::optional<std::string> copyFiles(const std::string& from, const std::vector<std::string>& rels, const std::string& to) {
    std::set<std::string> dirs;
    for (const auto& rel : rels) {
        const std::string target = filepath::Join(to, rel).str();
        const std::string dir = filepath::Dir(target).str();
        if (dirs.insert(dir).second) {
            if (auto err = gos::MkdirAll(dir, 0777)) return std::format("can't create {}: {}", dir, errText(err));
        }
        if (auto err = cloneOrCopy(filepath::Join(from, rel).str(), target)) return std::format("can't copy {} to {}: {}", filepath::Join(from, rel).str(), target, errText(err));
    }
    return std::nullopt;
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
        // A go.build or go.test job's go of 1.24 or later reads the caches
        // in place through GOCACHEPROG, and keeps what it writes in the
        // job's GOCACHE (GO-001 rule 9, cacheprog.hpp).
        if ((o_.mode == "build" || o_.mode == "test") && !o_.caches.empty() && HasCacheProg(std::string(gos::Getenv(VersionVariable).view()))) {
            cacheprog_ = quoted(o_.self) + " cacheprog --dir=" + quoted(filepath::Join(o_.tmp, "gocache").str());
            for (const auto& c : o_.caches) cacheprog_ += " " + quoted("--cache=" + c);
        }
        // Otherwise the job's GOCACHE starts as the union of the caches it
        // reads; go list compiles nothing.
        if (o_.mode != "list" && cacheprog_.empty()) {
            for (const auto& c : o_.caches) {
                if (auto e = copyFiles(c, filesBelow(c), filepath::Join(o_.tmp, "gocache").str())) {
                    print("jolt-go: " + *e + "\n");
                    return 1;
                }
            }
        }
        if (o_.mode == "stdcache") return stdcache();
        if (o_.mode == "depcache") return depcache();
        if (o_.mode == "build") return build();
        if (o_.mode == "test") return test();
        if (o_.mode == "list") return list();
        print(std::format("jolt-go: unknown mode \"{}\"\n", o_.mode));
        return 2;
    }

private:
    Options o_;
    std::string overlay_;
    std::string cacheprog_;  // GOCACHEPROG, if go reads the caches through it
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
        if (!cacheprog_.empty()) e.emplace_back("GOCACHEPROG", cacheprog_);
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

    // go with args in the module directory, or dir: its exit code and
    // output. With stdout_file, its stdout goes there and the output is
    // stderr's. With show, what it prints also goes to the helper's stdout
    // and stderr as it prints it, each to the stream it printed it to.
    std::pair<int, std::string> go(std::vector<std::string> args, const std::string& stdout_file = {}, const std::string& goflags = {},
                                   bool inModule = true, const std::string& dir = {}, bool show = false) const {
        args.insert(args.begin(), o_.go);
        ident::OutputOptions opts;
        opts.dir = dir.empty() ? o_.module : dir;
        opts.env = env();
        opts.unset = {VersionVariable};
        // Outside a module, go takes no -mod.
        if (!inModule) {
            for (auto& [k, v] : opts.env) {
                if (k == "GOFLAGS") v.clear();
            }
        }
        if (!goflags.empty()) {
            for (auto& [k, v] : opts.env) {
                if (k == "GOFLAGS") v += " " + goflags;
            }
        }
        opts.stdout_file = stdout_file;
        opts.pass_stdout = show;
        opts.pass_stderr = show;
        int status = -1;
        std::string failed;
        opts.wait_status = &status;
        opts.failed_output = &failed;
        auto out = ident::Output(args, opts);
        return {exitCode(status), out ? *out : failed};
    }

    // Publishes the files of the job's GOCACHE that rels names in --out.
    int publish(const std::vector<std::string>& rels) const {
        if (auto e = copyFiles(filepath::Join(o_.tmp, "gocache").str(), rels, o_.out)) {
            print("jolt-go: " + *e + "\n");
            return 1;
        }
        (void)gos::MkdirAll(o_.out, 0777);
        return 0;
    }

    // The packages that pattern matches and that build: go list -e
    // reports those that don't (build constraints, imports that no module
    // of go.sum provides); nothing if go list fails.
    std::vector<ListedName> buildable(const std::string& pattern, bool inModule) const {
        std::vector<std::string> args = {"list", "-e"};
        for (auto& a : common()) args.push_back(a);
        args.push_back("-f={{if and (not .Error) (not .DepsErrors) (not .Incomplete)}}{{.ImportPath}} {{.Name}}{{end}}");
        args.push_back(pattern);
        const std::string listed = filepath::Join(o_.tmp, "packages.txt").str();
        // -mod=readonly: an import that no module of go.sum provides is
        // the package's error; with -mod=mod go would look for its
        // module, writing to the read-only module cache.
        auto [code, output] = go(args, listed, inModule ? "-mod=readonly" : "", inModule);
        if (code != 0) return {};
        return ParseListedNames(readText(listed));
    }

    // go test's vet of pkgs, which it runs as it vets a package that
    // imports them, so that the job's GOCACHE holds the results go test
    // needs of them (GO-001 rule 9, GO-002 rule 3): go test with the job's
    // settings of a package of the module in dir, generated, that
    // blank-imports them, and has no test, so that nothing is linked or
    // run; vet's results of what go vet itself checks are kept apart from
    // those of go test's, which these are. All together, else each in a
    // package of its own, leaving out those that don't build.
    void vetImports(const std::string& dir, const std::string& modulePath, const std::vector<std::string>& pkgs) const {
        if (!o_.vet || pkgs.empty()) return;
        std::vector<std::string> args = {"test"};
        for (auto& a : common()) args.push_back(a);
        args.insert(args.end(), o_.flags.begin(), o_.flags.end());
        const std::string all = filepath::Join(dir, "joltvet").str();
        (void)gos::MkdirAll(all, 0777);
        writeText(filepath::Join(all, "joltvet.go").str(), VetImports("joltvet", pkgs));
        auto together = args;
        together.push_back(modulePath + "/joltvet");
        if (go(together, {}, {}, true, dir).first == 0) return;
        for (std::size_t k = 0; k < pkgs.size(); ++k) {
            const std::string one = filepath::Join(dir, std::format("joltveteach/p{}", k)).str();
            (void)gos::MkdirAll(one, 0777);
            writeText(filepath::Join(one, "joltvet.go").str(), VetImports("joltvet", {pkgs[k]}));
        }
        args.push_back(modulePath + "/joltveteach/...");
        (void)go(args, {}, {}, true, dir);
    }

    // go build std, in a directory of no module, and go test's vet of
    // every package of std that another module can import (GO-001 rule 9).
    int stdcache() {
        o_.module = filepath::Join(o_.tmp, "std").str();
        (void)gos::MkdirAll(o_.module, 0777);
        std::vector<std::string> args = {"build"};
        for (auto& a : common()) args.push_back(a);
        args.insert(args.end(), o_.flags.begin(), o_.flags.end());
        args.push_back("std");
        auto [code, output] = go(args, {}, {}, false, {}, true);
        if (code != 0) return code;
        std::vector<std::string> imports;
        for (const auto& p : buildable("std", false)) {
            if (Importable(p.import_path, p.name)) imports.push_back(p.import_path);
        }
        // A module of its own, which requires nothing.
        const std::string vet = filepath::Join(o_.tmp, "stdvet").str();
        (void)gos::MkdirAll(vet, 0777);
        writeText(filepath::Join(vet, "go.mod").str(), "module joltstdvet\n");
        vetImports(vet, "joltstdvet", imports);
        return publish(filesBelow(filepath::Join(o_.tmp, "gocache").str()));
    }

    // go build of the packages of each module whose .zip go.sum lists,
    // those that build for the configuration, in a copy of the module's
    // go.mod and go.sum; it publishes the cache entries it added (GO-001
    // rule 9).
    int depcache() {
        const std::string cache = filepath::Join(o_.tmp, "gocache").str();
        const std::vector<std::string> before = filesBelow(cache);
        const std::string main = filepath::Join(o_.tmp, "main").str();
        (void)gos::MkdirAll(main, 0777);
        for (const char* f : {"go.mod", "go.sum"}) {
            if (auto err = cloneOrCopy(filepath::Join(o_.module, f).str(), filepath::Join(main, f).str())) {
                print(std::format("jolt-go: can't copy {}: {}\n", f, errText(err)));
                return 1;
            }
        }
        o_.module = main;
        auto sum = ParseGoSum(readText(filepath::Join(main, "go.sum").str()));
        if (auto* e = std::get_if<ParseError>(&sum)) {
            print(std::format("jolt-go: go.sum:{}: {}\n", e->line, e->message));
            return 1;
        }
        std::set<std::string> modules;
        for (const auto& l : std::get<std::vector<SumLine>>(sum)) {
            if (!l.mod) modules.insert(l.path);
        }
        // The packages that build.
        std::vector<ListedName> pkgs;
        for (const auto& m : modules) {
            for (auto& p : buildable(m + "/...", true)) pkgs.push_back(std::move(p));
        }
        std::vector<ListedName> built;
        if (!pkgs.empty()) {
            std::vector<std::string> args = {"build"};
            for (auto& a : common()) args.push_back(a);
            args.insert(args.end(), o_.flags.begin(), o_.flags.end());
            auto all = args;
            for (const auto& p : pkgs) all.push_back(p.import_path);
            // Together, else each on its own, leaving out those that fail.
            if (go(all).first == 0) {
                built = pkgs;
            } else {
                for (const auto& p : pkgs) {
                    auto one = args;
                    one.push_back(p.import_path);
                    if (go(one).first == 0) built.push_back(p);
                }
            }
        }
        // And go test's vet of those that the module's packages can import.
        std::vector<std::string> imports;
        for (const auto& p : built) {
            if (Importable(p.import_path, p.name)) imports.push_back(p.import_path);
        }
        if (!imports.empty()) {
            auto mod = ParseGoMod(readText(filepath::Join(main, "go.mod").str()));
            if (auto* gm = std::get_if<GoMod>(&mod)) vetImports(main, gm->module, imports);
        }
        const std::set<std::string> had(before.begin(), before.end());
        std::vector<std::string> added;
        for (const auto& f : filesBelow(cache)) {
            if (!had.contains(f)) added.push_back(f);
        }
        return publish(added);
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
        auto [code, output] = go(args, {}, {}, true, {}, true);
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
        const int code = go(args, json, {}, true, {}, true).first;
        const std::string eventsJson = readText(json);
        // What go test prints without -json: the output of its events, a
        // package's build output on stderr, as go test writes it, the rest
        // on stdout; its stderr went to the helper's as go wrote it.
        std::vector<std::pair<bool, std::string>> text;  // (to stderr, text)
        auto add = [&](bool toStderr, std::string t) {
            if (!text.empty() && text.back().first == toStderr) text.back().second += t;
            else text.emplace_back(toStderr, std::move(t));
        };
        auto events = ParseTestEvents(eventsJson);
        std::vector<PackageResult> packages;
        if (auto* p = std::get_if<std::vector<PackageResult>>(&events)) packages = *p;
        std::string line;
        std::istringstream lines(eventsJson);
        while (std::getline(lines, line)) {
            gopp::json::Value v;
            if (line.starts_with("{") && !gopp::json::Unmarshal(std::string_view(line), &v) && v.IsObject() && v["Output"].IsString()) {
                add(v["Action"].IsString() && v["Action"].AsString().str() == "build-output", v["Output"].AsString().str());
            } else if (!line.starts_with("{")) {
                add(false, line + "\n");
            }
        }
        for (const auto& [toStderr, t] : text) printTo(toStderr, t);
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
    o.self = argv[0];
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
        else if (key == "--cache") o.caches.push_back(value);
        else if (key == "--out") o.out = value;
        else if (key == "--dir") o.dir = value;
        else if (key == "--vet") o.vet = true;
        else if (key == "--overlay") {
            auto at = value.find('=');
            o.overlays.emplace_back(value.substr(0, at), at == std::string::npos ? std::string() : value.substr(at + 1));
        } else {
            (void)gopp::fmt::Print(gos::Stderr, "jolt-go: unknown option {}\n", a);
            return 2;
        }
    }
    if (o.mode == "cacheprog") return ServeCacheProg(gos::Stdin, gos::Stdout, gos::Stderr, CacheProgOptions{o.caches, o.dir});
    return Helper(std::move(o)).Run();
}

}  // namespace jolt::golang
