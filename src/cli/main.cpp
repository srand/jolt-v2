#include "cli/main.hpp"

#include "cli/build.hpp"
#include "cli/clean.hpp"
#include "cli/fmt.hpp"
#include "cli/inspect.hpp"
#include "engine/session.hpp"
#include "lsp/server.hpp"

#include <gopp/cmd.hpp>
#include <gopp/fmt.hpp>
#include <gopp/os.hpp>

#include <iostream>
#include <string>

#include <unistd.h>

namespace jolt::cli {

using namespace gopp;

namespace {

// cobra writes to a ptr<io::Writer>; this lends it a writer the caller owns.
struct Borrowed : io::Writer {
    explicit Borrowed(io::Writer& w) : w(w) {}
    std::pair<isize, error> Write(std::span<const byte> p) override { return w.Write(p); }
    io::Writer& w;
};

std::vector<std::string> strings(std::span<const string> args) {
    std::vector<std::string> out;
    for (const auto& a : args) out.push_back(a.str());
    return out;
}

}  // namespace

int Main(std::vector<std::string> args, const std::filesystem::path& cwd, io::Writer& out, io::Writer& err, std::size_t terminal_columns) {
    // A command records its exit code and returns no error, so that cobra
    // reports only mistakes on the command line (ADR-0011).
    int code = 0;

    auto root = cmd::New({
        .Use = "jolt",
        .Short = "Build with jobs that can run anywhere",
        .Long = "Jolt builds the tasks of a workspace, marked by jolt.workspace, from the recipes in its jolt.build files.",
    });

    BuildOptions bo;
    string salt;
    isize verbosity = 0;
    root->PersistentFlags()->CountVarP(&verbosity, "verbose", "v", "more output: -v verbose, -vv debug (repeatable)");
    auto runBuild = [&](std::span<const string> a, bool salt_given) {
        bo.requests = strings(a);
        bo.salt = std::string(salt);
        bo.verbosity = static_cast<int>(verbosity);
        bo.terminal = terminal_columns > 0;
        bo.columns = terminal_columns;
        if (salt_given && bo.salt.empty()) {
            // An error before the build starts (ENGINE-008, ENGINE-003).
            gopp::fmt::Println(err, "--salt needs a salt that isn't empty");
            code = 2;
            return;
        }
        code = Build(bo, cwd, out, err);
    };
    // A bare jolt, with only global flags: jolt build, if the workspace has a
    // task named default, or else the help (ENGINE-013). Any other argument
    // is an unknown command, as before (ADR-0011).
    root->RunE = [&](cmd::Command& c, std::span<const string>) -> error {
        engine::SessionOptions opts;
        opts.cwd = cwd;
        if (engine::BareJoltBuilds(opts)) {
            runBuild({}, false);
            return nullptr;
        }
        return c.Help();
    };
    auto build = cmd::New({
        .Use = "build [<request>...]",
        .Short = "Build tasks: jolt build lib:debug=true@linux-amd64-gcc",
        .Long = "Builds the requested tasks, or the task named default, and the tasks they require. A request is "
                "<task>[:<param>=<value>...][@<config>].",
        .Args = cmd::ArbitraryArgs,
        .RunE = [&](cmd::Command& c, std::span<const string> a) -> error {
            runBuild(a, c.Flags()->Changed("salt"));
            return nullptr;
        },
    });
    build->Flags()->BoolVarP(&bo.keep_going, "keep-going", "k", false, "keep building what doesn't depend on a failed job");
    build->Flags()->BoolVarP(&bo.force, "force", "f", false, "run the jobs of the requested tasks again, whatever the cache holds");
    build->Flags()->StringVarP(&salt, "salt", "s", "", "include this text in every job's fingerprint");
    root->AddCommand(build);

    CleanOptions co;
    auto clean = cmd::New({
        .Use = "clean [<request>...]",
        .Short = "Remove build results, of the requested tasks or all of them",
        .Long = "Removes the local cache's artifacts of the requested task instances' jobs and their directories in "
                ".jolt/out; without a request, .jolt/out, .jolt/log and the whole local cache, which every workspace "
                "shares, after asking.",
        .Args = cmd::ArbitraryArgs,
        .RunE = [&](cmd::Command&, std::span<const string> a) -> error {
            co.requests = strings(a);
            co.terminal = ::isatty(0) != 0;
            co.confirm = [&] {
                gopp::fmt::Print(out, "Remove it all? [y/N] ");
                std::string line;
                std::getline(std::cin, line);
                return line == "y" || line == "Y" || line == "yes";
            };
            code = Clean(co, cwd, out, err);
            return nullptr;
        },
    });
    clean->Flags()->BoolVarP(&co.yes, "yes", "y", false, "remove everything without asking");
    root->AddCommand(clean);

    auto lsp = cmd::New({
        .Use = "lsp",
        .Short = "Serve the Language Server Protocol for recipes on stdin and stdout",
        .Long = "A language server for jolt.workspace, jolt.build, *.rules and *.classes files, for editors such as VS Code "
                "(IDE-001). Started by the editor, not by hand.",
        .Args = cmd::NoArgs,
        .RunE = [&](cmd::Command&, std::span<const string>) -> error {
            code = jolt::lsp::Serve(gopp::os::Stdin, out);
            return nullptr;
        },
    });
    root->AddCommand(lsp);

    auto list = cmd::New({
        .Use = "list",
        .Short = "List the tasks of the workspace",
        .Long = "Prints the name of every task in the workspace, one per line, sorted, including the tasks components generate.",
        .Args = cmd::NoArgs,
        .RunE = [&](cmd::Command&, std::span<const string>) -> error {
            engine::SessionOptions opts;
            opts.cwd = cwd;
            engine::ListResult r = engine::ListTasks(opts);
            for (const auto& e : r.errors) gopp::fmt::Println(err, "{}", e);
            code = r.exit_code;
            if (code == 0) {
                for (const auto& t : r.tasks) gopp::fmt::Println(out, "{}", t);
            }
            return nullptr;
        },
    });
    root->AddCommand(list);

    InspectOptions io;
    string inspectSalt;
    auto inspect = cmd::New({
        .Use = "inspect <request>",
        .Short = "Show a task's parameters, dependencies, jobs and fingerprints",
        .Long = "Shows how to build a task: its parameters, allowed values, dependencies, rules and artifacts. -v also "
                "shows its jobs by kind and name; -vv also their inputs, outputs, commands, fingerprints and what each "
                "fingerprint is computed from. A request is <task>[:<param>=<value>...][@<config>]. Nothing is built.",
        .Args = cmd::ExactArgs(1),
        .RunE = [&](cmd::Command& c, std::span<const string> a) -> error {
            io.request = std::string(a[0]);
            io.salt = std::string(inspectSalt);
            io.verbosity = static_cast<int>(verbosity);
            if (c.Flags()->Changed("salt") && io.salt.empty()) {
                gopp::fmt::Println(err, "--salt needs a salt that isn't empty");
                code = 2;
                return nullptr;
            }
            code = Inspect(io, cwd, out, err);
            return nullptr;
        },
    });
    inspect->Flags()->StringVarP(&inspectSalt, "salt", "s", "", "show fingerprints as jolt build --salt computes them (implies -vv)");
    inspect->Flags()->BoolVar(&io.json, "json", false, "print one JSON document with everything -vv shows (contracts/inspect.schema.json)");
    root->AddCommand(inspect);

    FmtOptions fo;
    auto fmt = cmd::New({
        .Use = "fmt [<file>...]",
        .Short = "Format recipe files canonically",
        .Long = "Rewrites recipe files in canonical format, or, without files, every recipe file of the workspace.",
        .Args = cmd::ArbitraryArgs,
        .RunE = [&](cmd::Command&, std::span<const string> a) -> error {
            fo.paths = strings(a);
            code = Fmt(fo, cwd, out, err);
            return nullptr;
        },
    });
    fmt->Flags()->BoolVar(&fo.check, "check", false, "list files that aren't canonical, changing nothing");
    root->AddCommand(fmt);

    std::vector<string> argv;
    for (const auto& a : args) argv.push_back(string(a));
    root->SetArgs(std::move(argv));
    root->SetOut(make_ptr<Borrowed>(out));
    root->SetErr(make_ptr<Borrowed>(err));
    if (root->Execute()) return 2;
    return code;
}

}  // namespace jolt::cli
