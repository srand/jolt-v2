// The primitive http (DOWNLOAD-001): one GET or POST, whose response body
// is checked against its SHA-256 and kept as a file or unpacked by Jolt.
// It executes no command and runs in no sandbox.
#pragma once

#include "cxx/primitives.hpp"
#include "download/credentials.hpp"
#include "download/progress.hpp"

#include <gopp/context.hpp>
#include <gopp/net/http.hpp>
#include <gopp/time.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::download {

// Its fields, typed like params.
const std::vector<cxx::FieldDecl>& Fields();

// A field's value that can't be used, and why.
struct FieldError {
    std::string field;  // the field, or the header for a credential header
    std::string message;
};

// An http job's fields, checked.
struct Job {
    std::string method;  // GET or POST
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;  // as written
    std::string body;
    std::string redirect;  // follow or error
    std::string sha256;
    bool extract = true;
    std::int64_t strip = 0;
    std::string filename;  // as given, or the last segment of url's path
};

// The job the fields describe, or the first field that can't be used.
// names gives the name messages call a field by: the rule param that sets
// it, as http.extract (DOWNLOAD-001, DSL-008); by default the field's own.
std::variant<Job, FieldError> Check(const cxx::FieldValues& fields, const std::string& task,
                                    const std::function<std::string(const std::string&)>& names = {});

// Its outputs, relative to ${out}: tree/ when it unpacks; else file/<filename>,
// then file/.
std::vector<std::string> Outputs(const Job& j);

// What its fingerprint covers besides the format version, kind, salt and
// taint: one (name, value) per field, headers sorted by lower-cased name.
std::vector<std::vector<std::string>> Influences(const Job& j);

// How requests are sent.
struct Options {
    // Sends each request; a transport that doesn't ask for compression if null.
    gopp::ptr<gopp::http::RoundTripper> transport;
    // The waits before each retry (DOWNLOAD-001).
    std::vector<gopp::time::Duration> waits = {1 * gopp::time::Second, 4 * gopp::time::Second, 10 * gopp::time::Second};
    // How long it may receive no data before the attempt fails.
    gopp::time::Duration idle = 60 * gopp::time::Second;
    // Told the bytes of the response bodies as they come, for a transfer
    // line (ENGINE-006 rule 26); none if null.
    std::shared_ptr<Progress> progress;
    // The response body's size, when the response gives it, is the
    // transfer's total: the job downloads this one file.
    bool sized = false;
    // Stops the transfer once done, as a second interrupt does (ENGINE-003
    // rule 10): the request in progress ends at once, and none is sent or
    // retried after it. Never if null.
    gopp::ptr<gopp::context::Context> ctx;
    // The credentials of the machine (DOWNLOAD-003), for the downloads of
    // its rule 2: each request, and each redirect, carries the credential
    // of its own URL's host, if there is one; a missing secret fails the
    // request, and a 401 or 403 answer fails it with RefusedError. None for
    // other downloads, which send none.
    std::shared_ptr<Credentials> credentials;
};

// The transport of Jolt's own requests when Options gives none: it asks
// for no compression, and goes through the proxy of HTTP_PROXY (http://),
// HTTPS_PROXY (https://) and NO_PROXY, or their lower-case forms, in this
// process's environment, read now: the client's or the worker's
// (DOWNLOAD-001 rule 18, PUBLISH-001 rule 2), as go++'s
// httpproxy::FromEnvironment reads them. Not in any fingerprint.
gopp::ptr<gopp::http::Transport> NewTransport();

// o.ctx, or Background if it is null.
gopp::ptr<gopp::context::Context> ContextOf(const Options& o);

// Whether o.ctx is done: the transfer was stopped.
bool Stopped(const Options& o);

// Waits d, before a retry; false, at once, if o.ctx is done meanwhile.
bool Wait(const Options& o, gopp::time::Duration d);

// rt's response to req, as RoundTrip gives it, and ended at once when
// req's context is done: the wait for the response with the context's
// error, a read of its body with an error, as its body is then closed.
// go++'s HTTP/1 transport only takes the context's deadline. req's context
// must be done once the caller has finished with the response, as that of
// context::WithCancel whose cancel runs then.
std::pair<gopp::ptr<gopp::http::Response>, gopp::error> RoundTrip(const gopp::ptr<gopp::http::RoundTripper>& rt,
                                                                   const gopp::ptr<gopp::http::Request>& req);

// Sends the request, following redirects as j.redirect says, retrying
// transient failures, with the credential of o.credentials for each URL, and writes the response body to file once its
// SHA-256 matches; any body if j.sha256 is empty, as for a page Jolt
// reads (PYTHON-001). An error names the url.
std::optional<std::string> Fetch(const Job& j, const std::string& file, const Options& o);

// Unpacks file into dir after the format filename's extension names,
// dropping strip leading path parts. Symbolic links stay links with the
// archive's targets, which must name a file or directory of the tree
// (CACHE-004); hard links become copies of what they name. The archive's
// directories are created, its empty ones kept empty (CACHE-005). An error names
// the entry, the link or the format.
std::optional<std::string> Unpack(const Job& j, const std::string& file, const std::string& dir);

// An entry of an archive, as Entries lists it.
struct Entry {
    std::string name;  // as the archive names it
    bool directory = false;
};

// The entries of file, in the format filename's extension names, without
// unpacking or checking them; an error names the format.
std::variant<std::vector<Entry>, std::string> Entries(const Job& j, const std::string& file);

// The one top-level directory below which every entry lies, as in a source
// archive of a git hosting service, or nothing: entries' paths are split at
// "/", without empty and "." parts; ".." is never that directory.
std::optional<std::string> TopDirectory(const std::vector<Entry>& entries);

}  // namespace jolt::download
