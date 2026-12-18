#include "dotnet/resolve.hpp"
#include "files/paths.hpp"

#include <gopp/encoding/json.hpp>
#include <gopp/os.hpp>

#include <algorithm>
#include <deque>
#include <format>
#include <map>
#include <set>

namespace jolt::dotnet {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

struct Request {
    Range range;
    std::string requester;  // the requesting package's key
};

class Resolver {
public:
    Resolver(const LockRequest& req, const std::string& tmp, const download::Options& o)
        : req_(req), tmp_(tmp), o_(o), target_(ParseFramework(req.target_framework)) {}

    LockOutcome Run() {
        LockOutcome out;
        (void)gos::MkdirAll(tmp_, 0777);
        if (auto e = resolve()) {
            out.error = std::format("the dotnet toolchain \"{}\": {}", req_.toolchain, *e);
            return out;
        }
        out.warnings = warnings_;
        // The lock, its entries' hashes from the .nupkg files fetched, and
        // the assets each must have (rules 6 and 7).
        Lock lock;
        lock.target_framework = req_.target_framework;
        lock.input_hash = InputHash(req_.packages, req_.target_framework);
        for (const auto& lid : reached_) {
            const Nuspec& n = nuspecs_.at({lid, Normalize(chosen_.at(lid))});
            LockEntry e;
            e.id = n.id.empty() ? ids_.at(lid) : n.id;
            e.version = Normalize(chosen_.at(lid));
            const std::string file = tmpFile("nupkg");
            const std::string url = NupkgUrl(base_, e.id, e.version);
            auto data = Get(url, file, o_);
            if (auto* err = std::get_if<1>(&data)) {
                out.error = std::format("the dotnet toolchain \"{}\": {} ({}): {}", req_.toolchain, e.Key(), chain(lid), *err);
                return out;
            }
            e.sha512 = Sha512Base64(std::get<0>(data));
            if (gos::WriteFile(file, std::get<0>(data), 0666)) {
                out.error = std::format("can't write {}", file);
                return out;
            }
            auto entries = NupkgEntries(file);
            (void)gos::Remove(file);
            if (auto* err = std::get_if<std::string>(&entries)) {
                out.error = std::format("the dotnet toolchain \"{}\": {}: {}", req_.toolchain, e.Key(), *err);
                return out;
            }
            if (auto missing = assetsMissing(std::get<std::vector<std::string>>(entries))) {
                out.error = std::format("the dotnet toolchain \"{}\": {} has no assets for {}: {}", req_.toolchain, e.Key(), req_.target_framework, *missing);
                return out;
            }
            for (const auto& d : DependenciesFor(n, target_)) {
                const std::string dl = Lower(d.id);
                if (!chosen_.contains(dl)) continue;
                const std::string key = keyOf(dl);
                if (std::find(e.deps.begin(), e.deps.end(), key) == e.deps.end()) e.deps.push_back(key);
            }
            std::sort(e.deps.begin(), e.deps.end());
            lock.entries.emplace(e.Key(), std::move(e));
        }
        const std::string text = WriteLock(lock);

        // What changed against the old lock, by package ID.
        std::optional<std::string> oldText;
        if (auto [data, err] = gos::ReadFile(req_.lock_file); !err) oldText = std::string(gopp::asStringView(data));
        std::map<std::string, std::pair<std::string, std::string>> before, after;  // lower-case ID -> ID, version
        if (oldText) {
            if (auto old = ParseLock(*oldText); std::holds_alternative<Lock>(old)) {
                for (const auto& [k, e] : std::get<Lock>(old).entries) before[Lower(e.id)] = {e.id, e.version};
            }
        }
        for (const auto& [k, e] : lock.entries) after[Lower(e.id)] = {e.id, e.version};
        for (const auto& [lid, now] : after) {
            auto it = before.find(lid);
            if (it == before.end()) out.lines.push_back(std::format("added {} {}", now.first, now.second));
            else if (it->second.second != now.second) out.lines.push_back(std::format("changed {} {} -> {}", now.first, it->second.second, now.second));
        }
        for (const auto& [lid, was] : before) {
            if (!after.contains(lid)) out.lines.push_back(std::format("removed {} {}", was.first, was.second));
        }
        for (const auto& w : warnings_) out.lines.push_back("warning: " + w);
        if (oldText && *oldText == text) {
            out.lines.push_back(std::format("{} is unchanged ({} packages)", req_.lock_path, lock.entries.size()));
            out.ok = true;
            return out;
        }
        // Written in one step: a new file renamed over the old one.
        const std::string next = req_.lock_file + ".jolt-new";
        if (auto err = gos::WriteFile(next, text, 0666)) {
            out.error = std::format("the dotnet toolchain \"{}\": can't write {}: {}", req_.toolchain, next, std::string(err.Error().view()));
            return out;
        }
        if (auto err = gos::Rename(next, req_.lock_file)) {
            (void)gos::Remove(next);
            out.error = std::format("the dotnet toolchain \"{}\": can't write {}: {}", req_.toolchain, req_.lock_path, std::string(err.Error().view()));
            return out;
        }
        out.lines.push_back(std::format("wrote {}: {} packages", req_.lock_path, lock.entries.size()));
        out.ok = true;
        return out;
    }

private:
    const LockRequest& req_;
    std::string tmp_;
    const download::Options& o_;
    Framework target_;
    std::string base_;
    int files_ = 0;
    std::map<std::pair<std::string, std::string>, Nuspec> nuspecs_;  // by lower-case ID and normalized version
    std::map<std::string, std::vector<Version>> versions_;          // the feed's version lists, by lower-case ID
    std::map<std::string, Version> pinned_;                         // the definition's versions
    std::vector<std::string> roots_;                                // the definition's IDs, lower case
    std::map<std::string, std::string> ids_;                        // lower-case ID -> as first written
    std::map<std::string, Version> chosen_;
    std::map<std::string, std::string> parent_;  // lower-case ID -> the lower-case ID of the package whose request chose its version
    std::map<std::string, std::vector<Request>> requests_;
    std::vector<std::string> reached_;  // in the order they were reached
    std::vector<std::string> warnings_;

    std::string tmpFile(const char* ext) { return filepath::Join(tmp_, std::format("{}.{}", files_++, ext)).str(); }

    // The package's key with its chosen version, as its .nuspec spells the
    // ID if it was read.
    std::string keyOf(const std::string& lid) const {
        const std::string v = Normalize(chosen_.at(lid));
        auto n = nuspecs_.find({lid, v});
        const std::string id = n != nuspecs_.end() && !n->second.id.empty() ? n->second.id : ids_.at(lid);
        return id + "/" + v;
    }

    // The chain of packages that requires a package, from the definition's
    // entry down: A/1.0.0 > B/2.0.0 > C/1.5.0.
    std::string chain(const std::string& lid) const {
        std::vector<std::string> keys;
        std::set<std::string> seen;
        for (std::string at = lid; seen.insert(at).second;) {
            keys.push_back(chosen_.contains(at) ? keyOf(at) : ids_.at(at));
            auto p = parent_.find(at);
            if (p == parent_.end()) break;
            at = p->second;
        }
        std::string out;
        for (auto it = keys.rbegin(); it != keys.rend(); ++it) out += (out.empty() ? "" : " > ") + *it;
        return out;
    }

    std::optional<std::string> nuspec(const std::string& lid, const Version& v, const Nuspec** out) {
        const std::string norm = Normalize(v);
        if (auto it = nuspecs_.find({lid, norm}); it != nuspecs_.end()) {
            *out = &it->second;
            return std::nullopt;
        }
        const std::string key = ids_.at(lid) + "/" + norm;
        const std::string url = NuspecUrl(base_, ids_.at(lid), norm);
        auto data = Get(url, tmpFile("nuspec"), o_);
        if (auto* e = std::get_if<1>(&data)) return std::format("{}, required by {}: {}", key, chain(lid), *e);
        auto parsed = ParseNuspec(std::get<0>(data));
        if (auto* e = std::get_if<std::string>(&parsed)) return std::format("the .nuspec of {} isn't valid: {}", key, *e);
        *out = &nuspecs_.emplace(std::pair{lid, norm}, std::get<Nuspec>(std::move(parsed))).first->second;
        return std::nullopt;
    }

    std::variant<const std::vector<Version>*, std::string> versionList(const std::string& lid) {
        if (auto it = versions_.find(lid); it != versions_.end()) return &it->second;
        const std::string url = VersionsUrl(base_, ids_.at(lid));
        auto data = Get(url, tmpFile("json"), o_);
        if (auto* e = std::get_if<1>(&data)) return std::format("{}, required by {}: {}", ids_.at(lid), chain(lid), *e);
        gopp::json::Value v;
        if (gopp::json::Unmarshal(std::get<0>(data), &v) || !v.IsObject() || !v["versions"].IsArray()) {
            return std::format("the version list {} of {} isn't valid", url, ids_.at(lid));
        }
        std::vector<Version> list;
        for (const auto& x : v["versions"].AsArray()) {
            if (!x.IsString()) continue;
            if (auto p = ParseVersion(x.AsString().str())) list.push_back(*p);
        }
        std::sort(list.begin(), list.end(), [](const Version& a, const Version& b) { return Compare(a, b) < 0; });
        return &versions_.emplace(lid, std::move(list)).first->second;
    }

    // A range's lowest version: its inclusive lower bound, or the lowest
    // version of the feed's list within it (rule 4).
    std::variant<Version, std::string> lowest(const std::string& lid, const Request& r) {
        if (r.range.min && r.range.min_inclusive) return *r.range.min;
        auto list = versionList(lid);
        if (auto* e = std::get_if<std::string>(&list)) return *e;
        for (const auto& v : *std::get<0>(list)) {
            if (Satisfies(r.range, v)) return v;
        }
        return std::format("no version of {} in the feed satisfies the range {} that {} requests", ids_.at(lid), FormatRange(r.range), r.requester);
    }

    // One pass over the graph from the definition's packages with the
    // versions chosen so far; then each package's version is chosen anew
    // from the requests found. Repeated until nothing changes.
    std::optional<std::string> resolve() {
        auto base = BaseAddressOf(req_.source, tmpFile("json"), o_);
        if (auto* e = std::get_if<1>(&base)) return *e;
        base_ = std::get<0>(base);
        for (const auto& p : req_.packages) {
            auto spec = ParsePackageSpec(p);
            if (auto* e = std::get_if<std::string>(&spec)) return *e;
            const PackageSpec& s = std::get<PackageSpec>(spec);
            const std::string lid = Lower(s.id);
            auto v = ParseVersion(s.version);
            if (!v) return std::format("the entry \"{}\" has no exact version", p);
            ids_.emplace(lid, s.id);
            pinned_[lid] = *v;
            chosen_[lid] = *v;
            roots_.push_back(lid);
        }
        for (int round = 0;; ++round) {
            if (round == 100) return std::string("the versions of the packages don't settle after 100 passes over the graph");
            requests_.clear();
            reached_.clear();
            std::set<std::string> seen;
            std::deque<std::string> todo(roots_.begin(), roots_.end());
            while (!todo.empty()) {
                std::string lid = todo.front();
                todo.pop_front();
                if (!seen.insert(lid).second) continue;
                reached_.push_back(lid);
                const Nuspec* n = nullptr;
                if (auto e = nuspec(lid, chosen_.at(lid), &n)) return e;
                const std::string requester = keyOf(lid);
                for (const auto& d : DependenciesFor(*n, target_)) {
                    const std::string dl = Lower(d.id);
                    ids_.emplace(dl, d.id);
                    Request r;
                    if (!d.range.empty()) {
                        auto range = ParseRange(d.range);
                        if (!range) return std::format("{} requests {} in the range \"{}\", which isn't a version range", requester, d.id, d.range);
                        r.range = *range;
                    }
                    r.requester = requester;
                    requests_[dl].push_back(r);
                    if (!chosen_.contains(dl)) {
                        parent_[dl] = lid;
                        auto v = lowest(dl, r);
                        if (auto* e = std::get_if<std::string>(&v)) return *e;
                        chosen_[dl] = std::get<Version>(v);
                    }
                    todo.push_back(dl);
                }
            }
            // Each package's version from its requests.
            bool changed = false;
            for (const auto& lid : reached_) {
                if (pinned_.contains(lid)) continue;
                std::optional<Version> best;
                std::string by;
                for (const auto& r : requests_[lid]) {
                    auto v = lowest(lid, r);
                    if (auto* e = std::get_if<std::string>(&v)) return *e;
                    if (!best || Compare(std::get<Version>(v), *best) > 0) {
                        best = std::get<Version>(v);
                        by = r.requester;
                    }
                }
                if (!best) continue;
                // Its parent: the package whose request chose the version.
                for (const auto& other : reached_) {
                    if (chosen_.contains(other) && keyOf(other) == by) parent_[lid] = other;
                }
                if (Compare(*best, chosen_.at(lid)) != 0) {
                    chosen_[lid] = *best;
                    changed = true;
                }
            }
            if (!changed) break;
        }
        // Packages no longer reached keep no version.
        for (auto it = chosen_.begin(); it != chosen_.end();) {
            if (std::find(reached_.begin(), reached_.end(), it->first) == reached_.end()) it = chosen_.erase(it);
            else ++it;
        }
        std::sort(reached_.begin(), reached_.end());
        // Every request against the version chosen (rule 5).
        for (const auto& lid : reached_) {
            const Version& v = chosen_.at(lid);
            std::vector<const Request*> violated;
            for (const auto& r : requests_[lid]) {
                if (!Satisfies(r.range, v)) violated.push_back(&r);
            }
            if (violated.empty()) continue;
            const bool pinned = pinned_.contains(lid);
            const bool above = std::all_of(violated.begin(), violated.end(), [&](const Request* r) { return r->range.max && Compare(v, *r->range.max) >= 0; });
            if (pinned && above) {
                for (const Request* r : violated) {
                    warnings_.push_back(std::format("{} {}, which the toolchain's packages name, is above the range {} that {} requests for it", keyOf(lid),
                                                    Normalize(v), FormatRange(r->range), r->requester));
                }
                continue;
            }
            std::string ranges;
            for (const auto& r : requests_[lid]) {
                ranges += std::format("{}{} requested by {}", ranges.empty() ? "" : ", ", FormatRange(r.range), r.requester);
            }
            if (pinned) ranges += std::format(", and {} named by the toolchain's packages", Normalize(v));
            return std::format("{}: no one version satisfies the ranges {}; the version chosen, {}, doesn't satisfy each", ids_.at(lid), ranges, Normalize(v));
        }
        return std::nullopt;
    }

    // Why a package's assets don't serve the target framework: the
    // frameworks it has assets for; nothing if they serve it, or it has no
    // assets of lib/ and ref/ (rule 6).
    std::optional<std::string> assetsMissing(const std::vector<std::string>& entries) const {
        for (const char* folder : {"ref", "lib"}) {
            auto fws = AssetFrameworks(entries, folder);
            if (fws.empty()) continue;
            if (AssetsFor(entries, folder, target_)) return std::nullopt;
            std::string names;
            for (const auto& f : fws) names += (names.empty() ? "" : ", ") + (f.empty() ? std::string(folder) + "/ itself" : f);
            return std::format("it has {}/ assets for {} only", folder, names);
        }
        return std::nullopt;
    }
};

}  // namespace

LockOutcome LockToolchain(const LockRequest& req, const std::string& tmp, const download::Options& o) { return Resolver(req, tmp, o).Run(); }

}  // namespace jolt::dotnet
