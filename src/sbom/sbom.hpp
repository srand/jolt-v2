// Software bills of materials (SBOM-001): the primitives sbom and
// sbom.license, which Jolt performs itself, without a command or a sandbox,
// and the CycloneDX 1.6 and SPDX 2.3 JSON documents the sbom job writes of a
// task instance and its closure.
#pragma once

#include "cxx/primitives.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::dsl {
struct Config;
}

namespace jolt::sbom {

// Whether kind is sbom or sbom.license.
bool IsPrimitive(const std::string& kind);

// Their fields, typed like params: sbom's format; sbom.license's files,
// sha256 and license (SBOM-001 rule 1).
const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);

// A field's value that can't be used, and why.
struct FieldError {
    std::string field;
    std::string message;
};

// ---- SPDX license expressions (SPDX 2.3 Annex D)

// Why text isn't an SPDX license expression, with the 0-based byte position
// where it fails; nothing if it is one. License identifiers aren't checked
// against the SPDX license list.
struct ExpressionError {
    std::size_t position = 0;
    std::string message;  // as "\"OR\" where a license identifier is expected"
};
std::optional<ExpressionError> CheckExpression(std::string_view text);

// ---- sbom.license

struct LicenseJob {
    std::vector<std::pair<std::string, dsl::Value>> files;  // by name, sorted
    std::map<std::string, std::string> sha256;               // pins, "sha256:<hex>"
    std::optional<std::string> license;                      // none if unset
};

// The job the fields describe, or the first field that can't be used
// (SBOM-001 rule 17). names gives the name messages call a field by, as
// sbom.license (DSL-008).
std::variant<LicenseJob, FieldError> CheckLicense(const cxx::FieldValues& fields, const std::string& task,
                                                  const std::function<std::string(const std::string&)>& names = {});

// What an sbom.license job publishes besides the copies of its files,
// sha256/<hex>: a JSON file that gives its expression and each file's name
// and hashes, which the sbom job reads.
inline constexpr const char* LicenseManifest = "license.json";
std::vector<std::string> LicenseOutputs();

struct LicensedFile {
    std::string name;
    std::string sha256, sha1;  // hex
};
struct LicenseManifestData {
    std::optional<std::string> expression;
    std::vector<LicensedFile> files;  // sorted by name
};
std::string EncodeLicenseManifest(const LicenseManifestData& m);
std::variant<LicenseManifestData, std::string> DecodeLicenseManifest(std::string_view text);

// ---- sbom

// The format field, checked: "cyclonedx" or "spdx".
std::variant<std::string, FieldError> CheckFormat(const cxx::FieldValues& fields, const std::string& task,
                                                  const std::function<std::string(const std::string&)>& names = {});
// The document's file name: <task>.cdx.json or <task>.spdx.json.
std::string DocumentName(const std::string& task, const std::string& format);
// The sbom job's outputs: the document, and licenses/, the copies of the
// license files.
std::vector<std::string> Outputs(const std::string& task, const std::string& format);

// A job of the closure whose fields the document records, by its id.
struct PlannedJob {
    std::string id;
    cxx::FieldValues fields;
    std::string workspace;  // its task's workspace directory, relative to the root (DSL-022)
};

// A toolchain a task instance's jobs run (SBOM-001 rule 7).
struct ToolchainUse {
    std::string kind;     // gcc, clang, msvc, go, rust, zig or python
    std::string version;  // "" if unknown
    std::vector<std::string> store_paths;  // its Nix store paths, if any
    std::string task_instance;             // a toolchain from a task (DSL-016)
    std::string wheels;                    // a python toolchain's python.wheels job, if any
    std::string name;                      // as the configuration names it (rule 18): its bom-ref
    bool operator==(const ToolchainUse&) const = default;
};

// A task instance of the closure (SBOM-001 rules 2 to 6).
struct TaskPlan {
    std::string instance;  // its request form (ENGINE-002 rule 14)
    std::string task;
    std::string config;
    std::string os, arch;  // the configuration's
    const dsl::Config* cfg = nullptr;
    bool subject = false;
    bool tool = false;     // a tool or toolchain task instance of another
    std::string version;   // the BLAKE3 of the sorted fingerprints of its declared jobs, hex
    std::string include_url, include_sha256;  // a task of a remote include (DSL-024)
    // Its edges to other task instances, and whether each is a build-time
    // edge: a tool, a toolchain task, or a requires entry with @exec.
    std::vector<std::pair<std::string, bool>> edges;
    std::vector<PlannedJob> http, git, oci, go_modules, rust_crates;
    std::string license;  // its sbom.license job, if any
    struct Syslib {
        std::string ref;        // syslib:<name>, unique per workspace (DSL-022 rule 7)
        std::string name;
        std::string pkgconfig;  // its module, or ""
        std::vector<std::string> libs;
    };
    std::vector<Syslib> syslibs;
    std::vector<ToolchainUse> toolchains;
};

struct Plan {
    std::string format;   // cyclonedx or spdx
    std::string subject;  // the subject's instance
    std::vector<TaskPlan> tasks;  // sorted by instance
};

// ---- the document

struct Hash {
    std::string alg;  // SHA-1, SHA-256 or SHA-512, as CycloneDX names them
    std::string hex;
};

struct Component {
    std::string ref;   // bom-ref
    std::string type;  // application, library or file
    std::string name, version, purl;
    std::vector<Hash> hashes;
    std::vector<std::pair<std::string, std::string>> properties;  // sorted by name
    // Its declared license: an SPDX license expression, or a value that
    // isn't one (recorded by name); none gives NOASSERTION.
    std::optional<std::string> license;
    std::vector<LicensedFile> files;  // its license files
    std::string download;             // SPDX downloadLocation; "" is NOASSERTION
    std::string distribution_url, distribution_sha256;  // a remote include's
};

struct Edge {
    enum class Kind { runtime, tool, dev };  // DEPENDS_ON, BUILD_TOOL_OF, DEV_DEPENDENCY_OF
    std::string from, to;
    Kind kind = Kind::runtime;
};

struct Graph {
    Component subject;
    std::vector<Component> components;  // the others
    std::vector<Edge> edges;
};

// The components every path from the subject reaches through at least one
// build-time edge, by bom-ref (SBOM-001 rule 3).
std::map<std::string, bool> BuildTime(const Graph& g);

// The CycloneDX 1.6 and SPDX 2.3 JSON documents of the graph, with their
// serialNumber or documentNamespace (SBOM-001 rules 9 to 11); name is the
// SPDX document's name, the subject's task instance.
std::string CycloneDX(const Graph& g);
std::string SPDX(const Graph& g, const std::string& name);

// A package URL (purl): pkg:<type>/<namespace>/<name>@<version>?<qualifiers>,
// namespace segments, name and version percent-encoded, qualifiers sorted
// by key, their values percent-encoded but for ':', '/', '@' and '+'.
std::string Purl(const std::string& type, const std::string& ns, const std::string& name, const std::string& version,
                 std::vector<std::pair<std::string, std::string>> qualifiers = {});
std::string PercentEncode(std::string_view s, std::string_view safe = {});

// SPDXRef- and the bom-ref with every character other than A-Z, a-z, 0-9,
// . and - replaced by -, then - and the first 8 hexadecimal characters of
// the SHA-256 of the bom-ref (SBOM-001 rule 10).
std::string SpdxId(const std::string& ref);

// urn:uuid: and the RFC 9562 version 5 (SHA-1, name-based) UUID of name in
// Jolt's namespace 6e2ba1ea-9028-577f-95ce-cc320245f2cb (rule 22).
std::string Uuid5(std::string_view name);

// Hex of SHA-256, SHA-1, SHA-512.
std::string Sha256Hex(std::string_view data);
std::string Sha1Hex(std::string_view data);
std::string Sha512Hex(std::string_view data);

// Whether a file at a package's root is a license file by its name: it
// starts with LICENSE, LICENCE, COPYING or NOTICE in any letter case.
bool IsLicenseFileName(std::string_view name);

// A crate's license field as an SPDX expression: a legacy / read as OR.
std::string CrateLicense(std::string_view license);

// The License-Expression of a wheel's METADATA, else its License field
// when that is a valid SPDX license expression; and the License-File
// entries.
struct WheelMetadata {
    std::string name, version;
    std::optional<std::string> license;
    std::vector<std::string> license_files;
};
WheelMetadata ParseWheelMetadata(std::string_view metadata);

}  // namespace jolt::sbom
