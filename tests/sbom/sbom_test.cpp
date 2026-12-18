// Unit tests of the bills of materials (SBOM-001): SPDX license
// expressions, package URLs, SPDXIDs, the version 8 UUIDs, the checks of
// rule.sbom.license's fields, build-time components, the CycloneDX and SPDX
// documents against the schemas' parts (tests/sbom/schema.hpp), and package
// metadata.
#include "sbom/sbom.hpp"
#include "sbom/schema.hpp"

#include <gopp/encoding/json.hpp>

#include <gtest/gtest.h>

using namespace jolt;
using namespace jolt::sbom;
namespace json = gopp::json;

namespace {

json::Value parse(const std::string& text) {
    json::Value v;
    EXPECT_FALSE(json::Unmarshal(std::string_view(text), &v)) << text;
    return v;
}

std::string joined(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += x + "\n";
    return s;
}

cxx::FieldValues licenseFields(std::vector<std::pair<std::string, dsl::Value>> files, std::vector<std::pair<std::string, dsl::Value>> pins,
                               std::optional<std::string> license) {
    cxx::FieldValues f;
    f["files"] = dsl::Value::Map(std::move(files));
    f["sha256"] = dsl::Value::Map(std::move(pins));
    f["license"] = license ? dsl::Value::String(*license) : dsl::Value::None();
    return f;
}

Component comp(std::string ref, std::string type, std::string name, std::string version = {},
               std::vector<std::pair<std::string, std::string>> props = {}) {
    Component c;
    c.ref = std::move(ref);
    c.type = std::move(type);
    c.name = std::move(name);
    c.version = std::move(version);
    c.properties = std::move(props);
    return c;
}

constexpr std::size_t Z = 0;  // an index that isn't a null pointer constant

std::function<std::string(const std::string&)> names = [](const std::string& f) { return "sbom." + f; };

// A graph as the Background's: app.sbom requires app, which requires zlib,
// which requires zlib_src and its download; gcc builds app.
Graph background() {
    Graph g;
    g.subject = comp("task:app.sbom@linux-amd64-gcc", "application", "app.sbom", std::string(64, 'a'), {{"jolt:config", "linux-amd64-gcc"}});
    g.components.push_back(comp("task:app@linux-amd64-gcc", "library", "app", std::string(64, 'b'), {{"jolt:config", "linux-amd64-gcc"}}));
    g.components.push_back(comp("task:zlib@linux-amd64-gcc", "library", "zlib", std::string(64, 'c'), {{"jolt:config", "linux-amd64-gcc"}}));
    Component src = comp("task:zlib_src@linux-amd64-gcc", "library", "zlib_src", std::string(64, 'd'), {{"jolt:config", "linux-amd64-gcc"}});
    src.license = "Zlib";
    src.files = {LicensedFile{"LICENSE", std::string(64, 'e'), std::string(40, 'f')}};
    g.components.push_back(src);
    Component dl;
    dl.type = "library";
    dl.name = "zlib-1.3.1.tar.gz";
    dl.purl = Purl("generic", "", dl.name, "", {{"download_url", "https://zlib.net/zlib-1.3.1.tar.gz"}, {"checksum", "sha256:" + std::string(64, '9')}});
    dl.ref = dl.purl;
    dl.hashes = {Hash{"SHA-256", std::string(64, '9')}};
    dl.download = "https://zlib.net/zlib-1.3.1.tar.gz";
    dl.license = "Zlib";
    g.components.push_back(dl);
    g.components.push_back(comp("toolchain:gcc@linux-amd64-gcc", "application", "gcc", "16.1.0"));
    g.edges = {
        {"task:app.sbom@linux-amd64-gcc", "task:app@linux-amd64-gcc", Edge::Kind::runtime},
        {"task:app@linux-amd64-gcc", "task:zlib@linux-amd64-gcc", Edge::Kind::runtime},
        {"task:zlib@linux-amd64-gcc", "task:zlib_src@linux-amd64-gcc", Edge::Kind::runtime},
        {"task:zlib_src@linux-amd64-gcc", dl.ref, Edge::Kind::runtime},
        {"task:app@linux-amd64-gcc", "toolchain:gcc@linux-amd64-gcc", Edge::Kind::tool},
        {"task:zlib@linux-amd64-gcc", "toolchain:gcc@linux-amd64-gcc", Edge::Kind::tool},
    };
    return g;
}

}  // namespace

TEST(SBOM001Expression, ValidExpressions) {
    for (const char* e : {"MIT", "MIT OR Apache-2.0", "(MIT OR Apache-2.0) AND Zlib", "GPL-2.0-or-later WITH Classpath-exception-2.0", "GPL-2.0+",
                          "LicenseRef-mine", "DocumentRef-spdx-tool-1.2:LicenseRef-MIT-Style-2", "mit and zlib", "((MIT))"}) {
        EXPECT_FALSE(CheckExpression(e)) << e;
    }
}

TEST(SBOM001Expression, S18_InvalidExpressionsNameThePosition) {
    auto e = CheckExpression("Zlib AND OR MIT");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->position, 9u);
    EXPECT_NE(e->message.find("\"OR\""), std::string::npos) << e->message;
    for (const char* bad : {"", "MIT OR", "(MIT", "MIT)", "SEE LICENSE IN LICENSE.txt", "MIT WITH", "LicenseRef-", "M!T", "MIT Apache-2.0"}) {
        EXPECT_TRUE(CheckExpression(bad)) << bad;
    }
    EXPECT_EQ(CheckExpression("MIT OR")->position, 6u);
}

TEST(SBOM001LicenseFields, Rule17_Errors) {
    const auto lf = dsl::Value::Path("LICENSE");
    auto err = [&](const cxx::FieldValues& f) {
        auto r = CheckLicense(f, "zlib_src", names);
        return std::holds_alternative<FieldError>(r) ? std::get<FieldError>(r).message : std::string();
    };
    EXPECT_NE(err(licenseFields({}, {}, std::nullopt)).find("sbom.files is empty and sbom.license is none"), std::string::npos);
    EXPECT_NE(err(licenseFields({{"", lf}}, {}, std::nullopt)).find("is empty"), std::string::npos);
    EXPECT_NE(err(licenseFields({{"/LICENSE", lf}}, {}, std::nullopt)).find("is absolute"), std::string::npos);
    EXPECT_NE(err(licenseFields({{"a/../b", lf}}, {}, std::nullopt)).find("has a .. part"), std::string::npos);
    EXPECT_NE(err(licenseFields({{"LICENSE", lf}}, {{"COPYING", dsl::Value::String("sha256:" + std::string(64, '0'))}}, std::nullopt))
                  .find("\"COPYING\", which isn't a name of sbom.files"),
              std::string::npos);
    EXPECT_NE(err(licenseFields({{"LICENSE", lf}}, {{"LICENSE", dsl::Value::String("sha256:ABC")}}, std::nullopt)).find("\"sha256:ABC\""), std::string::npos);
    const std::string bad = err(licenseFields({{"LICENSE", lf}}, {}, "Zlib AND OR MIT"));
    for (const char* s : {"zlib_src", "sbom.license", "\"Zlib AND OR MIT\"", "position 9"}) EXPECT_NE(bad.find(s), std::string::npos) << s << "\n" << bad;
    // A license alone, or files alone, is a declaration.
    EXPECT_TRUE(std::holds_alternative<LicenseJob>(CheckLicense(licenseFields({}, {}, "MIT"), "t")));
    EXPECT_TRUE(std::holds_alternative<LicenseJob>(CheckLicense(licenseFields({{"LICENSE", lf}}, {}, std::nullopt), "t")));
}

TEST(SBOM001Purl, Rule5_PurlsOfEachKind) {
    EXPECT_EQ(Purl("generic", "", "zlib-1.3.1.tar.gz", "",
                   {{"download_url", "https://zlib.net/zlib-1.3.1.tar.gz"},
                    {"checksum", "sha256:9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"}}),
              "pkg:generic/zlib-1.3.1.tar.gz?checksum=sha256:9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23&download_url=https://"
              "zlib.net/zlib-1.3.1.tar.gz");
    EXPECT_EQ(Purl("golang", "golang.org/x", "text", "v0.21.0"), "pkg:golang/golang.org/x/text@v0.21.0");
    EXPECT_EQ(Purl("cargo", "", "serde", "1.0.215"), "pkg:cargo/serde@1.0.215");
    EXPECT_EQ(Purl("npm", "@types", "node", "22.10.1"), "pkg:npm/%40types/node@22.10.1");
    EXPECT_EQ(Purl("oci", "", "busybox", "sha256:7b3c", {{"repository_url", "docker.io/library/busybox"}, {"arch", "amd64"}}),
              "pkg:oci/busybox@sha256%3A7b3c?arch=amd64&repository_url=docker.io/library/busybox");
    EXPECT_EQ(Purl("pypi", "", "pytest", "8.3.4", {{"file_name", "pytest-8.3.4-py3-none-any.whl"}}),
              "pkg:pypi/pytest@8.3.4?file_name=pytest-8.3.4-py3-none-any.whl");
    EXPECT_EQ(Purl("generic", "", "fmt", "0c9f", {{"vcs_url", "git+https://github.com/fmtlib/fmt.git@0c9f"}}),
              "pkg:generic/fmt@0c9f?vcs_url=git+https://github.com/fmtlib/fmt.git@0c9f");
    EXPECT_EQ(PercentEncode("a b&c=d"), "a%20b%26c%3Dd");
}

TEST(SBOM001Ids, Rule10_SpdxIdAndUuid) {
    const std::string id = SpdxId("task:lib:debug=true@linux-amd64-gcc");
    EXPECT_TRUE(id.starts_with("SPDXRef-task-lib-debug-true-linux-amd64-gcc-")) << id;
    EXPECT_EQ(id.size(), std::string("SPDXRef-task-lib-debug-true-linux-amd64-gcc-").size() + 8);
    EXPECT_NE(SpdxId("a:b"), SpdxId("a-b"));  // the hash keeps them apart
    const std::string u = Uuid8("text");
    ASSERT_EQ(u.size(), 45u) << u;
    EXPECT_EQ(u[9 + 14], '8') << u;  // version 8
    EXPECT_NE(std::string("89ab").find(u[9 + 19]), std::string::npos) << u;  // RFC 9562 variant
    EXPECT_EQ(Uuid8("text"), u);
    EXPECT_NE(Uuid8("text2"), u);
}

TEST(SBOM001Graph, Rule3_BuildTimeComponents) {
    Graph g = background();
    // A tool, and what only it requires.
    g.components.push_back(comp("task:protoc@linux-amd64-gcc", "application", "protoc"));
    g.components.push_back(comp("task:absl@linux-amd64-gcc", "library", "absl"));
    g.edges.push_back({"task:app@linux-amd64-gcc", "task:protoc@linux-amd64-gcc", Edge::Kind::tool});
    g.edges.push_back({"task:protoc@linux-amd64-gcc", "task:absl@linux-amd64-gcc", Edge::Kind::runtime});
    g.edges.push_back({"task:protoc@linux-amd64-gcc", "task:zlib@linux-amd64-gcc", Edge::Kind::runtime});
    auto b = BuildTime(g);
    EXPECT_FALSE(b.at("task:app@linux-amd64-gcc"));
    EXPECT_FALSE(b.at("task:zlib@linux-amd64-gcc"));  // also reached at runtime
    EXPECT_TRUE(b.at("toolchain:gcc@linux-amd64-gcc"));
    EXPECT_TRUE(b.at("task:protoc@linux-amd64-gcc"));
    EXPECT_TRUE(b.at("task:absl@linux-amd64-gcc"));
}

TEST(SBOM001Document, S01_CycloneDXMatchesTheSchema) {
    const std::string text = CycloneDX(background());
    auto d = parse(text);
    EXPECT_EQ(joined(jolt::testing::sbomschema::CheckCycloneDX(d)), "") << text;
    EXPECT_EQ(d["metadata"]["component"]["bom-ref"].AsString().str(), "task:app.sbom@linux-amd64-gcc");
    EXPECT_EQ(d["metadata"]["tools"]["components"][Z]["name"].AsString().str(), "jolt");
    EXPECT_TRUE(d["metadata"]["tools"]["components"][Z]["version"].IsNull());
    EXPECT_TRUE(d["metadata"]["timestamp"].IsNull());
    // Sorted by bom-ref, each with its scope.
    std::vector<std::string> refs;
    for (const auto& c : d["components"].AsArray()) refs.push_back(c["bom-ref"].AsString().str());
    EXPECT_TRUE(std::is_sorted(refs.begin(), refs.end()));
    for (const auto& c : d["components"].AsArray()) {
        const std::string ref = c["bom-ref"].AsString().str();
        EXPECT_EQ(c["scope"].AsString().str(), ref.starts_with("toolchain:") ? "excluded" : "required") << ref;
        if (ref == "task:zlib_src@linux-amd64-gcc") {
            EXPECT_EQ(c["licenses"][Z]["expression"].AsString().str(), "Zlib");
            EXPECT_EQ(c["components"][Z]["type"].AsString().str(), "file");
            EXPECT_EQ(c["components"][Z]["name"].AsString().str(), "LICENSE");
            EXPECT_EQ(c["components"][Z]["hashes"][Z]["content"].AsString().str(), std::string(64, 'e'));
        }
        if (ref == "task:app@linux-amd64-gcc") {
            EXPECT_EQ(c["licenses"][Z]["license"]["name"].AsString().str(), "NOASSERTION");
        }
    }
    // The same graph, the same bytes (rule 11).
    EXPECT_EQ(CycloneDX(background()), text);
}

TEST(SBOM001Document, S03_SPDXMatchesTheSchema) {
    const std::string text = SPDX(background(), "app.sbom@linux-amd64-gcc");
    auto d = parse(text);
    EXPECT_EQ(joined(jolt::testing::sbomschema::CheckSPDX(d)), "") << text;
    EXPECT_EQ(d["creationInfo"]["created"].AsString().str(), "1970-01-01T00:00:00Z");
    EXPECT_EQ(d["creationInfo"]["creators"][Z].AsString().str(), "Tool: jolt");
    auto has = [&](const std::string& a, const std::string& type, const std::string& b) {
        for (const auto& r : d["relationships"].AsArray()) {
            if (r["spdxElementId"].AsString().str() == a && r["relationshipType"].AsString().str() == type && r["relatedSpdxElement"].AsString().str() == b) return true;
        }
        return false;
    };
    EXPECT_TRUE(has("SPDXRef-DOCUMENT", "DESCRIBES", SpdxId("task:app.sbom@linux-amd64-gcc")));
    EXPECT_TRUE(has(SpdxId("task:app@linux-amd64-gcc"), "DEPENDS_ON", SpdxId("task:zlib@linux-amd64-gcc")));
    EXPECT_TRUE(has(SpdxId("toolchain:gcc@linux-amd64-gcc"), "BUILD_TOOL_OF", SpdxId("task:app@linux-amd64-gcc")));
    EXPECT_TRUE(has(SpdxId("task:zlib_src@linux-amd64-gcc"), "CONTAINS", SpdxId("task:zlib_src@linux-amd64-gcc/LICENSE")));
    for (const auto& p : d["packages"].AsArray()) {
        EXPECT_EQ(p["licenseConcluded"].AsString().str(), "NOASSERTION");
        if (p["name"].AsString().str() == "app") {
            EXPECT_EQ(p["licenseDeclared"].AsString().str(), "NOASSERTION");  // S09
        }
        if (p["name"].AsString().str() == "zlib-1.3.1.tar.gz") {
            EXPECT_EQ(p["downloadLocation"].AsString().str(), "https://zlib.net/zlib-1.3.1.tar.gz");
            EXPECT_EQ(p["externalRefs"][Z]["referenceType"].AsString().str(), "purl");
        }
    }
}

TEST(SBOM001Document, Rule8_ALicenseThatIsntAnExpression) {
    Graph g = background();
    g.components[0].license = "SEE LICENSE IN LICENSE.txt";
    auto c = parse(CycloneDX(g));
    auto s = parse(SPDX(g, "app.sbom"));
    for (const auto& x : c["components"].AsArray()) {
        if (x["bom-ref"].AsString().str() == "task:app@linux-amd64-gcc") {
            EXPECT_EQ(x["licenses"][Z]["license"]["name"].AsString().str(), "SEE LICENSE IN LICENSE.txt");
        }
    }
    for (const auto& p : s["packages"].AsArray()) {
        if (p["name"].AsString().str() != "app") continue;
        EXPECT_EQ(p["licenseDeclared"].AsString().str(), "NOASSERTION");
        EXPECT_EQ(p["licenseComments"].AsString().str(), "SEE LICENSE IN LICENSE.txt");
    }
}

TEST(SBOM001Document, Rule11_SerialNumberIsTheHashOfTheUnnumberedDocument) {
    const std::string text = CycloneDX(background());
    auto d = parse(text);
    const std::string serial = d["serialNumber"].AsString().str();
    std::string unnumbered = text;
    unnumbered.replace(unnumbered.find(serial), serial.size(), "");
    EXPECT_EQ(Uuid8(unnumbered), serial);
}

TEST(SBOM001Metadata, Rule8_PackageLicenses) {
    EXPECT_EQ(CrateLicense("MIT/Apache-2.0"), "MIT OR Apache-2.0");
    EXPECT_EQ(CrateLicense("MIT OR Apache-2.0"), "MIT OR Apache-2.0");
    auto m = ParseWheelMetadata("Metadata-Version: 2.4\nName: pytest\nVersion: 8.3.4\nLicense-Expression: MIT\nLicense-File: LICENSE\n\nbody\n");
    EXPECT_EQ(m.name, "pytest");
    EXPECT_EQ(m.license, "MIT");
    EXPECT_EQ(m.license_files, std::vector<std::string>{"LICENSE"});
    // License only when it is an expression.
    EXPECT_EQ(ParseWheelMetadata("Name: a\nLicense: MIT\n").license, "MIT");
    EXPECT_FALSE(ParseWheelMetadata("Name: a\nLicense: The MIT License\n  more text\n").license);
    for (const char* n : {"LICENSE", "license.txt", "Licence", "COPYING.md", "NOTICE"}) EXPECT_TRUE(IsLicenseFileName(n)) << n;
    EXPECT_FALSE(IsLicenseFileName("README"));
}

TEST(SBOM001Manifest, Rule15_RoundTrip) {
    LicenseManifestData m;
    m.expression = "Zlib";
    m.files = {LicensedFile{"LICENSE", std::string(64, 'a'), std::string(40, 'b')}};
    auto back = DecodeLicenseManifest(EncodeLicenseManifest(m));
    ASSERT_TRUE(std::holds_alternative<LicenseManifestData>(back));
    EXPECT_EQ(std::get<LicenseManifestData>(back).expression, "Zlib");
    EXPECT_EQ(std::get<LicenseManifestData>(back).files.size(), 1u);
}
