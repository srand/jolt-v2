// The primitive http.put (PUBLISH-001): one PUT request that uploads a
// file a build produced, which Jolt sends itself, without a command or a
// sandbox. Like oci.push (DOCKER-003), a job of it is never looked up in a
// cache and publishes nothing: it runs in every build that needs it.
#pragma once

#include "cxx/primitives.hpp"
#include "download/download.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::publish {

// Whether kind is http.put or github.release (publish/github.hpp).
bool IsPrimitive(const std::string& kind);

// http.put's fields, typed like params.
const std::vector<cxx::FieldDecl>& Fields();

// A field's value that can't be used, and why.
struct FieldError {
    std::string field;  // the field, or the header for a credential header
    std::string message;
};

// An http.put job's fields, checked.
struct PutJob {
    dsl::Value file;  // the file to upload
    std::string url;  // as given
    // Where the file goes: url followed by the file's name, percent-encoded,
    // if url ends with /; else url.
    std::string target;
    std::vector<std::pair<std::string, std::string>> headers;  // as written
    std::string secret;                                        // the secret's name, or ""
    std::string auth = "bearer";                               // bearer, basic or token
    std::string username;
    std::vector<std::int64_t> status = {200, 201, 204};
    std::int64_t retries = 3;
};

// The job the fields describe, or the first field that can't be used
// (PUBLISH-001 rule 9). names gives the name messages call a field by: the
// rule param that sets it, as http.url (DSL-008); by default the field's
// own.
std::variant<PutJob, FieldError> Check(const cxx::FieldValues& fields, const std::string& task,
                                       const std::function<std::string(const std::string&)>& names = {});

// The last part of a path: the file's name.
std::string FileName(const std::string& path);

// What its fingerprint covers besides its kind, its file and the
// fingerprint of the job that produces it: one (name, value) per field,
// headers sorted by lower-cased name; the secret's name, never a value
// (PUBLISH-001 rule 10, IDENT-INV-001).
std::vector<std::vector<std::string>> Influences(const PutJob& j);

// The value of the Authorization header that sends a secret's value as
// auth says (PUBLISH-001 rule 8, as DOWNLOAD-003 rule 2 sends a
// credential): "Bearer <value>", "Basic <base64 of username:value>" or
// "<value>".
std::string Authorization(const std::string& auth, const std::string& username, const std::string& value);

// What a successful upload answered.
struct Uploaded {
    int status = 0;
};

// Sends the file with one PUT request to j.target, with authorization as
// its Authorization header if it isn't empty, retrying a transient failure
// up to j.retries times after o.waits (then their last before each further
// attempt). A redirect isn't followed. An error names the URL, the status
// and, for 401 and 403, the secret; every occurrence of each of redact in
// it is ****.
std::variant<Uploaded, std::string> Put(const PutJob& j, const std::string& file, const std::string& authorization,
                                        const std::vector<std::string>& redact, const download::Options& o);

}  // namespace jolt::publish
