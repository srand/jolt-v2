// The primitive github.release (PUBLISH-001 rules 5 to 7): a GitHub
// release, created if its tag has none, and its assets attached, through
// GitHub's REST API, which Jolt uses itself, without a command or a
// sandbox. Like http.put, a job of it is never looked up in a cache and
// publishes nothing: it runs in every build that needs it.
#pragma once

#include "cxx/primitives.hpp"
#include "download/download.hpp"
#include "publish/put.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::publish {

// Whether kind is github.release.
bool IsRelease(const std::string& kind);

// Its fields, typed like params.
const std::vector<cxx::FieldDecl>& ReleaseFields();

// A github.release job's fields, checked.
struct ReleaseJob {
    std::string repo;  // <owner>/<name>
    std::string tag;
    std::string name;  // the release's title: the tag if empty
    std::string notes;
    std::string target;  // "" for the repository's default branch
    bool draft = false;
    bool prerelease = false;
    std::vector<dsl::Value> assets;  // in the order of the list
    bool replace = false;
    std::string secret = "github_token";
    std::string api = "https://api.github.com";  // without a trailing /
};

// The job the fields describe, or the first field that can't be used
// (PUBLISH-001 rule 9). names gives the name messages call a field by, as
// for Check.
std::variant<ReleaseJob, FieldError> CheckRelease(const cxx::FieldValues& fields, const std::string& task,
                                                  const std::function<std::string(const std::string&)>& names = {});

// What its fingerprint covers besides its kind, its assets and the
// fingerprints of the jobs that produce them: one (name, value) per field;
// the secret's name, never a value (PUBLISH-001 rule 10, IDENT-INV-001).
std::vector<std::vector<std::string>> Influences(const ReleaseJob& j);

// What a successful job did (rule 6).
struct Released {
    std::string html_url;
    int uploaded = 0;
    int replaced = 0;
    int kept = 0;
};

// Finds or creates the release and attaches files, the local copies of
// j.assets in their order, with token in "Authorization: Bearer" on each
// request (rule 8). Each request is retried as Put retries (rule 7, with
// retries = 3), after o.waits; a 403 or 429 that gives a time to wait is
// retried after it if it is at most 60 s. An error names the repository,
// the tag, the request's URL and the status; every occurrence of each of
// redact and of token in it is ****. log, if set, is told each request.
std::variant<Released, std::string> Release(const ReleaseJob& j, const std::vector<std::string>& files, const std::string& token,
                                            const std::vector<std::string>& redact, const download::Options& o,
                                            const std::function<void(const std::string&)>& log = {});

}  // namespace jolt::publish
