// Kubernetes manifests as Jolt reads them (K8S-001, K8S-004, K8S-006,
// ADR-0023): YAML streams split into their documents, each document's text
// kept as it was written, checked to be one Kubernetes object, and read
// through go++'s x/yaml. The image fields of pod templates are pinned to
// digests by editing their bytes in place (K8S-004), and objects are
// validated against OpenAPI v3 schemas (K8S-006).
#pragma once

#include <gopp/yaml.hpp>

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::k8s {

// ---- YAML streams (K8S-001 rules 3 and 4)

// A document of a YAML stream, as the stream holds it.
struct Document {
    std::string text;     // its lines after its --- line, if it has one
    int line = 1;         // the line of the file its text starts at, from 1
    int position = 1;     // its position in the file, counted from 1
    bool blank = false;   // it holds nothing but blank lines and comments
};

// The documents of a stream, split at its document markers (--- and ...
// at the start of a line). Comments and blank lines before the first ---
// aren't a document.
std::vector<Document> SplitStream(std::string_view text);

// A YAML error, at a line and column of the file, from 1.
struct YamlError {
    int line = 0;
    int column = 0;
    std::string message;
};

// The root node of a document (its content, not the document node), or
// the YAML error at a line and column of the file. A blank document has a
// null root.
std::variant<gopp::ptr<gopp::yaml::Node>, YamlError> ParseDocument(const Document& d);

// The first line of a document that isn't blank or a comment, trimmed.
std::string FirstLine(const Document& d);

// A document checked to be a Kubernetes object (K8S-001 rule 4).
struct Object {
    Document doc;
    gopp::ptr<gopp::yaml::Node> root;  // a mapping
    std::string source;                // the file it came from
    int position = 1;                  // its position in source
    std::string api_version, kind, name, ns;
    // As errors name it: <kind> <namespace>/<name>, or <kind> <name>.
    std::string Label() const;
};

// The non-blank documents of text, which came from source, each checked
// to be a mapping with apiVersion, kind and metadata.name set to
// non-empty strings and not of kind List; or the first that isn't, in an
// error naming source, the document's position, its first line and the
// missing field or the YAML error with its line and column.
std::variant<std::vector<Object>, std::string> ReadObjects(std::string_view text, const std::string& source);

// The value of a mapping's key, or null.
const gopp::yaml::Node* Get(const gopp::yaml::Node* mapping, std::string_view key);

// A YAML stream of the objects: each document's text after a line ---.
std::string WriteStream(const std::vector<Object>& objects);

// Where each document of a published stream came from: one line
// "<position>\t<file>" per document, in the stream's order, in the file
// beside it named <stream>.sources (SourcesSuffix).
inline constexpr std::string_view SourcesSuffix = ".sources";
std::string WriteSources(const std::vector<Object>& objects);
// The (file, position) of each line of a sources file.
std::vector<std::pair<std::string, int>> ReadSources(std::string_view text);

// ---- Image pinning (K8S-004)

// An image of a direct dependency (K8S-004 rule 2).
struct Image {
    std::string task;
    // The references a manifest's image field matches: the tags of a built
    // image, the name of a pulled one.
    std::vector<std::string> refs;
    bool pulled = false;
    std::string image;   // a pulled image's <registry>/<repository>
    std::string digest;  // sha256:<hex>
};

// The repository of a reference: registry.example/app of
// registry.example/app:1.0 (and of registry.example/app@sha256:...).
std::string RepositoryOf(const std::string& ref);
// The tag of a reference, or "": 1.0 of registry.example/app:1.0.
std::string TagOf(const std::string& ref);

// An image field no image matched.
struct Unpinned {
    std::string ref;
    std::string object;  // the document's kind, namespace and name
    std::string path;    // spec.template.spec.initContainers[0].image
};

struct Pinned {
    std::vector<Object> objects;  // with the edited texts, re-read
    std::vector<Unpinned> unpinned;
};

// The objects with each image field of a pod template that matches an
// image replaced by <repository>:<tag>@<digest>, every other byte kept
// (K8S-004 rules 3 and 4); or an error.
std::variant<Pinned, std::string> PinImages(const std::vector<Object>& objects, const std::vector<Image>& images,
                                            const std::map<std::string, std::string>& repositories);

// ---- Validation (K8S-006)

// The schemas to validate against: the OpenAPI v3 documents of a
// Kubernetes version and the CustomResourceDefinitions given.
class Schemas {
public:
    Schemas();
    ~Schemas();
    Schemas(Schemas&&) noexcept;
    Schemas& operator=(Schemas&&) noexcept;

    // Adds an OpenAPI v3 document's components.schemas; an error names
    // the problem.
    std::optional<std::string> AddOpenApi(std::string_view json);
    // Adds the served versions of a CustomResourceDefinition.
    std::optional<std::string> AddCrd(const gopp::yaml::Node* root);
    // Whether a document is a CustomResourceDefinition.
    static bool IsCrd(const Object& o);
    // Whether there is a schema of apiVersion and kind.
    bool Has(const std::string& api_version, const std::string& kind) const;

    struct Impl;

private:
    friend std::vector<std::string> Validate(const std::vector<Object>& objects, const Schemas& schemas, bool strict,
                                             const std::vector<std::string>& allow_unknown);
    std::unique_ptr<Impl> impl_;
};

// Whether an allow_unknown entry is <apiVersion>/<kind> or <apiVersion>/*.
bool IsAllowEntry(const std::string& entry);

// Every error of the objects (K8S-006 rules 2 to 5), each naming the
// document's file, position, kind, namespace and name, the field's path and
// what the schema expects; none if they are valid.
std::vector<std::string> Validate(const std::vector<Object>& objects, const Schemas& schemas, bool strict, const std::vector<std::string>& allow_unknown);

}  // namespace jolt::k8s
