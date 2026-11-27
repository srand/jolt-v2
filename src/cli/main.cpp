#include "cli/main.hpp"

#include "cli/build.hpp"
#include "cli/fmt.hpp"

#include <gopp/cmd.hpp>
#include <gopp/fmt.hpp>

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

int Main(std::vector<std::string> args, const std::filesystem::path& cwd, io::Writer& out, io::Writer& err) {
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
    auto build = cmd::New({
        .Use = "build [<request>...]",
        .Short = "Build tasks: jolt build lib:debug=true@linux-amd64-gcc",
        .Long = "Builds the requested tasks, or the task named default, and the tasks they require. A request is "
                "<task>[:<param>=<value>...][@<config>].",
        .Args = cmd::ArbitraryArgs,
        .RunE = [&](cmd::Command& c, std::span<const string> a) -> error {
            bo.requests = strings(a);
            bo.salt = std::string(salt);
            if (c.Flags()->Changed("salt") && bo.salt.empty()) {
                // An error before the build starts (ENGINE-008, ENGINE-003).
                gopp::fmt::Println(err, "--salt needs a salt that isn't empty");
                code = 2;
                return nullptr;
            }
            code = Build(bo, cwd, out, err);
            return nullptr;
        },
    });
    build->Flags()->BoolVarP(&bo.keep_going, "keep-going", "k", false, "keep building what doesn't depend on a failed job");
    build->Flags()->BoolVarP(&bo.force, "force", "f", false, "run the jobs of the requested tasks again, whatever the cache holds");
    build->Flags()->StringVarP(&salt, "salt", "s", "", "include this text in every job's fingerprint");
    root->AddCommand(build);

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
