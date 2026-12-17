#include "cli/fmt.hpp"
#include "files/paths.hpp"

#include "dsl/format.hpp"
#include "dsl/parser.hpp"
#include "dsl/workspace.hpp"
#include "engine/discover.hpp"

#include <gopp/fmt.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sync.hpp>

#include <algorithm>
#include <format>
#include <mutex>
#include <vector>

namespace jolt::cli {

using namespace gopp;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

// Every recipe file of the workspace containing cwd, as paths relative to
// cwd, or an error message. Each listed rules directory that doesn't exist
// or isn't a directory adds an error to problems (DSL-011 rule 3); the
// other files are still formatted.
std::variant<std::vector<std::string>, std::string> workspaceFiles(const std::string& cwd, std::vector<std::string>& problems) {
    auto found = engine::FindWorkspace(cwd, cwd);
    if (auto* e = std::get_if<1>(&found)) return *e;
    const std::string root = std::get<0>(found);
    std::vector<std::string> rel{"jolt.workspace"};

    // The rules directory and the exclusions come from jolt.workspace; if it
    // doesn't parse, it is still formatted (and reported) on its own.
    dsl::WorkspaceSettings ws;
    {
        auto [data, rerr] = os::ReadFile(filepath::Join(root, "jolt.workspace"));
        if (!rerr) {
            auto r = dsl::Parse(dsl::SourceFile{"jolt.workspace", std::string(asStringView(data)), dsl::FileKind::workspace});
            if (r.file) {
                auto s = dsl::LoadWorkspaceSettings(*r.file);
                if (auto* w = std::get_if<dsl::WorkspaceSettings>(&s)) ws = *w;
            }
        }
    }
    engine::Build b;
    auto mu = std::make_shared<sync::Mutex>();
    auto recipes = std::make_shared<std::vector<std::string>>();
    engine::DiscoverOptions o;
    o.root = root;
    o.exclude = std::set<std::string>(ws.exclude.begin(), ws.exclude.end());
    o.on_recipe = [mu, recipes](engine::JobContext&, const std::string& r) {
        std::lock_guard lock(*mu);
        recipes->push_back(r);
    };
    engine::AddDiscovery(b, o);
    engine::Report report = b.Run();
    if (!report.succeeded && !report.failed.empty()) return report.failed.front().error;
    std::sort(recipes->begin(), recipes->end());
    rel.insert(rel.end(), recipes->begin(), recipes->end());
    // The files directly in each rules directory (DSL-011).
    for (const auto& r : ws.rules) {
        auto [info, serr] = os::Stat(filepath::Join(root, r.dir));
        if (serr || !info->IsDir()) {
            auto [wsRel, wrerr] = filepath::Rel(cwd, filepath::Join(root, "jolt.workspace"));
            const std::string wsPath = wrerr ? filepath::Join(root, "jolt.workspace").str() : wsRel.str();
            problems.push_back(dsl::Error{wsPath, r.pos,
                                          std::format("the rules directory \"{}\" {}", r.written, serr ? "doesn't exist" : "isn't a directory")}
                                   .String());
            continue;
        }
        std::vector<std::string> rules;
        auto [entries, derr] = os::ReadDir(filepath::Join(root, r.dir));
        for (const auto& e : entries) {
            std::string name = e->Name().str();
            if (e->Type().IsRegular() && (name.ends_with(".rules") || name.ends_with(".classes"))) {
                rules.push_back(r.dir.empty() ? name : r.dir + "/" + name);
            }
        }
        std::sort(rules.begin(), rules.end());
        rel.insert(rel.end(), rules.begin(), rules.end());
    }
    std::vector<std::string> out;
    for (const auto& r : rel) {
        std::string p = filepath::Join(root, r).str();
        auto [rp, rerr] = filepath::Rel(cwd, p);
        out.push_back(rerr ? p : rp.str());
    }
    return out;
}

}  // namespace

int Fmt(const FmtOptions& fo, const std::string& cwd, io::Writer& out, io::Writer& err) {
    bool check = fo.check;
    std::vector<std::string> paths = fo.paths;
    int code = 0;
    // An error in jolt.workspace: exit code 2 (DSL-011 rule 10).
    bool workspaceError = false;
    if (paths.empty()) {
        std::vector<std::string> problems;
        auto files = workspaceFiles(cwd, problems);
        if (auto* e = std::get_if<std::string>(&files)) {
            fmt::Println(err, "jolt fmt: {}", *e);
            return 2;
        }
        paths = std::get<std::vector<std::string>>(files);
        for (const auto& p : problems) {
            fmt::Println(err, "{}", p);
            workspaceError = true;
        }
    }
    for (const auto& path : paths) {
        std::string full = filepath::IsAbs(path) ? path : filepath::Join(cwd, path).str();
        auto [data, rerr] = os::ReadFile(full);
        if (rerr) {
            fmt::Println(err, "{}: {}", path, rerr.Error().view());
            code = 1;
            continue;
        }
        dsl::SourceFile src{path, std::string(asStringView(data)), dsl::KindOf(path)};
        auto res = dsl::Format(src);
        if (auto* e = std::get_if<dsl::SyntaxError>(&res)) {
            fmt::Println(err, "{}", e->String());
            code = 1;
            continue;
        }
        const std::string& formatted = std::get<std::string>(res);
        if (formatted == src.text) continue;
        if (check) {
            fmt::Println(out, "{}", path);
            code = 1;
            continue;
        }
        auto [info, serr] = os::Stat(full);
        auto mode = serr ? fs::FileMode(0644) : info->Mode().Perm();
        if (auto werr = os::WriteFile(full, std::string_view(formatted), mode)) {
            fmt::Println(err, "{}: {}", path, werr.Error().view());
            code = 1;
        }
    }
    return workspaceError ? 2 : code;
}

}  // namespace jolt::cli
