#include "cli/main.hpp"

#include "cli/build.hpp"
#include "cli/cache.hpp"
#include "cli/clean.hpp"
#include "cli/complete.hpp"
#include "cli/cluster.hpp"
#include "cli/fmt.hpp"
#include "engine/client_config.hpp"
#include "engine/maven_lock.hpp"
#include "cli/inspect.hpp"
#include "cli/monitor.hpp"
#include "cli/scheduler.hpp"
#include "cli/token.hpp"
#include "cli/worker.hpp"
#include "engine/client_config.hpp"
#include "engine/cpus.hpp"
#include "files/paths.hpp"
#include "engine/session.hpp"
#include "lsp/server.hpp"
#include "mem/fast.hpp"
#include "sec/client.hpp"

#include <gopp/bytes.hpp>
#include <gopp/cmd.hpp>
#include <gopp/errors.hpp>
#include <gopp/fmt.hpp>
#include <gopp/os.hpp>
#include <gopp/term.hpp>

#include <algorithm>
#include <format>
#include <istream>
#include <streambuf>
#include <string>
#include <variant>

namespace jolt::cli {

using namespace gopp;

namespace {

// cobra writes to a ptr<io::Writer>; this lends it a writer the caller owns.
struct Borrowed : io::Writer {
    explicit Borrowed(io::Writer& w) : w(w) {}
    std::pair<isize, error> Write(std::span<const byte> p) override { return w.Write(p); }
    io::Writer& w;
};

// A std::istream's buffer that reads from a go++ reader: standard input,
// for the commands that read a line from it.
class ReaderBuf : public std::streambuf {
public:
    explicit ReaderBuf(io::Reader& r) : r_(r) {}

protected:
    int_type underflow() override {
        if (gptr() < egptr()) return traits_type::to_int_type(*gptr());
        auto [n, rerr] = r_.Read(std::span<byte>(reinterpret_cast<byte*>(buf_), sizeof buf_));
        if (n <= 0) return traits_type::eof();
        setg(buf_, buf_, buf_ + n);
        return traits_type::to_int_type(*gptr());
    }

private:
    io::Reader& r_;
    char buf_[4096];
};

std::vector<std::string> strings(std::span<const string> args) {
    std::vector<std::string> out;
    for (const auto& a : args) out.push_back(a.str());
    return out;
}

// The -d and --default options in args, each as given, as
// "-d lib:debug=true", with the arguments pflag parsed, in the same order
// (DSL-004). "-d" when the options can't be told apart in args.
std::vector<std::pair<std::string, std::string>> defaultOptions(const std::vector<std::string>& args, const std::vector<string>& values) {
    std::vector<std::string> spelled;
    for (std::size_t k = 0; k < args.size(); ++k) {
        const std::string& a = args[k];
        if (a == "--") break;
        if (a == "-d" || a == "--default") {
            spelled.push_back(a);
            ++k;
        } else if (a.starts_with("--default=")) {
            spelled.push_back("--default");
        } else if (a.starts_with("-d") && a.size() > 2) {
            spelled.push_back("-d");
        }
    }
    std::vector<std::pair<std::string, std::string>> out;
    for (std::size_t k = 0; k < values.size(); ++k) {
        std::string option = spelled.size() == values.size() ? spelled[k] : std::string("-d");
        out.emplace_back(option + " " + values[k].str(), values[k].str());
    }
    return out;
}

// An option that selects the build mode (DIST-007), each time it is given:
// a short one, -l or -r, by its letter, or a long one by its mode.
struct ModeOption {
    char letter = 0;
    engine::BuildMode mode = engine::BuildMode::local;
    std::string spelled;  // as given, for a long one
};

// A flag that records itself in order each time it is given, so that -l -l
// is -ll and two different modes can be named as given (DIST-007).
class ModeFlag final : public pflag::Value {
public:
    ModeFlag(std::vector<ModeOption>* given, ModeOption option) : given_(given), option_(std::move(option)) {}
    gopp::string String() const override { return "false"; }
    gopp::error Set(gopp::string s) override {
        if (s == "false") return nullptr;
        if (s != "true") return errors::New("a build mode option takes no value");
        given_->push_back(option_);
        return nullptr;
    }
    gopp::string Type() const override { return "bool"; }

private:
    std::vector<ModeOption>* given_;
    ModeOption option_;
};

// The build mode the options select, as given, or none; or a usage error
// (DIST-007 rules 2 and 4). A short option given twice is its doubled form,
// -l -l is -ll; the same mode given twice is as if given once; two
// different modes are an error naming both options as given.
std::variant<std::optional<std::pair<engine::BuildMode, std::string>>, std::string> selectedMode(const std::vector<ModeOption>& given) {
    using engine::BuildMode;
    struct Selected {
        BuildMode mode;
        std::string spelled;
        std::size_t at;
    };
    std::vector<Selected> selected;
    for (char letter : {'l', 'r'}) {
        std::size_t n = 0, first = 0;
        for (std::size_t k = 0; k < given.size(); ++k) {
            if (given[k].letter != letter) continue;
            if (n++ == 0) first = k;
        }
        if (n == 0) continue;
        const std::string one = std::string("-") + letter, two = one + letter;
        if (n > 2) {
            return std::format("{} is given {} times: {} selects the build mode {} and {} the build mode {}", one, n, one,
                               letter == 'l' ? "local" : "remote", two, letter == 'l' ? "local-only" : "remote-only");
        }
        BuildMode m = letter == 'l' ? (n == 1 ? BuildMode::local : BuildMode::local_only) : (n == 1 ? BuildMode::remote : BuildMode::remote_only);
        selected.push_back({m, n == 1 ? one : two, first});
    }
    for (std::size_t k = 0; k < given.size(); ++k) {
        if (!given[k].letter) selected.push_back({given[k].mode, given[k].spelled, k});
    }
    if (selected.empty()) return std::nullopt;
    std::sort(selected.begin(), selected.end(), [](const Selected& a, const Selected& b) { return a.at < b.at; });
    for (const auto& s : selected) {
        if (s.mode == selected[0].mode) continue;
        return std::format("{} and {} select different build modes, {} and {}: give one", selected[0].spelled, s.spelled,
                           engine::BuildModeName(selected[0].mode), engine::BuildModeName(s.mode));
    }
    return std::pair{selected[0].mode, selected[0].spelled};
}

}  // namespace

int Main(std::vector<std::string> args, const std::string& wd, io::Writer& out, io::Writer& err, std::size_t terminal_columns, bool exits_after,
         std::function<std::size_t()> terminal_width, bool err_terminal, std::size_t terminal_rows,
         std::function<std::size_t()> terminal_height) {
    // The memory functions of mem/fast.cpp are this program's (ADR-0016):
    // naming one of its functions links them.
    (void)jolt::mem::Fast();
    // A command records its exit code and returns no error, so that cobra
    // reports only mistakes on the command line (ADR-0011).
    int code = 0;
    // The working directory as Jolt's paths are written: /-separated on
    // every OS (DSL-002 rule 10).
    const std::string cwd = paths::FromOS(wd).str();
    // Standard input, for the commands that read a line from it.
    ReaderBuf inBuf(os::Stdin);
    std::istream in(&inBuf);

    auto root = cmd::New({
        .Use = "jolt",
        .Short = "Build with jobs that can run anywhere",
        .Long = "Jolt builds the tasks of a workspace, marked by jolt.workspace, from the recipes in its jolt.build files.",
    });

    BuildOptions bo;
    string salt;
    isize verbosity = 0;
    root->PersistentFlags()->CountVarP(&verbosity, "verbose", "v", "more output: -v verbose, -vv debug (repeatable)");
    gopp::isize priority = 0;  // jolt build --priority (DIST-001)
    gopp::isize jobs = 0;      // jolt build -j (ENGINE-005)
    string jobserver;          // jolt build --jobserver (ENGINE-005)
    std::vector<string> defaultValues;  // jolt build, inspect and clean -d (DSL-004)
    string emailWhen;      // jolt build --email-when (ENGINE-015)
    bool noEmail = false;  // jolt build --no-email (ENGINE-015)
    bool audit = false, noAudit = false;  // jolt build --audit and --no-audit (SANDBOX-011)
    std::vector<ModeOption> modeGiven;  // jolt build's build mode options, in order (DIST-007)
    bool monitoring = false;            // jolt monitor runs the build (ENGINE-017)
    const std::string defaultUsage = "make <value> the default of the task's parameter, for every instance that doesn't bind it (repeatable)";
    auto runBuild = [&](std::span<const string> a, bool salt_given, bool jobs_given = false, bool jobserver_given = false) {
        bo.requests = strings(a);
        bo.defaults = defaultOptions(args, defaultValues);
        bo.salt = std::string(salt);
        bo.verbosity = static_cast<int>(verbosity);
        bo.terminal = terminal_columns > 0;
        bo.columns = terminal_columns;
        bo.width = terminal_width;
        if (terminal_rows > 0) bo.rows = terminal_rows;
        bo.height = terminal_height;
        bo.red_stderr = err_terminal && os::Getenv("NO_COLOR").empty();  // ENGINE-006 rule 28
        bo.grey_stdout = bo.terminal && os::Getenv("NO_COLOR").empty();
        bo.exits_after = exits_after;
        bo.priority = static_cast<int>(priority);
        if (salt_given && bo.salt.empty()) {
            // An error before the build starts (ENGINE-008, ENGINE-003).
            gopp::fmt::Println(err, "--salt needs a salt that isn't empty");
            code = 2;
            return;
        }
        // Whether the build audits (SANDBOX-011 rule 1): as the command
        // line says, and as the workspace says if it says nothing.
        bo.audit.reset();
        if (audit && noAudit) {
            gopp::fmt::Println(err, "--audit and --no-audit can't be given together: a build checks its jobs for sandbox violations or it doesn't");
            code = 2;
            return;
        }
        if (audit) bo.audit = true;
        else if (noAudit) bo.audit = false;
        // The build mode; two different ones are a usage error before the
        // build starts (DIST-007, ENGINE-003).
        auto mode = selectedMode(modeGiven);
        if (auto* e = std::get_if<std::string>(&mode)) {
            gopp::fmt::Println(err, "{}", *e);
            code = 2;
            return;
        }
        if (const auto& m = std::get<0>(mode)) {
            bo.mode = m->first;
            bo.mode_option = m->second;
        }
        if (jobs_given) {
            // At least 1; an error before the build starts (ENGINE-005,
            // ENGINE-003). A non-number is cobra's usage error.
            if (jobs < 1) {
                gopp::fmt::Println(err, "-j, --jobs needs a number of CPUs of at least 1, not {}", jobs);
                code = 2;
                return;
            }
            bo.jobs = static_cast<int>(std::min<isize>(jobs, 1 << 20));
        }
        if (jobserver_given) {
            // A FIFO or a character device (a named semaphore on
            // Windows); a usage error naming the option and the path
            // otherwise (ENGINE-005 rules 12, 23, ENGINE-003).
            std::string p(jobserver);
            if (auto why = engine::NotAJobserver(p)) {
                gopp::fmt::Println(err, "--jobserver: {}", *why);
                code = 2;
                return;
            }
            bo.jobserver = p;
        }
        code = monitoring ? Monitor(bo, cwd, out, err) : Build(bo, cwd, out, err);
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
                "<task>[:<param>=<value>[,<param>=<value>...]][@<config>][:<output>]. A value that holds ',', ':' or "
                "'@' is quoted inside the request: jolt build \"unittests:filter='A*:B*'\". An <output> with '*' or '?' is a "
                "pattern that names every job with an output that matches ('*' and '?' within a directory, a part '**' any "
                "number of directories): quote the request where the shell would expand it (zsh by default, bash with "
                "failglob): jolt build \"jolt.lib:src/dsl/*\".",
        .Args = cmd::ArbitraryArgs,
        .RunE = [&](cmd::Command& c, std::span<const string> a) -> error {
            // The email report's options (ENGINE-015 rule 4): --email-when's
            // value always, failure or never, and not with --no-email;
            // usage errors before the build starts.
            bo.no_email = noEmail;
            bo.email_when.reset();
            if (c.Flags()->Changed("email-when")) {
                if (noEmail) {
                    gopp::fmt::Println(err, "--email-when and --no-email can't be given together: --no-email sends no report");
                    code = 2;
                    return nullptr;
                }
                bo.email_when = dsl::ParseEmailWhen(emailWhen.view());
                if (!bo.email_when) {
                    gopp::fmt::Println(err, "--email-when \"{}\" isn't when a report is sent: it is always, failure or never", emailWhen.view());
                    code = 2;
                    return nullptr;
                }
            }
            runBuild(a, c.Flags()->Changed("salt"), c.Flags()->Changed("jobs"), c.Flags()->Changed("jobserver"));
            return nullptr;
        },
    });
    // jolt build's options, which jolt monitor takes too (ENGINE-017 rule 1).
    auto buildFlags = [&](cmd::Command* c) {
        c->Flags()->StringVar(&emailWhen, "email-when", "", "when this build sends its email report: always, failure or never, instead of the configured when");
        c->Flags()->BoolVar(&noEmail, "no-email", false, "send no email report of this build");
        c->Flags()->BoolVarP(&bo.keep_going, "keep-going", "k", false, "keep building what doesn't depend on a failed job");
        c->Flags()->BoolVarP(&bo.force, "force", "f", false, "run the jobs of the requested tasks again, whatever the cache holds");
        c->Flags()->BoolVarP(&bo.mute, "mute", "m", false, "show no output of jobs that succeed");
        c->Flags()->StringVarP(&salt, "salt", "s", "", "include this text in every job's fingerprint");
        c->Flags()->BoolVar(&audit, "audit", false,
                            "check every job for sandbox violations: fail those that reach for what they didn't declare, and name it");
        c->Flags()->BoolVar(&noAudit, "no-audit", false, "don't check jobs for sandbox violations, whatever the workspace's audit says");
        c->Flags()->BoolVar(&bo.probe_toolchains, "probe-toolchains", false,
                            "discover every toolchain the build uses again, rather than use what the local cache keeps of it");
        c->Flags()->BoolVar(&bo.evaluate, "evaluate", false,
                            "evaluate every task again, rather than use what the local cache keeps of its evaluation");
        // The build modes (DIST-007): a long option each, and -l and -r, which
        // given twice (-ll, -rr) select local-only and remote-only. The short
        // ones are flags of their own, hidden, so that each option is named as
        // given.
        auto modeFlag = [&](std::string_view name, std::string_view shorthand, ModeOption o, std::string_view usage) {
            pflag::Flag* f = c->Flags()->VarPF(make_ptr<ModeFlag>(&modeGiven, std::move(o)), name, shorthand, usage);
            f->NoOptDefVal = "true";
            if (!shorthand.empty()) f->Hidden = true;
        };
        using engine::BuildMode;
        modeFlag("local", "", {0, BuildMode::local, "--local"},
                 "-l: run the jobs on this machine, with the shared cache if one is configured (the default)");
        modeFlag("local-only", "", {0, BuildMode::local_only, "--local-only"},
                 "-ll: run the jobs on this machine, with the local cache only: never connect to the shared cache");
        modeFlag("remote", "", {0, BuildMode::remote, "--remote"},
                 "-r: run the jobs on the cluster of the scheduler; this machine also runs those that would wait");
        modeFlag("remote-only", "", {0, BuildMode::remote_only, "--remote-only"},
                 "-rr: run the jobs on the cluster of the scheduler, none of the cluster's jobs on this machine");
        modeFlag("mode-l", "l", {'l', BuildMode::local, "-l"}, "-l, -ll");
        modeFlag("mode-r", "r", {'r', BuildMode::remote, "-r"}, "-r, -rr");
        c->Flags()->IntVar(&priority, "priority", 0, "the priority of a --remote build, from -10 to 10");
        c->Flags()->IntVarP(&jobs, "jobs", "j", 0, "use at most this many CPUs for the jobs that run on this machine");
        c->Flags()->StringVar(&jobserver, "jobserver", "", "take job slots from this jobserver, a FIFO or character device (on Windows, a semaphore's name), as make does");
        c->Flags()->StringArrayVarP(&defaultValues, "default", "d", {}, defaultUsage);
    };
    buildFlags(build.get());
    root->AddCommand(build);

    // jolt monitor (ENGINE-017): jolt build's requests and options, built
    // again each time one of their inputs changes. --email-when and
    // --no-email are usage errors (rule 1): it sends no email report.
    auto monitor = cmd::New({
        .Use = "monitor [<request>...]",
        .Short = "Build tasks, and build them again each time one of their inputs changes",
        .Long = "Builds the requested tasks, or the task named default, as jolt build does, then watches the files and "
                "directories of the workspace that the build read, and builds the same requests again each time one "
                "of them changes, until Ctrl-C. A change while a build runs cancels it. Requests and options are those "
                "of jolt build.",
        .Args = cmd::ArbitraryArgs,
        .RunE = [&](cmd::Command& c, std::span<const string> a) -> error {
            for (std::string_view option : {"email-when", "no-email"}) {
                if (c.Flags()->Changed(option)) {
                    gopp::fmt::Println(err, "--{}: jolt monitor sends no email report", option);
                    code = 2;
                    return nullptr;
                }
            }
            monitoring = true;
            runBuild(a, c.Flags()->Changed("salt"), c.Flags()->Changed("jobs"), c.Flags()->Changed("jobserver"));
            return nullptr;
        },
    });
    buildFlags(monitor.get());
    for (std::string_view option : {"email-when", "no-email"}) monitor->Flags()->Lookup(option)->Hidden = true;
    root->AddCommand(monitor);

    // jolt generate <generator> (CLI-002): the builtin generators, its
    // subcommands, which cobra lists in alphabetical order. Without one, the
    // help that lists them (rule 3); an unknown one is a usage error naming
    // it, with cobra's suggestion, that lists them (rule 4). It is runnable,
    // so that its arguments are checked rather than its help printed.
    auto generate = cmd::New({
        .Use = "generate <generator>",
        .Short = "Write files for other tools: jolt generate compdb app",
        .Long = "Runs a generator, built into Jolt, that writes a file for another tool or for the workspace: a compilation "
                "database or a lock file. jolt generate <generator> --help shows a generator's arguments and options.",
        .Args = [](cmd::Command& c, std::span<const string> a) -> error {
            if (a.empty()) return nullptr;
            std::string text = std::format("unknown generator \"{}\" for \"{}\"", a[0].view(), c.CommandPath().view());
            auto suggestions = c.SuggestionsFor(a[0].view());
            if (!suggestions.empty()) {
                text += "\n\nDid you mean this?\n";
                for (const auto& s : suggestions) text += "\t" + s.str() + "\n";
            }
            text += "\nThe generators:";
            for (const auto& g : c.Commands()) {
                if (g->IsAvailableCommand()) text += std::format("\n  {}  {}", g->Name().view(), g->Short.view());
            }
            return errors::New(text);
        },
        .RunE = [](cmd::Command& c, std::span<const string>) -> error { return c.Help(); },
    });
    generate->SuggestionsMinimumDistance = 2;
    // ENGINE-020 rule 7, for every generator.
    generate->PersistentFlags()->BoolVar(&bo.evaluate, "evaluate", false, "evaluate every task again, rather than use what the local cache keeps of its evaluation");
    // The error lists the generators: no usage after it.
    generate->SilenceUsage = true;
    // After jolt generate, Tab offers the generators, never file names (rule 7).
    generate->ValidArgsFunction = cmd::NoFileCompletions;
    root->AddCommand(generate);

    // jolt generate compdb (IDE-002, CLI-002): jolt build's requests and its
    // -d, -j, --salt, -v and -m, and -o; any other build option is unknown
    // (rule 1).
    string compdbOutput;
    auto compdb = cmd::New({
        .Use = "compdb [<request>...]",
        .Short = "Write a compilation database, compile_commands.json, for clangd and other tools",
        .Long = "Writes compile_commands.json at the workspace root, or the file -o names, with an entry for each C and C++ "
                "compile of the requested tasks, or the task named default, and of the tasks they require, for clangd and "
                "other tools. Runs the jobs that make what those compiles read available, but not the compiles, and places "
                "the files the entries name outside the workspace in .jolt/compdb. A request is "
                "<task>[:<param>=<value>[,<param>=<value>...]][@<config>].",
        .Args = cmd::ArbitraryArgs,
        .RunE = [&](cmd::Command& c, std::span<const string> a) -> error {
            bo.compdb = std::string(compdbOutput);
            runBuild(a, c.Flags()->Changed("salt"), c.Flags()->Changed("jobs"));
            return nullptr;
        },
    });
    compdb->Flags()->BoolVarP(&bo.mute, "mute", "m", false, "show no output of jobs that succeed");
    compdb->Flags()->StringVarP(&salt, "salt", "s", "", "include this text in every job's fingerprint");
    compdb->Flags()->IntVarP(&jobs, "jobs", "j", 0, "use at most this many CPUs for the jobs that run on this machine");
    compdb->Flags()->StringArrayVarP(&defaultValues, "default", "d", {}, defaultUsage);
    compdb->Flags()->StringVarP(&compdbOutput, "output", "o", "", "write the database to this file instead of compile_commands.json at the workspace root");
    generate->AddCommand(compdb);

    CleanOptions co;
    auto clean = cmd::New({
        .Use = "clean [<request>...]",
        .Short = "Remove build results, of the requested tasks or all of them",
        .Long = "Removes the local cache's artifacts of the requested task instances' jobs and their directories in "
                ".jolt/out; without a request, .jolt/out, .jolt/log, .jolt/compdb and the whole local cache, which every workspace "
                "shares, after asking.",
        .Args = cmd::ArbitraryArgs,
        .RunE = [&](cmd::Command&, std::span<const string> a) -> error {
            co.requests = strings(a);
            co.defaults = defaultOptions(args, defaultValues);
            co.terminal = term::IsTerminal(static_cast<int>(os::Stdin.Fd()));
            co.confirm = [&] {
                gopp::fmt::Print(out, "Remove it all? [y/N] ");
                std::string line;
                std::getline(in, line);
                return line == "y" || line == "Y" || line == "yes";
            };
            code = Clean(co, cwd, out, err);
            return nullptr;
        },
    });
    clean->Flags()->BoolVarP(&co.yes, "yes", "y", false, "remove everything without asking");
    clean->Flags()->StringArrayVarP(&defaultValues, "default", "d", {}, defaultUsage);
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
        .Long = "Shows how to build a task: its parameters, allowed values, dependencies, rules with their params' values "
                "and where they came from, per-file values and artifacts. -v also "
                "shows its jobs by kind and name; -vv also their inputs, outputs, commands, fingerprints and what each "
                "fingerprint is computed from. A request is <task>[:<param>=<value>[,<param>=<value>...]][@<config>]; rule.<name>, "
                "preset.<name>, host.<name> or syslib.<name> shows that definition instead. Nothing is built.",
        .Args = cmd::ExactArgs(1),
        .RunE = [&](cmd::Command& c, std::span<const string> a) -> error {
            io.request = std::string(a[0]);
            io.defaults = defaultOptions(args, defaultValues);
            io.salt = std::string(inspectSalt);
            io.verbosity = static_cast<int>(verbosity);
            io.exits_after = exits_after;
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
    inspect->Flags()->StringArrayVarP(&defaultValues, "default", "d", {}, defaultUsage);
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

    // jolt generate nuget.lock [<toolchain>...] (DOTNET-002, CLI-002)
    auto nugetLock = cmd::New({
        .Use = "nuget.lock [<toolchain>...]",
        .Short = "Resolve dotnet toolchains' NuGet packages and write their lock files",
        .Long = "Resolves the packages of the named dotnet toolchains of the workspace root's rules, or of every dotnet toolchain that sets "
                "packages, from the toolchain's NuGet source (client.conf's nuget { source }, else the definition's), as NuGet chooses "
                "versions, and writes each toolchain's lock file. Prints the packages added, removed or changed, then the lock file and its "
                "number of packages. Runs no program and no code of the packages.",
        .Args = cmd::ArbitraryArgs,
        .RunE = [&](cmd::Command&, std::span<const string> a) -> error {
            engine::SessionOptions opts;
            opts.cwd = cwd;
            opts.verbosity = static_cast<int>(verbosity);
            opts.client_config = engine::DefaultClientConfig();  // DSL-026, DOTNET-001 rule 9
            opts.kept = true;  // ENGINE-020 rule 7
            opts.evaluate = bo.evaluate;
            auto r = engine::NugetLock(opts, strings(a), [&](const std::string& line) { gopp::fmt::Println(out, "{}", line); });
            for (const auto& e : r.errors) gopp::fmt::Println(err, "{}", e);
            code = r.exit_code;
            return nullptr;
        },
    });
    generate->AddCommand(nugetLock);

    // jolt generate helm.lock [<dir>...] (K8S-005, CLI-002)
    auto helmLock = cmd::New({
        .Use = "helm.lock [<dir>...]",
        .Short = "Pin Helm charts' dependencies and write their lock files",
        .Long = "Resolves the dependencies that the Chart.yaml of each named chart directory lists, or of every workspace chart that a task "
                "of the workspace root's recipes renders with rule.helm.template, to the highest version their constraint allows, from "
                "their OCI registry or chart repository, and writes jolt.helm.lock next to Chart.yaml with each chart's version and "
                "digest. A file:// dependency is locked too. Prints the dependencies added, removed or changed, then the lock file. Runs "
                "no program and no code of the charts.",
        .Args = cmd::ArbitraryArgs,
        .RunE = [&](cmd::Command&, std::span<const string> a) -> error {
            engine::SessionOptions opts;
            opts.cwd = cwd;
            opts.verbosity = static_cast<int>(verbosity);
            opts.client_config = engine::DefaultClientConfig();  // DSL-026, DOWNLOAD-003
            opts.kept = true;  // ENGINE-020 rule 7
            opts.evaluate = bo.evaluate;
            auto r = engine::HelmLock(opts, strings(a), [&](const std::string& line) { gopp::fmt::Println(out, "{}", line); });
            for (const auto& e : r.errors) gopp::fmt::Println(err, "{}", e);
            code = r.exit_code;
            return nullptr;
        },
    });
    generate->AddCommand(helmLock);

    // jolt generate maven.lock [<toolchain>...] (JAVA-002, CLI-002)
    auto mavenLock = cmd::New({
        .Use = "maven.lock [<toolchain>...]",
        .Short = "Resolve java toolchains' Maven artifacts and write their lock files",
        .Long = "Resolves the Maven artifacts of the named java toolchains of the workspace's rules, or of every java toolchain that sets "
                "artifacts, the highest requested version of each winning, and writes the lock file of each with the sha256 of every jar.",
        .Args = cmd::ArbitraryArgs,
        .RunE = [&](cmd::Command&, std::span<const string> a) -> error {
            engine::MavenLockOptions mo;
            mo.cwd = cwd;
            mo.toolchains = strings(a);
            mo.client_config = engine::DefaultClientConfig();
            mo.print = [&](const std::string& line) { gopp::fmt::Print(out, "{}", line); };
            auto r = engine::MavenLock(mo);
            for (const auto& e : r.errors) gopp::fmt::Println(err, "{}", e);
            code = r.exit_code;
            return nullptr;
        },
    });
    generate->AddCommand(mavenLock);

    // jolt cache serve and jolt cache check (CACHE-003)
    auto cacheCmd = cmd::New({
        .Use = "cache",
        .Short = "Run and check the shared cache server",
        .Long = "Commands of the shared cache server (CACHE-002, CACHE-003).",
        .Args = cmd::NoArgs,
    });
    CacheServeOptions cso;
    string csConfig, csListen, csStorage, csCert, csKey, csTokens, csLimit, csMinFree;
    auto serve = cmd::New({
        .Use = "serve",
        .Short = "Serve the shared cache over gRPC with TLS 1.3",
        .Long = "Starts the shared cache server from its configuration file, /etc/jolt/cache.conf or the file named with "
                "--config. Command-line options override the file's settings of the same name. It logs to standard error "
                "and stops on SIGTERM or SIGINT, letting calls in progress finish for up to 30 s.",
        .Args = cmd::NoArgs,
        .RunE = [&](cmd::Command& c, std::span<const string>) -> error {
            auto opt = [&](const char* name, const string& v) -> std::optional<std::string> {
                if (!c.Flags()->Changed(name)) return std::nullopt;
                return std::string(v);
            };
            if (auto v = opt("config", csConfig)) cso.config = *v;
            cso.listen = opt("listen", csListen);
            cso.storage = opt("storage", csStorage);
            cso.certificate = opt("certificate", csCert);
            cso.key = opt("key", csKey);
            cso.token_store = opt("token-store", csTokens);
            cso.size_limit = opt("size-limit", csLimit);
            cso.min_free = opt("min-free", csMinFree);
            code = CacheServe(cso, err);
            return nullptr;
        },
    });
    serve->Flags()->StringVar(&csConfig, "config", "", "the configuration file (default /etc/jolt/cache.conf)");
    serve->Flags()->StringVar(&csListen, "listen", "", "the address to listen on (default :9090)");
    serve->Flags()->StringVar(&csStorage, "storage", "", "the storage directory (default /var/lib/jolt/cache)");
    serve->Flags()->StringVar(&csCert, "certificate", "", "the PEM file of the certificate chain");
    serve->Flags()->StringVar(&csKey, "key", "", "the PEM file of the private key");
    serve->Flags()->StringVar(&csTokens, "token-store", "", "the token store file (default token-store in the storage directory)");
    serve->Flags()->StringVar(&csLimit, "size-limit", "", "the size limit, as 500 GiB (default 80% of the storage's file system)");
    serve->Flags()->StringVar(&csMinFree, "min-free", "", "the free space to keep on the storage's file system, as 50 GiB (default 10% of it)");
    cacheCmd->AddCommand(serve);
    string ccConfig;
    auto cacheCheck = cmd::New({
        .Use = "check",
        .Short = "Check that the shared cache server is ready, for a health check",
        .Long = "Connects to the address that the configuration file (/etc/jolt/cache.conf or --config) names and "
                "completes a TLS 1.3 handshake that succeeds only if the server presents the leaf certificate of the "
                "configuration's certificate file. Sends no token and no request. Exits with code 0 if the server is "
                "ready and 1 otherwise.",
        .Args = cmd::NoArgs,
        .RunE = [&](cmd::Command& c, std::span<const string>) -> error {
            std::optional<std::string> config;
            if (c.Flags()->Changed("config")) config = std::string(ccConfig);
            code = CacheCheck(config, err);
            return nullptr;
        },
    });
    cacheCheck->Flags()->StringVar(&ccConfig, "config", "", "the configuration file (default /etc/jolt/cache.conf)");
    cacheCmd->AddCommand(cacheCheck);
    root->AddCommand(cacheCmd);

    // jolt scheduler and jolt scheduler check (DIST-004)
    SchedulerOptions so;
    string scConfig, scListen, scCert, scKey, scTokens, scRetention, scWorkerTimeout, scNoWorkerWait, scMaxReturns, scHeartbeat;
    auto schedulerCmd = cmd::New({
        .Use = "scheduler",
        .Short = "Run the scheduler server",
        .Long = "Starts the scheduler from its configuration file, /etc/jolt/scheduler.conf or the file named with "
                "--config. Command-line options override the file's settings of the same name. It logs to standard "
                "error, -v also logs each change of a job's state, and it stops at once on SIGTERM or SIGINT. Linux only.",
        .Args = cmd::NoArgs,
        .RunE = [&](cmd::Command& c, std::span<const string>) -> error {
            auto opt = [&](const char* name, const string& v) -> std::optional<std::string> {
                if (!c.Flags()->Changed(name)) return std::nullopt;
                return std::string(v);
            };
            if (auto v = opt("config", scConfig)) so.config = *v;
            so.listen = opt("listen", scListen);
            so.certificate = opt("certificate", scCert);
            so.key = opt("key", scKey);
            so.token_store = opt("token-store", scTokens);
            so.retention = opt("retention", scRetention);
            so.worker_timeout = opt("worker-timeout", scWorkerTimeout);
            so.no_worker_wait = opt("no-worker-wait", scNoWorkerWait);
            so.max_returns = opt("max-returns", scMaxReturns);
            so.heartbeat = opt("heartbeat", scHeartbeat);
            so.verbose = verbosity > 0;
            code = Scheduler(so, err);
            return nullptr;
        },
    });
    schedulerCmd->Flags()->StringVar(&scConfig, "config", "", "the configuration file (default /etc/jolt/scheduler.conf)");
    schedulerCmd->Flags()->StringVar(&scListen, "listen", "", "the address to listen on (default :9091)");
    schedulerCmd->Flags()->StringVar(&scCert, "certificate", "", "the PEM file of the certificate chain");
    schedulerCmd->Flags()->StringVar(&scKey, "key", "", "the PEM file of the private key");
    schedulerCmd->Flags()->StringVar(&scTokens, "token-store", "", "the token store file (default /var/lib/jolt/scheduler/token-store)");
    schedulerCmd->Flags()->StringVar(&scRetention, "retention", "", "how long a build whose client disconnected is kept (default 180 s)");
    schedulerCmd->Flags()->StringVar(&scWorkerTimeout, "worker-timeout", "", "how long a worker may send nothing before it is lost (default 60 s)");
    schedulerCmd->Flags()->StringVar(&scNoWorkerWait, "no-worker-wait", "", "how long a job no registered worker can run stays ready (default 60 s)");
    schedulerCmd->Flags()->StringVar(&scMaxReturns, "max-returns", "", "how many times a job may return to ready (default 3)");
    schedulerCmd->Flags()->StringVar(&scHeartbeat, "heartbeat", "", "the heartbeat interval sent to workers (default 10 s)");
    string schConfig;
    auto schedulerCheck = cmd::New({
        .Use = "check",
        .Short = "Check that the scheduler answers, for a liveness probe",
        .Long = "Connects to the listen address that the configuration file (/etc/jolt/scheduler.conf or --config) "
                "names and completes a TLS 1.3 handshake that succeeds only if the scheduler presents the leaf "
                "certificate of the configuration's certificate file. Sends no token and no request. Exits with code 0 "
                "if it completes and 1 otherwise.",
        .Args = cmd::NoArgs,
        .RunE = [&](cmd::Command& c, std::span<const string>) -> error {
            std::optional<std::string> config;
            if (c.Flags()->Changed("config")) config = std::string(schConfig);
            code = SchedulerCheck(config, err);
            return nullptr;
        },
    });
    schedulerCheck->Flags()->StringVar(&schConfig, "config", "", "the configuration file (default /etc/jolt/scheduler.conf)");
    schedulerCmd->AddCommand(schedulerCheck);
    root->AddCommand(schedulerCmd);

    // jolt worker (DIST-002)
    WorkerCliOptions wo;
    string wkConfig, wkScheduler, wkCache, wkCa, wkTokenFile, wkCacheDir, wkCacheSize, wkCpus, wkMemory, wkId, wkNixStoreSize;
    auto workerCmd = cmd::New({
        .Use = "worker",
        .Short = "Run a worker of the build cluster",
        .Long = "Starts a worker from its configuration file: the file named with --config, or else your own "
                "~/.config/jolt/worker/worker.conf if it exists, and /etc/jolt/worker.conf otherwise "
                "(%ProgramData%\\jolt\\worker.conf on Windows). "
                "Command-line options override the file's settings of the same name. It registers with the scheduler, "
                "runs the jobs it is assigned in the sandbox and publishes their artifacts to the shared cache. The "
                "first SIGTERM or SIGINT (Ctrl-C or Ctrl-Break on Windows) lets its running jobs finish, then it deregisters and exits with 0; a second "
                "stops them at once and it exits with 1.",
        .Args = cmd::NoArgs,
        .RunE = [&](cmd::Command& c, std::span<const string>) -> error {
            auto opt = [&](const char* name, const string& v) -> std::optional<std::string> {
                if (!c.Flags()->Changed(name)) return std::nullopt;
                return std::string(v);
            };
            if (auto v = opt("config", wkConfig)) wo.config = *v;
            wo.scheduler = opt("scheduler", wkScheduler);
            wo.cache = opt("cache", wkCache);
            wo.ca = opt("ca", wkCa);
            wo.token_file = opt("token-file", wkTokenFile);
            wo.cache_dir = opt("cache-dir", wkCacheDir);
            wo.cache_size = opt("cache-size", wkCacheSize);
            wo.cpus = opt("cpus", wkCpus);
            wo.memory_threshold = opt("memory-threshold", wkMemory);
            wo.id = opt("id", wkId);
            wo.nix_store_size = opt("nix-store-size", wkNixStoreSize);
            code = Worker(wo, err);
            return nullptr;
        },
    });
    workerCmd->Flags()->StringVar(&wkConfig, "config", "", "the configuration file (default ~/.config/jolt/worker/worker.conf if it exists, otherwise /etc/jolt/worker.conf; %ProgramData%\\jolt\\worker.conf on Windows)");
    workerCmd->Flags()->StringVar(&wkScheduler, "scheduler", "", "the scheduler's url, https://<host>[:<port>]");
    workerCmd->Flags()->StringVar(&wkCache, "cache", "", "the shared cache's url, https://<host>[:<port>]");
    workerCmd->Flags()->StringVar(&wkCa, "ca", "", "a PEM file of certificates trusted besides the OS's");
    workerCmd->Flags()->StringVar(&wkTokenFile, "token-file", "", "the file that holds the worker token, unless JOLT_TOKEN is set");
    workerCmd->Flags()->StringVar(&wkCacheDir, "cache-dir", "", "the local cache's directory");
    workerCmd->Flags()->StringVar(&wkCacheSize, "cache-size", "", "the local cache's size limit, as 50 GiB");
    workerCmd->Flags()->StringVar(&wkCpus, "cpus", "", "the CPU limit (default the logical CPUs)");
    workerCmd->Flags()->StringVar(&wkMemory, "memory-threshold", "", "the memory threshold, as 4 GiB (default 10% of total RAM)");
    workerCmd->Flags()->StringVar(&wkId, "id", "", "the worker id (default the host name)");
    workerCmd->Flags()->StringVar(&wkNixStoreSize, "nix-store-size", "", "the Nix store size limit, as 50 GiB");
    root->AddCommand(workerCmd);

    // jolt token (SEC-001)
    TokenOptions to;
    string tokenConfig, tokenRole, tokenFile;
    bool tokenIfAbsent = false;
    auto tokenCmd = cmd::New({
        .Use = "token",
        .Short = "Manage a server's tokens on its host",
        .Long = "Creates, imports, lists and revokes the tokens of the token store that a server configuration file names: "
                "--config, or /etc/jolt/scheduler.conf if it exists, and /etc/jolt/cache.conf otherwise.",
        .Args = cmd::NoArgs,
    });
    tokenCmd->PersistentFlags()->StringVar(&tokenConfig, "config", "", "the server configuration file that names the token store");
    auto tokenSetup = [&](cmd::Command& c) {
        if (c.Flags()->Changed("config")) to.config = std::string(tokenConfig);
        to.role = std::string(tokenRole);
    };
    auto tokenCreate = cmd::New({
        .Use = "create --role <role>",
        .Short = "Create a token and print it, once",
        .Args = cmd::NoArgs,
        .RunE = [&](cmd::Command& c, std::span<const string>) -> error {
            tokenSetup(c);
            code = TokenCreate(to, out, err);
            return nullptr;
        },
    });
    tokenCreate->Flags()->StringVar(&tokenRole, "role", "", "developer, ci or worker");
    auto tokenImport = cmd::New({
        .Use = "import --role <role>",
        .Short = "Add an existing token, read from standard input or --file",
        .Args = cmd::NoArgs,
        .RunE = [&](cmd::Command& c, std::span<const string>) -> error {
            tokenSetup(c);
            to.in = &in;
            to.in_is_terminal = term::IsTerminal(static_cast<int>(os::Stdin.Fd()));
            if (c.Flags()->Changed("file")) to.file = std::string(tokenFile);
            to.if_absent = tokenIfAbsent;
            code = TokenImport(to, out, err);
            return nullptr;
        },
    });
    tokenImport->Flags()->StringVar(&tokenRole, "role", "", "developer, ci or worker");
    tokenImport->Flags()->StringVar(&tokenFile, "file", "", "read the token from this file instead of standard input");
    tokenImport->Flags()->BoolVar(&tokenIfAbsent, "if-absent", false,
                                  "succeed for a token the store already holds with the role, changing nothing (a revoked one stays revoked)");
    auto tokenList = cmd::New({
        .Use = "list",
        .Short = "List each token's id, role, creation time and last use",
        .Args = cmd::NoArgs,
        .RunE = [&](cmd::Command& c, std::span<const string>) -> error {
            tokenSetup(c);
            code = TokenList(to, out, err);
            return nullptr;
        },
    });
    auto tokenRevoke = cmd::New({
        .Use = "revoke <id>",
        .Short = "Revoke a token by its id",
        .Args = cmd::ExactArgs(1),
        .RunE = [&](cmd::Command& c, std::span<const string> a) -> error {
            tokenSetup(c);
            to.id = std::string(a[0]);
            code = TokenRevoke(to, out, err);
            return nullptr;
        },
    });
    tokenCmd->AddCommand(tokenCreate);
    tokenCmd->AddCommand(tokenImport);
    tokenCmd->AddCommand(tokenList);
    tokenCmd->AddCommand(tokenRevoke);
    root->AddCommand(tokenCmd);

    // jolt login (SEC-001)
    auto login = cmd::New({
        .Use = "login",
        .Short = "Store the token for the shared cache and the scheduler",
        .Long = "Reads a token from standard input, without echoing it, and writes it to the token file, "
                "~/.config/jolt/token ($XDG_CONFIG_HOME/jolt/token if set, %APPDATA%\\jolt\\token on Windows), readable "
                "and writable only by you. JOLT_TOKEN, if set, is used instead of the file. A token is never accepted "
                "as a command-line argument.",
        .Args = cmd::NoArgs,
        .RunE = [&](cmd::Command&, std::span<const string>) -> error {
            LoginOptions lo;
            lo.in = &in;
            lo.in_is_terminal = term::IsTerminal(static_cast<int>(os::Stdin.Fd()));
            lo.file = sec::TokenFilePath();
            code = Login(lo, out, err);
            return nullptr;
        },
    });
    root->AddCommand(login);

    // jolt cluster (DIST-008)
    auto clusterCmd = cmd::New({
        .Use = "cluster",
        .Short = "Set up a build cluster and add machines to it",
        .Long = "jolt cluster init sets up the scheduler and the shared cache on this machine and prints a join string per role; "
                "jolt cluster join adds a developer machine, CI runner or worker with one, read from standard input (DIST-008).",
        .Args = cmd::NoArgs,
    });
    ClusterOptions clo;
    string clDir, clAdvertise;
    isize clSchedulerPort = dist::DefaultClusterSchedulerPort, clCachePort = dist::DefaultClusterCachePort;
    auto clusterDir = [&](cmd::Command& c) {
        clo.dir = c.Flags()->Changed("dir") ? std::string(clDir) : dist::DefaultClusterDir();
    };
    const char* dirUsage = "the cluster directory (default /var/lib/jolt/cluster for root and for a user who can write it, otherwise "
                           "~/.local/state/jolt/cluster)";
    auto clusterInit = cmd::New({
        .Use = "init",
        .Short = "Set up a cluster on this machine, print its join strings and serve it",
        .Long = "Creates the cluster directory, --dir or else /var/lib/jolt/cluster for root and for a user who can write it, and "
                "~/.local/state/jolt/cluster for any other user, readable only by you, with a certificate authority, a "
                "server certificate for the advertise address and this machine's host name, scheduler.conf, cache.conf, their token "
                "stores and a join secret per role; prints a join string per role, developer, ci, worker and inspect, and serves the "
                "cluster as jolt cluster serve does. On a directory that holds a cluster, --advertise-addr with a new address issues a "
                "new server certificate, and --scheduler-port or --cache-port with a new port changes that port; everything else is "
                "kept. Linux only.",
        .Args = cmd::NoArgs,
        .RunE = [&](cmd::Command& c, std::span<const string>) -> error {
            clusterDir(c);
            if (c.Flags()->Changed("advertise-addr")) clo.advertise_addr = std::string(clAdvertise);
            if (c.Flags()->Changed("scheduler-port")) clo.scheduler_port = static_cast<int>(clSchedulerPort);
            if (c.Flags()->Changed("cache-port")) clo.cache_port = static_cast<int>(clCachePort);
            code = ClusterInit(clo, out, err);
            return nullptr;
        },
    });
    clusterInit->Flags()->StringVar(&clDir, "dir", "", dirUsage);
    clusterInit->Flags()->StringVar(&clAdvertise, "advertise-addr", "",
                                    "the host name or IP address the cluster is reached at (default this machine's one IP address that is neither loopback nor "
                                    "link-local)");
    clusterInit->Flags()->IntVar(&clSchedulerPort, "scheduler-port", dist::DefaultClusterSchedulerPort,
                                 "the scheduler's port (an existing cluster's if not given)");
    clusterInit->Flags()->IntVar(&clCachePort, "cache-port", dist::DefaultClusterCachePort, "the shared cache's port (an existing cluster's if not given)");
    auto clusterServe = cmd::New({
        .Use = "serve",
        .Short = "Serve the cluster's scheduler and shared cache",
        .Long = "Runs the scheduler and the shared cache of the cluster directory, --dir or the one jolt cluster init uses without it, in one process in "
                "the foreground, logging both on standard error. The first SIGTERM or SIGINT stops them, letting the shared cache's "
                "calls in progress finish for up to 30 s; a second stops at once. Linux only.",
        .Args = cmd::NoArgs,
        .RunE = [&](cmd::Command& c, std::span<const string>) -> error {
            clusterDir(c);
            code = ClusterServe(clo, err);
            return nullptr;
        },
    });
    clusterServe->Flags()->StringVar(&clDir, "dir", "", dirUsage);
    ClusterJoinOptions cjo;
    string cjName, cjConfig;
    bool cjForce = false;
    auto clusterJoin = cmd::New({
        .Use = "join",
        .Short = "Add this machine to a cluster with a join string read from standard input",
        .Long = "Reads a join string from standard input, without echoing it, verifies the cluster's server against the CA the join "
                "string names, and enrolls this machine. With a developer, ci or inspect join string it writes the token file, ca.pem and "
                "client.conf in your configuration directory; with a worker join string it writes worker.conf (--config, or else "
                "/etc/jolt/worker.conf for root and for a user who can write it, and ~/.config/jolt/worker/worker.conf for any other user), ca.pem and token beside it, and runs the worker. A join string is never taken as an argument.",
        .Args = cmd::ArbitraryArgs,
        .RunE = [&](cmd::Command& c, std::span<const string> a) -> error {
            cjo.args = strings(a);
            cjo.in = &in;
            cjo.in_is_terminal = term::IsTerminal(static_cast<int>(os::Stdin.Fd()));
            if (c.Flags()->Changed("name")) cjo.name = std::string(cjName);
            if (c.Flags()->Changed("config")) cjo.config = std::string(cjConfig);
            cjo.force = cjForce;
            code = ClusterJoin(cjo, out, err);
            return nullptr;
        },
    });
    clusterJoin->Flags()->StringVar(&cjName, "name", "", "the machine's name in the cluster (default its host name)");
    clusterJoin->Flags()->StringVar(&cjConfig, "config", "", "where a worker's worker.conf is written (default /etc/jolt/worker.conf for root and for a user who can write it, "
                                    "otherwise ~/.config/jolt/worker/worker.conf)");
    clusterJoin->Flags()->BoolVar(&cjForce, "force", false, "replace an earlier token file, client.conf or worker.conf");
    bool clRotate = false;
    auto clusterJoinString = cmd::New({
        .Use = "join-string <role>",
        .Short = "Print the join string of a role: developer, ci, worker or inspect",
        .Long = "Prints the join string of the role on the cluster's machine. With --rotate it first replaces the role's join secret: "
                "the old join string is refused from then on, and machines that joined with it keep their tokens.",
        .Args = cmd::ExactArgs(1),
        .RunE = [&](cmd::Command& c, std::span<const string> a) -> error {
            clusterDir(c);
            code = ClusterJoinString(clo, std::string(a[0]), clRotate, out, err);
            return nullptr;
        },
    });
    clusterJoinString->Flags()->StringVar(&clDir, "dir", "", dirUsage);
    clusterJoinString->Flags()->BoolVar(&clRotate, "rotate", false, "replace the role's join secret first");
    auto clusterTokens = cmd::New({
        .Use = "tokens",
        .Short = "List the tokens of the machines that joined",
        .Long = "Lists each enrolled token's id, role, machine name, creation time and last use, never the token. Tokens of jolt "
                "token are listed with jolt token list.",
        .Args = cmd::NoArgs,
        .RunE = [&](cmd::Command& c, std::span<const string>) -> error {
            clusterDir(c);
            code = ClusterTokens(clo, out, err);
            return nullptr;
        },
    });
    clusterTokens->Flags()->StringVar(&clDir, "dir", "", dirUsage);
    auto clusterRevoke = cmd::New({
        .Use = "revoke <id>",
        .Short = "Revoke a joined machine's token on the scheduler and the shared cache",
        .Args = cmd::ExactArgs(1),
        .RunE = [&](cmd::Command& c, std::span<const string> a) -> error {
            clusterDir(c);
            code = ClusterRevoke(clo, std::string(a[0]), out, err);
            return nullptr;
        },
    });
    clusterRevoke->Flags()->StringVar(&clDir, "dir", "", dirUsage);
    auto clusterLs = cmd::New({
        .Use = "ls",
        .Short = "List the cluster's servers, workers and clients",
        .Long = "On a machine joined with the inspect join string, asks the cluster's scheduler what is connected: the scheduler "
                "and the shared cache, each registered worker and each connected client. It reaches the scheduler of your client.conf, "
                "verified against its ca, with your token (JOLT_TOKEN or the token file); only an inspect token may list the cluster.",
        .Args = cmd::NoArgs,
        .RunE = [&](cmd::Command&, std::span<const string>) -> error {
            code = ClusterLs(ClusterLsOptions{}, out, err);
            return nullptr;
        },
    });
    clusterCmd->AddCommand(clusterInit, clusterServe, clusterJoin, clusterJoinString, clusterTokens, clusterRevoke, clusterLs);
    root->AddCommand(clusterCmd);

    // Shell completion of build requests (CLI-001): the arguments of jolt
    // build, clean, generate compdb and inspect, and the value of their -d. Every candidate
    // is offered with no file completion, whatever happens (rule 14).
    auto completion = [&](CompleteFor what) -> cmd::CompletionFunc {
        return [&, what](cmd::Command&, std::span<const string> a, std::string_view word) {
            using D = cmd::ShellCompDirective;
            std::vector<cmd::Completion> out;
            // jolt inspect takes one request (rule 2).
            if (what == CompleteFor::inspect && !a.empty()) return std::pair{out, D::ShellCompDirectiveNoFileComp};
            CompleteResult r = CompleteRequest(what, std::string(word), cwd, defaultOptions(args, defaultValues));
            D d = D::ShellCompDirectiveNoFileComp;
            if (r.no_space) d = d | D::ShellCompDirectiveNoSpace;
            if (r.keep_order) d = d | D::ShellCompDirectiveKeepOrder;
            for (auto& c : r.candidates) out.push_back(string(c));
            return std::pair{out, d};
        };
    };
    build->ValidArgsFunction = completion(CompleteFor::build);
    monitor->ValidArgsFunction = completion(CompleteFor::build);  // ENGINE-017 rule 11
    clean->ValidArgsFunction = completion(CompleteFor::clean);
    compdb->ValidArgsFunction = completion(CompleteFor::compdb);
    inspect->ValidArgsFunction = completion(CompleteFor::inspect);
    for (auto* c : {build.get(), monitor.get(), clean.get(), compdb.get(), inspect.get()}) c->RegisterFlagCompletionFunc("default", completion(CompleteFor::default_option));
    // --email-when's values (ENGINE-015 rule 4, CLI-001).
    build->RegisterFlagCompletionFunc("email-when", [](cmd::Command&, std::span<const string>, std::string_view) {
        std::vector<cmd::Completion> out = {string("always"), string("failure"), string("never")};
        return std::pair{out, cmd::ShellCompDirective::ShellCompDirectiveNoFileComp};
    });

    std::vector<string> argv;
    for (const auto& a : args) argv.push_back(string(a));
    root->SetOut(make_ptr<Borrowed>(out));
    root->SetErr(make_ptr<Borrowed>(err));
    // jolt completion bash: cobra's script, with each candidate replacing
    // the whole word whatever bash splits words at (CLI-001 rule 12).
    root->InitDefaultCompletionCmd(argv);
    for (const auto& c : root->Commands()) {
        if (c->Name() != "completion") continue;
        for (const auto& sub : c->Commands()) {
            if (sub->Name() != "bash") continue;
            sub->RunE = [&](cmd::Command& self, std::span<const string>) -> error {
                bool descriptions = true;
                if (pflag::Flag* f = self.Flags()->Lookup("no-descriptions")) descriptions = f->Value->String() != "true";
                bytes::Buffer script;
                if (auto e = self.Root()->GenBashCompletionV2(script, descriptions)) return e;
                gopp::fmt::Print(out, "{}", FixBashScript(script.String().str()));
                return nullptr;
            };
        }
    }
    root->SetArgs(std::move(argv));
    if (root->Execute()) return 2;
    return code;
}

}  // namespace jolt::cli
