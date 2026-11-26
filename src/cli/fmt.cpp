#include "cli/fmt.hpp"

#include "dsl/format.hpp"
#include "dsl/parser.hpp"
#include "dsl/workspace.hpp"
#include "engine/discover.hpp"

#include <gopp/fmt.hpp>
#include <gopp/os.hpp>

#include <algorithm>
#include <mutex>
#include <vector>

namespace jolt::cli {

using namespace gopp;
namespace stdfs = std::filesystem;

namespace {

// Every recipe file of the workspace containing cwd, as paths relative to
// cwd, or an error message.
std::variant<std::vector<std::string>, std::string> workspaceFiles(const stdfs::path& cwd) {
    auto found = engine::FindWorkspace(cwd, cwd.string());
    if (auto* e = std::get_if<std::string>(&found)) return *e;
    const stdfs::path root = std::get<stdfs::path>(found);
    std::vector<std::string> rel{"jolt.workspace"};

    // The rules directory and the exclusions come from jolt.workspace; if it
    // doesn't parse, it is still formatted (and reported) on its own.
    dsl::WorkspaceSettings ws;
    {
        auto [data, rerr] = os::ReadFile((root / "jolt.workspace").string());
        if (!rerr) {
            auto r = dsl::Parse(dsl::SourceFile{"jolt.workspace", std::string(asStringView(data)), dsl::FileKind::workspace});
            if (r.file) {
                auto s = dsl::LoadWorkspaceSettings(*r.file);
                if (auto* w = std::get_if<dsl::WorkspaceSettings>(&s)) ws = *w;
            }
        }
    }
    engine::Build b;
    auto mu = std::make_shared<std::mutex>();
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
    if (ws.rules) {
        std::error_code ec;
        std::vector<std::string> rules;
        for (stdfs::directory_iterator it(root / *ws.rules, ec), end; !ec && it != end; it.increment(ec)) {
            std::string name = it->path().filename().string();
            if (it->symlink_status(ec).type() == stdfs::file_type::regular && (name.ends_with(".rules") || name.ends_with(".classes"))) {
                rules.push_back(*ws.rules + "/" + name);
            }
        }
        std::sort(rules.begin(), rules.end());
        rel.insert(rel.end(), rules.begin(), rules.end());
    }
    std::vector<std::string> out;
    for (const auto& r : rel) out.push_back(stdfs::proximate(root / r, cwd).generic_string());
    return out;
}

}  // namespace

int Fmt(std::span<const std::string> args, const stdfs::path& cwd, io::Writer& out, io::Writer& err) {
    bool check = false;
    std::vector<std::string> paths;
    for (const auto& a : args) {
        if (a == "--check") {
            check = true;
        } else if (a.starts_with("-")) {
            fmt::Println(err, "jolt fmt: unknown option {}", a);
            return 2;
        } else {
            paths.push_back(a);
        }
    }
    if (paths.empty()) {
        auto files = workspaceFiles(cwd);
        if (auto* e = std::get_if<std::string>(&files)) {
            fmt::Println(err, "jolt fmt: {}", *e);
            return 2;
        }
        paths = std::get<std::vector<std::string>>(files);
    }
    int code = 0;
    for (const auto& path : paths) {
        stdfs::path full = stdfs::path(path).is_absolute() ? stdfs::path(path) : cwd / path;
        auto [data, rerr] = os::ReadFile(full.string());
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
        auto [info, serr] = os::Stat(full.string());
        auto mode = serr ? fs::FileMode(0644) : info->Mode().Perm();
        if (auto werr = os::WriteFile(full.string(), std::string_view(formatted), mode)) {
            fmt::Println(err, "{}: {}", path, werr.Error().view());
            code = 1;
        }
    }
    return code;
}

}  // namespace jolt::cli
