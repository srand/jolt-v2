// Jolt's npm helper (NODE-001 to NODE-003): this executable started as
// jolt-npm in an npm.install, npm.run or npm.test job's sandbox.
//
//   jolt-npm install --node=<node> --npm=<npm's package directory>
//            --out=<dir> --tmp=<dir> --files=<list> --cache=<npm cache>
//            --modules=<node_modules directory>... [--scripts]
//
// copies package.json, package-lock.json and the workspaces' package.json
// that the list names into <out> and runs npm ci --offline there with the
// npm cache, with --ignore-scripts unless --scripts is given; each
// node_modules directory the job publishes exists afterwards, empty if npm
// made none.
//
//   jolt-npm run --node=... --npm=... --out=<dir> --tmp=<dir> --files=<list>
//            [--module=<path>=<dir>...] --script=<name> [--workspace=<ws>]
//            [--output=<path>...] [--env=<name>=<value>...] -- <args>
//   jolt-npm test ... --report=<file> --suite=<name> [--env=...] -- <args>
//
// makes a copy of the package's directory in <tmp>/work with the files the
// list names and each node_modules directory of the modules artifact, whose
// entries lead to the staged ones, and runs npm run <script> there; run
// copies the outputs into <out>, test sets JOLT_JUNIT to the report and
// puts the testcases of a report that has them outside a testsuite into
// one. A script package.json doesn't have is an error naming the scripts it
// has.
#include "node/npm.hpp"
#include "node/primitives.hpp"
#include "files/paths.hpp"

#include "ident/run.hpp"
#include "util/files.hpp"
#include "util/process.hpp"
#include "util/text.hpp"

#include <gopp/os.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <format>
#include <map>

namespace jolt::node {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

struct Options {
    std::string mode;
    std::map<std::string, std::string> values;
    std::vector<std::string> cache, modules, outputs;
    std::vector<std::pair<std::string, std::string>> module, env;
    bool scripts = false;
    std::vector<std::string> args;  // after --
    std::string value(const char* k) const {
        auto it = values.find(k);
        return it == values.end() ? std::string() : it->second;
    }
};

// The helper's own error, on its stderr, which the job's error is
// (Failure).
int fail(const std::string& message) {
    (void)gos::Stderr.WriteString("jolt-npm: " + message + "\n");
    return 1;
}

// What separates the directories of PATH.
#if defined(_WIN32)
constexpr const char* pathSeparator = ";";
#else
constexpr const char* pathSeparator = ":";
#endif

// Copies a file, a symbolic link as it is, or a directory's tree. On
// Windows, where making a link takes a privilege that a job doesn't have,
// what a link leads to is copied in its place.
std::optional<std::string> copy(const std::string& from, const std::string& to) {
    auto [info, err] = gos::Lstat(from);
    if (err) return std::format("can't read {}", from);
    (void)gos::MkdirAll(filepath::Dir(to).str(), 0777);
    if (info->Mode() & gos::ModeSymlink) {
        auto [target, lerr] = gos::Readlink(from);
        if (lerr) return std::format("can't read the link {}", from);
        (void)gos::Remove(to);
#if defined(_WIN32)
        return copy(filepath::IsAbs(target) ? target.str() : filepath::Join(filepath::Dir(from), target).str(), to);
#else
        if (gos::Symlink(target.str(), to)) return std::format("can't make the link {}", to);
        return std::nullopt;
#endif
    }
    if (info->IsDir()) {
        if (gos::MkdirAll(to, 0777)) return std::format("can't make {}", to);
        auto [entries, derr] = gos::ReadDir(from);
        if (derr) return std::format("can't read {}", from);
        for (const auto& e : entries) {
            const std::string n = e->Name().str();
            if (auto x = copy(filepath::Join(from, n).str(), filepath::Join(to, n).str())) return x;
        }
        return std::nullopt;
    }
    auto data = util::ReadFile(from);
    if (!data) return std::format("can't read {}", from);
    if (gos::WriteFile(to, *data, (info->Mode().Perm() & gos::FileMode(0111)) ? 0777 : 0666)) return std::format("can't write {}", to);
    return std::nullopt;
}

// The files the list names, copied below dir.
std::optional<std::string> copyFiles(const Options& o, const std::string& dir) {
    auto list = util::ReadFile(o.value("files"));
    if (!list) return std::format("can't read {}", o.value("files"));
    for (const auto& l : util::Lines(*list)) {
        auto tab = l.find('\t');
        if (tab == std::string::npos) continue;
        if (auto e = copy(l.substr(tab + 1), filepath::Join(dir, l.substr(0, tab)).str())) return e;
    }
    return std::nullopt;
}

// An entry of a node_modules directory at dst that leads to the staged one
// at src: a link, or on Windows, where a job can't make one, a copy.
std::optional<std::string> leadTo(const std::string& src, const std::string& dst) {
    (void)gos::RemoveAll(dst);
#if defined(_WIN32)
    return copy(src, dst);
#else
    if (gos::Symlink(src, dst)) return std::format("can't make the link {}", dst);
    return std::nullopt;
#endif
}

// node_modules/.bin at to for the staged one at from. A package's
// executable starts with #!/usr/bin/env node, and a job's sandbox has no
// /usr/bin/env: such an entry becomes a script that runs the toolchain's
// node on its file; any other is linked as it is. On Windows npm wrote a
// .cmd file for each, which runs node on the file by its path from there.
std::optional<std::string> linkBins(const std::string& from, const std::string& to, const std::string& node) {
    if (gos::MkdirAll(to, 0777)) return std::format("can't make {}", to);
    auto [entries, err] = gos::ReadDir(from);
    if (err) return std::format("can't read {}", from);
    for (const auto& e : entries) {
        const std::string n = e->Name().str();
        const std::string src = filepath::Join(from, n).str(), dst = filepath::Join(to, n).str();
        std::string target = src;
        if (auto [link, lerr] = gos::Readlink(src); !lerr) {
            target = filepath::IsAbs(link) ? link.str() : filepath::Join(from, link).str();
        }
        auto head = util::ReadFile(target);
        std::string first = head ? head->substr(0, head->find('\n')) : std::string();
        while (!first.empty() && (first.back() == '\r' || first.back() == ' ')) first.pop_back();
        if (first == "#!/usr/bin/env node") {
            const std::string script = std::format("#!/bin/sh\nexec '{}' '{}' \"$@\"\n", node, target);
            if (gos::WriteFile(dst, script, 0777)) return std::format("can't write {}", dst);
            continue;
        }
        if (auto x = leadTo(src, dst)) return x;
    }
    return std::nullopt;
}

// A node_modules directory at to whose entries lead to those of the staged
// one at from: links as they are, so that a workspace's link leads to the
// copy's directory, and a scope's packages one by one.
std::optional<std::string> linkModules(const std::string& from, const std::string& to, const std::string& node, bool scope = false) {
    if (gos::MkdirAll(to, 0777)) return std::format("can't make {}", to);
    auto [entries, err] = gos::ReadDir(from);
    if (err) return std::format("can't read {}", from);
    for (const auto& e : entries) {
        const std::string n = e->Name().str();
        const std::string src = filepath::Join(from, n).str(), dst = filepath::Join(to, n).str();
        auto [info, lerr] = gos::Lstat(src);
        if (lerr) return std::format("can't read {}", src);
        if (info->Mode() & gos::ModeSymlink) {
            if (auto x = copy(src, dst)) return x;
        } else if (!scope && info->IsDir() && n == ".bin") {
            if (auto x = linkBins(src, dst, node)) return x;
        } else if (!scope && info->IsDir() && n.starts_with("@")) {
            if (auto x = linkModules(src, dst, node, true)) return x;
        } else {
            if (auto x = leadTo(src, dst)) return x;
        }
    }
    return std::nullopt;
}

// The environment npm runs with: node's directory first on PATH, its cache
// and logs in tmp, no update check (NODE-001 rule 7).
std::vector<std::pair<std::string, std::string>> npmEnvironment(const Options& o) {
    std::string path = filepath::Dir(o.value("node")).str();
    if (auto p = gos::Getenv("PATH").str(); !p.empty()) path += pathSeparator + p;
    const std::string tmp = o.value("tmp");
    std::vector<std::pair<std::string, std::string>> env = {
            {"PATH", path},
#if defined(__APPLE__)
            // Homebrew's node ends when it can't read the settings of the
            // machine's OpenSSL.
            {"OPENSSL_CONF", "/dev/null"},
#endif
            {"npm_config_cache", filepath::Join(tmp, "npm-cache").str()},
            {"npm_config_logs_dir", filepath::Join(tmp, "npm-logs").str()},
            {"npm_config_update_notifier", "false"},
            {"npm_config_fund", "false"},
            {"npm_config_audit", "false"},
            {"npm_config_offline", "true"},
            {"npm_config_userconfig", filepath::Join(tmp, "npmrc").str()}};
#if defined(_WIN32)
    // As the job's own (execute.cpp).
    for (const char* v : {"NODE_PRESERVE_SYMLINKS", "NODE_PRESERVE_SYMLINKS_MAIN"}) {
        if (auto value = gos::Getenv(v).str(); !value.empty()) env.emplace_back(v, value);
    }
#endif
    return env;
}

// Runs node with npm-cli.js and args in dir, what it prints going to the
// helper's stdout and stderr, each to the stream it printed it to,
// directly (ENGINE-006 rules 7 and 28); its exit code.
int npm(const Options& o, const std::vector<std::string>& args, const std::string& dir, std::vector<std::pair<std::string, std::string>> env) {
    std::vector<std::string> argv = {o.value("node"), filepath::Join(o.value("npm"), "bin", "npm-cli.js").str()};
    argv.insert(argv.end(), args.begin(), args.end());
    ident::OutputOptions opts;
    opts.dir = dir;
    opts.env = std::move(env);
    opts.pass_stdout = true;
    opts.pass_stderr = true;
    opts.pass_only = true;
    int status = -1;
    opts.wait_status = &status;
    (void)ident::Output(argv, opts);
    return util::ExitCode(status);
}

int install(const Options& o) {
    const std::string out = o.value("out");
    if (auto e = copyFiles(o, out)) return fail(*e);
    if (o.cache.empty()) return fail("no npm cache");
    std::vector<std::string> args = {"ci", "--offline", "--no-audit", "--no-fund", "--cache", o.cache.front(), "--logs-dir",
                                     filepath::Join(o.value("tmp"), "npm-logs").str()};
    if (!o.scripts) args.push_back("--ignore-scripts");
    auto env = npmEnvironment(o);
    std::erase_if(env, [](const auto& kv) { return kv.first == "npm_config_cache"; });
    const int code = npm(o, args, out, env);
    if (code != 0) return code;
    for (const auto& m : o.modules) (void)gos::MkdirAll(filepath::Join(out, m).str(), 0777);
    return 0;
}

int runOrTest(const Options& o) {
    const bool test = o.mode == "test";
    const std::string work = filepath::Join(o.value("tmp"), "work").str();
    if (gos::MkdirAll(work, 0777)) return fail(std::format("can't make {}", work));
    if (auto e = copyFiles(o, work)) return fail(*e);
    for (const auto& [rel, dir] : o.module) {
        if (auto e = linkModules(dir, filepath::Join(work, rel).str(), o.value("node"))) return fail(*e);
    }
    const std::string script = o.value("script"), workspace = o.value("workspace");
    const std::string at = workspace.empty() ? work : filepath::Join(work, workspace).str();
    // The script must be in package.json (NODE-002 rule 3).
    const std::string pj = workspace.empty() ? std::string("package.json") : workspace + "/package.json";
    auto text = util::ReadFile(filepath::Join(at, "package.json").str());
    if (!text) return fail(std::format("there is no {} to run the script \"{}\" of", pj, script));
    auto scripts = Scripts(*text);
    if (!scripts) return fail(std::format("{} can't be read as JSON", pj));
    if (std::find(scripts->begin(), scripts->end(), script) == scripts->end()) {
        std::string has;
        for (const auto& s : *scripts) has += (has.empty() ? "" : ", ") + std::format("\"{}\"", s);
        return fail(std::format("{} has no script \"{}\"; {}", pj, script, has.empty() ? std::string("it has no scripts") : "its scripts are " + has));
    }
    std::vector<std::string> args = {"run", script};
    if (!workspace.empty()) {
        args.push_back("--workspace");
        args.push_back(workspace);
    }
    args.push_back("--");
    args.insert(args.end(), o.args.begin(), o.args.end());
    auto env = npmEnvironment(o);
    for (const auto& [k, v] : o.env) {
        std::erase_if(env, [&](const auto& kv) { return kv.first == k; });
        env.emplace_back(k, v);
    }
    const std::string report = o.value("report");
    if (test) {
        (void)gos::MkdirAll(filepath::Dir(report).str(), 0777);
        env.emplace_back("JOLT_JUNIT", report);
    }
    const int code = npm(o, args, work, env);
    if (test) {
        // Its testcases in a testsuite, as Jolt's reports have them.
        if (auto xml = util::ReadFile(report)) {
            const std::string normal = NormalizeReport(*xml, o.value("suite"));
            if (normal != *xml) (void)gos::WriteFile(report, normal, 0666);
        }
        return code;
    }
    if (code != 0) return code;
    const std::string out = o.value("out");
    for (const auto& p : o.outputs) {
        std::string rel = p;
        while (rel.ends_with("/")) rel.pop_back();
        const std::string from = filepath::Join(at, rel).str();
        // A declared output the script didn't write, or a directory it
        // wrote nothing into, fails the job naming it (NODE-002 S05).
        auto [info, lerr] = gos::Lstat(from);
        bool missing = static_cast<bool>(lerr);
        if (!missing && p.ends_with("/")) {
            auto [entries, derr] = gos::ReadDir(from);
            missing = derr || entries.empty();
        }
        if (missing) return fail(std::format("the script \"{}\" wrote nothing into the output \"{}\"", script, p));
        if (auto e = copy(from, filepath::Join(out, rel).str())) return fail(*e);
    }
    return 0;
}

}  // namespace

std::optional<int> ProgramMain(int argc, char** argv) {
    if (argc < 2 || !util::StartedAs(argv[0], "jolt-npm")) return std::nullopt;
    Options o;
    o.mode = argv[1];
    int k = 2;
    for (; k < argc; ++k) {
        std::string a = argv[k];
        if (a == "--") {
            ++k;
            break;
        }
        if (a == "--scripts") {
            o.scripts = true;
            continue;
        }
        if (!a.starts_with("--")) return fail(std::format("unexpected argument {}", a));
        auto eq = a.find('=');
        std::string key = a.substr(2, eq == std::string::npos ? std::string::npos : eq - 2);
        std::string v = eq == std::string::npos ? std::string() : a.substr(eq + 1);
        if (key == "cache") {
            o.cache.push_back(v);
        } else if (key == "modules") {
            o.modules.push_back(v);
        } else if (key == "output") {
            o.outputs.push_back(v);
        } else if (key == "module" || key == "env") {
            auto at = v.find('=');
            if (at == std::string::npos) return fail(std::format("--{} takes <name>=<value>, not {}", key, v));
            (key == "module" ? o.module : o.env).emplace_back(v.substr(0, at), v.substr(at + 1));
        } else {
            o.values[key] = v;
        }
    }
    for (; k < argc; ++k) o.args.push_back(argv[k]);
    if (o.mode == "install") return install(o);
    if (o.mode == "run" || o.mode == "test") return runOrTest(o);
    return fail(std::format("unknown mode \"{}\"", o.mode));
}

}  // namespace jolt::node
