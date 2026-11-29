#include "dist/nix_store.hpp"

#include "ident/run.hpp"

#include <algorithm>
#include <atomic>
#include <format>
#include <fstream>
#include <set>
#include <sstream>

#include <sys/statvfs.h>

namespace jolt::dist {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view storeDir = "/nix/store/";

std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> out;
    std::stringstream ss(text);
    for (std::string l; std::getline(ss, l);) {
        if (!l.empty()) out.push_back(l);
    }
    return out;
}

std::string lastLine(const std::string& text) {
    auto ls = lines(text);
    for (auto it = ls.rbegin(); it != ls.rend(); ++it) {
        if (it->find("error") != std::string::npos) return *it;
    }
    return ls.empty() ? std::string("nix-store failed") : ls.back();
}

class SystemStore : public NixStore {
public:
    SystemStore(fs::path dir, std::vector<std::string> caches) : dir_(std::move(dir)), caches_(std::move(caches)) {}

    std::variant<std::vector<std::string>, std::string> Missing(const std::vector<std::string>& names) override {
        if (names.empty()) return std::vector<std::string>{};
        std::vector<std::string> argv = {"nix-store", "--check-validity", "--print-invalid"};
        for (const auto& n : names) argv.push_back(std::string(storeDir) + n);
        ident::OutputOptions o;
        o.with_stderr = false;
        auto out = ident::Output(argv, o);
        if (!out) return std::string("nix-store --check-validity failed or isn't on PATH");
        std::vector<std::string> missing;
        for (const auto& l : lines(*out)) {
            if (l.starts_with(storeDir)) missing.push_back(l.substr(storeDir.size()));
        }
        return missing;
    }

    std::optional<Failure> Realise(const std::vector<std::string>& names) override {
        if (names.empty()) return std::nullopt;
        std::string failed;
        if (realise(names, failed)) return std::nullopt;
        // The store path nix-store names, or the first that fails alone.
        for (const auto& n : names) {
            if (failed.find(std::string(storeDir) + n) != std::string::npos) return Failure{n, lastLine(failed)};
        }
        for (const auto& n : names) {
            std::string one;
            if (!realise({n}, one)) return Failure{n, lastLine(one)};
        }
        return Failure{"", lastLine(failed)};
    }

    std::optional<std::string> AddRoots(const std::vector<std::string>& names) override {
        if (names.empty()) return std::nullopt;
        std::error_code ec;
        fs::create_directories(dir_, ec);
        // nix-store names the roots of several store paths <root>, <root>-2,
        // ...; Rooted reads their targets.
        fs::path root = dir_ / std::format("r{}-{}", std::chrono::system_clock::now().time_since_epoch().count(), counter_++);
        std::vector<std::string> argv = {"nix-store", "--add-root", root.string(), "--realise"};
        for (const auto& n : names) argv.push_back(std::string(storeDir) + n);
        std::string failed;
        ident::OutputOptions o;
        o.failed_output = &failed;
        if (!ident::Output(argv, o)) return std::format("nix-store --add-root: {}", lastLine(failed));
        return std::nullopt;
    }

    void RemoveRoot(const std::string& name) override {
        std::error_code ec;
        for (auto it = fs::directory_iterator(dir_, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            std::error_code lec;
            if (fs::read_symlink(it->path(), lec) == fs::path(std::string(storeDir) + name)) fs::remove(it->path(), lec);
        }
    }

    void Delete(const std::string& name) override {
        ident::OutputOptions o;
        o.with_stderr = false;
        ident::Output({"nix-store", "--delete", std::string(storeDir) + name}, o);  // refused while another root keeps it
    }

    std::vector<std::string> Rooted() override {
        std::set<std::string> out;
        std::error_code ec;
        for (auto it = fs::directory_iterator(dir_, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            std::error_code lec;
            std::string target = fs::read_symlink(it->path(), lec).string();
            if (!lec && target.starts_with(storeDir)) out.insert(target.substr(storeDir.size()));
        }
        return {out.begin(), out.end()};
    }

private:
    fs::path dir_;
    std::vector<std::string> caches_;
    std::atomic<unsigned> counter_{0};

    bool realise(const std::vector<std::string>& names, std::string& failed) {
        std::vector<std::string> argv = {"nix-store", "--realise"};
        for (const auto& n : names) argv.push_back(std::string(storeDir) + n);
        // worker.conf's Nix binary caches replace the substituters of Nix's
        // configuration (DIST-002).
        if (!caches_.empty()) {
            std::string list;
            for (const auto& c : caches_) list += (list.empty() ? "" : " ") + c;
            argv.insert(argv.end(), {"--option", "substituters", list});
        }
        ident::OutputOptions o;
        o.failed_output = &failed;
        return ident::Output(argv, o).has_value();
    }
};

}  // namespace

std::shared_ptr<NixStore> SystemNixStore(fs::path roots_dir, std::vector<std::string> caches) {
    return std::make_shared<SystemStore>(std::move(roots_dir), std::move(caches));
}

std::uint64_t DefaultNixStoreSize() {
    constexpr std::uint64_t most = std::uint64_t(100) << 30;
    struct statvfs s {};
    if (::statvfs("/nix/store", &s) != 0) return most;
    std::uint64_t size = static_cast<std::uint64_t>(s.f_blocks) * s.f_frsize;
    return std::min(size / 10, most);
}

NixRoots::NixRoots(std::shared_ptr<NixStore> store, fs::path state, std::uint64_t limit, Now now)
    : store_(std::move(store)), state_(std::move(state)), limit_(limit), now_(std::move(now)) {
    if (!now_) now_ = [] { return std::chrono::system_clock::now(); };
    // What its roots keep, with the sizes and last uses it kept; a root it
    // has no record of counts as unused since ever, of unknown size until
    // an environment that holds it is prepared again.
    std::map<std::string, Entry> known;
    std::ifstream in(state_);
    for (std::string line; std::getline(in, line);) {
        std::istringstream ls(line);
        std::string name;
        std::uint64_t size = 0;
        std::int64_t used = 0;
        if (ls >> name >> size >> used) known[name] = Entry{size, std::chrono::system_clock::time_point(std::chrono::seconds(used))};
    }
    for (const auto& n : store_->Rooted()) {
        auto it = known.find(n);
        rooted_[n] = it != known.end() ? it->second : Entry{};
    }
}

void NixRoots::save() {
    std::error_code ec;
    fs::create_directories(state_.parent_path(), ec);
    fs::path tmp = state_;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        for (const auto& [n, e] : rooted_) {
            out << n << ' ' << e.nar_size << ' ' << std::chrono::duration_cast<std::chrono::seconds>(e.used.time_since_epoch()).count() << '\n';
        }
    }
    fs::rename(tmp, state_, ec);
}

// Over the limit, the roots of the least recently used store paths go, and
// Nix deletes those no other root keeps; never one a job staging or
// running here needs (DIST-005).
void NixRoots::evict() {
    std::uint64_t total = 0;
    for (const auto& [n, e] : rooted_) total += e.nar_size;
    if (total <= limit_) return;
    std::vector<std::pair<std::chrono::system_clock::time_point, std::string>> order;
    for (const auto& [n, e] : rooted_) {
        if (!in_use_.contains(n)) order.emplace_back(e.used, n);
    }
    std::sort(order.begin(), order.end());
    for (const auto& [used, n] : order) {
        if (total <= limit_) break;
        total -= rooted_.at(n).nar_size;
        rooted_.erase(n);
        store_->RemoveRoot(n);
        store_->Delete(n);
    }
}

bool NixRoots::Holds(const ident::NixEnvironment& env) {
    std::lock_guard g(mu_);
    return std::all_of(env.closure.begin(), env.closure.end(), [&](const auto& p) { return rooted_.contains(p.name); });
}

std::variant<NixRoots::Realised, NixStore::Failure> NixRoots::Prepare(const ident::NixEnvironment& env) {
    std::lock_guard one(prepare_);
    const auto start = std::chrono::steady_clock::now();
    std::vector<std::string> unrooted;
    std::map<std::string, std::uint64_t> sizes;
    {
        std::lock_guard g(mu_);
        for (const auto& p : env.closure) {
            sizes[p.name] = p.nar_size;
            if (!rooted_.contains(p.name)) unrooted.push_back(p.name);
        }
    }
    Realised r;
    if (!unrooted.empty()) {
        auto missing = store_->Missing(unrooted);
        if (auto* e = std::get_if<std::string>(&missing)) return NixStore::Failure{"", *e};
        const auto& m = std::get<std::vector<std::string>>(missing);
        if (auto f = store_->Realise(m)) return *f;
        if (auto e = store_->AddRoots(unrooted)) return NixStore::Failure{"", *e};
        for (const auto& n : m) r.bytes += sizes[n];
        r.objects = m.size();
        r.rooted = true;
    }
    std::lock_guard g(mu_);
    const auto now = now_();
    for (const auto& p : env.closure) rooted_[p.name] = Entry{p.nar_size, now};
    evict();
    save();
    r.ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
    return r;
}

void NixRoots::Acquire(const ident::NixEnvironment& env) {
    std::lock_guard g(mu_);
    const auto now = now_();
    for (const auto& p : env.closure) {
        ++in_use_[p.name];
        if (auto it = rooted_.find(p.name); it != rooted_.end()) {
            it->second.used = now;
            it->second.nar_size = p.nar_size;
        }
    }
    save();
}

void NixRoots::Release(const ident::NixEnvironment& env) {
    std::lock_guard g(mu_);
    for (const auto& p : env.closure) {
        auto it = in_use_.find(p.name);
        if (it != in_use_.end() && --it->second <= 0) in_use_.erase(it);
    }
}

std::vector<std::string> NixRoots::Names() {
    std::lock_guard g(mu_);
    std::vector<std::string> out;
    for (const auto& [n, e] : rooted_) out.push_back(n);
    return out;
}

std::uint64_t NixRoots::Total() {
    std::lock_guard g(mu_);
    std::uint64_t total = 0;
    for (const auto& [n, e] : rooted_) total += e.nar_size;
    return total;
}

}  // namespace jolt::dist
