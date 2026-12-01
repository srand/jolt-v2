// A worker's Nix store (DIST-005): which store paths it holds, realising
// those of a build's Nix environment from the Nix binary caches of
// worker.conf (DIST-002), and the garbage-collector roots the worker keeps
// for them, within its Nix store size limit, least recently used first.
//
// NixStore is the store itself, through nix-store (SystemNixStore); tests
// give their own. NixRoots is what the worker decides: what to realise and
// root when it prepares an environment, and what to evict. Local store
// paths of an environment come from the shared cache (NixPathSource),
// imported once their NAR hash checks, or are built from the derivations
// the client exported.
#pragma once

#include "cache/client.hpp"
#include "ident/nix.hpp"

#include <gopp/sync.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dist {

class NixStore {
public:
    virtual ~NixStore() = default;
    // Of the store paths names (by name, such as 9w3fk2-cmake-3.30.5), those
    // the store doesn't hold; an error if the store can't be asked.
    virtual std::variant<std::vector<std::string>, std::string> Missing(const std::vector<std::string>& names) = 0;
    // A store path that couldn't be realised, if it is known, and why.
    struct Failure {
        std::string store_path;
        std::string error;
    };
    // Realises the store paths names, with nix-store --realise; nothing once
    // the store holds them all.
    virtual std::optional<Failure> Realise(const std::vector<std::string>& names) = 0;
    // Makes each of names a garbage-collector root of the worker's.
    virtual std::optional<std::string> AddRoots(const std::vector<std::string>& names) = 0;
    // No longer a root of the worker's.
    virtual void RemoveRoot(const std::string& name) = 0;
    // Has Nix delete the store path, unless another root keeps it.
    virtual void Delete(const std::string& name) = 0;
    // The store paths the worker's roots keep, by name.
    virtual std::vector<std::string> Rooted() = 0;
    // Imports a store path from its NAR (a file), with the store paths it
    // references, which the store holds (nix-store --import).
    virtual std::optional<Failure> Import(const std::string& name, const std::filesystem::path& nar, const std::vector<std::string>& references) = 0;
    // Adds derivation files to the store (nix-store --import), after
    // realising from the caches the sources they name that it doesn't hold.
    virtual std::optional<Failure> AddDerivations(const std::vector<ident::NixDerivation>& drvs) = 0;
    // Builds the derivations, by name, with nix-store --realise, the
    // caches substituting their inputs.
    virtual std::optional<Failure> Build(const std::vector<std::string>& drvs) = 0;
    // Whether this user may import and build: a single-user Nix, or a
    // user the Nix daemon trusts (trusted-users); nothing if it can't tell.
    virtual std::optional<bool> Trusted() = 0;
};

// Where a worker gets the store paths of an environment that clients
// uploaded (DIST-005): the shared cache.
class NixPathSource {
public:
    virtual ~NixPathSource() = default;
    // The records of those of names it holds; an error if it can't be asked.
    virtual std::variant<std::vector<cache::NixPathRecord>, std::string> Records(const std::vector<std::string>& names) = 0;
    // Writes the NAR of a record to file; an error.
    virtual std::optional<std::string> Fetch(const cache::NixPathRecord& r, const std::filesystem::path& file) = 0;
};

// The shared cache, through c.
std::unique_ptr<NixPathSource> SharedCacheNixPaths(cache::Client& c);

// The store at /nix/store, through nix-store: roots are symbolic links in
// roots_dir, registered with Nix as indirect roots (nix-store --add-root);
// store paths are realised from caches, which replace the substituters of
// Nix's configuration if there are any (DIST-002).
std::shared_ptr<NixStore> SystemNixStore(std::filesystem::path roots_dir, std::vector<std::string> caches);

// What nix-store --export writes for one store path whose NAR is nar
// (bytes), and what nix-store --import reads: the stream's opening, the
// NAR, and its closing, with the path's references and no deriver or
// signature; the stream's end follows the last path (ExportEnd).
std::string ExportStart();
std::string ExportClose(const std::string& name, const std::vector<std::string>& references);
std::string ExportEnd();
// The NAR of a regular file of content, as nix-store --dump writes it.
std::string RegularFileNar(std::string_view content);
// The store paths a derivation (.drv, in ATerm) references, by name: its
// input derivations and input sources; nothing if it can't be parsed.
std::optional<std::vector<std::string>> DerivationReferences(std::string_view drv);
// Its input sources alone, by name, sorted; nothing if it can't be parsed.
std::optional<std::vector<std::string>> DerivationInputSources(std::string_view drv);

// Whether nix store info's output says the daemon trusts the user
// ("Trusted: 1"); nothing if it doesn't say.
std::optional<bool> TrustedIn(std::string_view store_info);

// The Nix store size limit's default (DIST-002): 10% of the file system
// that holds /nix/store, at most 100 GiB.
std::uint64_t DefaultNixStoreSize();

class NixRoots {
public:
    using Now = std::function<std::chrono::system_clock::time_point()>;
    // state keeps each rooted store path's NAR size and when it was last
    // used, across restarts; limit is the most NAR size it roots.
    NixRoots(std::shared_ptr<NixStore> store, std::filesystem::path state, std::uint64_t limit, Now now = {});

    // What preparing an environment realised (AttemptRunning.realised).
    struct Realised {
        // From the Nix binary caches: for the measured throughput.
        std::uint64_t bytes = 0;    // NAR size
        std::uint64_t objects = 0;  // store paths
        std::uint64_t ms = 0;
        bool rooted = false;  // it rooted store paths, rather than finding them all rooted
        std::uint64_t imported = 0;  // store paths from the shared cache
        std::uint64_t built = 0;     // store paths built from their derivations
    };
    // Whether every store path of the environment's closure is rooted: it
    // is prepared, and needs nothing realised.
    bool Holds(const ident::NixEnvironment& env);
    // Prepares the environment: realises the store paths of its closure
    // that the store doesn't hold, roots those not rooted yet, and evicts
    // what is over the limit. Each store path of it is used now.
    //
    // A store path that source holds is imported from it once its NAR
    // matches the NAR hash and size of its record, and one that doesn't
    // match is a store path it can't realise; the others are realised
    // from the Nix binary caches, and a local store path with a derivation
    // that no cache has is built from it (DIST-005).
    std::variant<Realised, NixStore::Failure> Prepare(const ident::NixEnvironment& env, NixPathSource* source = nullptr);
    // A job that needs the environment is staged: its store paths are used
    // now, and aren't evicted until Release.
    void Acquire(const ident::NixEnvironment& env);
    void Release(const ident::NixEnvironment& env);
    // The names of the store paths it roots (RegisterWorker.store_paths).
    std::vector<std::string> Names();
    // Their total NAR size.
    std::uint64_t Total();

private:
    struct Entry {
        std::uint64_t nar_size = 0;
        std::chrono::system_clock::time_point used{};
    };
    std::shared_ptr<NixStore> store_;
    std::filesystem::path state_;
    std::uint64_t limit_;
    Now now_;
    gopp::sync::Mutex prepare_;  // one preparation at a time
    gopp::sync::Mutex mu_;       // what follows
    std::map<std::string, Entry> rooted_;
    std::map<std::string, int> in_use_;  // by store path, including those not yet rooted

    void save();     // with mu_ held
    void evict();    // with mu_ held
};

}  // namespace jolt::dist
