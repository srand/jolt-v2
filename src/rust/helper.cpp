// Jolt's Rust helper (RUST-001, RUST-002): this executable started as
// jolt-rust in a rust.build, rust.test or rust.list job's sandbox. It runs
// the job's cargo with the environment its options give, and writes the
// binary, the report or the listing that Jolt reads.
//
//   jolt-rust build|test|list [options] -- <cargo arguments>
//
// Options: --cargo=<cargo> --rustc=<rustc> --workspace=<dir>
// --workspace-ws=<workspace path> --cargo-config=<file> --crates=<dir> --tmp=<dir> --target=<triple>
// --linker=<cc> --host=<triple> --host-linker=<cc> --cc= --cxx= --ar=
// --cflag=<flag>... --archive=<file>...
// --shared=<file>... --lib=<name>... --link-arg=<arg>... --generated=<dir> --bin=<name>
// --out=<file> --report=<file> --depfile=<file> --listing=<file>
// --coverage=<file> --raw=<dir> --profdata=<llvm-profdata> --llvm-cov=<llvm-cov>
#include "golang/primitives.hpp"
#include "coverage/coverage.hpp"
#include "files/paths.hpp"
#include "golang/report.hpp"
#include "rust/cargo.hpp"
#include "rust/primitives.hpp"
#include "rust/report.hpp"

#include "ident/run.hpp"
#include "util/files.hpp"
#include "util/process.hpp"

#include <gopp/encoding/json.hpp>
#include <gopp/fmt.hpp>
#include <gopp/os.hpp>
#include <gopp/syscall.hpp>
#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <map>
#include <set>


namespace jolt::rust {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

struct Options {
    std::string mode;
    std::string cargo, rustc, workspace, workspace_ws, cargo_config, crates, tmp, target, linker, host, host_linker;
    std::string cc, cxx, ar, generated, bin, out, report, depfile, listing;
    // Coverage (COVERAGE-001 rule 6): the job's coverage data, the directory
    // the test binaries write their profiles into, and the rust
    // toolchain's llvm-tools that convert them.
    std::string coverage, raw, profdata, llvm_cov;
    std::vector<std::string> cflags, archives, shared, libs, args, link_args;
};

bool writeText(const std::string& p, const std::string& text, gos::FileMode mode = 0666) {
    (void)gos::MkdirAll(filepath::Dir(p), 0777);
    return !gos::WriteFile(p, text, mode);
}

// The helper's own errors, and cargo's stderr when the helper prints it
// once cargo is done, on its stderr (ENGINE-006 rules 7 and 28).
void printErr(const std::string& s) { (void)gos::Stderr.WriteString(s); }

// A TOML literal string.
std::string tomlLiteral(const std::string& s) {
    if (s.find('\'') == std::string::npos) return "'" + s + "'";
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + "\"";
}

// The JSON lines of cargo's --message-format=json.
std::vector<gopp::json::Value> jsonLines(const std::string& text) {
    std::vector<gopp::json::Value> out;
    std::size_t k = 0;
    while (k < text.size()) {
        std::size_t nl = text.find('\n', k);
        std::string_view l = std::string_view(text).substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? text.size() : nl + 1;
        if (!l.starts_with("{")) continue;
        gopp::json::Value v;
        if (!gopp::json::Unmarshal(l, &v) && v.IsObject()) out.push_back(std::move(v));
    }
    return out;
}

std::string str(const gopp::json::Value& v) { return v.IsString() ? v.AsString().str() : std::string(); }

struct Package {
    std::string id, name, manifest_dir;
    std::vector<std::string> path_deps;  // the directories of its path dependencies
    bool tests = false;
    std::string lib;  // its library crate's name, "" if none
};

class Helper {
public:
    explicit Helper(Options o) : o_(std::move(o)) {}

    int Run() {
        for (const char* d : {"cargo-home", "target"}) (void)gos::MkdirAll(filepath::Join(o_.tmp, d), 0777);
        // The crates of Cargo.lock as a source replacement for crates.io
        // (RUST-003); the network stays off.
        std::string config = "[net]\noffline = true\n";
        if (!o_.crates.empty()) {
            config += "\n[source.crates-io]\nreplace-with = \"jolt-crates\"\n\n[source.jolt-crates]\ndirectory = " + tomlLiteral(o_.crates) + "\n";
            // And the alternative registries its crates come from
            // (DOWNLOAD-003 rule 4).
            int k = 0;
            if (auto [data, err] = gos::ReadFile(filepath::Join(o_.crates, RegistriesFile).str()); !err) {
                std::string text(gopp::asStringView(data));
                for (std::size_t at = 0; at < text.size();) {
                    std::size_t nl = text.find('\n', at);
                    std::string line = text.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
                    at = nl == std::string::npos ? text.size() : nl + 1;
                    if (line.empty()) continue;
                    config += std::format("\n[source.jolt-registry-{}]\nregistry = {}\nreplace-with = \"jolt-crates\"\n", k++, tomlLiteral(line));
                }
            }
        }
        writeText(filepath::Join(o_.tmp, "cargo-home", "config.toml").str(), config);
        if (o_.mode == "build") return build();
        if (o_.mode == "test") return test();
        if (o_.mode == "list") return list();
        printErr(std::format("jolt-rust: unknown mode \"{}\"\n", o_.mode));
        return 2;
    }

private:
    Options o_;

    std::vector<std::pair<std::string, std::string>> env() const {
        // Paths of the stage don't reach the binary (RUST-001 rule 2).
        std::vector<std::string> flags;
        auto remap = [&](const std::string& from, const char* to) {
            if (!from.empty()) flags.push_back(std::format("--remap-path-prefix={}={}", from, to));
        };
        remap(o_.workspace, "/jolt/workspace");
        remap(o_.crates, "/jolt/crates");
        remap(o_.tmp, "/jolt/tmp");
        remap(o_.generated, "/jolt/generated");
        // The dependencies' libraries (RUST-001 rule 5): their directories
        // with -L, and the libraries as link arguments, which the linker
        // gets after every crate's own native libraries, so that a library
        // a build script compiled can use them. (rustc's -l would come
        // before the build scripts' libraries, which cargo passes after
        // RUSTFLAGS.)
        for (const auto& a : o_.archives) {
            flags.push_back("-L");
            flags.push_back("native=" + filepath::Dir(a).str());
        }
        for (const auto& s : o_.shared) {
            flags.push_back("-L");
            flags.push_back("native=" + filepath::Dir(s).str());
        }
        for (const auto& a : o_.archives) flags.push_back("-Clink-arg=" + a);
        for (const auto& s : o_.shared) flags.push_back("-Clink-arg=" + s);
        for (const auto& l : o_.libs) flags.push_back("-Clink-arg=-l" + l);
        for (const auto& a : o_.link_args) flags.push_back("-Clink-arg=" + a);  // the rpath (DSL-037 rule 12)
        // The test programs it runs find the shared libraries they link
        // where the job has them staged (DSL-037 rule 12).
        if (o_.mode == "test") {
            std::set<std::string> dirs;
            for (const auto& s : o_.shared) {
                if (dirs.insert(filepath::Dir(s).str()).second) flags.push_back("-Clink-arg=-Wl,-rpath," + filepath::Dir(s).str());
            }
        }
        // The crates instrumented for coverage (COVERAGE-001 rule 6).
        if (!o_.coverage.empty()) {
            flags.push_back("-C");
            flags.push_back("instrument-coverage");
        }
        std::string encoded;
        for (std::size_t k = 0; k < flags.size(); ++k) encoded += (k ? "\x1f" : "") + flags[k];
        std::vector<std::pair<std::string, std::string>> e = {
            {"CARGO_HOME", filepath::Join(o_.tmp, "cargo-home").str()},
            {"CARGO_TARGET_DIR", filepath::Join(o_.tmp, "target").str()},
            {"CARGO_ENCODED_RUSTFLAGS", encoded},
            {"CARGO_TERM_COLOR", "never"},
            {"CARGO_INCREMENTAL", "0"},
            {"RUSTC", o_.rustc},
        };
#if defined(__APPLE__)
        // Apple's LibreSSL, which cargo loads, reads the machine's settings
        // and ends cargo when it can't; cargo reads no configuration of the
        // machine (RUST-001 rule 3).
        e.emplace_back("OPENSSL_CONF", "/dev/null");
#endif
        // The rustdoc beside rustc, which has the target's standard library,
        // for cargo's doc tests, rather than one found on PATH (RUST-001
        // rules 1 and 3, RUST-002).
        if (!o_.rustc.empty()) {
            const std::string rustdoc = filepath::Join(filepath::Dir(o_.rustc), util::ProgramFile("rustdoc")).str();
            if (auto [st, err] = gos::Stat(rustdoc); !err && st->Mode().IsRegular()) e.emplace_back("RUSTDOC", rustdoc);
        }
        // cargo's linker for a triple: CARGO_TARGET_<TRIPLE>_LINKER.
        auto linkerOf = [&](const std::string& triple, const std::string& cc) {
            std::string var = "CARGO_TARGET_";
            for (char c : triple) var += c == '-' || c == '.' ? '_' : static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            e.emplace_back(var + "_LINKER", cc);
        };
        if (!o_.linker.empty()) linkerOf(o_.target, o_.linker);
        // Cross-compiling, the build scripts and procedural macros, built for
        // the host, link with the host configuration's toolchain (RUST-001
        // rule 8).
        if (!o_.host_linker.empty() && !o_.host.empty() && o_.host != o_.target) linkerOf(o_.host, o_.host_linker);
        if (!o_.generated.empty()) e.emplace_back("JOLT_GENERATED_DIR", o_.generated);  // PROTO-003
        // Each test binary's profile, in the job's own output directory.
        if (!o_.coverage.empty()) e.emplace_back("LLVM_PROFILE_FILE", filepath::Join(o_.raw, "%p-%m.profraw").str());
        if (!o_.cc.empty()) {
            std::string cflags;
            for (const auto& f : o_.cflags) cflags += (cflags.empty() ? "" : " ") + f;
            e.insert(e.end(), {{"CC", o_.cc}, {"CXX", o_.cxx}, {"AR", o_.ar}, {"CFLAGS", cflags}, {"CXXFLAGS", cflags}});
        }
        return e;
    }

    // cargo with args for the workspace's Cargo.toml: its exit code and
    // output (stdout and stderr together). With stdout_file, its stdout goes
    // there and the output is stderr's. With show, what it prints also goes
    // to the helper's stdout and stderr as it prints it, each to the stream
    // it printed it to (ENGINE-006 rules 7 and 28). It runs in /: cargo looks for
    // configuration in each directory above where it runs, which below the
    // workspace, or the temp directory at its real path in a nested Jolt,
    // would reach the user's home (SANDBOX-001 rules 6 and 18). The
    // workspace's .cargo/config.toml, a declared input, comes with --config
    // instead, and CARGO_HOME is in the temp directory (RUST-001 rule 3).
    std::pair<int, std::string> cargo(std::vector<std::string> args, const std::string& stdout_file = {}, bool show = false) const {
        std::vector<std::string> global = {"--manifest-path=" + filepath::Join(o_.workspace, "Cargo.toml").str()};
        if (!o_.cargo_config.empty()) {
            global.push_back("--config");
            global.push_back(o_.cargo_config);
        }
        args.insert(args.begin() + (args.empty() ? 0 : 1), global.begin(), global.end());
        args.insert(args.begin(), o_.cargo);
        ident::OutputOptions opts;
#if defined(_WIN32)
        opts.dir = o_.tmp;  // a job can't enter a drive's root
#else
        opts.dir = "/";
#endif
        opts.env = env();
        opts.stdout_file = stdout_file;
        opts.pass_stdout = show;
        opts.pass_stderr = show;
        int status = -1;
        std::string failed;
        opts.wait_status = &status;
        opts.failed_output = &failed;
        auto out = ident::Output(args, opts);
        return {util::ExitCode(status), out ? *out : failed};
    }

    // The cargo arguments with more before the first "--" of them, which
    // passes the rest to the test binaries.
    std::vector<std::string> with(const std::vector<std::string>& more) const {
        std::vector<std::string> a = o_.args;
        auto dashes = std::find(a.begin(), a.end(), "--");
        a.insert(dashes, more.begin(), more.end());
        return a;
    }

    // The workspace's packages, from cargo metadata --no-deps; an error says why.
    std::variant<std::vector<Package>, std::string> metadata() const {
        const std::string file = filepath::Join(o_.tmp, "metadata.json").str();
        auto [code, output] = cargo({"metadata", "--format-version", "1", "--no-deps", "--offline", "--locked"}, file);
        if (code != 0) return std::format("cargo metadata failed:\n{}", output);
        gopp::json::Value v;
        if (gopp::json::Unmarshal(std::string_view(util::ReadFile(file).value_or("")), &v) || !v.IsObject() || !v["packages"].IsArray()) {
            return std::string("cargo metadata printed JSON that can't be read");
        }
        std::vector<Package> out;
        for (const auto& p : v["packages"].AsArray()) {
            Package pk;
            pk.id = str(p["id"]);
            pk.name = str(p["name"]);
            pk.manifest_dir = filepath::Dir(str(p["manifest_path"])).str();
            if (p["dependencies"].IsArray()) {
                for (const auto& d : p["dependencies"].AsArray()) {
                    if (d["path"].IsString()) pk.path_deps.push_back(filepath::Clean(str(d["path"])).str());
                }
            }
            if (p["targets"].IsArray()) {
                for (const auto& t : p["targets"].AsArray()) {
                    if (t["test"].IsBool() && t["test"].AsBool()) pk.tests = true;
                    if (t["doctest"].IsBool() && t["doctest"].AsBool()) pk.tests = true;
                    if (t["kind"].IsArray()) {
                        for (const auto& k : t["kind"].AsArray()) {
                            std::string kind = str(k);
                            if (kind == "lib" || kind == "rlib" || kind == "proc-macro") {
                                pk.lib = str(t["name"]);
                                std::replace(pk.lib.begin(), pk.lib.end(), '-', '_');
                            }
                        }
                    }
                }
            }
            out.push_back(std::move(pk));
        }
        return out;
    }

    int build() const {
        const std::string json = filepath::Join(o_.tmp, "build.json").str();
        auto [code, output] = cargo(with({"--message-format=json-render-diagnostics"}), json, true);
        if (code != 0) return code;
        // The binary bin, where cargo reports it.
        for (const auto& m : jsonLines(util::ReadFile(json).value_or(""))) {
            if (str(m["reason"]) != "compiler-artifact" || !m["executable"].IsString() || str(m["target"]["name"]) != o_.bin) continue;
            bool isBin = false;
            if (m["target"]["kind"].IsArray()) {
                for (const auto& k : m["target"]["kind"].AsArray()) isBin |= str(k) == "bin";
            }
            if (!isBin) continue;
            auto [data, err] = gos::ReadFile(str(m["executable"]));
            if (err || !writeText(o_.out, std::string(reinterpret_cast<const char*>(data.data()), data.size()), 0777)) {
                printErr(std::format("jolt-rust: can't copy the binary {} to {}\n", str(m["executable"]), o_.out));
                return 1;
            }
            (void)gos::Chmod(o_.out, 0755);
            return 0;
        }
        printErr(std::format("jolt-rust: cargo build built no binary \"{}\"\n", o_.bin));
        return 1;
    }

    // The package of a run of cargo test that fails before any test runs.
    std::string selection() const {
        auto p = std::find(o_.args.begin(), o_.args.end(), "-p");
        if (p != o_.args.end() && std::next(p) != o_.args.end()) return *std::next(p);
        return filepath::Base(o_.workspace).str();
    }

    int writeReport(std::vector<golang::PackageResult> packages, int code, const std::string& output) const {
        bool failedTest = std::any_of(packages.begin(), packages.end(), [](const golang::PackageResult& p) { return p.action == "fail"; });
        if (code != 0 && !failedTest) {
            // cargo test failed without a failed test, as when a package
            // doesn't build: a failed case named after the package.
            golang::PackageResult p;
            p.name = selection();
            p.action = "fail";
            p.output = output;
            packages.push_back(std::move(p));
        }
        if (!o_.report.empty()) writeText(o_.report, golang::JUnit(packages));
        // Its candidates, the workspace's other files, aren't read: only
        // their paths count (IDENT-002).
        if (!o_.depfile.empty()) writeText(o_.depfile, golang::Depfile(filepath::Base(o_.depfile).str(), {}));
        return code;
    }

    int test() const {
        auto meta = metadata();
        if (auto* e = std::get_if<std::string>(&meta)) {
            printErr(*e + "\n");
            return writeReport({}, 1, *e);
        }
        TestBinaries binaries;
        std::map<std::string, std::string> names;  // package id -> name
        for (const auto& p : std::get<std::vector<Package>>(meta)) {
            names[p.id] = p.name;
            if (!p.lib.empty()) binaries.libraries[p.lib] = p.name;
        }
        // The test binaries, built, and the packages they belong to.
        const std::string json = filepath::Join(o_.tmp, "tests.json").str();
        auto [built, buildOutput] = cargo(with({"--no-run", "--message-format=json-render-diagnostics"}), json);
        if (built != 0) {
            // cargo's stderr, its rendered diagnostics: its stdout, the
            // JSON, went to the file.
            printErr(buildOutput);
            return writeReport({}, built, buildOutput);
        }
        std::vector<std::string> tests;  // the test binaries, for coverage
        for (const auto& m : jsonLines(util::ReadFile(json).value_or(""))) {
            if (str(m["reason"]) != "compiler-artifact" || !m["executable"].IsString()) continue;
            auto it = names.find(str(m["package_id"]));
            if (it != names.end()) binaries.executables[filepath::Base(str(m["executable"])).str()] = it->second;
            if (m["profile"]["test"].IsBool() && m["profile"]["test"].AsBool()) tests.push_back(str(m["executable"]));
        }
        if (!o_.coverage.empty()) (void)gos::MkdirAll(o_.raw, 0777);
        // Read together: the report attributes the tests' results on
        // stdout to the test binaries cargo names on stderr.
        auto [code, output] = cargo(o_.args, {}, true);
        int result = writeReport(ParseCargoTest(output, binaries), code, output);
        // A test that fails publishes no coverage data (COVERAGE-001 rule 16).
        if (result != 0 || o_.coverage.empty()) return result;
        return writeCoverage(tests);
    }

    // Jolt's coverage data of the Cargo workspace's own files, from the
    // profiles the test binaries wrote, with the rust toolchain's
    // llvm-profdata and llvm-cov (COVERAGE-001 rules 6 and 7): not the
    // files of the crates of Cargo.lock, the standard library or generated
    // sources, which lie outside the workspace as the paths are remapped,
    // and no branches.
    int writeCoverage(std::vector<std::string> tests) const {
        auto fail = [&](const std::string& why) {
            printErr("jolt-rust: " + why + "\n");
            return 1;
        };
        std::vector<std::string> raws;
        if (auto [entries, err] = gos::ReadDir(o_.raw); !err) {
            for (const auto& e : entries) {
                if (!e->IsDir() && e->Name().str().ends_with(".profraw")) raws.push_back(filepath::Join(o_.raw, e->Name().str()).str());
            }
        }
        std::sort(raws.begin(), raws.end());
        std::sort(tests.begin(), tests.end());
        tests.erase(std::unique(tests.begin(), tests.end()), tests.end());
        coverage::Data d;
        if (!raws.empty() && !tests.empty()) {
            const std::string merged = filepath::Join(o_.tmp, "coverage.profdata").str();
            std::vector<std::string> merge = {o_.profdata, "merge", "-sparse", "-o", merged};
            merge.insert(merge.end(), raws.begin(), raws.end());
            std::string failed;
            ident::OutputOptions opts;
            opts.failed_output = &failed;
            if (!ident::Output(merge, opts)) return fail(std::format("{} merge failed: {}", o_.profdata, failed));
            std::vector<std::string> args = {o_.llvm_cov, "export", "-format=lcov", "-instr-profile=" + merged, tests.front()};
            for (std::size_t k = 1; k < tests.size(); ++k) args.push_back("-object=" + tests[k]);
            opts.with_stderr = false;
            std::string err;
            opts.stderr_text = &err;
            auto out = ident::Output(args, opts);
            if (!out) return fail(std::format("{} export failed: {}{}", o_.llvm_cov, failed, err));
            const std::string prefix = o_.workspace_ws == "." ? std::string() : o_.workspace_ws;
            auto converted = coverage::FromLcov(*out, "/jolt/workspace", prefix);
            if (auto* e = std::get_if<std::string>(&converted)) return fail(*e);
            d = std::get<coverage::Data>(converted);
            for (auto& [path, f] : d.files) f.branches.clear();
        }
        if (!writeText(o_.coverage, coverage::Encode(d))) return fail(std::format("can't write {}", o_.coverage));
        return 0;
    }

    int list() const {
        auto meta = metadata();
        if (auto* e = std::get_if<std::string>(&meta)) {
            printErr(*e + "\n");
            return 1;
        }
        const auto& packages = std::get<std::vector<Package>>(meta);
        const std::string ws = filepath::Clean(o_.workspace).str();
        auto wsPath = [&](const std::string& dir) {
            std::string rel = filepath::Rel(ws, dir).first.str();
            if (rel == ".") return o_.workspace_ws == "." ? std::string() : o_.workspace_ws;
            return o_.workspace_ws == "." ? rel : o_.workspace_ws + "/" + rel;
        };
        std::map<std::string, const Package*> byDir;
        for (const auto& p : packages) byDir[filepath::Clean(p.manifest_dir).str()] = &p;
        const std::string only = std::find(o_.args.begin(), o_.args.end(), "-p") != o_.args.end() ? selection() : std::string();
        std::vector<ListedPackage> listed;
        for (const auto& p : packages) {
            ListedPackage l;
            l.name = p.name;
            l.dir = wsPath(p.manifest_dir);
            l.tests = p.tests && (only.empty() || only == p.name);
            // The workspace packages it depends on, directly or not.
            std::set<std::string> seen;
            std::vector<const Package*> pending = {&p};
            while (!pending.empty()) {
                const Package* q = pending.back();
                pending.pop_back();
                for (const auto& d : q->path_deps) {
                    auto it = byDir.find(d);
                    if (it == byDir.end() || !seen.insert(d).second) continue;
                    l.deps.push_back(wsPath(d));
                    pending.push_back(it->second);
                }
            }
            listed.push_back(std::move(l));
        }
        writeText(o_.listing, EncodeListing(listed));
        return 0;
    }
};

}  // namespace

std::optional<int> ProgramMain(int argc, char** argv) {
    if (argc < 2 || !util::StartedAs(argv[0], "jolt-rust")) return std::nullopt;
    Options o;
    o.mode = argv[1];
    bool rest = false;
    for (int k = 2; k < argc; ++k) {
        std::string a = argv[k];
        if (rest) {
            o.args.push_back(a);
            continue;
        }
        if (a == "--") {
            rest = true;
            continue;
        }
        auto eq = a.find('=');
        std::string key = a.substr(0, eq), value = eq == std::string::npos ? std::string() : a.substr(eq + 1);
        std::map<std::string, std::string*> single = {
            {"--cargo", &o.cargo},       {"--rustc", &o.rustc},     {"--workspace", &o.workspace}, {"--workspace-ws", &o.workspace_ws},
            {"--crates", &o.crates},     {"--tmp", &o.tmp},         {"--target", &o.target},       {"--linker", &o.linker},
            {"--host", &o.host},         {"--host-linker", &o.host_linker},
            {"--cc", &o.cc},             {"--cxx", &o.cxx},         {"--ar", &o.ar},               {"--generated", &o.generated},
            {"--bin", &o.bin},           {"--out", &o.out},         {"--report", &o.report},       {"--depfile", &o.depfile},
            {"--listing", &o.listing},   {"--cargo-config", &o.cargo_config},
            {"--coverage", &o.coverage}, {"--raw", &o.raw},         {"--profdata", &o.profdata},   {"--llvm-cov", &o.llvm_cov},
        };
        std::map<std::string, std::vector<std::string>*> many = {
            {"--cflag", &o.cflags}, {"--archive", &o.archives}, {"--shared", &o.shared}, {"--lib", &o.libs}, {"--link-arg", &o.link_args}};
        if (auto s = single.find(key); s != single.end()) {
            *s->second = value;
        } else if (auto m = many.find(key); m != many.end()) {
            m->second->push_back(value);
        } else {
            (void)gopp::fmt::Print(gos::Stderr, "jolt-rust: unknown option {}\n", a);
            return 2;
        }
    }
    // The generated directory without a trailing "/", for include!(concat!(
    // env!("JOLT_GENERATED_DIR"), "/api.rs")) (PROTO-003).
    while (o.generated.size() > 1 && o.generated.ends_with("/")) o.generated.pop_back();
    return Helper(std::move(o)).Run();
}

}  // namespace jolt::rust
