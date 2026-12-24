// End-to-end tests of rule.sbom and rule.sbom.license (SBOM-001): builds
// that write a CycloneDX or SPDX document of a program and its closure, the
// Background's zlib downloaded from a local HTTPS server through a
// transport that trusts its test certificate. Documents are checked
// against the parts of the schemas they use (tests/sbom/schema.hpp).
#include "acceptance/compose.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"
#include "sbom/sbom.hpp"
#include "sbom/schema.hpp"

#include "golang/modules.hpp"

#include <gopp/archive/zip.hpp>
#include <gopp/bytes.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <map>

using namespace jolt::engine;
using namespace jolt::testing;
namespace json = gopp::json;

namespace {

constexpr std::size_t Z = 0;  // an index that isn't a null pointer constant

const std::string licenseText = "zlib License\n\nThis software is provided 'as-is'...\n";

std::string zipOf(const std::vector<std::pair<std::string, std::string>>& files) {
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto w = gopp::make_ptr<gopp::zip::Writer>(buf);
    for (const auto& [name, text] : files) {
        auto [fw, err] = w->Create(name);
        EXPECT_FALSE(err);
        EXPECT_FALSE(gopp::io::WriteString(*fw, text).second);
    }
    EXPECT_FALSE(w->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

// Sends static.crates.io's requests to the test's server, which also
// serves the module proxy and the downloads.
class ToServer : public gopp::http::RoundTripper {
public:
    ToServer(gopp::ptr<gopp::http::RoundTripper> inner, std::string host) : inner_(std::move(inner)), host_(std::move(host)) {}
    std::pair<gopp::ptr<gopp::http::Response>, gopp::error> RoundTrip(gopp::http::Request& r) override {
        if (r.URL.Host == "static.crates.io") {
            r.URL.Host = gopp::string(host_);
            r.Host = gopp::string(host_);
        }
        return inner_->RoundTrip(r);
    }

private:
    gopp::ptr<gopp::http::RoundTripper> inner_;
    std::string host_;
};

// Workspace rules that declare the go.modules and rust.crates jobs of a
// module and a Cargo workspace (GO-003, RUST-003), as rule.go.executable
// and rule.rust.executable declare them, without their builds.
const char* packageRules = R"(rule gomods {
  param module: path

  job go.modules {
    module = module
  }
}

rule crates {
  param workspace: path

  job rust.crates {
    workspace = workspace
  }
}
)";

class SbomTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    gopp::ptr<gopp::httptest::Server> server;
    std::string tarball, tarballSha;
    std::map<std::string, std::string> served;  // by path

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        HelperOnPath();
        tarball = TarGz({{"zlib-1.3.1/LICENSE", licenseText},
                         {"zlib-1.3.1/zlib.c", "#include \"zlib.h\"\nint zlib_version() { return 131; }\n"},
                         {"zlib-1.3.1/zlib.h", "int zlib_version();\n"}});
        tarballSha = Sha256Hex(tarball);
        served["/zlib-1.3.1.tar.gz"] = tarball;
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            auto it = served.find(r.URL.Path.str());
            if (it == served.end()) {
                w.WriteHeader(404);
                return;
            }
            gopp::io::WriteString(w, it->second);
        }));
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "sbom-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        zlibSrc();
        write("app/main.cpp", "int zlib_version();\nint main() { return zlib_version() == 131 ? 0 : 1; }\n");
        app();
        appSbom();
        WriteFile(Join(base, "machine.conf"), "");
        MkdirAll(Join(ws, "rules"));
    }
    void TearDown() override {
        if (server) server->Close();
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    void replace(const std::string& rel, const std::string& from, const std::string& to) {
        std::string text = ReadFile(Join(ws, rel));
        auto at = text.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        text.replace(at, from.size(), to);
        write(rel, text);
    }
    std::string url() const { return server->URL.str() + "/zlib-1.3.1.tar.gz"; }
    // third_party/jolt.build, as the Background's, with more lines in the
    // use block of rule.sbom.license.
    void zlibSrc(const std::string& license = "\"Zlib\"", const std::string& more = "") {
        write("third_party/jolt.build", std::format(R"(task zlib_src {{
  src = use rule.http.get {{
    url    = "{}"
    sha256 = "{}"
    strip  = 1
  }}
  use rule.sbom.license {{
    license = {}
    files   = {{ "LICENSE" = src.dir / "LICENSE" }}{}
  }}
}}

task zlib {{
  requires    = [zlib_src]
  cxx.sources = [zlib_src.download.dir / "zlib.c"]
  use rule.cxx.library
}}
)",
                                                    url(), tarballSha, license, more));
    }
    void app(const std::string& requires_ = "[zlib]", const std::string& more = "") {
        write("app/jolt.build", std::format("task app {{\n  requires    = {}\n  cxx.sources = [\"main.cpp\"]\n  use rule.cxx.executable\n{}}}\n", requires_, more));
    }
    void appSbom(const std::string& requires_ = "[app]", const std::string& block = "") {
        write("sbom/jolt.build", std::format("task app.sbom {{\n  requires = {}\n  use rule.sbom{}\n}}\n", requires_, block));
    }
    SessionOptions options(std::vector<std::string> requests, const std::string& at = {}, const std::string& cacheDir = {}) {
        SessionOptions o;
        o.stage_after = std::chrono::hours(1);
        o.cwd = at.empty() ? ws : at;
        o.requests = std::move(requests);
        o.cache_dir = cacheDir.empty() ? cache : cacheDir;
        o.machine_file = Join(base, "machine.conf");
        o.device_locks_dir = Join(base, "locks");
        o.cpu_slots_dir = Join(base, "cpus");
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = gopp::make_ptr<ToServer>(server->Client().Transport, server->URL.str().substr(std::string_view("https://").size()));
        o.http.waits = {};
        o.goproxy = server->URL.str() + "/goproxy";
        return o;
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        return RunSession(options(std::move(requests)));
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    std::string sbomDir(const std::string& root = {}) const { return Join(root.empty() ? ws : root, ".jolt/out/linux-amd64-gcc/app.sbom/sbom"); }
    std::string document(const std::string& format = "cdx", const std::string& root = {}) const {
        return ReadFile(Join(sbomDir(root), "app.sbom." + format + ".json"));
    }
    static json::Value parse(const std::string& text) {
        json::Value v;
        EXPECT_FALSE(json::Unmarshal(std::string_view(text), &v)) << text;
        return v;
    }
    static std::string joined(const std::vector<std::string>& v) {
        std::string s;
        for (const auto& x : v) s += x + "\n";
        return s;
    }
    // The CycloneDX component with this bom-ref, or null.
    static const json::Value* component(const json::Value& d, const std::string& ref) {
        if (d["metadata"]["component"]["bom-ref"] == json::Value(std::string_view(ref))) return &d["metadata"]["component"];
        for (const auto& c : d["components"].AsArray()) {
            if (c["bom-ref"].IsString() && c["bom-ref"].AsString().str() == ref) return &c;
        }
        return nullptr;
    }
    static const json::Value* componentWithPurl(const json::Value& d, const std::string& purl) {
        for (const auto& c : d["components"].AsArray()) {
            if (c["purl"].IsString() && c["purl"].AsString().str() == purl) return &c;
        }
        return nullptr;
    }
    static std::vector<std::string> dependsOn(const json::Value& d, const std::string& ref) {
        std::vector<std::string> out;
        for (const auto& e : d["dependencies"].AsArray()) {
            if (e["ref"].AsString().str() != ref) continue;
            for (const auto& t : e["dependsOn"].AsArray()) out.push_back(t.AsString().str());
        }
        return out;
    }
    static bool contains(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }
    static std::string str(const json::Value* v, const char* key) { return v && (*v)[key].IsString() ? (*v)[key].AsString().str() : std::string(); }
    static bool hex64(const std::string& s) {
        return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    }
};

const std::string subject = "task:app.sbom@linux-amd64-gcc";
const std::string appRef = "task:app@linux-amd64-gcc";
const std::string zlibRef = "task:zlib@linux-amd64-gcc";
const std::string srcRef = "task:zlib_src@linux-amd64-gcc";

}  // namespace

TEST_F(SbomTest, SBOM001_S01_ACycloneDXDocumentListsTheClosuresTasksDownloadsAndToolchain) {
    auto r = run({"app.sbom@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string text = document();
    auto d = parse(text);
    EXPECT_EQ(joined(jolt::testing::sbomschema::CheckCycloneDX(d)), "") << text;
    EXPECT_EQ(d["bomFormat"].AsString().str(), "CycloneDX");
    EXPECT_EQ(d["specVersion"].AsString().str(), "1.6");
    EXPECT_EQ(str(&d["metadata"]["component"], "bom-ref"), subject);
    for (const auto& ref : {appRef, zlibRef, srcRef}) {
        const json::Value* c = component(d, ref);
        ASSERT_TRUE(c) << ref << "\n" << text;
        EXPECT_TRUE(hex64(str(c, "version"))) << ref;
        EXPECT_EQ(str(c, "type"), "library") << ref;
    }
    // No machine path, user or host name.
    EXPECT_EQ(text.find(ws), std::string::npos);
    EXPECT_EQ(text.find(base), std::string::npos);
    auto [host, herr] = gopp::os::Hostname();
    if (!herr && host.str().size() > 3) {
        EXPECT_EQ(text.find(host.str()), std::string::npos) << host.str();
    }
    // The download, which zlib_src depends on.
    const std::string purl = std::format("pkg:generic/zlib-1.3.1.tar.gz?checksum=sha256:{}&download_url={}", tarballSha, url());
    const json::Value* dl = componentWithPurl(d, purl);
    ASSERT_TRUE(dl) << purl << "\n" << text;
    EXPECT_EQ(str(dl, "name"), "zlib-1.3.1.tar.gz");
    ASSERT_EQ((*dl)["hashes"].size(), 1u) << text;
    EXPECT_EQ((*dl)["hashes"][Z]["content"].AsString().str(), tarballSha);
    EXPECT_TRUE(contains(dependsOn(d, srcRef), str(dl, "bom-ref")));
    EXPECT_TRUE(contains(dependsOn(d, appRef), zlibRef));
    EXPECT_TRUE(contains(dependsOn(d, zlibRef), srcRef));
    // The configuration's gcc, build-time, with the version its driver reports.
    const json::Value* gcc = component(d, "toolchain:gcc@linux-amd64-gcc");
    ASSERT_TRUE(gcc) << text;
    EXPECT_EQ(str(gcc, "name"), "gcc");
    EXPECT_TRUE(str(gcc, "version").starts_with("16.")) << str(gcc, "version");
    EXPECT_EQ(str(gcc, "scope"), "excluded");
    EXPECT_TRUE(contains(dependsOn(d, appRef), "toolchain:gcc@linux-amd64-gcc"));
    EXPECT_EQ(str(component(d, appRef), "scope"), "required");
}

TEST_F(SbomTest, SBOM001_S02_WritingTheBillOfMaterialsCompilesNothing) {
    auto r = run({"app.sbom"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded zlib_src@linux-amd64-gcc http zlib-1.3.1.tar.gz"), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded zlib_src@linux-amd64-gcc sbom.license"), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded app.sbom@linux-amd64-gcc sbom"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("cxx.compile"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("cxx.link"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("cxx.archive"), std::string::npos) << printed;
}

TEST_F(SbomTest, SBOM001_S03_FormatSpdxWritesAnSPDX23Document) {
    appSbom("[app]", " {\n    format = spdx\n  }");
    auto r = run({"app.sbom@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(Exists(Join(sbomDir(), "app.sbom.cdx.json")));
    const std::string text = document("spdx");
    auto d = parse(text);
    EXPECT_EQ(joined(jolt::testing::sbomschema::CheckSPDX(d)), "") << text;
    EXPECT_EQ(d["spdxVersion"].AsString().str(), "SPDX-2.3");
    EXPECT_EQ(d["name"].AsString().str(), "app.sbom@linux-amd64-gcc");
    EXPECT_EQ(d["creationInfo"]["created"].AsString().str(), "1970-01-01T00:00:00Z");
    ASSERT_EQ(d["creationInfo"]["creators"].size(), 1u);
    EXPECT_EQ(d["creationInfo"]["creators"][Z].AsString().str(), "Tool: jolt");
    using jolt::sbom::SpdxId;
    auto has = [&](const std::string& a, const std::string& type, const std::string& b) {
        for (const auto& x : d["relationships"].AsArray()) {
            if (x["spdxElementId"].AsString().str() == a && x["relationshipType"].AsString().str() == type && x["relatedSpdxElement"].AsString().str() == b) return true;
        }
        return false;
    };
    EXPECT_TRUE(has("SPDXRef-DOCUMENT", "DESCRIBES", SpdxId(subject))) << text;
    EXPECT_TRUE(has(SpdxId(appRef), "DEPENDS_ON", SpdxId(zlibRef))) << text;
    EXPECT_TRUE(has(SpdxId("toolchain:gcc@linux-amd64-gcc"), "BUILD_TOOL_OF", SpdxId(appRef))) << text;
}

TEST_F(SbomTest, SBOM001_S04_TheDocumentIsTheSameOnEveryMachine) {
    auto r = run({"app.sbom"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string kept = document();
    // Another machine: the workspace elsewhere, an empty local cache, --force.
    const std::string other = Join(base, "other");
    for (const auto& rel : WalkTree(ws)) {
        if (rel.starts_with(".jolt")) continue;
        if (IsRegular(Join(ws, rel))) WriteFile(Join(other, rel), ReadFile(Join(ws, rel)));
    }
    MkdirAll(Join(other, "rules"));
    auto o = options({"app.sbom"}, other, Join(base, "cache2"));
    o.force = true;
    printed.clear();
    auto r2 = RunSession(o);
    ASSERT_EQ(r2.exit_code, 0) << errors(r2) << printed;
    EXPECT_NE(printed.find("succeeded app.sbom@linux-amd64-gcc sbom"), std::string::npos) << printed;
    EXPECT_EQ(document("cdx", other), kept);
    auto d = parse(kept);
    EXPECT_TRUE(d["metadata"]["timestamp"].IsNull());
    const std::string serial = d["serialNumber"].AsString().str();
    ASSERT_EQ(serial.size(), 45u) << serial;
    EXPECT_TRUE(serial.starts_with("urn:uuid:")) << serial;
    EXPECT_EQ(serial[9 + 14], '5') << serial;  // version 5 (rule 22)
    EXPECT_NE(std::string("89ab").find(serial[9 + 19]), std::string::npos) << serial;
}

TEST_F(SbomTest, SBOM001_S05_TheDocumentIsCachedUntilATaskOfTheClosureChanges) {
    ASSERT_EQ(run({"app.sbom"}).exit_code, 0) << printed;
    auto before = parse(document());
    // Unchanged: found in the cache.
    ASSERT_EQ(run({"app.sbom"}).exit_code, 0) << printed;
    EXPECT_EQ(printed.find("succeeded app.sbom@linux-amd64-gcc sbom"), std::string::npos) << printed;
    write("app/main.cpp", "int zlib_version();\nint main() { return zlib_version() == 131 ? 0 : 2; }\n");
    auto r = run({"app.sbom"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded app.sbom@linux-amd64-gcc sbom"), std::string::npos) << printed;
    auto after = parse(document());
    EXPECT_NE(str(component(after, appRef), "version"), str(component(before, appRef), "version"));
    EXPECT_EQ(str(component(after, zlibRef), "version"), str(component(before, zlibRef), "version"));
}

// The version of a task whose task instance uses its kept fingerprints,
// whose jobs are declared with what executing them needs only if one is
// executed (IDENT-005 rule 3), is what it is without them: the document,
// which names the versions, is found in the cache.
TEST_F(SbomTest, SBOM001_TheVersionsOfTaskInstancesThatUseTheirKeptFingerprintsAreTheSame) {
    JOLT_SKIP_LINUX_WORKSPACE();
    // As a build without the check does it: with it, every job is
    // declared at once.
    const std::string check(gopp::os::Getenv("JOLT_CHECK_KEPT").view());
    gopp::os::Unsetenv("JOLT_CHECK_KEPT");
    struct Restore {
        const std::string& check;
        ~Restore() {
            if (!check.empty()) gopp::os::Setenv("JOLT_CHECK_KEPT", check);
        }
    } restore{check};
    // The program links here: zlib.c is C.
    write("app/main.cpp", "extern \"C\" int zlib_version();\nint main() { return zlib_version() == 131 ? 0 : 1; }\n");
    auto o = options({"app.sbom"});
    o.kept = true;
    o.verbosity = 2;
    printed.clear();
    auto first = RunSession(o);
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_NE(printed.find("succeeded app.sbom@linux-amd64-gcc sbom"), std::string::npos) << printed;
    const std::string document1 = document();
    // app built: its task instances' fingerprints are kept.
    o.requests = {"app"};
    printed.clear();
    auto built = RunSession(o);
    ASSERT_EQ(built.exit_code, 0) << errors(built) << printed;
    o.requests = {"app.sbom"};
    printed.clear();
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("kept: app@linux-amd64-gcc: its kept fingerprints are used"), std::string::npos) << printed;
    EXPECT_NE(printed.find("kept: zlib@linux-amd64-gcc: its kept fingerprints are used"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("succeeded app.sbom@linux-amd64-gcc sbom"), std::string::npos) << printed;
    EXPECT_EQ(document(), document1);
}

TEST_F(SbomTest, SBOM001_S06_AToolBuiltForTheExecutionPlatformIsABuildTimeComponent) {
    write("rules/codegen.rules", R"(rule codegen {
  tool protoc = task protoc@exec
  job {
    outputs = ["gen.txt"]
    run     = ["${protoc}", "${out}/gen.txt"]
  }
}
)");
    app("[zlib]", "  use rule.codegen\n");
    write("protoc/jolt.build", "task protoc {\n  requires    = [absl, zlib]\n  cxx.sources = [\"protoc.cpp\"]\n  use rule.cxx.executable\n}\n\ntask absl {\n"
                               "  cxx.sources = [\"absl.cpp\"]\n  use rule.cxx.library\n}\n");
    write("protoc/protoc.cpp", "int main() { return 0; }\n");
    write("protoc/absl.cpp", "int absl() { return 0; }\n");
    auto r = run({"app.sbom"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(printed.find("cxx.compile"), std::string::npos) << printed;
    const std::string text = document();
    auto d = parse(text);
    EXPECT_EQ(joined(jolt::testing::sbomschema::CheckCycloneDX(d)), "") << text;
    const json::Value* protoc = component(d, "task:protoc@linux-amd64-gcc");
    ASSERT_TRUE(protoc) << text;
    EXPECT_EQ(str(protoc, "scope"), "excluded");
    EXPECT_EQ(str(protoc, "type"), "application");
    EXPECT_TRUE(contains(dependsOn(d, appRef), "task:protoc@linux-amd64-gcc"));
    // absl only protoc requires; zlib app requires too.
    EXPECT_EQ(str(component(d, "task:absl@linux-amd64-gcc"), "scope"), "excluded") << text;
    EXPECT_EQ(str(component(d, zlibRef), "scope"), "required") << text;
}

TEST_F(SbomTest, SBOM001_S07_ADeclaredLicenseAndItsFileAreRecordedWithACopyOfTheFile) {
    auto r = run({"app.sbom"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto d = parse(document());
    const std::string sha = jolt::sbom::Sha256Hex(licenseText);
    const json::Value* src = component(d, srcRef);
    ASSERT_TRUE(src);
    ASSERT_EQ((*src)["licenses"].size(), 1u);
    EXPECT_EQ((*src)["licenses"][Z]["expression"].AsString().str(), "Zlib");
    const json::Value* dl = componentWithPurl(d, std::format("pkg:generic/zlib-1.3.1.tar.gz?checksum=sha256:{}&download_url={}", tarballSha, url()));
    ASSERT_TRUE(dl);
    EXPECT_EQ((*dl)["licenses"][Z]["expression"].AsString().str(), "Zlib");
    const auto& nested = (*src)["components"];
    ASSERT_EQ(nested.size(), 1u);
    EXPECT_EQ(nested[Z]["type"].AsString().str(), "file");
    EXPECT_EQ(nested[Z]["name"].AsString().str(), "LICENSE");
    EXPECT_EQ(nested[Z]["hashes"][Z]["content"].AsString().str(), sha);
    EXPECT_EQ(ReadFile(Join(sbomDir(), "licenses/sha256", sha)), licenseText);
}

TEST_F(SbomTest, SBOM001_S08_ALicenseFileThatDiffersFromItsPinFailsTheLicenseJob) {
    const std::string zeros = "sha256:" + std::string(64, '0');
    zlibSrc("\"Zlib\"", std::format("\n    sha256  = {{ \"LICENSE\" = \"{}\" }}", zeros));
    auto r = run({"app.sbom"});
    EXPECT_EQ(r.exit_code, 1) << errors(r) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string("zlib_src"), std::string("sbom.license"), std::string("\"LICENSE\""), zeros,
                                 "sha256:" + jolt::sbom::Sha256Hex(licenseText)}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(printed.find("succeeded app.sbom@linux-amd64-gcc sbom"), std::string::npos) << printed;
    EXPECT_FALSE(Exists(sbomDir()));
}

TEST_F(SbomTest, SBOM001_S09_AComponentWithoutALicenseGetsNOASSERTION) {
    appSbom("[app]", " {\n    format = spdx\n  }");
    auto r = run({"app.sbom"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto d = parse(document("spdx"));
    bool found = false;
    for (const auto& p : d["packages"].AsArray()) {
        if (p["SPDXID"].AsString().str() != jolt::sbom::SpdxId(appRef)) continue;
        found = true;
        EXPECT_EQ(p["licenseDeclared"].AsString().str(), "NOASSERTION");
        EXPECT_EQ(p["licenseConcluded"].AsString().str(), "NOASSERTION");
    }
    EXPECT_TRUE(found);
}

TEST_F(SbomTest, SBOM001_S14_APulledImageIsListedByItsDigest) {
    const std::string digest = "sha256:7b3ccabffc97de872a30dfd234fd972a66d247c8cfc69b0550f276481852627c";
    write("base/jolt.build", std::format("task base {{\n  use rule.oci.pull {{\n    image    = \"docker.io/library/busybox\"\n    digest   = \"{}\"\n"
                                         "    platform = \"linux/amd64\"\n  }}\n}}\n",
                                         digest));
    appSbom("[app, base]");
    auto r = run({"app.sbom"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // Nothing is pulled.
    EXPECT_EQ(printed.find("oci.pull"), std::string::npos) << printed;
    auto d = parse(document());
    // The scenario's purl, exactly.
    const json::Value* c =
        componentWithPurl(d, "pkg:oci/busybox@sha256%3A7b3ccabffc97de872a30dfd234fd972a66d247c8cfc69b0550f276481852627c?arch=amd64&repository_url=docker.io/"
                             "library/busybox");
    ASSERT_TRUE(c) << document();
    EXPECT_EQ(str(c, "version"), digest);
    EXPECT_TRUE(contains(dependsOn(d, "task:base@linux-amd64-gcc"), str(c, "bom-ref")));
}

TEST_F(SbomTest, SBOM001_S15_AGitCheckoutIsListedByItsURLAndCommit) {
    const std::string rev = "0c9fce2ffefecfdce794e1859584e25877b7b592";
    write("fmt/jolt.build", std::format("task fmt_src {{\n  use rule.git {{\n    url = \"https://github.com/fmtlib/fmt.git\"\n    rev = \"{}\"\n  }}\n}}\n", rev));
    appSbom("[app, fmt_src]");
    auto r = run({"app.sbom"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(printed.find(" git fmt"), std::string::npos) << printed;  // nothing is checked out
    auto d = parse(document());
    const json::Value* c = componentWithPurl(d, "pkg:generic/fmt@" + rev + "?vcs_url=git+https://github.com/fmtlib/fmt.git@" + rev);
    ASSERT_TRUE(c) << document();
    EXPECT_EQ(str(c, "name"), "fmt");
    EXPECT_EQ(str(c, "version"), rev);
}

TEST_F(SbomTest, SBOM001_S16_ASystemLibraryIsListedByItsPkgConfigModuleAndVersion) {
    const std::string pc = Join(base, "machine/lib/pkgconfig");
    WriteFile(Join(pc, "zlib.pc"), "prefix=/opt/z\nName: zlib\nDescription: z\nVersion: 1.3.1\nLibs: -lz\nCflags:\n");
    const auto saved = gopp::os::LookupEnv("PKG_CONFIG_PATH");
    gopp::os::Setenv("PKG_CONFIG_PATH", pc);
    struct Restore {
        std::pair<gopp::string, bool> saved;
        ~Restore() {
            if (saved.second) gopp::os::Setenv("PKG_CONFIG_PATH", saved.first);
            else gopp::os::Unsetenv("PKG_CONFIG_PATH");
        }
    } restore{saved};
    write("rules/sys.rules", "syslib z {\n  pkgconfig = \"zlib\"\n}\n");
    app("[syslib.z]");
    auto r = run({"app.sbom"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto d = parse(document());
    const json::Value* c = component(d, "syslib:z");
    ASSERT_TRUE(c) << document();
    EXPECT_EQ(str(c, "name"), "zlib");
    EXPECT_EQ(str(c, "version"), "1.3.1");
    EXPECT_EQ(str(c, "purl"), "pkg:generic/zlib@1.3.1");
    EXPECT_EQ(str(c, "scope"), "required");
    EXPECT_TRUE(contains(dependsOn(d, appRef), "syslib:z"));
}

TEST_F(SbomTest, SBOM001_S17_ANixToolchainListsItsStorePaths) {
    auto r = run({"app.sbom"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto d = parse(document());
    auto deps = dependsOn(d, "toolchain:gcc@linux-amd64-gcc");
    std::size_t nix = 0;
    for (const auto& ref : deps) {
        if (!ref.starts_with("nix:")) continue;
        ++nix;
        const json::Value* c = component(d, ref);
        ASSERT_TRUE(c) << ref;
        const std::string base = ref.substr(4);
        EXPECT_EQ(str(c, "version"), base.substr(0, base.find('-')));
        EXPECT_EQ(str(c, "name"), base.substr(base.find('-') + 1));
        EXPECT_EQ(str(c, "scope"), "excluded");
        ASSERT_EQ((*c)["properties"].size(), 1u) << ref;
        EXPECT_EQ((*c)["properties"][Z]["name"].AsString().str(), "jolt:nix.store_path");
        EXPECT_EQ((*c)["properties"][Z]["value"].AsString().str(), "/nix/store/" + base);
    }
    if (nix == 0) GTEST_SKIP() << "the configuration's gcc isn't a Nix toolchain on this machine";
}

TEST_F(SbomTest, SBOM001_S18_ALicenseThatIsntAnSPDXExpressionIsAnEvaluationError) {
    zlibSrc("\"Zlib AND OR MIT\"");
    auto r = run({"app.sbom"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"zlib_src", "sbom.license", "\"Zlib AND OR MIT\"", "position 9"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_EQ(printed.find("succeeded zlib_src"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("succeeded app.sbom"), std::string::npos) << printed;
}

TEST_F(SbomTest, SBOM001_Rule12_ATaskUsesRuleSbomOnce) {
    write("sbom/jolt.build", "task app.sbom {\n  requires = [app]\n  use rule.sbom\n  use rule.sbom\n}\n");
    auto r = run({"app.sbom"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("the task \"app.sbom\" uses rule.sbom twice: at sbom/jolt.build line 3 and sbom/jolt.build line 4"), std::string::npos) << e;
}

TEST_F(SbomTest, SBOM001_Rule11_TheArtifactProvidesTheDocument) {
    write("rules/show.rules", R"(host jolttest

rule show {
  param doc: path
  use host.jolttest
  job {
    outputs = ["copy.json"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", doc, "${out}/copy.json"]
  }
}
)");
    write("sbom/jolt.build", "task app.sbom {\n  doc = use rule.sbom\n  use rule.show { doc = doc.file }\n  requires = [app]\n}\n");
    auto r = run({"app.sbom"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsRegular(Join(sbomDir(), "app.sbom.cdx.json")));
    EXPECT_TRUE(IsDir(Join(sbomDir(), "licenses")));
}

TEST_F(SbomTest, SBOM001_S10_GoModulesAreListedByTheirPurlWithTheirLicenseFilesAndNOASSERTION) {
    // golang.org/x/text v0.21.0, as the proxy serves it: its go.mod, a
    // source and its LICENSE.
    const std::string mod = "module golang.org/x/text\n\ngo 1.21\n";
    const std::string license = "Copyright 2009 The Go Authors.\n";
    const std::string zip = zipOf({{"golang.org/x/text@v0.21.0/go.mod", mod},
                                   {"golang.org/x/text@v0.21.0/LICENSE", license},
                                   {"golang.org/x/text@v0.21.0/doc.go", "package text\n"}});
    const std::string zipFile = Join(base, "text.zip");
    WriteFile(zipFile, zip);
    auto h = jolt::golang::HashZip(zipFile);
    ASSERT_EQ(h.index(), 0u) << std::get<1>(h);
    ASSERT_TRUE(std::get<0>(h).starts_with("h1:"));
    const std::string zipHash = std::get<0>(h);
    served["/goproxy/golang.org/x/text/@v/v0.21.0.zip"] = zip;
    served["/goproxy/golang.org/x/text/@v/v0.21.0.mod"] = mod;
    write("rules/packages.rules", packageRules);
    write("server/go.mod", "module example.com/server\n\ngo 1.21\n\nrequire golang.org/x/text v0.21.0\n");
    write("server/go.sum", std::format("golang.org/x/text v0.21.0 {}\ngolang.org/x/text v0.21.0/go.mod {}\n", zipHash, jolt::golang::HashMod(mod)));
    write("server/jolt.build", "task server {\n  use rule.gomods {\n    module = \".\"\n  }\n}\n");
    appSbom("[app, server]");
    auto r = run({"app.sbom"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded server@linux-amd64-gcc go.modules"), std::string::npos) << printed;
    const std::string text = document();
    auto d = parse(text);
    EXPECT_EQ(joined(jolt::testing::sbomschema::CheckCycloneDX(d)), "") << text;
    const json::Value* c = componentWithPurl(d, "pkg:golang/golang.org/x/text@v0.21.0");
    ASSERT_TRUE(c) << text;
    ASSERT_EQ((*c)["properties"].size(), 1u) << text;
    EXPECT_EQ((*c)["properties"][Z]["name"].AsString().str(), "jolt:go.sum");
    EXPECT_EQ((*c)["properties"][Z]["value"].AsString().str(), zipHash);
    EXPECT_EQ((*c)["licenses"][Z]["license"]["name"].AsString().str(), "NOASSERTION");
    ASSERT_EQ((*c)["components"].size(), 1u) << text;
    EXPECT_EQ((*c)["components"][Z]["type"].AsString().str(), "file");
    EXPECT_EQ((*c)["components"][Z]["name"].AsString().str(), "LICENSE");
    EXPECT_EQ(ReadFile(Join(sbomDir(), "licenses/sha256", jolt::sbom::Sha256Hex(license))), license);
    EXPECT_TRUE(contains(dependsOn(d, "task:server@linux-amd64-gcc"), str(c, "bom-ref")));
}

TEST_F(SbomTest, SBOM001_S11_ACratesLicenseComesFromItsCargoToml) {
    const std::string crate = TarGz({{"serde-1.0.215/Cargo.toml", "[package]\nname = \"serde\"\nversion = \"1.0.215\"\nlicense = \"MIT OR Apache-2.0\"\n"},
                                     {"serde-1.0.215/LICENSE-MIT", "MIT License\n"},
                                     {"serde-1.0.215/src/lib.rs", "\n"}});
    const std::string checksum = Sha256Hex(crate);
    served["/crates/serde/serde-1.0.215.crate"] = crate;
    write("rules/packages.rules", packageRules);
    // rust.crates needs a rust toolchain in the configuration (RUST-003).
    replace("jolt.workspace", "toolchain = \"gcc\"", "toolchain = [\"gcc\", \"rust\"]");
    write("parser/Cargo.lock", std::format("version = 3\n\n[[package]]\nname = \"parser\"\nversion = \"0.1.0\"\ndependencies = [\n \"serde\",\n]\n\n"
                                           "[[package]]\nname = \"serde\"\nversion = \"1.0.215\"\nsource = \"registry+https://github.com/rust-lang/"
                                           "crates.io-index\"\nchecksum = \"{}\"\n",
                                           checksum));
    write("parser/jolt.build", "task parser {\n  use rule.crates {\n    workspace = \".\"\n  }\n}\n");
    appSbom("[app, parser]");
    auto r = run({"app.sbom"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string text = document();
    auto d = parse(text);
    EXPECT_EQ(joined(jolt::testing::sbomschema::CheckCycloneDX(d)), "") << text;
    const json::Value* c = componentWithPurl(d, "pkg:cargo/serde@1.0.215");
    ASSERT_TRUE(c) << text;
    ASSERT_EQ((*c)["hashes"].size(), 1u) << text;
    EXPECT_EQ((*c)["hashes"][Z]["alg"].AsString().str(), "SHA-256");
    EXPECT_EQ((*c)["hashes"][Z]["content"].AsString().str(), checksum);
    EXPECT_EQ((*c)["licenses"][Z]["expression"].AsString().str(), "MIT OR Apache-2.0");
    ASSERT_EQ((*c)["components"].size(), 1u) << text;
    EXPECT_EQ((*c)["components"][Z]["name"].AsString().str(), "LICENSE-MIT");
}

// Rule 18: a toolchain's bom-ref names it as the configuration does, so
// that two toolchains of one kind are two components, each named by its
// kind.
TEST_F(SbomTest, SBOM001_Rule18_TwoToolchainsOfOneKindAreTwoComponents) {
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
config linux-amd64-mygcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "mygcc"
}
)");
    write("rules/toolchains.rules", "toolchain mygcc : gcc {\n}\n");
    appSbom("[app, app@linux-amd64-mygcc]");
    auto r = run({"app.sbom"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string text = document();
    auto d = parse(text);
    EXPECT_EQ(joined(jolt::testing::sbomschema::CheckCycloneDX(d)), "") << text;
    const json::Value* builtin = component(d, "toolchain:gcc@linux-amd64-gcc");
    const json::Value* mine = component(d, "toolchain:mygcc@linux-amd64-mygcc");
    ASSERT_TRUE(builtin) << text;
    ASSERT_TRUE(mine) << text;
    EXPECT_EQ(str(builtin, "name"), "gcc");
    EXPECT_EQ(str(mine, "name"), "gcc");
    EXPECT_TRUE(contains(dependsOn(d, "task:app@linux-amd64-mygcc"), "toolchain:mygcc@linux-amd64-mygcc")) << text;
}

// Rule 15: the license artifact's expression is known at evaluation, so a
// dependent task reads it like any field.
TEST_F(SbomTest, SBOM001_Rule15_TheLicenseArtifactHoldsTheExpression) {
    write("rules/show.rules", R"(host jolttest

rule show {
  param text: string
  use host.jolttest
  job {
    outputs = ["license.txt"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/license.txt", text]
  }
  export notice { files = outputs("license.txt") }
}
)");
    write("notice/jolt.build", "task notice {\n  use rule.show { text = zlib_src.license.expression }\n  requires = [zlib_src]\n}\n");
    auto r = run({"notice"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/notice/notice/license.txt")), "Zlib\n");
}
