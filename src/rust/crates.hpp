// The primitive rust.crates (RUST-003): Jolt itself fetches the .crate
// file of every package Cargo.lock locks from crates.io, checks it against
// its checksum, and unpacks it in the layout of cargo vendor, which cargo
// build and cargo test jobs read as a source replacement for crates.io with
// the network off (RUST-001, RUST-002). It executes no command and runs in
// no sandbox; no job gets network access.
#pragma once

#include "cxx/primitives.hpp"
#include "download/download.hpp"
#include "rust/cargo.hpp"

#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::rust {

// A field's value that can't be used, and why.
struct FieldError {
    std::string field;
    std::string message;
};

// A rust.crates job's fields, checked: the workspace directory of
// Cargo.lock, "" for the root.
struct CratesJob {
    std::string workspace;
};
std::variant<CratesJob, FieldError> CheckCrates(const cxx::FieldValues& fields, const std::string& task,
                                                const std::function<std::string(const std::string&)>& names = {});

// Its declared input, a workspace path: Cargo.lock.
std::string CratesInput(const CratesJob& j);

// Its outputs, relative to ${out}: the crates, crates/.
std::vector<std::string> CratesOutputs();

// Fetches every crate from crates.io into dir in the layout of cargo
// vendor: <name>-<version>/ with the crate's files and its
// .cargo-checksum.json. tmp is for downloads. An error names the crate, its
// version and the reason: both checksums for a mismatch, the status or
// error for a registry that can't be reached or answers with an error
// (RUST-003). base_url is crates.io's (CratesURL); o sends the requests.
std::optional<std::string> FetchCrates(const std::vector<Crate>& crates, const std::string& dir, const std::string& tmp, const download::Options& o,
                                       const std::string& base_url = CratesURL);

}  // namespace jolt::rust
