// A Nix store a test controls (DIST-005): what it holds, which store paths
// its binary cache can't realise, and the roots the worker keeps, with the
// realisations it was asked for. It holds nothing until a test says so or
// realises it, so preparing an environment realises its whole closure.
#pragma once

#include "dist/nix_store.hpp"

#include <gopp/sync.hpp>

#include <mutex>
#include <set>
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
};

}  // namespace jolt::testing
