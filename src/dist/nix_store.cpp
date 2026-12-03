#include "dist/nix_store.hpp"

#include "ident/run.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>

#include <sys/statvfs.h>
#include <unistd.h>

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

// Nix's serialisation: a number as 8 bytes, little-endian; a string as its
// length and its bytes, padded with zeros to a multiple of 8.
void putNum(std::string& s, std::uint64_t n) {
    for (int k = 0; k < 8; ++k) s += static_cast<char>((n >> (8 * k)) & 0xff);
}
void putStr(std::string& s, std::string_view v) {
    putNum(s, v.size());
    s += v;
    s.append((8 - v.size() % 8) % 8, '\0');
}

// A term of a derivation's ATerm: a string, or a list, tuple or
// constructor application of terms.
struct Term {
    bool is_string = false;
    std::string text;  // the string, or the constructor's name
    std::vector<Term> items;
};

std::optional<Term> parseTerm(std::string_view& s, int depth = 0) {
    if (s.empty() || depth > 64) return std::nullopt;
    Term t;
    if (s.front() == '"') {
        s.remove_prefix(1);
        t.is_string = true;
        while (!s.empty() && s.front() != '"') {
            char c = s.front();
            s.remove_prefix(1);
            if (c == '\\') {
                if (s.empty()) return std::nullopt;
                c = s.front();
                s.remove_prefix(1);
                if (c == 'n') c = '\n';
                else if (c == 'r') c = '\r';
                else if (c == 't') c = '\t';
            }
            t.text += c;
        }
        if (s.empty()) return std::nullopt;
        s.remove_prefix(1);
        return t;
    }
    while (!s.empty() && (std::isalnum(static_cast<unsigned char>(s.front())) || s.front() == '_')) {
        t.text += s.front();
        s.remove_prefix(1);
    }
    if (s.empty() || (s.front() != '[' && s.front() != '(')) return std::nullopt;
    char close = s.front() == '[' ? ']' : ')';
    s.remove_prefix(1);
    while (!s.empty() && s.front() != close) {
        auto item = parseTerm(s, depth + 1);
        if (!item) return std::nullopt;
        t.items.push_back(std::move(*item));
        if (!s.empty() && s.front() == ',') s.remove_prefix(1);
    }
    if (s.empty()) return std::nullopt;
    s.remove_prefix(1);
    return t;
}

// names in an order where each comes after those of names it references.
std::vector<std::string> topological(const std::map<std::string, std::vector<std::string>>& refs) {
    std::vector<std::string> out;
    std::set<std::string> done, visiting;
    std::function<void(const std::string&)> visit = [&](const std::string& n) {
        if (done.contains(n) || visiting.contains(n)) return;
        visiting.insert(n);
        for (const auto& r : refs.at(n)) {
            if (r != n && refs.contains(r)) visit(r);
        }
        visiting.erase(n);
        done.insert(n);
        out.push_back(n);
    };
    for (const auto& [n, rs] : refs) visit(n);
    return out;
}

class SystemStore : public NixStore {
public:
    SystemStore(fs::path dir, std::vector<std::string> caches) : dir_(std::move(dir)), caches_(std::move(caches)) {}

    std::optional<Failure> Import(const std::string& name, const std::string& nar, const std::vector<std::string>& references) override {
        fs::path exp = nar;
        exp += ".export";
        struct Remove {
            fs::path p;
            ~Remove() {
                std::error_code e;
                fs::remove(p, e);
            }
        } remove{exp};
        {
            std::ofstream out(exp, std::ios::binary | std::ios::trunc);
            std::ifstream in(nar, std::ios::binary);
            out << ExportStart();
            out << in.rdbuf();
            out << ExportClose(name, references) << ExportEnd();
            if (!in || !out) return Failure{name, "its export for nix-store --import can't be written"};
        }
        std::string failed;
        if (!import(exp, failed)) return Failure{name, "nix-store --import: " + lastLine(failed)};
        return std::nullopt;
    }

    std::optional<Failure> AddDerivations(const std::vector<ident::NixDerivation>& drvs) override {
        if (drvs.empty()) return std::nullopt;
        std::map<std::string, std::vector<std::string>> refs;
        std::map<std::string, const ident::NixDerivation*> byName;
        for (const auto& d : drvs) {
            auto r = DerivationReferences(d.content);
            if (!r) return Failure{d.name, "the derivation can't be parsed"};
            refs[d.name] = *r;
            byName[d.name] = &d;
        }
        // The sources they name, from the caches.
        std::set<std::string> sources;
        for (const auto& [n, rs] : refs) {
            for (const auto& r : rs) {
                if (!refs.contains(r)) sources.insert(r);
            }
        }
        if (!sources.empty()) {
            auto missing = Missing({sources.begin(), sources.end()});
            if (auto* e = std::get_if<std::string>(&missing)) return Failure{"", *e};
            if (auto f = Realise(std::get<std::vector<std::string>>(missing))) return f;
        }
        // Those the store doesn't hold, each after those it references.
        std::vector<std::string> names;
        for (const auto& [n, rs] : refs) names.push_back(n);
        auto missing = Missing(names);
        if (auto* e = std::get_if<std::string>(&missing)) return Failure{"", *e};
        std::set<std::string> add(std::get<std::vector<std::string>>(missing).begin(), std::get<std::vector<std::string>>(missing).end());
        if (add.empty()) return std::nullopt;
        std::error_code ec;
        fs::path tmp = dir_.parent_path() / "nix-import";
        fs::create_directories(tmp, ec);
        fs::path exp = tmp / std::format("drvs-{}-{}.export", ::getpid(), counter_++);
        struct Remove {
            fs::path p;
            ~Remove() {
                std::error_code e;
                fs::remove(p, e);
            }
        } remove{exp};
        {
            std::ofstream out(exp, std::ios::binary | std::ios::trunc);
            for (const auto& n : topological(refs)) {
                if (!add.contains(n)) continue;
                out << ExportStart() << RegularFileNar(byName.at(n)->content) << ExportClose(n, refs.at(n));
            }
            out << ExportEnd();
            if (!out) return Failure{"", "the derivations' export for nix-store --import can't be written"};
        }
        std::string failed;
        if (!import(exp, failed)) return Failure{"", "nix-store --import of the derivations: " + lastLine(failed)};
        return std::nullopt;
    }

    std::optional<Failure> Build(const std::vector<std::string>& drvs) override {
        if (drvs.empty()) return std::nullopt;
        std::string failed;
        if (realise(drvs, failed)) return std::nullopt;
        for (const auto& n : drvs) {
            if (failed.find(std::string(storeDir) + n) != std::string::npos) return Failure{n, lastLine(failed)};
        }
        return Failure{drvs.front(), lastLine(failed)};
    }

    std::optional<bool> Trusted() override {
        auto store = ident::FindOnPath("nix-store", std::getenv("PATH") ? std::getenv("PATH") : "");
        if (!store) return std::nullopt;
        std::error_code ec;
        fs::path nix = fs::canonical(*store, ec).parent_path() / "nix";
        ident::OutputOptions o;
        o.with_stderr = false;
        for (const char* cmd : {"info", "ping"}) {
            auto out = ident::Output({nix.string(), "--extra-experimental-features", "nix-command", "store", cmd}, o);
            if (out) return TrustedIn(*out);
        }
        return std::nullopt;
    }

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

    bool import(const fs::path& exp, std::string& failed) {
        ident::OutputOptions o;
        o.failed_output = &failed;
        o.stdin_file = exp;
        return ident::Output({"nix-store", "--import"}, o).has_value();
    }
};

class CacheSource : public NixPathSource {
public:
    explicit CacheSource(cache::Client& c) : c_(c) {}

    std::variant<std::vector<cache::NixPathRecord>, std::string> Records(const std::vector<std::string>& names) override {
        auto r = c_.GetNixPaths(names);
        if (auto* e = std::get_if<cache::CallError>(&r)) return e->String();
        return std::get<std::vector<cache::NixPathRecord>>(std::move(r));
    }

    std::optional<std::string> Fetch(const cache::NixPathRecord& r, const std::string& file) override {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        if (!out) return std::format("can't write {}", file);
        auto err = c_.ReadObject(r.nar_object, [&](std::string_view chunk) { out.write(chunk.data(), static_cast<std::streamsize>(chunk.size())); });
        if (err) return err.String();
        out.close();
        if (!out) return std::format("can't write {}", file);
        return std::nullopt;
    }

private:
    cache::Client& c_;
};

}  // namespace

std::unique_ptr<NixPathSource> SharedCacheNixPaths(cache::Client& c) { return std::make_unique<CacheSource>(c); }

std::string ExportStart() {
    std::string s;
    putNum(s, 1);
    return s;
}

std::string ExportClose(const std::string& name, const std::vector<std::string>& references) {
    std::string s;
    putNum(s, 0x4558494e);  // "NIXE"
    putStr(s, std::string(storeDir) + name);
    putNum(s, references.size());
    for (const auto& r : references) putStr(s, std::string(storeDir) + r);
    putStr(s, "");  // no deriver
    putNum(s, 0);   // no signature
    return s;
}

std::string ExportEnd() {
    std::string s;
    putNum(s, 0);
    return s;
}

std::string RegularFileNar(std::string_view content) {
    std::string s;
    for (std::string_view v : {"nix-archive-1", "(", "type", "regular", "contents"}) putStr(s, v);
    putStr(s, content);
    putStr(s, ")");
    return s;
}

std::optional<std::vector<std::string>> DerivationReferences(std::string_view drv) {
    std::string_view s = drv;
    auto t = parseTerm(s);
    if (!t || t->is_string || t->text != "Derive" || t->items.size() < 3) return std::nullopt;
    std::set<std::string> out;
    auto name = [](const std::string& path) -> std::optional<std::string> {
        if (!path.starts_with(storeDir) || path.find('/', storeDir.size()) != std::string::npos) return std::nullopt;
        return path.substr(storeDir.size());
    };
    for (const auto& in : t->items[1].items) {  // input derivations: ("/nix/store/...drv", [outputs])
        if (in.items.empty() || !in.items[0].is_string) return std::nullopt;
        auto n = name(in.items[0].text);
        if (!n) return std::nullopt;
        out.insert(*n);
    }
    for (const auto& src : t->items[2].items) {  // input sources
        if (!src.is_string) return std::nullopt;
        auto n = name(src.text);
        if (!n) return std::nullopt;
        out.insert(*n);
    }
    return std::vector<std::string>(out.begin(), out.end());
}

std::optional<std::vector<std::string>> DerivationInputSources(std::string_view drv) {
    std::string_view s = drv;
    auto t = parseTerm(s);
    if (!t || t->is_string || t->text != "Derive" || t->items.size() < 3) return std::nullopt;
    std::set<std::string> out;
    for (const auto& src : t->items[2].items) {
        if (!src.is_string || !src.text.starts_with(storeDir) || src.text.find('/', storeDir.size()) != std::string::npos) return std::nullopt;
        out.insert(src.text.substr(storeDir.size()));
    }
    return std::vector<std::string>(out.begin(), out.end());
}

std::optional<bool> TrustedIn(std::string_view info) {
    auto at = info.find("Trusted:");
    if (at == std::string_view::npos) return std::nullopt;
    std::string_view rest = info.substr(at + 8);
    while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
    if (rest.starts_with("1")) return true;
    if (rest.starts_with("0")) return false;
    return std::nullopt;
}

std::shared_ptr<NixStore> SystemNixStore(std::string roots_dir, std::vector<std::string> caches) {
    return std::make_shared<SystemStore>(std::move(roots_dir), std::move(caches));
}

std::uint64_t DefaultNixStoreSize() {
    constexpr std::uint64_t most = std::uint64_t(100) << 30;
    struct statvfs s {};
    if (::statvfs("/nix/store", &s) != 0) return most;
    std::uint64_t size = static_cast<std::uint64_t>(s.f_blocks) * s.f_frsize;
    return std::min(size / 10, most);
}

NixRoots::NixRoots(std::shared_ptr<NixStore> store, std::string state, std::uint64_t limit, Now now)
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
    fs::create_directories(fs::path(state_).parent_path(), ec);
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

std::variant<NixRoots::Realised, NixStore::Failure> NixRoots::Prepare(const ident::NixEnvironment& env, NixPathSource* source) {
    std::lock_guard one(prepare_);
    std::vector<std::string> unrooted;
    std::map<std::string, const ident::NixEnvironment::StorePath*> paths;
    {
        std::lock_guard g(mu_);
        for (const auto& p : env.closure) {
            paths[p.name] = &p;
            if (!rooted_.contains(p.name)) unrooted.push_back(p.name);
        }
    }
    Realised r;
    const auto start = std::chrono::steady_clock::now();
    if (!unrooted.empty()) {
        auto missing = store_->Missing(unrooted);
        if (auto* e = std::get_if<std::string>(&missing)) return NixStore::Failure{"", *e};
        const auto& m = std::get<std::vector<std::string>>(missing);
        // Where each comes from (DIST-005): the shared cache first, then
        // the Nix binary caches, and a local store path no cache has is
        // built from its derivation.
        std::map<std::string, cache::NixPathRecord> shared;
        if (source && !m.empty()) {
            auto got = source->Records(m);
            if (auto* recs = std::get_if<std::vector<cache::NixPathRecord>>(&got)) {
                std::set<std::string> wanted(m.begin(), m.end());
                for (auto& rec : *recs) {
                    if (wanted.contains(rec.name)) shared[rec.name] = std::move(rec);
                }
            }
        }
        // A local store path without a derivation that the client pushed as
        // an input source (rule 24) comes from the NAR it pushed.
        auto pushedSource = [&](const std::string& n) -> const ident::NixSource* {
            auto it = std::find_if(env.sources.begin(), env.sources.end(), [&](const auto& x) { return x.name == n; });
            return it == env.sources.end() ? nullptr : &*it;
        };
        auto recordOf = [](const ident::NixSource& x) { return cache::NixPathRecord{x.name, x.nar_object, x.nar_hash, x.nar_size, x.references}; };
        std::set<std::string> pushed;
        std::vector<std::string> substitute, build;
        std::set<std::string> derivers;
        for (const auto& n : m) {
            if (shared.contains(n)) continue;
            const auto* p = paths.at(n);
            if (const auto* x = p->local && p->deriver.empty() ? pushedSource(n) : nullptr) {
                shared[n] = recordOf(*x);
                pushed.insert(n);
            } else if (p->local && !p->deriver.empty()) {
                build.push_back(n);
                derivers.insert(p->deriver);
            } else {
                substitute.push_back(n);
            }
        }
        // The Nix binary caches first in time, since a local store path may
        // reference store paths only they have; what they realise is
        // measured for the throughput from them.
        const auto realising = std::chrono::steady_clock::now();
        if (auto f = store_->Realise(substitute)) return *f;
        for (const auto& n : substitute) r.bytes += paths.at(n)->nar_size;
        r.objects = substitute.size();
        if (!substitute.empty()) {
            r.ms = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - realising).count());
        }
        // Imports store paths, each after those of them it references, once
        // its NAR matches its record: from the shared cache, or those of
        // fromBuild from the NAR the client pushed to the object store
        // under the build id. One that doesn't match isn't imported and is
        // a store path the worker can't realise; blame, if given, names the
        // store path that counts as such for it.
        auto importAll = [&](const std::map<std::string, cache::NixPathRecord>& recs, const std::set<std::string>& fromBuild,
                             const std::function<std::string(const std::string&)>& blame) -> std::optional<NixStore::Failure> {
            if (recs.empty()) return std::nullopt;
            std::map<std::string, std::vector<std::string>> refs;
            for (const auto& [n, rec] : recs) refs[n] = rec.references;
            std::error_code ec;
            fs::path dir = fs::path(state_).parent_path() / "nix-nars";
            fs::create_directories(dir, ec);
            for (const auto& n : topological(refs)) {
                const auto& rec = recs.at(n);
                const std::string who = blame ? blame(n) : n;
                const std::string what = who == n ? std::string() : std::format("its input source /nix/store/{}: ", n);
                const std::string where = fromBuild.contains(n) ? "the NAR the client pushed" : "its NAR in the shared cache";
                if (!source) return NixStore::Failure{who, what + "the shared cache can't be used"};
                fs::path nar = dir / (n + ".nar");
                struct Remove {
                    fs::path p;
                    ~Remove() {
                        std::error_code e;
                        fs::remove(p, e);
                    }
                } remove{nar};
                if (auto e = source->Fetch(rec, nar)) {
                    return NixStore::Failure{who, std::format("{}{} can't be fetched: {}", what, where, *e)};
                }
                auto got = ident::NarHashOfFile(nar);
                if (!got || got->first != rec.nar_hash || got->second != rec.nar_size) {
                    return NixStore::Failure{who, std::format("{}{} doesn't match the NAR hash of its record ({}, {} bytes), so it isn't imported", what,
                                                              where, rec.nar_hash, rec.nar_size)};
                }
                if (auto f = store_->Import(n, nar, rec.references)) {
                    if (who != n) f->error = what + f->error;
                    f->store_path = who;
                    return *f;
                }
                ++r.imported;
            }
            return std::nullopt;
        };
        // From the shared cache, or the NARs the client pushed.
        if (auto f = importAll(shared, pushed, {})) return *f;
        // Built from the exported derivations, once the input sources they
        // name that the store doesn't hold are imported, from the shared
        // cache or else from the NAR the client pushed (rule 24); any other
        // is realised from the caches as the derivations are added.
        if (!build.empty()) {
            std::map<std::string, std::vector<std::string>> drvRefs, drvSources;
            std::set<std::string> sources;
            for (const auto& d : env.derivations) {
                drvRefs[d.name] = DerivationReferences(d.content).value_or(std::vector<std::string>{});
                drvSources[d.name] = DerivationInputSources(d.content).value_or(std::vector<std::string>{});
                sources.insert(drvSources[d.name].begin(), drvSources[d.name].end());
            }
            auto lacking = store_->Missing({sources.begin(), sources.end()});
            if (auto* e = std::get_if<std::string>(&lacking)) return NixStore::Failure{"", *e};
            const auto& ls = std::get<std::vector<std::string>>(lacking);
            std::map<std::string, cache::NixPathRecord> recs;
            std::set<std::string> fromBuild;
            if (source && !ls.empty()) {
                auto got = source->Records(ls);
                if (auto* rs = std::get_if<std::vector<cache::NixPathRecord>>(&got)) {
                    std::set<std::string> w(ls.begin(), ls.end());
                    for (auto& rec : *rs) {
                        if (w.contains(rec.name)) recs[rec.name] = std::move(rec);
                    }
                }
            }
            for (const auto& n : ls) {
                if (recs.contains(n)) continue;
                if (const auto* x = pushedSource(n)) {
                    recs[n] = recordOf(*x);
                    fromBuild.insert(n);
                }
            }
            // The store path to build whose derivation, or one it needs,
            // names the input source.
            auto blame = [&](const std::string& src) {
                for (const auto& out : build) {
                    std::set<std::string> seen;
                    std::vector<std::string> todo = {paths.at(out)->deriver};
                    while (!todo.empty()) {
                        std::string d = todo.back();
                        todo.pop_back();
                        if (!drvRefs.contains(d) || !seen.insert(d).second) continue;
                        const auto& ss = drvSources.at(d);
                        if (std::find(ss.begin(), ss.end(), src) != ss.end()) return out;
                        for (const auto& x : drvRefs.at(d)) todo.push_back(x);
                    }
                }
                return build.front();
            };
            if (auto f = importAll(recs, fromBuild, blame)) return *f;
            if (auto f = store_->AddDerivations(env.derivations)) return *f;
            if (auto f = store_->Build({derivers.begin(), derivers.end()})) return *f;
            auto still = store_->Missing(build);
            if (auto* e = std::get_if<std::string>(&still)) return NixStore::Failure{"", *e};
            const auto& s = std::get<std::vector<std::string>>(still);
            if (!s.empty()) return NixStore::Failure{s.front(), "building its derivation " + paths.at(s.front())->deriver + " didn't produce it"};
            r.built = build.size();
        }
        if (auto e = store_->AddRoots(unrooted)) return NixStore::Failure{"", *e};
        r.rooted = true;
    }
    std::lock_guard g(mu_);
    const auto now = now_();
    for (const auto& p : env.closure) rooted_[p.name] = Entry{p.nar_size, now};
    evict();
    save();
    if (r.objects == 0) {
        r.ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
    }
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
