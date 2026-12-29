#include "engine/whole_dirs.hpp"

#include "files/sys.hpp"

#include <gopp/os.hpp>

#include <algorithm>
#include <functional>
#include <mutex>
#include <string_view>
#include <unordered_set>

namespace jolt::engine {

namespace os = gopp::os;

namespace {

// The directory of an absolute path, "/" for one directly below it.
std::string parentOf(const std::string& p) {
    const auto slash = p.rfind('/');
    if (slash == std::string::npos) return p;
    return slash == 0 ? std::string("/") : p.substr(0, slash);
}

std::size_t depthOf(const std::string& dir) { return dir == "/" ? 0 : static_cast<std::size_t>(std::count(dir.begin(), dir.end(), '/')); }

// Whether p is an absolute path in Jolt's form: from / or, on Windows, a
// drive's root.
bool absolute(const std::string& p) {
#if defined(_WIN32)
    if (p.size() >= 3 && p[1] == ':' && p[2] == '/') return true;
#endif
    return p.starts_with('/');
}

}  // namespace

std::shared_ptr<const WholeDirs::Listing> WholeDirs::read(const std::string& dir) {
    auto l = std::make_shared<Listing>();
    // Its time first: an entry added while it is listed changes it.
    files::Stat_t st;
    const bool statted = !files::Lstat(dir, &st);
    if (statted) l->mtime_ns = files::ModTimeNs(st);
    auto [entries, err] = os::ReadDir(dir);
    l->ok = statted && !err;
    for (const auto& e : entries) {
        const auto type = e->Type();
        if (type.IsDir()) {
            l->dirs.push_back(e->Name().str());
        } else if (type.IsRegular()) {
            l->files.push_back(e->Name().str());
        } else {
            // A symbolic link, a socket and the like: shown as what it is
            // only by itself.
            l->ok = false;
            l->other = true;
        }
    }
    std::sort(l->files.begin(), l->files.end());
    std::sort(l->dirs.begin(), l->dirs.end());
    return l;
}

std::shared_ptr<const WholeDirs::Listing> WholeDirs::list(const std::string& dir) {
    {
        std::lock_guard lock(mu_);
        if (auto it = listings_.find(dir); it != listings_.end()) return it->second;
    }
    auto l = read(dir);
    std::lock_guard lock(mu_);
    return listings_.try_emplace(dir, std::move(l)).first->second;
}

std::shared_ptr<const WholeDirPlan> WholeDirs::Plan(const std::string& below, const std::vector<std::string>& files) {
    ident::Hasher h;
    h.UpdateTag('b', below.size());
    h.Update(below);
    for (const auto& f : files) {
        h.UpdateTag('f', f.size());
        h.Update(f);
    }
    const ident::Digest id = h.Final();
    {
        std::lock_guard lock(mu_);
        if (auto it = plans_.find(id); it != plans_.end()) return it->second;
    }
    // Two jobs may make the same plan at once: one of them is kept.
    auto plan = make(below, files);
    std::lock_guard lock(mu_);
    // Those that no job uses go when there are many: a plan is as large as
    // its list, and a build has one for each task with its own headers.
    if (plans_.size() >= 4096) std::erase_if(plans_, [](const auto& p) { return p.second.use_count() == 1; });
    auto [it, added] = plans_.try_emplace(id, std::move(plan));
    if (added) ++made_;
    return it->second;
}

std::optional<std::string> WholeDirs::Changed(const WholeDirPlan& plan) {
    for (const auto& [dir, was] : plan.listed) {
        files::Stat_t st;
        if (files::Lstat(dir, &st) || files::ModTimeNs(st) != was->mtime_ns) return dir;
    }
    return std::nullopt;
}

std::optional<std::string> WholeDirs::Added(const WholeDirPlan& plan) {
    for (const auto& [dir, was] : plan.listed) {
        files::Stat_t st;
        if (!files::Lstat(dir, &st) && files::ModTimeNs(st) == was->mtime_ns) continue;
        // What it holds now: nothing, if it is gone.
        const auto now = read(dir);
        if (now->other) return dir;
        if (!std::includes(was->files.begin(), was->files.end(), now->files.begin(), now->files.end())) return dir;
        if (!std::includes(was->dirs.begin(), was->dirs.end(), now->dirs.begin(), now->dirs.end())) return dir;
    }
    return std::nullopt;
}

void WholeDirs::Forget(const WholeDirPlan& plan) {
    std::lock_guard lock(mu_);
    for (const auto& [dir, was] : plan.listed) listings_.erase(dir);
    plans_.clear();
}

std::shared_ptr<const WholeDirPlan> WholeDirs::make(const std::string& below, const std::vector<std::string>& files) {
    auto plan = std::make_shared<WholeDirPlan>();
    plan->dir_of.assign(files.size(), -1);
    // A directory below `below`.
    std::string prefix = below;
    while (prefix.size() > 1 && prefix.ends_with('/')) prefix.pop_back();
    if (!absolute(prefix)) return plan;
    if (prefix != "/") prefix += "/";
    auto inside = [&](const std::string& dir) { return dir.size() > prefix.size() && dir.starts_with(prefix); };
    // Each directory with the files of the list in it, by name, at their
    // first places in the list.
    struct Node {
        std::unordered_map<std::string_view, std::uint32_t> files;
    };
    std::unordered_map<std::string, Node> nodes;
    std::vector<std::string> dirOfFile(files.size());
    for (std::uint32_t i = 0; i < files.size(); ++i) {
        const std::string& p = files[i];
        const auto slash = p.rfind('/');
        if (!absolute(p) || slash + 1 == p.size()) continue;
        // Only a path that names its directories as they are.
        if (p.find("//") != std::string::npos || p.find("/./") != std::string::npos || p.find("/../") != std::string::npos || p.ends_with("/.") ||
            p.ends_with("/..")) {
            continue;
        }
        std::string dir = parentOf(p);
        if (!inside(dir)) continue;
        dirOfFile[i] = std::move(dir);
        nodes[dirOfFile[i]].files.try_emplace(std::string_view(p).substr(slash + 1), i);
    }
    // The deepest directories first: a directory is whole only if the
    // directories in it are.
    std::map<std::size_t, std::vector<std::string>, std::greater<>> levels;
    for (const auto& [dir, n] : nodes) levels[depthOf(dir)].push_back(dir);
    std::unordered_set<std::string> whole;
    std::unordered_map<std::string, std::shared_ptr<const Listing>> listed;  // the whole ones, as listed
    while (!levels.empty()) {
        const std::size_t depth = levels.begin()->first;
        std::vector<std::string> dirs = std::move(levels.begin()->second);
        levels.erase(levels.begin());
        std::sort(dirs.begin(), dirs.end());
        dirs.erase(std::unique(dirs.begin(), dirs.end()), dirs.end());
        for (const auto& dir : dirs) {
            auto l = list(dir);
            if (!l->ok || (l->files.empty() && l->dirs.empty())) continue;
            const Node& n = nodes[dir];
            if (l->files.size() != n.files.size()) continue;
            bool ok = true;
            for (const auto& f : l->files) ok = ok && n.files.contains(std::string_view(f));
            for (const auto& d : l->dirs) ok = ok && whole.contains(dir + "/" + d);
            if (!ok) continue;
            whole.insert(dir);
            listed.emplace(dir, l);
            const std::string up = parentOf(dir);
            if (!inside(up)) continue;
            nodes.try_emplace(up);
            levels[depth - 1].push_back(up);
        }
    }
    // Each file's highest whole directory.
    std::unordered_map<std::string, std::int32_t> top;  // a whole directory -> its place in plan->dirs
    for (std::uint32_t i = 0; i < files.size(); ++i) {
        std::string dir = dirOfFile[i];
        if (dir.empty() || !whole.contains(dir)) continue;
        auto known = top.find(dir);
        if (known == top.end()) {
            std::string at = dir;
            for (std::string up = parentOf(at); whole.contains(up); up = parentOf(at)) at = up;
            auto [t, added] = top.try_emplace(at, static_cast<std::int32_t>(plan->dirs.size()));
            if (added) plan->dirs.push_back(WholeDirPlan::Dir{at, {}});
            known = top.try_emplace(dir, t->second).first;
        }
        plan->dir_of[i] = known->second;
        const auto slash = files[i].rfind('/');
        if (nodes[dir].files.at(std::string_view(files[i]).substr(slash + 1)) == i) plan->dirs[static_cast<std::size_t>(known->second)].files.push_back(i);
    }
    // The directories of the plan's, those inside them too: the whole
    // ones at or below one of dirs, which every whole one is, as the
    // highest whole directory above it is one of dirs.
    plan->listed.assign(listed.begin(), listed.end());
    std::sort(plan->listed.begin(), plan->listed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return plan;
}

std::size_t WholeDirs::Listed() const {
    std::lock_guard lock(mu_);
    return listings_.size();
}

std::size_t WholeDirs::Made() const {
    std::lock_guard lock(mu_);
    return made_;
}

}  // namespace jolt::engine
