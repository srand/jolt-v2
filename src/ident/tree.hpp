// The identity of a toolchain that is a directory tree outside the Nix
// store (IDENT-001 rules 4 and 15): a go toolchain's GOROOT (GO-001), a
// rust toolchain's sysroot (RUST-001). Shared by src/ident/go.cpp and
// src/ident/rust.cpp.
#pragma once

#include "ident/fingerprint.hpp"
#include "ident/index.hpp"

#include <gopp/errors.hpp>

#include <functional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::ident {

// Absolute, with every link resolved; or the error.
std::pair<std::string, gopp::error> CanonicalPath(const std::string& p);

// strerror's message for a system call's error, or the error's text.
std::string ErrorMessage(const gopp::error& err);

// The identity of the tree below root: head encodes what comes first (the
// toolchain's kind and version), then the content hash of every file
// below root, each with its path relative to root and whether it is
// executable. A symbolic link counts by its target and, when it leads to a
// file or directory, by the files it leads to, under their paths through
// the link. index hashes each file only when its size or modification time
// changed (IDENT-001 rule 13). dirs, if given, gets root and the
// directories outside it that its links lead to, which a job may read
// (SANDBOX-001 rule 3). what names the toolchain and root_name its root in
// errors: "the go toolchain", "GOROOT". An error names a file that can't be
// read. A directory whose name skip_dir accepts, if given, isn't walked and
// doesn't count: a python toolchain's site-packages (PYTHON-001).
std::variant<Digest, std::string> TreeIdentity(const std::string& root, WorkspaceIndex& index, std::vector<std::string>* dirs,
                                               const std::string& what, const std::string& root_name,
                                               const std::function<void(Encoder&)>& head,
                                               const std::function<bool(const std::string&)>& skip_dir = {});

}  // namespace jolt::ident
