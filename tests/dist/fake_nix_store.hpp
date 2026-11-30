// A Nix store a test controls (DIST-005): what it holds, which store paths
// its binary cache can't realise, and the roots the worker keeps, with the
// realisations it was asked for. It holds nothing until a test says so or
// realises it, so preparing an environment realises its whole closure.
#pragma once

#include "dist/nix_store.hpp"

#include <gopp/sync.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace jolt::testing {

struct FakeNixStore : dist::NixStore {
    gopp::sync::Mutex mu;
    std::set<std::string> valid, rooted, unrealisable, deleted;
    int realisations = 0;  // calls of Realise with store paths to realise
    std::vector<std::string> realised;

    std::variant<std::vector<std::string>, std::string> Missing(const std::vector<std::string>& names) override {
        std::lock_guard g(mu);
        std::vector<std::string> out;
        for (const auto& n : names) {
            if (!valid.contains(n)) out.push_back(n);
        }
        return out;
    }
    std::optional<Failure> Realise(const std::vector<std::string>& names) override {
        std::lock_guard g(mu);
        if (names.empty()) return std::nullopt;
        ++realisations;
        for (const auto& n : names) {
            if (unrealisable.contains(n)) return Failure{n, "error: some substitutes for the outputs of derivation failed to build"};
        }
        for (const auto& n : names) {
            valid.insert(n);
            realised.push_back(n);
        }
        return std::nullopt;
    }
    std::optional<std::string> AddRoots(const std::vector<std::string>& names) override {
        std::lock_guard g(mu);
        for (const auto& n : names) rooted.insert(n);
        return std::nullopt;
    }
    void RemoveRoot(const std::string& name) override {
        std::lock_guard g(mu);
        rooted.erase(name);
    }
    void Delete(const std::string& name) override {
        std::lock_guard g(mu);
        valid.erase(name);
        deleted.insert(name);
    }
    std::vector<std::string> Rooted() override {
        std::lock_guard g(mu);
        return {rooted.begin(), rooted.end()};
    }
    int Realisations() {
        std::lock_guard g(mu);
        return realisations;
    }

    // DIST-005: what it imported (by name, with its NAR's content), the
    // derivations it was given, those it built and the store paths that
    // building each produces, and whether its user is trusted.
    std::map<std::string, std::string> imported;
    std::map<std::string, std::string> derivations;
    std::vector<std::string> built;
    std::map<std::string, std::vector<std::string>> outputs;  // by derivation
    std::optional<bool> trusted = true;

    std::optional<Failure> Import(const std::string& name, const std::filesystem::path& nar, const std::vector<std::string>& references) override {
        std::lock_guard g(mu);
        for (const auto& r : references) {
            if (r != name && !valid.contains(r)) return Failure{name, "error: cannot add path because it references an invalid path " + r};
        }
        std::ifstream in(nar, std::ios::binary);
        std::stringstream ss;
        ss << in.rdbuf();
        imported[name] = ss.str();
        valid.insert(name);
        return std::nullopt;
    }
    std::optional<Failure> AddDerivations(const std::vector<ident::NixDerivation>& drvs) override {
        std::lock_guard g(mu);
        for (const auto& d : drvs) {
            derivations[d.name] = d.content;
            valid.insert(d.name);
        }
        return std::nullopt;
    }
    std::optional<Failure> Build(const std::vector<std::string>& drvs) override {
        std::lock_guard g(mu);
        for (const auto& d : drvs) {
            if (!derivations.contains(d)) return Failure{d, "error: path '/nix/store/" + d + "' is not valid"};
            built.push_back(d);
            for (const auto& o : outputs[d]) valid.insert(o);
        }
        return std::nullopt;
    }
    std::optional<bool> Trusted() override {
        std::lock_guard g(mu);
        return trusted;
    }
};

}  // namespace jolt::testing
