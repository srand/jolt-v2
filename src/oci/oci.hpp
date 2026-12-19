// The primitives oci.pull (DOCKER-002), oci.push (DOCKER-003) and
// oci.build (DOCKER-001, src/oci/build.hpp), which Jolt runs itself,
// without a command or a sandbox, as it runs http (DOWNLOAD-001; ADR-0018):
// it talks to registries with the OCI distribution API over HTTPS. A pulled
// or built image is published as an OCI image archive; a push uploads an
// archive's image under references and never publishes anything.
#pragma once

#include "cxx/primitives.hpp"
#include "download/download.hpp"

#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::oci {

// oci.pull, oci.push or oci.build.
bool IsPrimitive(const std::string& kind);

// Whether a job of this kind is never looked up in a cache and never
// publishes an artifact, but runs in every build that needs it: oci.push
// (DOCKER-003), and http.put and github.release (PUBLISH-001 rule 2), which upload as it does.
bool NeverCached(const std::string& kind);

// Its fields, typed like params.
const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);

// A field's value that can't be used, and why.
struct FieldError {
    std::string field;
    std::string message;
};

// An image reference: <registry>/<repository>[:<tag>][@<digest>].
struct Reference {
    std::string registry;    // docker.io, ghcr.io, localhost:5000
    std::string repository;  // library/busybox
    std::string tag;
    std::string digest;
    // <registry>/<repository>, then :<tag> and @<digest> if set.
    std::string String() const;
};

// The reference s names, with its registry: the first part of its path is a
// host (it has a dot or a port, or is localhost); nothing if s isn't one.
std::optional<Reference> ParseReference(const std::string& s);

// sha256: followed by 64 lower-case hexadecimal characters.
bool IsDigest(const std::string& s);

// <os>/<arch>[/<variant>].
bool IsPlatform(const std::string& s);

// A oci.pull job's fields, checked.
struct PullJob {
    std::string image;     // <registry>/<repository>
    std::string digest;    // of the manifest or index
    std::string name;      // as Dockerfiles name it; image if unset
    std::string platform;  // <os>/<arch>[/<variant>]
    // When not empty, the platforms whose images it pulls into an index,
    // instead of platform's (DOCKER-002 rule 1, DOCKER-006).
    std::vector<std::string> platforms;
    Reference ref;
};

// The job the fields describe, or the first field that can't be used, in
// a message naming the task. platform is used when the field is empty: the configuration's
// <os>/<arch>. names gives the name messages call a field by: the rule
// param that sets it, as oci.digest (DSL-008).
std::variant<PullJob, FieldError> CheckPull(const cxx::FieldValues& fields, const std::string& task, const std::string& platform,
                                            const std::function<std::string(const std::string&)>& names = {});

// A oci.push job's fields, checked.
struct PushJob {
    dsl::Value archive;             // the image's OCI archive, another job's output
    std::vector<Reference> refs;    // empty: the image's tags
};

std::variant<PushJob, FieldError> CheckPush(const cxx::FieldValues& fields, const std::string& task,
                                            const std::function<std::string(const std::string&)>& names = {});

// A oci.pull job's outputs, relative to ${out}: the archive
// <task>.oci.tar and <task>.digest, which holds the digest of its image
// manifest.
std::vector<std::string> PullOutputs(const std::string& task);

// What a oci.pull job's fingerprint covers besides the format version,
// kind, outputs, salt and taint: image, digest and platform, not name
// (DOCKER-002, IDENT-INV-001).
std::vector<std::vector<std::string>> PullInfluences(const PullJob& j);

// The command of a job, which runs none: its inputs and outputs.
std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// Credentials of a registry in a Docker config file (DOCKER-003): an auths
// entry's auth, as base64 user:password, or identitytoken. Credential
// helpers aren't run.
struct Credentials {
    std::string username;
    std::string password;
    std::string identitytoken;
};

// The Docker config file of this machine: $DOCKER_CONFIG/config.json, else
// ~/.docker/config.json.
std::string ConfigFile();

// The credentials of registry in file; nothing without an entry or a file;
// an error if the file can't be read or its entry can't be used. The error
// never holds a secret.
std::variant<std::optional<Credentials>, std::string> CredentialsFor(const std::string& registry, const std::string& file);

// Fetches the image j names, checking every digest, and writes it to
// archive as an OCI image archive holding the image of j.platform. Returns
// the digest of the image manifest, or an error naming the image.
std::variant<std::string, std::string> Pull(const PullJob& j, const std::string& archive, const std::string& tmp,
                                            const download::Options& o);

// The tags of a repository, as the registry lists them (the OCI
// distribution API's tags/list, following its Link pages), for jolt
// generate helm.lock (K8S-005). An error names the repository.
std::variant<std::vector<std::string>, std::string> ListTags(const Reference& repo, const download::Options& o);

// A manifest of a repository by tag or digest: its bytes, media type and
// digest (of its bytes). An error names the reference.
struct Manifest {
    std::string bytes;
    std::string media_type;
    std::string digest;
};
std::variant<Manifest, std::string> GetManifest(const Reference& repo, const std::string& reference, const download::Options& o);

// A blob of a repository written to file once its digest matches; an error
// names the blob.
std::optional<std::string> GetBlob(const Reference& repo, const std::string& digest, const std::string& file, const download::Options& o);

// One reference an image was pushed to.
struct Pushed {
    std::string ref;
    std::string digest;  // of its manifest
    std::size_t uploaded = 0;  // blobs the registry didn't have
};

// Uploads the image of the OCI archive under each reference (its tags if
// refs is empty): the blobs the registry doesn't have yet, then the
// manifest. Returns what was pushed, or an error naming the reference.
std::variant<std::vector<Pushed>, std::string> Push(const std::string& archive, const std::vector<Reference>& refs,
                                                    const std::string& tmp, const download::Options& o);

}  // namespace jolt::oci
