// The primitive git (DOWNLOAD-002): a git repository checked out at a
// pinned commit, with its submodules, by the machine's git run with a
// configuration of Jolt's own. Like http (DOWNLOAD-001), it executes no
// command of the recipe and runs in no sandbox.
#pragma once

#include "cxx/primitives.hpp"
#include "download/credentials.hpp"
#include "download/progress.hpp"

#include <gopp/context.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::git {

// Its fields, typed like params.
const std::vector<cxx::FieldDecl>& Fields();

// A field's value that can't be used, and why.
struct FieldError {
    std::string field;
    std::string message;
};

// A git job's fields, checked.
struct Job {
    std::string url;  // https:// without credentials, or ssh (DOWNLOAD-003 rule 3)
    std::string rev;  // a full commit id: 40 or 64 lower-case hexadecimal characters
    bool submodules = false;
    std::int64_t depth = 1;  // 0: all of the history
    std::string reference;   // a local repository to borrow objects from, if it exists
    bool lfs = false;
    std::vector<std::string> sparse;  // directories to check out; all if empty
    // Keeps the checkout's own .git directory: ADD --keep-git-dir of a
    // Dockerfile (DOCKER-005); never set for rule.git.
    bool keep_git = false;
};

// The job the fields describe, or the first field that can't be used.
// names gives the name messages call a field by: the rule param that sets
// it, as git.rev (DSL-008); by default the field's own.
std::variant<Job, FieldError> Check(const cxx::FieldValues& fields, const std::string& task,
                                    const std::function<std::string(const std::string&)>& names = {});

// Its outputs, relative to ${out}: tree/.
std::vector<std::string> Outputs(const Job& j);

// What its fingerprint covers besides the format version, kind, salt and
// taint: url, rev, submodules, lfs and sparse; not depth or reference,
// which change how the commit is fetched but not what is checked out.
std::vector<std::vector<std::string>> Influences(const Job& j);

// Why url isn't an absolute https:// URL without a user name or password,
// or an ssh URL, ssh://[user@]host[:port]/path or [user@]host:path, without
// a password (DOWNLOAD-003 rule 3); nothing if it is one.
std::optional<std::string> UrlProblem(const std::string& url);

// url for messages: a user name and password it holds replaced with ***.
std::string Redacted(const std::string& url);

// A submodule's URL from .gitmodules, relative ones ("./x", "../x")
// resolved against the URL of the repository that records it, as git
// does; an error if a relative one climbs above its host.
std::variant<std::string, std::string> SubmoduleUrl(const std::string& base, const std::string& url);

// Why a submodule's path, as its superproject's tree records it, can't be
// checked out: absolute, empty, or with an empty, ".", ".." or ".git" part.
std::optional<std::string> SubmodulePathProblem(const std::string& path);

// The pattern of a non-cone sparse-checkout file that selects the
// directory entry and everything below it, and nothing else.
std::string SparsePattern(const std::string& entry);

// How git is run.
struct Options {
    // Environment variables given to git besides its own, as a test's
    // GIT_SSL_CAINFO that trusts its server.
    std::vector<std::pair<std::string, std::string>> env;
    // Told the bytes git writes to the repositories' object stores and LFS
    // objects while it fetches and checks out, for a transfer line
    // (ENGINE-006 rule 26); none if null.
    std::shared_ptr<download::Progress> progress;
    // Stops the checkout once done, as a second interrupt does (ENGINE-003
    // rule 10): git, and the programs it started, are killed at once, and
    // no other git command runs. Never if null.
    gopp::ptr<gopp::context::Context> ctx;
    // The credentials of the machine (DOWNLOAD-003 rules 2 and 3): the
    // repository and each submodule is fetched with the credential of its
    // own URL's host. An https credential reaches git as
    // http.<scheme://host[:port]/>.extraHeader in its environment
    // (GIT_CONFIG_COUNT), never on a command line or in a file; an ssh one
    // as a private key file only its owner can read, the entry's host key as
    // the only known host, and the machine's ssh. None: no credentials, and
    // no ssh URL can be fetched.
    std::shared_ptr<download::Credentials> credentials;
};

// The programs a checkout runs, found on the machine that runs the job.
struct Programs {
    std::string git;
    std::optional<std::string> lfs;            // git-lfs, when the job fetches LFS objects
    std::optional<std::string> ssh;            // ssh, for ssh URLs (DOWNLOAD-003 rule 3)
    std::string path;                          // the PATH git and git-lfs get
};

// The environment git runs with: none of this process's but the proxies
// and the TLS trust of inherited (this process's environment, as
// NAME=value), and
// PATH, a home directory of its own, no system or user configuration and
// no prompts.
std::vector<std::pair<std::string, std::string>> Environment(const Programs& p, const std::string& home,
                                                             const std::string& tmp, const std::vector<std::string>& inherited,
                                                             const Options& o);

// The -c options every git command of a checkout runs with: no hooks, no
// credential helper, core.autocrlf off, https:// and ssh as the only transports,
// and no filters but Git LFS's, with lfs.
std::vector<std::string> ConfigArgs(const Programs& p, bool lfs);

// Checks the repository out at j.rev into tree, which must not exist, with
// its submodules if j.submodules, and without .git directories or files
// (but its own .git with j.keep_git);
// tmp is an empty directory for its work. An error names the url, the rev
// and git's message, or the submodule. git runs in a process group of its
// own, which a terminal's Ctrl-C doesn't reach (ENGINE-003).
std::optional<std::string> Checkout(const Job& j, const Programs& p, const std::string& tmp, const std::string& tree,
                                    const Options& o);

}  // namespace jolt::git
