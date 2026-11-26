#include "cli/build.hpp"

#include "dsl/format.hpp"
#include "dsl/parser.hpp"
#include "dsl/workspace.hpp"
#include "engine/build.hpp"
#include "engine/discover.hpp"

#include <gopp/fmt.hpp>
#include <gopp/sync.hpp>

#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <vector>

namespace jolt::cli {

using namespace gopp;
namespace fs = std::filesystem;

namespace {

std::optional<std::string> readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return std::nullopt;
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Parses one recipe file and checks its format (DSL-001, DSL-017).
std::variant<dsl::File, std::string> parseRecipe(const fs::path& root, const std::string& rel) {
    auto text = readFile(root / rel);
    if (!text) return rel + ": can't read the file";
    dsl::SourceFile src{rel, *text, dsl::KindOf(rel)};
    dsl::ParseResult r = dsl::Parse(src);
    if (r.error) return r.error->String();
    auto formatted = dsl::Format(*r.file);
    if (auto* e = std::get_if<dsl::Error>(&formatted)) return e->String();
    if (std::get<std::string>(formatted) != src.text) {
        if (auto e = dsl::CheckFormat(src)) return e->String();
    }
    return std::move(*r.file);
}

// The recipes parsed so far, shared by the parse jobs.
struct Recipes {
    sync::Mutex mu;
    std::map<std::string, dsl::File> files;
};

}  // namespace

int Build(std::span<const std::string> args, const fs::path& cwd, io::Writer& out, io::Writer& err) {
    engine::Options opts;
    std::vector<std::string> requests;
    for (const auto& a : args) {
        if (a == "--keep-going") {
            opts.keep_going = true;
        } else if (a.starts_with("-")) {
            fmt::Println(err, "jolt build: unknown option {}", a);
            return 2;
        } else {
            requests.push_back(a);
        }
    }

    // The workspace (ENGINE-001).
    auto found = engine::FindWorkspace(cwd, cwd.string());
    if (auto* e = std::get_if<std::string>(&found)) {
        fmt::Println(err, "{}", *e);
        return 2;
    }
    const fs::path root = std::get<fs::path>(found);

    // Its settings (DSL-011).
    auto wsFile = parseRecipe(root, "jolt.workspace");
    if (auto* e = std::get_if<std::string>(&wsFile)) {
        fmt::Println(err, "{}", *e);
        return 1;
    }
    auto settings = dsl::LoadWorkspaceSettings(std::get<dsl::File>(wsFile));
    if (auto* e = std::get_if<dsl::Error>(&settings)) {
        fmt::Println(err, "{}", e->String());
        return 1;
    }
    const auto& ws = std::get<dsl::WorkspaceSettings>(settings);

    // Discover the recipes and parse each as soon as it is found.
    engine::Build build(opts);
    auto recipes = std::make_shared<Recipes>();
    engine::DiscoverOptions dopts;
    dopts.root = root;
    dopts.exclude = std::set<std::string>(ws.exclude.begin(), ws.exclude.end());
    dopts.on_recipe = [root, recipes](engine::JobContext& ctx, const std::string& rel) {
        ctx.build().Add(engine::JobSpec{"parse", rel, {}, [root, recipes, rel](engine::JobContext&) -> engine::JobError {
            auto r = parseRecipe(root, rel);
            if (auto* e = std::get_if<std::string>(&r)) return *e;
            std::lock_guard lock(recipes->mu);
            recipes->files.emplace(rel, std::move(std::get<dsl::File>(r)));
            return std::nullopt;
        }, /*runs_after_stop=*/true});
    };
    auto addParse = dopts.on_recipe;
    engine::AddDiscovery(build, std::move(dopts));

    // The rules directory's *.rules and *.classes files (DSL-011) are parsed
    // and format-checked too (DSL-017).
    if (ws.rules) {
        std::string rules = *ws.rules;
        build.Add(engine::JobSpec{"discover", rules, {}, [root, rules, addParse](engine::JobContext& ctx) -> engine::JobError {
            std::error_code ec;
            fs::directory_iterator it(root / rules, ec);
            if (ec) return std::format("{}: can't read the rules directory: {}", rules, ec.message());
            for (fs::directory_iterator end; it != end; it.increment(ec)) {
                if (ec) return std::format("{}: can't read the rules directory: {}", rules, ec.message());
                std::string name = it->path().filename().string();
                if (it->symlink_status(ec).type() != fs::file_type::regular) continue;
                if (name.ends_with(".rules") || name.ends_with(".classes")) addParse(ctx, rules + "/" + name);
            }
            return std::nullopt;
        }, /*runs_after_stop=*/true});
    }
    engine::Report report = build.Run();

    if (!report.succeeded) {
        for (const auto& j : report.failed) fmt::Println(err, "{}", j.error);
        fmt::Println(err, "build failed: {} succeeded, {} failed, {} cancelled", report.succeeded_jobs,
                     report.failed_jobs, report.cancelled_jobs);
        return 1;
    }
    (void)out;
    fmt::Println(err, "jolt build: {} recipes parsed; instantiating tasks (ENGINE-002) isn't implemented yet",
                 recipes->files.size());
    return 1;
}

}  // namespace jolt::cli
