// The local store paths of a build's Nix environment (DIST-005): those that
// neither the shared cache holds nor a substituter of the client's Nix
// configuration offers, such as a toolchain the workspace's shell builds
// from source. Before a --remote build is submitted, the client finds them
// and marks them in the exported closure (StorePath.local). With a token
// that may write to the shared cache it uploads each one: its NAR, as
// nix-store --dump writes it, as an object of the object store, and its
// record (contracts/cache.proto PutNixPaths). Otherwise, or for those whose
// upload failed, it exports the derivations that produce them, with the
// closure of derivations they need (NixEnvironment.derivations), for the
// workers to build. The input sources of those derivations that no cache
// has, such as the store path of src = ./tools, are uploaded the same way
// with a ci or worker token, and otherwise pushed to the object store under
// the build id and sent as records (NixEnvironment.sources).
//
//     dist::NixExportOptions o{.cache = client, .build = id, .may_write = true, .client = env};
//     auto exported = dist::ExportNixEnvironment(env, o);   // or the error that fails the build
#pragma once

#include "cache/client.hpp"
#include "download/download.hpp"
#include "ident/nix.hpp"

#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dist {

struct NixExportOptions {
    // The shared cache; none if it can't be used, so that no store path is
    // held there and none is uploaded.
    cache::Client* cache = nullptr;
    cache::BuildId build{};  // the NAR objects it uploads are protected for it
    bool may_write = false;  // a ci or worker token (SEC-001)
    // The client's environment: its PATH finds nix-store and nix, which
    // run with it.
    ident::EnvVars client;
    // Where NARs are dumped before they are uploaded; removed again.
    std::filesystem::path tmp;
    // Of names, those that a substituter of the client's Nix configuration
    // offers; NixSubstitutersOf and OfferedBySubstituters if unset. Tests
    // give their own.
    std::function<std::set<std::string>(const std::vector<std::string>& names)> substituted;
    // How narinfo files are asked for over http(s).
    download::Options http;
    // A warning for the user, such as a failed upload; lines for the
    // build's debug level.
    std::function<void(const std::string&)> warn, debug;
};

struct NixExport {
    ident::NixEnvironment environment;  // with its local store paths marked, derivers, derivations and sources
    std::vector<std::string> local;     // the names of its local store paths
    std::vector<std::string> uploaded;  // those uploaded to the shared cache now
    // The input sources of the derivations of its local store paths that
    // neither cache has (rule 24); those of them uploaded to the shared
    // cache now; and those pushed to the object store under the build id
    // instead, whose records are environment.sources.
    std::vector<std::string> local_sources, sources_uploaded, pushed;
};

// The environment to export: env with its local store paths marked, each
// uploaded or else given its derivation, and the local input sources of
// those derivations uploaded or else pushed to the object store (DIST-005
// rules 18-20 and 24); however large the derivations, they are sent in
// batches (rule 23). An error, which fails the build before it starts, if
// the derivations can't be read.
std::variant<NixExport, std::string> ExportNixEnvironment(const ident::NixEnvironment& env, const NixExportOptions& o);

// The substituters of the client's Nix configuration, as nix config show
// substituters prints them, with the nix next to the nix-store of the
// client's PATH; none if it can't be asked.
std::vector<std::string> NixSubstitutersOf(const ident::EnvVars& client);

// Of names, those one of the substituters offers, as nix path-info --store
// <substituter> --json reports, which keeps what it learns in Nix's own
// cache of narinfos; for an http(s):// or file:// substituter, whether its
// <hash>.narinfo exists if nix path-info can't be run. Batched, and in
// parallel; a substituter that can't be asked offers nothing, and one that
// isn't a store URL (the local store) isn't asked.
std::set<std::string> OfferedBySubstituters(const std::vector<std::string>& substituters, const std::vector<std::string>& names,
                                            const ident::EnvVars& client, const download::Options& http = {});

// Of names, those that nix path-info --json's output says the store
// has: an object by store path, null for one it doesn't have (Nix 2.19 and
// later), or a list whose entries without "valid": false it has; nothing
// if it is neither.
std::optional<std::set<std::string>> PathInfoOffers(std::string_view json, const std::vector<std::string>& names);

// The exported derivations' and the environment's estimated size in an
// OpenBuild (DIST-004), with what the environment adds to it.
std::size_t ExportedSize(const ident::NixEnvironment& env);

}  // namespace jolt::dist
