#include "cli/monitor.hpp"

#include "engine/discover.hpp"
#include "engine/session.hpp"
#include "engine/sigexit.hpp"
#include "engine/terminal.hpp"
#include "files/inputs.hpp"
#include "files/paths.hpp"

#include <gopp/chan.hpp>
#include <gopp/errors.hpp>
#include <gopp/fmt.hpp>
#include <gopp/fsnotify.hpp>
#include <gopp/os.hpp>
#include <gopp/runtime.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <charconv>
#include <format>
#include <map>
#include <utility>

namespace jolt::cli {

using namespace gopp;
namespace paths = jolt::paths;

namespace {

// How long no change must be seen before a build starts (ENGINE-017 rules
// 4 and 5).
constexpr auto quiet = std::chrono::milliseconds(200);

// The directory of a workspace path, "." for one at the root.
std::string parentOf(const std::string& rel) {
    auto slash = rel.rfind('/');
    return slash == std::string::npos ? std::string(".") : rel.substr(0, slash);
}

// The absolute path of a workspace path, as the operating system writes it.
std::string onDisk(const std::string& root, const std::string& rel) {
    return paths::ToOS(rel == "." ? std::string_view(root) : std::string_view(paths::Join(root, rel).view())).str();
}

// A file's size and modification time, as the change of rule 3 compares them.
struct Stamp {
    std::int64_t size = -1;
    std::int64_t mtime = 0;
    bool operator==(const Stamp&) const = default;
};

std::optional<Stamp> stampOf(const std::string& p) {
    auto [fi, err] = os::Lstat(p);
    if (err) return std::nullopt;
    return Stamp{static_cast<std::int64_t>(fi->Size()), fi->ModTime().UnixNano()};
}

#if !defined(_WIN32)
// A number in a file of /proc/sys; nothing if it can't be read.
std::optional<long long> sysctlValue(const std::string& file) {
    auto [data, err] = os::ReadFile(file);
    if (err) return std::nullopt;
    std::string_view s = asStringView(data);
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.remove_suffix(1);
    long long v = 0;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || end != s.data() + s.size()) return std::nullopt;
    return v;
}
#endif

// The error of an input the operating system refuses to watch (ENGINE-017
// rule 10): the input, the system's reason and, for Linux's limit of
// inotify watches, its value and the sysctl that raises it.
std::string refusal(const std::string& rel, const error& e) {
    std::string text = std::format("jolt monitor: can't watch {}: {}", rel, e.Error().view());
#if !defined(_WIN32)
    if (errors::Is(e, syscall::ENOSPC_)) {
        // The limit in force: the sysctl's, or a lower one of the user
        // namespace jolt runs in, whose user.max_inotify_watches the
        // namespace's root may set.
        auto limit = sysctlValue("/proc/sys/fs/inotify/max_user_watches");
        if (auto ns = sysctlValue("/proc/sys/user/max_inotify_watches"); ns && (!limit || *ns < *limit)) limit = ns;
        std::string value = limit ? std::to_string(*limit) : std::string("unknown");
        text += std::format(": this user's inotify watches reached the limit fs.inotify.max_user_watches, {}; raise it with "
                            "\"sudo sysctl fs.inotify.max_user_watches=<more>\" (and in /etc/sysctl.d to keep it)",
                            value);
    }
#endif
    return text;
}

// What jolt monitor watches: the inputs of rule 2, with their stamps, and
// the paths it gave the operating system.
class Watches {
public:
    Watches(std::string root, ptr<fsnotify::Watcher> w) : root_(std::move(root)), w_(std::move(w)) {}

    const WatchSet& Set() const { return set_; }

    // Watches set instead of what it watched: each file, each directory,
    // and the directory of each file, so that a file an editor replaces by
    // renaming a new one over it stays watched. An error if the operating
    // system refuses one; a path that no longer exists is left to its
    // directory's watch.
    std::optional<std::string> Update(WatchSet set) {
        std::map<std::string, std::string> want;  // on disk -> workspace path
        for (const auto& f : set.files) {
            want.emplace(onDisk(root_, f), f);
            const std::string dir = parentOf(f);
            want.emplace(onDisk(root_, dir), dir);
        }
        for (const auto& d : set.dirs) want.emplace(onDisk(root_, d), d);
        // What the watcher still watches: a path deleted or renamed is no
        // longer, and is added again.
        for (const auto& p : w_->WatchList()) {
            if (!want.contains(p.str())) (void)w_->Remove(p.view());
        }
        for (const auto& [p, rel] : want) {
            if (error e = w_->Add(p)) {
                if (errors::Is(e, os::ErrNotExist) || errors::Is(e, syscall::ENOENT_) || errors::Is(e, syscall::ENOTDIR_)) continue;
                return refusal(rel, e);
            }
        }
        stamps_.clear();
        for (const auto& f : set.files) {
            if (auto s = stampOf(onDisk(root_, f))) stamps_[f] = *s;
        }
        set_ = std::move(set);
        return std::nullopt;
    }

    // The changed workspace path of an event, if it is a change of the
    // inputs (rule 3).
    std::optional<std::string> Changed(const fsnotify::Event& ev) const {
        auto rel = WorkspacePath(root_, paths::FromOS(ev.Name.view()).view());
        if (!rel) return std::nullopt;
        PathEvent e;
        e.created = ev.Has(fsnotify::Create);
        e.removed = ev.Has(fsnotify::Remove) || ev.Has(fsnotify::Rename);
        e.written = ev.Has(fsnotify::Write);
        e.attrib = ev.Has(fsnotify::Chmod);
        auto same = [&] {
            auto it = stamps_.find(*rel);
            return it != stamps_.end() && stampOf(onDisk(root_, *rel)) == it->second;
        };
        if (!IsChange(set_, *rel, e, same)) return std::nullopt;
        return rel;
    }

private:
    std::string root_;
    ptr<fsnotify::Watcher> w_;
    WatchSet set_;
    std::map<std::string, Stamp> stamps_;
};

WatchSet unite(WatchSet a, const WatchSet& b) {
    a.files.insert(b.files.begin(), b.files.end());
    a.dirs.insert(b.dirs.begin(), b.dirs.end());
    a.excluded.insert(b.excluded.begin(), b.excluded.end());
    // Nothing in an excluded directory, of either (rule 2).
    std::erase_if(a.files, [&](const std::string& f) { return IsExcluded(a.excluded, f); });
    std::erase_if(a.dirs, [&](const std::string& d) { return IsExcluded(a.excluded, d); });
    return a;
}

}  // namespace

std::optional<std::string> WorkspacePath(const std::string& root, std::string_view p) {
    std::string r = paths::Clean(root).str();
    std::string c = paths::Clean(p).str();
    if (c == r) return std::string(".");
    std::string prefix = r.ends_with('/') ? r : r + "/";
    if (!c.starts_with(prefix)) return std::nullopt;
    std::string rel = c.substr(prefix.size());
    // Never under an output directory .jolt (ENGINE-017 rule 2).
    for (std::size_t k = 0; k <= rel.size();) {
        std::size_t e = rel.find('/', k);
        if (e == std::string::npos) e = rel.size();
        if (rel.compare(k, e - k, ".jolt") == 0 && e - k == 5) return std::nullopt;
        k = e + 1;
    }
    return rel;
}

bool IsExcluded(const std::set<std::string>& excluded, const std::string& rel) {
    for (std::string p = rel; p != ".";) {
        if (excluded.contains(p)) return true;
        p = parentOf(p);
    }
    return false;
}

WatchSet WorkspaceInputs(const std::string& root, const std::set<std::string>& files, const std::set<std::string>& dirs,
                         const std::set<std::string>& excluded) {
    WatchSet w;
    for (const auto& x : excluded) {
        if (auto rel = WorkspacePath(root, x); rel && *rel != ".") w.excluded.insert(*rel);
    }
    for (const auto& f : files) {
        if (auto rel = WorkspacePath(root, f); rel && *rel != "." && !IsExcluded(w.excluded, *rel)) w.files.insert(*rel);
    }
    for (const auto& d : dirs) {
        if (auto rel = WorkspacePath(root, d); rel && !IsExcluded(w.excluded, *rel)) w.dirs.insert(*rel);
    }
    return w;
}

bool IsChange(const WatchSet& w, const std::string& rel, const PathEvent& e, const std::function<bool()>& same) {
    if (IsExcluded(w.excluded, rel)) return false;
    if (w.files.contains(rel)) {
        if (e.created || e.removed || e.written) return true;
        return e.attrib && !same();
    }
    // A watched directory itself deleted or renamed, or an entry created,
    // deleted or renamed in one.
    if (w.dirs.contains(rel) && (e.created || e.removed)) return true;
    return rel != "." && w.dirs.contains(parentOf(rel)) && (e.created || e.removed);
}

std::string ChangedLine(const std::set<std::string>& names) {
    constexpr std::size_t shown = 5;
    std::vector<std::string> v(names.begin(), names.end());
    std::string text = "changed: ";
    const std::size_t n = std::min(v.size(), shown);
    for (std::size_t k = 0; k < n; ++k) {
        if (k > 0) text += (k + 1 == n && v.size() <= shown) ? " and " : ", ";
        text += v[k];
    }
    if (v.size() > shown) text += std::format(" and {} more", v.size() - shown);
    return text;
}

std::string WatchingLine(std::size_t n) { return std::format("watching {} files; Ctrl-C to stop", n); }

int Monitor(BuildOptions bo, const std::string& cwd, io::Writer& out, io::Writer& err) {
    // An error before the first build: no workspace (rule 9).
    auto found = engine::FindWorkspace(cwd, cwd);
    if (auto* e = std::get_if<1>(&found)) {
        fmt::Println(err, "{}", *e);
        return 2;
    }
    const std::string root = std::get<0>(found);
    // No email report (rule 11), and the process lives on after each build.
    bo.no_email = true;
    bo.email_when.reset();
    bo.exits_after = false;

    auto [watcher, werr] = fsnotify::NewWatcher();
    if (werr) {
        fmt::Println(err, "jolt monitor: can't watch files: {}", werr.Error().view());
        return 1;
    }
    struct Closed {
        ptr<fsnotify::Watcher> w;
        ~Closed() { (void)w->Close(); }
    } closed{watcher};
    Watches watches(root, watcher);

    // SIGINT and SIGTERM: the first stops a running build as jolt build's
    // first interrupt does, and then ends jolt monitor; a second cancels
    // the running jobs too; while no build runs, one ends it (rule 9).
    auto signals = bo.interrupts ? *bo.interrupts : make_chan<int>(16);
    if (!bo.interrupts) engine::SetInterruptHandler([signals] { signals.trySend(1); });
    struct Handler {
        bool set;
        ~Handler() {
            if (set) engine::ClearInterruptHandler();
        }
    } handler{!bo.interrupts};

    WatchSet lastGood;  // the inputs of the last build whose evaluation succeeded
    std::set<std::string> changed;
    auto lastChange = std::chrono::steady_clock::now();
    // A watcher error: events lost start a build; any other ends jolt
    // monitor with code 1.
    std::optional<int> fatal;
    auto onError = [&](const error& e, bool ok) {
        if (!ok) {
            fmt::Println(err, "jolt monitor: the file change notifications stopped");
            fatal = 1;
            return false;
        }
        if (errors::Is(e, fsnotify::ErrEventOverflow)) {
            fmt::Println(err, "jolt monitor: file change notifications were lost: building again");
            changed.insert("(notifications lost)");
            lastChange = std::chrono::steady_clock::now();
            return true;
        }
        fmt::Println(err, "jolt monitor: {}", e.Error().view());
        fatal = 1;
        return false;
    };
    auto onEvent = [&](const fsnotify::Event& e, bool ok) {
        if (!ok) return onError(nullptr, false);
        if (auto rel = watches.Changed(e)) {
            changed.insert(*rel);
            lastChange = std::chrono::steady_clock::now();
            return true;
        }
        return false;
    };

    for (bool first = true;; first = false) {
        // A build as jolt build runs it (rule 4), on a fiber of its own,
        // while changes and interrupts are taken here.
        auto interrupts = make_chan<int>(16);
        bo.interrupts = interrupts;
        files::InputLog log;
        files::SetInputLog(&log);
        auto done = make_chan<int>(1);
        const auto started = std::chrono::steady_clock::now();
        bo.summary = std::make_shared<std::string>();
        bo.recipe_error = std::make_shared<bool>(false);
        go([bo, cwd, &out, &err, done] { done.trySend(Build(bo, cwd, out, err)); });
        int code = 0;
        bool interrupted = false, cancelled = false;
        for (bool running = true; running;) {
            select(recv(done, [&](int c, bool) {
                       code = c;
                       running = false;
                   }),
                   recv(watcher->Events, [&](fsnotify::Event e, bool ok) {
                       // A change cancels the build at once (rule 5).
                       if (onEvent(e, ok) && !cancelled && !interrupted) {
                           cancelled = true;
                           interrupts.trySend(int(engine::CancelBuild));
                       }
                       if (fatal && !interrupted) {
                           interrupted = true;
                           interrupts.trySend(int(engine::CancelBuild));
                       }
                   }),
                   recv(watcher->Errors, [&](error e, bool ok) {
                       if (onError(e, ok) && !cancelled && !interrupted) {
                           cancelled = true;
                           interrupts.trySend(int(engine::CancelBuild));
                       }
                       if (fatal && !interrupted) {
                           interrupted = true;
                           interrupts.trySend(int(engine::CancelBuild));
                       }
                   }),
                   recv(signals, [&](int, bool) {
                       interrupted = true;
                       interrupts.trySend(1);
                   }));
        }
        files::SetInputLog(nullptr);
        if (fatal) return *fatal;
        if (interrupted) return 130;
        // A first build that ends with exit code 2 for anything but an
        // error in the recipes, such as --remote with no scheduler, ends
        // jolt monitor once jolt build has printed its error (rule 7).
        const bool recipeError = (code == 1 || code == 2) && *bo.recipe_error;
        if (first && code == 2 && !recipeError && !cancelled) return 2;
        // The build's result and duration (rule 6), where jolt build prints
        // none: an error in the recipes, and a build whose jobs all hit
        // the cache (ENGINE-006 rule 10).
        if (bo.summary->empty()) {
            const std::string took = engine::TotalTimeText(std::chrono::steady_clock::now() - started);
            if (code == 0) fmt::Println(err, "build succeeded in {}", took);
            else if (recipeError) fmt::Println(err, "build failed in {}: the recipes have errors", took);
            else fmt::Println(err, "build failed in {}", took);
        }
        if (cancelled) fmt::Println(err, "the build was cancelled because files changed");

        // What the build read (rule 2); after an error in the recipes,
        // whatever its exit code, another error before the build started,
        // or a cancelled build, which read only part of it, with the inputs
        // of the last build whose evaluation succeeded (rule 7).
        WatchSet inputs = WorkspaceInputs(root, log.Files(), log.Dirs(), log.Excluded());
        if (code == 2 || recipeError || cancelled) {
            inputs = unite(std::move(inputs), lastGood);
        } else {
            lastGood = inputs;
        }
        if (auto refused = watches.Update(std::move(inputs))) {
            fmt::Println(err, "{}", *refused);
            return 1;
        }
        fmt::Println(err, "{}", WatchingLine(watches.Set().Count()));

        // The next change, then 200 ms without one (rules 4 and 5).
        for (;;) {
            auto now = std::chrono::steady_clock::now();
            if (!changed.empty() && now >= lastChange + quiet) break;
            bool stop = false;
            if (changed.empty()) {
                select(recv(watcher->Events, [&](fsnotify::Event e, bool ok) { onEvent(e, ok); }),
                       recv(watcher->Errors, [&](error e, bool ok) { onError(e, ok); }),
                       recv(signals, [&](int, bool) { stop = true; }));
            } else {
                select(recv(watcher->Events, [&](fsnotify::Event e, bool ok) { onEvent(e, ok); }),
                       recv(watcher->Errors, [&](error e, bool ok) { onError(e, ok); }),
                       recv(signals, [&](int, bool) { stop = true; }),
                       recv(time::After(time::Duration(lastChange + quiet - now)), [](time::Time, bool) {}));
            }
            if (fatal) return *fatal;
            if (stop) return 130;
        }
        fmt::Println(err, "{}", ChangedLine(changed));
        changed.clear();
    }
}

}  // namespace jolt::cli
