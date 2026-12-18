// A check of bills of materials against the parts of the CycloneDX 1.6 and
// SPDX 2.3 JSON schemas that Jolt's documents use (SBOM-001): no schema
// validator or schema file is in the tree, and tests reach no network.
// It checks the required members, their types, the enumerations
// (component type and scope, hash algorithms, external reference types,
// SPDX checksum algorithms, reference categories and relationship types),
// the patterns (serialNumber and documentNamespace as urn:uuid:, SPDXID,
// hash contents), that no other member appears in the objects it knows
// (additionalProperties: false in both schemas), that bom-refs and SPDXIDs
// are unique, and that every dependency and relationship names an element
// of the document.
#pragma once

#include <gopp/encoding/json.hpp>

#include <format>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace jolt::testing::sbomschema {

namespace json = gopp::json;

inline bool hexOf(const std::string& s, std::size_t n) {
    if (s.size() != n) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

inline bool uuidUrn(const std::string& s) {
    // urn:uuid: and 8-4-4-4-12 lower-case hexadecimal digits.
    if (!s.starts_with("urn:uuid:") || s.size() != 45) return false;
    std::string u = s.substr(9);
    for (std::size_t i = 0; i < u.size(); ++i) {
        const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash != (u[i] == '-')) return false;
        if (!dash && !hexOf(std::string(1, u[i]), 1)) return false;
    }
    return true;
}

// CycloneDX 1.6's serialNumber pattern:
// ^urn:uuid:[0-9a-f]{8}-[0-9a-f]{4}-[1-5][0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$
inline bool cdxSerial(const std::string& s) {
    return uuidUrn(s) && s[9 + 14] >= '1' && s[9 + 14] <= '5' && std::string("89ab").find(s[9 + 19]) != std::string::npos;
}

struct Checker {
    std::vector<std::string> errors;
    void fail(const std::string& at, const std::string& why) { errors.push_back(at + ": " + why); }
    bool object(const json::Value& v, const std::string& at, std::set<std::string> allowed, std::set<std::string> required) {
        if (!v.IsObject()) {
            fail(at, "isn't an object");
            return false;
        }
        for (const auto& [k, x] : v.AsObject()) {
            if (!allowed.contains(k.str())) fail(at, std::format("has the member \"{}\", which the schema doesn't allow", k.str()));
        }
        for (const auto& r : required) {
            if (v[r].IsNull()) fail(at, std::format("has no \"{}\"", r));
        }
        return true;
    }
    void string(const json::Value& v, const std::string& at) {
        if (!v.IsNull() && !v.IsString()) fail(at, "isn't a string");
    }
    void oneOf(const json::Value& v, const std::string& at, std::set<std::string> values) {
        if (v.IsNull()) return;
        if (!v.IsString() || !values.contains(v.AsString().str())) fail(at, "isn't one of the schema's values");
    }
};

// CycloneDX 1.6 (bom-1.6.schema.json), the members Jolt writes.
inline std::vector<std::string> CheckCycloneDX(const json::Value& d) {
    Checker c;
    if (!c.object(d, "bom", {"$schema", "bomFormat", "specVersion", "serialNumber", "version", "metadata", "components", "services", "externalReferences",
                             "dependencies", "compositions", "properties", "vulnerabilities", "annotations", "formulation", "declarations", "definitions",
                             "signature"},
                  {"bomFormat", "specVersion"})) {
        return c.errors;
    }
    c.oneOf(d["bomFormat"], "bomFormat", {"CycloneDX"});
    c.string(d["specVersion"], "specVersion");
    if (!d["serialNumber"].IsString() || !cdxSerial(d["serialNumber"].AsString().str())) c.fail("serialNumber", "doesn't match the schema's urn:uuid pattern");
    if (!d["version"].IsNumber() || d["version"].AsNumber() < 1) c.fail("version", "isn't an integer of at least 1");
    std::set<std::string> refs;
    auto hashes = [&](const json::Value& hs, const std::string& at) {
        if (hs.IsNull()) return;
        if (!hs.IsArray()) return c.fail(at, "isn't an array");
        for (std::size_t i = 0; i < hs.size(); ++i) {
            const auto& h = hs[i];
            const std::string hat = std::format("{}[{}]", at, i);
            if (!c.object(h, hat, {"alg", "content"}, {"alg", "content"})) continue;
            c.oneOf(h["alg"], hat + ".alg", {"MD5", "SHA-1", "SHA-256", "SHA-384", "SHA-512", "SHA3-256", "SHA3-384", "SHA3-512", "BLAKE2b-256", "BLAKE2b-384",
                                             "BLAKE2b-512", "BLAKE3"});
            if (!h["content"].IsString()) continue;
            const std::string alg = h["alg"].IsString() ? h["alg"].AsString().str() : "";
            const std::string content = h["content"].AsString().str();
            std::size_t n = alg == "SHA-1" ? 40 : alg == "SHA-256" ? 64 : alg == "SHA-512" ? 128 : content.size();
            if (!hexOf(content, n)) c.fail(hat + ".content", "isn't the hash's hexadecimal digits");
        }
    };
    auto component = [&](const json::Value& comp, const std::string& at, auto& self) -> void {
        if (!c.object(comp, at, {"type", "mime-type", "bom-ref", "supplier", "manufacturer", "authors", "author", "publisher", "group", "name", "version",
                                 "description", "scope", "hashes", "licenses", "copyright", "cpe", "purl", "omniborId", "swhid", "swid", "modified",
                                 "pedigree", "externalReferences", "properties", "components", "evidence", "releaseNotes", "modelCard", "data",
                                 "cryptoProperties", "tags", "signature"},
                      {"type", "name"})) {
            return;
        }
        c.oneOf(comp["type"], at + ".type", {"application", "framework", "library", "container", "platform", "operating-system", "device",
                                            "device-driver", "firmware", "file", "machine-learning-model", "data", "cryptographic-asset"});
        c.oneOf(comp["scope"], at + ".scope", {"required", "optional", "excluded"});
        for (const char* s : {"bom-ref", "name", "version", "purl"}) c.string(comp[s], at + "." + s);
        if (comp["bom-ref"].IsString() && !refs.insert(comp["bom-ref"].AsString().str()).second) c.fail(at, "repeats a bom-ref");
        hashes(comp["hashes"], at + ".hashes");
        if (const auto& ls = comp["licenses"]; !ls.IsNull()) {
            if (!ls.IsArray()) c.fail(at + ".licenses", "isn't an array");
            for (std::size_t i = 0; ls.IsArray() && i < ls.size(); ++i) {
                const auto& l = ls[i];
                const std::string lat = std::format("{}.licenses[{}]", at, i);
                if (!l.IsObject()) {
                    c.fail(lat, "isn't an object");
                    continue;
                }
                if (!l["expression"].IsNull()) {
                    c.object(l, lat, {"expression", "acknowledgement", "bom-ref"}, {"expression"});
                    c.string(l["expression"], lat + ".expression");
                } else if (c.object(l, lat, {"license"}, {"license"})) {
                    const auto& lic = l["license"];
                    if (c.object(lic, lat + ".license", {"bom-ref", "id", "name", "acknowledgement", "text", "url", "licensing", "properties"}, {})) {
                        if (lic["id"].IsNull() == lic["name"].IsNull()) c.fail(lat + ".license", "has neither or both of id and name");
                    }
                }
            }
        }
        if (const auto& xs = comp["externalReferences"]; !xs.IsNull()) {
            for (std::size_t i = 0; xs.IsArray() && i < xs.size(); ++i) {
                const std::string xat = std::format("{}.externalReferences[{}]", at, i);
                if (!c.object(xs[i], xat, {"url", "comment", "type", "hashes"}, {"url", "type"})) continue;
                c.oneOf(xs[i]["type"], xat + ".type", {"vcs", "issue-tracker", "website", "advisories", "bom", "mailing-list", "social", "chat",
                                                     "documentation", "support", "source-distribution", "distribution", "distribution-intake", "license",
                                                     "build-meta", "build-system", "release-notes", "security-contact", "model-card", "log",
                                                     "configuration", "evidence", "formulation", "attestation", "threat-model", "adversary-model",
                                                     "risk-assessment", "vulnerability-assertion", "exploitability-statement", "pentest-report",
                                                     "static-analysis-report", "dynamic-analysis-report", "runtime-analysis-report",
                                                     "component-analysis-report", "maturity-report", "certification-report", "codified-infrastructure",
                                                     "quality-metrics", "poam", "electronic-signature", "digital-signature", "rfc-9116", "other"});
                hashes(xs[i]["hashes"], xat + ".hashes");
            }
        }
        if (const auto& ps = comp["properties"]; !ps.IsNull()) {
            for (std::size_t i = 0; ps.IsArray() && i < ps.size(); ++i) {
                const std::string pat = std::format("{}.properties[{}]", at, i);
                if (c.object(ps[i], pat, {"name", "value"}, {"name"})) c.string(ps[i]["value"], pat + ".value");
            }
        }
        if (const auto& cs = comp["components"]; !cs.IsNull()) {
            for (std::size_t i = 0; cs.IsArray() && i < cs.size(); ++i) self(cs[i], std::format("{}.components[{}]", at, i), self);
        }
    };
    const auto& md = d["metadata"];
    if (c.object(md, "metadata", {"timestamp", "lifecycles", "tools", "authors", "component", "manufacture", "manufacturer", "supplier", "licenses",
                                  "properties"},
                 {})) {
        const auto& tools = md["tools"];
        if (c.object(tools, "metadata.tools", {"components", "services"}, {})) {
            for (std::size_t i = 0; tools["components"].IsArray() && i < tools["components"].size(); ++i) {
                component(tools["components"][i], std::format("metadata.tools.components[{}]", i), component);
            }
        }
        if (!md["component"].IsNull()) component(md["component"], "metadata.component", component);
    }
    for (std::size_t i = 0; d["components"].IsArray() && i < d["components"].size(); ++i) {
        component(d["components"][i], std::format("components[{}]", i), component);
    }
    for (std::size_t i = 0; d["dependencies"].IsArray() && i < d["dependencies"].size(); ++i) {
        const auto& dep = d["dependencies"][i];
        const std::string at = std::format("dependencies[{}]", i);
        if (!c.object(dep, at, {"ref", "dependsOn", "provides"}, {"ref"})) continue;
        if (!dep["ref"].IsString() || !refs.contains(dep["ref"].AsString().str())) c.fail(at + ".ref", "names no component");
        for (std::size_t k = 0; dep["dependsOn"].IsArray() && k < dep["dependsOn"].size(); ++k) {
            const auto& t = dep["dependsOn"][k];
            if (!t.IsString() || !refs.contains(t.AsString().str())) c.fail(std::format("{}.dependsOn[{}]", at, k), "names no component");
        }
    }
    return c.errors;
}

// SPDX 2.3 (spdx-schema.json of SPDX 2.3), the members Jolt writes.
inline std::vector<std::string> CheckSPDX(const json::Value& d) {
    Checker c;
    if (!c.object(d, "document", {"$schema", "SPDXID", "annotations", "comment", "creationInfo", "dataLicense", "documentDescribes", "documentNamespace",
                                  "externalDocumentRefs", "files", "hasExtractedLicensingInfos", "name", "packages", "relationships", "snippets",
                                  "spdxVersion"},
                  {"SPDXID", "creationInfo", "dataLicense", "name", "spdxVersion", "documentNamespace"})) {
        return c.errors;
    }
    c.oneOf(d["spdxVersion"], "spdxVersion", {"SPDX-2.3"});
    c.oneOf(d["dataLicense"], "dataLicense", {"CC0-1.0"});
    c.oneOf(d["SPDXID"], "SPDXID", {"SPDXRef-DOCUMENT"});
    if (!d["documentNamespace"].IsString() || !uuidUrn(d["documentNamespace"].AsString().str())) c.fail("documentNamespace", "isn't urn:uuid:<uuid>");
    if (c.object(d["creationInfo"], "creationInfo", {"comment", "created", "creators", "licenseListVersion"}, {"created", "creators"})) {
        if (!d["creationInfo"]["creators"].IsArray() || d["creationInfo"]["creators"].size() == 0) c.fail("creationInfo.creators", "isn't a non-empty array");
    }
    std::set<std::string> ids{"SPDXRef-DOCUMENT"};
    auto spdxId = [&](const json::Value& v, const std::string& at) {
        if (!v.IsString()) return c.fail(at, "isn't a string");
        const std::string s = v.AsString().str();
        bool ok = s.starts_with("SPDXRef-") && s.size() > 8;
        for (char ch : s.substr(std::min<std::size_t>(8, s.size()))) {
            ok = ok && ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '-');
        }
        if (!ok) c.fail(at, "isn't SPDXRef- followed by letters, digits, . and -");
        if (!ids.insert(s).second) c.fail(at, "repeats an SPDXID");
    };
    auto checksums = [&](const json::Value& cs, const std::string& at) {
        for (std::size_t i = 0; cs.IsArray() && i < cs.size(); ++i) {
            const std::string cat = std::format("{}[{}]", at, i);
            if (!c.object(cs[i], cat, {"algorithm", "checksumValue"}, {"algorithm", "checksumValue"})) continue;
            c.oneOf(cs[i]["algorithm"], cat + ".algorithm", {"SHA1", "BLAKE3", "SHA3-384", "SHA256", "SHA384", "BLAKE2b-512", "BLAKE2b-256", "SHA3-512",
                                                             "MD2", "ADLER32", "MD4", "SHA3-256", "BLAKE2b-384", "SHA512", "MD6", "MD5", "SHA224"});
        }
    };
    for (std::size_t i = 0; d["packages"].IsArray() && i < d["packages"].size(); ++i) {
        const auto& p = d["packages"][i];
        const std::string at = std::format("packages[{}]", i);
        if (!c.object(p, at, {"SPDXID", "annotations", "attributionTexts", "builtDate", "checksums", "comment", "copyrightText", "description",
                              "downloadLocation", "externalRefs", "filesAnalyzed", "hasFiles", "homepage", "licenseComments", "licenseConcluded",
                              "licenseDeclared", "licenseInfoFromFiles", "name", "originator", "packageFileName", "packageVerificationCode",
                              "primaryPackagePurpose", "releaseDate", "sourceInfo", "summary", "supplier", "validUntilDate", "versionInfo"},
                      {"SPDXID", "downloadLocation", "name"})) {
            continue;
        }
        spdxId(p["SPDXID"], at + ".SPDXID");
        checksums(p["checksums"], at + ".checksums");
        for (std::size_t k = 0; p["externalRefs"].IsArray() && k < p["externalRefs"].size(); ++k) {
            const auto& r = p["externalRefs"][k];
            const std::string rat = std::format("{}.externalRefs[{}]", at, k);
            if (!c.object(r, rat, {"comment", "referenceCategory", "referenceLocator", "referenceType"}, {"referenceCategory", "referenceLocator",
                                                                                                          "referenceType"})) {
                continue;
            }
            c.oneOf(r["referenceCategory"], rat + ".referenceCategory", {"OTHER", "PERSISTENT-ID", "SECURITY", "PACKAGE-MANAGER", "PACKAGE_MANAGER"});
        }
        if (!p["filesAnalyzed"].IsNull() && !p["filesAnalyzed"].IsBool()) c.fail(at + ".filesAnalyzed", "isn't a boolean");
    }
    for (std::size_t i = 0; d["files"].IsArray() && i < d["files"].size(); ++i) {
        const auto& f = d["files"][i];
        const std::string at = std::format("files[{}]", i);
        if (!c.object(f, at, {"SPDXID", "annotations", "artifactOfs", "attributionTexts", "checksums", "comment", "copyrightText", "fileContributors",
                              "fileDependencies", "fileName", "fileTypes", "licenseComments", "licenseConcluded", "licenseInfoInFiles", "noticeText"},
                      {"SPDXID", "checksums", "fileName"})) {
            continue;
        }
        spdxId(f["SPDXID"], at + ".SPDXID");
        checksums(f["checksums"], at + ".checksums");
        bool sha1 = false;
        for (std::size_t k = 0; f["checksums"].IsArray() && k < f["checksums"].size(); ++k) sha1 = sha1 || f["checksums"][k]["algorithm"] == json::Value("SHA1");
        if (!sha1) c.fail(at + ".checksums", "has no SHA1, which SPDX 2.3 requires of a file");
    }
    for (std::size_t i = 0; d["relationships"].IsArray() && i < d["relationships"].size(); ++i) {
        const auto& r = d["relationships"][i];
        const std::string at = std::format("relationships[{}]", i);
        if (!c.object(r, at, {"comment", "relatedSpdxElement", "relationshipType", "spdxElementId"}, {"relatedSpdxElement", "relationshipType",
                                                                                                         "spdxElementId"})) {
            continue;
        }
        c.oneOf(r["relationshipType"], at + ".relationshipType",
                {"VARIANT_OF", "COPY_OF", "PATCH_FOR", "TEST_DEPENDENCY_OF", "CONTAINED_BY", "DATA_FILE_OF", "OPTIONAL_COMPONENT_OF", "ANCESTOR_OF",
                 "GENERATES", "CONTAINS", "OPTIONAL_DEPENDENCY_OF", "FILE_ADDED", "REQUIREMENT_DESCRIPTION_FOR", "DEV_DEPENDENCY_OF", "DEPENDENCY_OF",
                 "BUILD_DEPENDENCY_OF", "DESCRIBES", "PREREQUISITE_FOR", "HAS_PREREQUISITE", "PROVIDED_DEPENDENCY_OF", "DYNAMIC_LINK", "DESCRIBED_BY",
                 "METAFILE_OF", "DEPENDENCY_MANIFEST_OF", "PATCH_APPLIED", "RUNTIME_DEPENDENCY_OF", "TEST_OF", "TEST_TOOL_OF", "DEPENDS_ON",
                 "SPECIFICATION_FOR", "FILE_MODIFIED", "DISTRIBUTION_ARTIFACT", "AMENDS", "DOCUMENTATION_OF", "GENERATED_FROM", "STATIC_LINK", "OTHER",
                 "BUILD_TOOL_OF", "TEST_CASE_OF", "PACKAGE_OF", "DESCENDANT_OF", "FILE_DELETED", "EXPANDED_FROM_ARCHIVE", "DEV_TOOL_OF",
                 "EXAMPLE_OF"});
    }
    // Every relationship names elements of the document.
    for (std::size_t i = 0; d["relationships"].IsArray() && i < d["relationships"].size(); ++i) {
        const auto& r = d["relationships"][i];
        for (const char* k : {"spdxElementId", "relatedSpdxElement"}) {
            if (!r[k].IsString() || !ids.contains(r[k].AsString().str())) c.fail(std::format("relationships[{}].{}", i, k), "names no element");
        }
    }
    return c.errors;
}

}  // namespace jolt::testing::sbomschema
