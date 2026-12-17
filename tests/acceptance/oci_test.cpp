// End-to-end tests of rule.oci.pull (DOCKER-002) and rule.oci.push
// (DOCKER-003): builds that pull from and push to an OCI registry served by
// the test program over HTTPS with a test certificate, never the internet.
#include "oci/oci.hpp"
#include "acceptance/compose.hpp"
#include "engine/session.hpp"
#include "oci/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/netserver.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/bzip2.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/io.hpp>
#include <gopp/lz4.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/strings.hpp>
#include <gopp/sync.hpp>
#include <gopp/xz.hpp>
#include <gopp/zstd.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <utility>

using namespace jolt::engine;
using namespace jolt::testing;
namespace json = gopp::json;

namespace {

std::string digestOf(const std::string& data) {
    auto sum = gopp::sha256::Sum256(data);
    static const char digits[] = "0123456789abcdef";
    std::string out = "sha256:";
    for (auto c : sum) {
        out += digits[static_cast<unsigned char>(c) >> 4];
        out += digits[static_cast<unsigned char>(c) & 15];
    }
    return out;
}

std::string readFile(const std::string& p) {
    return ReadFile(p);
}

// A gzip-compressed tar of one file: an image layer.
std::string layer(const std::string& name, const std::string& text) {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = gopp::gzip::NewWriter(buf);
    auto tw = tar::NewWriter(zw);
    tar::Header h;
    h.Name = gopp::string(name);
    h.Typeflag = tar::TypeReg;
    h.Mode = 0644;
    h.Size = static_cast<gopp::int64>(text.size());
    EXPECT_FALSE(tw->WriteHeader(h));
    EXPECT_FALSE(gopp::io::WriteString(*tw, text).second);
    EXPECT_FALSE(tw->Close());
    EXPECT_FALSE(zw->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

// A tiny image: a config and one layer, and its manifest.
struct Image {
    std::string config, layer, manifest;
    std::string digest() const { return digestOf(manifest); }
};

Image makeImage(const std::string& arch, const std::string& text) {
    Image i;
    i.layer = layer("hello.txt", text);
    // A label of the layer's digest makes each image's config its own blob.
    i.config = std::format(R"({{"architecture":"{}","os":"linux","config":{{"Labels":{{"layer":"{}"}}}},"rootfs":{{"type":"layers","diff_ids":[]}}}})", arch,
                           digestOf(i.layer));
    i.manifest = std::format(
        R"({{"schemaVersion":2,"mediaType":"application/vnd.oci.image.manifest.v1+json","config":{{"mediaType":"application/vnd.oci.image.config.v1+json","digest":"{}","size":{}}},"layers":[{{"mediaType":"application/vnd.oci.image.layer.v1.tar+gzip","digest":"{}","size":{}}}]}})",
        digestOf(i.config), i.config.size(), digestOf(i.layer), i.layer.size());
    return i;
}

// An index naming images by platform.
std::string makeIndex(const std::vector<std::pair<std::string, const Image*>>& images) {
    std::string ms;
    for (const auto& [platform, img] : images) {
        std::string arch = platform.substr(platform.find('/') + 1);
        ms += std::format(R"({}{{"mediaType":"application/vnd.oci.image.manifest.v1+json","digest":"{}","size":{},"platform":{{"architecture":"{}","os":"linux"}}}})",
                          ms.empty() ? "" : ",", img->digest(), img->manifest.size(), arch);
    }
    return std::format(R"({{"schemaVersion":2,"mediaType":"application/vnd.oci.image.index.v1+json","manifests":[{}]}})", ms);
}

// The files of a tar archive, by name.
std::map<std::string, std::string> untar(const std::string& file) {
    std::map<std::string, std::string> out;
    auto [f, err] = gopp::os::Open(file);
    if (err) return out;
    auto tr = gopp::tar::NewReader(f);
    for (;;) {
        auto [h, e] = tr->Next();
        if (e) break;
        auto [b, re] = gopp::io::ReadAll(*tr);
        out[h.Name.str()] = std::string(gopp::asStringView(b));
    }
    f->Close();
    return out;
}

// An OCI image archive of img, tagged with each of names.
std::string archiveOf(const Image& img, const std::vector<std::string>& names) {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto tw = tar::NewWriter(buf);
    std::string ms;
    for (const auto& n : names) {
        ms += std::format(R"({}{{"mediaType":"application/vnd.oci.image.manifest.v1+json","digest":"{}","size":{},"annotations":{{"org.opencontainers.image.ref.name":"{}"}}}})",
                          ms.empty() ? "" : ",", img.digest(), img.manifest.size(), n);
    }
    std::vector<std::pair<std::string, std::string>> files = {
        {"oci-layout", R"({"imageLayoutVersion":"1.0.0"})"},
        {"index.json", std::format(R"({{"schemaVersion":2,"manifests":[{}]}})", ms)},
        {"blobs/sha256/" + img.digest().substr(7), img.manifest},
        {"blobs/sha256/" + digestOf(img.config).substr(7), img.config},
        {"blobs/sha256/" + digestOf(img.layer).substr(7), img.layer},
    };
    for (const auto& [name, text] : files) {
        tar::Header h;
        h.Name = gopp::string(name);
        h.Typeflag = tar::TypeReg;
        h.Mode = 0644;
        h.Size = static_cast<gopp::int64>(text.size());
        EXPECT_FALSE(tw->WriteHeader(h));
        EXPECT_FALSE(gopp::io::WriteString(*tw, text).second);
    }
    EXPECT_FALSE(tw->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

// A rule that publishes an image archive of the workspace as its image
// artifact, as rule.oci.build would (DOCKER-001), so that pushes have
// an image with tags.
const char* imageRules = R"(host jolttest

rule test.image {
  param file: path
  use host.jolttest
  job {
    inputs  = [file]
    outputs = ["app.oci.tar"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", file, "${out}/app.oci.tar"]
  }
  export image {
    archive = outputs(".oci.tar")
  }
}
)";

// The secrets of the Docker config file and the token service.
const std::string user = "jolt-ci";
const std::string password = "pa55-Xq9-secret-word";
const std::string token = "tok-7f3a9c-registry-secret";

// A request the registry received.
struct Received {
    std::string method, path, authorization;
};

class OciTest : public ::testing::Test {
protected:
    std::string base, ws, cache, dockerConfig;
    std::string printed;
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::vector<Received> received;
    // The registry's content: manifests by repository and reference (tag or
    // digest), with their media types; blobs by digest.
    std::map<std::string, std::pair<std::string, std::string>> manifests;  // "<repo>@<ref>" -> type, bytes
    std::map<std::string, std::string> blobs;
    std::map<std::string, std::string> uploads;  // upload id -> repository
    int uploadSeq = 0;
    // Files served below /files/, by path (DOCKER-005's ADD of a URL).
    std::map<std::string, std::string> files;
    // With auth, every /v2/ request needs the token, which the token service
    // gives for user and password.
    bool auth = false;
    Image amd64 = makeImage("amd64", "hello amd64\n"), arm64 = makeImage("arm64", "hello arm64\n");
    // The image of app.image, whose blobs the registry doesn't have.
    Image appImage = makeImage("amd64", "hello app\n");
    std::string index;
    bool savedDockerConfig = false;
    std::string savedDockerConfigValue;

    void SetUp() override {
        jolt::testing::HelperOnPath();  // host jolttest
        server = gopp::httptest::NewTLSServer(
            gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) { serve(w, r); }));
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "oci-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        dockerConfig = Join(base, "docker");
        write("jolt.workspace", workspaceText);
        write("build/rules/test.rules", imageRules);
        index = makeIndex({{"linux/amd64", &amd64}, {"linux/arm64", &arm64}});
        publish("library/busybox", index, "application/vnd.oci.image.index.v1+json");
        for (const Image* i : {&amd64, &arm64}) addImage("library/busybox", *i);
        busybox(digestOf(index));
        // The Docker config file of this machine (DOCKER-003).
        if (auto [d, ok] = gopp::os::LookupEnv("DOCKER_CONFIG"); ok) {
            savedDockerConfig = true;
            savedDockerConfigValue = d.view();
        }
        gopp::os::Setenv("DOCKER_CONFIG", dockerConfig);
        credentials(password);
    }
    void TearDown() override {
        server->Close();
        if (savedDockerConfig) gopp::os::Setenv("DOCKER_CONFIG", savedDockerConfigValue);
        else gopp::os::Unsetenv("DOCKER_CONFIG");
        if (!base.empty()) RemoveAll(base);
    }

    std::string host() const { return server->URL.str().substr(std::string("https://").size()); }
    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    void credentials(const std::string& pw) {
        MkdirAll(dockerConfig);
        std::string up = user + ":" + pw;
        std::string auth64 = gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view(up))).str();
        WriteFile(Join(dockerConfig, "config.json"), std::format(R"({{"auths":{{"{}":{{"auth":"{}"}}}}}})", host(), auth64));
    }
    std::string auth64() const {
        std::string up = user + ":" + password;
        return gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view(up))).str();
    }
    void publish(const std::string& repo, const std::string& bytes, const std::string& type, const std::string& tag = "") {
        manifests[repo + "@" + digestOf(bytes)] = {type, bytes};
        if (!tag.empty()) manifests[repo + "@" + tag] = {type, bytes};
    }
    void addImage(const std::string& repo, const Image& i) {
        publish(repo, i.manifest, "application/vnd.oci.image.manifest.v1+json");
        blobs[digestOf(i.config)] = i.config;
        blobs[digestOf(i.layer)] = i.layer;
    }
    // base/jolt.build: line 4 sets the digest (DOCKER-002's Background).
    void busybox(const std::string& digest, const std::string& extra = "") {
        write("base/jolt.build", std::format("task busybox {{\n  use rule.oci.pull {{\n    image  = \"{}/library/busybox\"\n    digest = \"{}\"\n"
                                             "    name   = \"busybox:1.36\"\n{}  }}\n}}\n",
                                             host(), digest, extra));
    }
    // app/: app.image, an image tagged <registry>/app:1.0, and app.push.
    void app(const std::string& pushBody = "  use rule.oci.push\n") {
        write("app/app.oci.tar", archiveOf(appImage, {host() + "/app:1.0"}));
        write("app/jolt.build", "task app.image {\n  use rule.test.image\n  test.file = \"app.oci.tar\"\n}\n\ntask app.push {\n  requires = [app.image]\n" +
                                    pushBody + "}\n");
    }

    void serve(gopp::http::ResponseWriter& w, gopp::http::Request& r) {
        std::string path = r.URL.Path.str();
        std::string method = r.Method.str();
        auto [body, berr] = gopp::io::ReadAll(*r.Body);
        std::string authz = r.Header.Get("Authorization").str();
        std::lock_guard lock(mu);
        received.push_back(Received{method, path, authz});
        auto status = [&](int code, const std::string& text = "") {
            w.WriteHeader(code);
            if (!text.empty() && method != "HEAD") gopp::io::WriteString(w, text);
        };
        if (path == "/token") {
            if (authz != "Basic " + auth64()) return status(401, R"({"errors":[{"code":"UNAUTHORIZED","message":"bad credentials"}]})");
            w.Header().Set("Content-Type", "application/json");
            return status(200, std::format(R"({{"token":"{}"}})", token));
        }
        if (path.starts_with("/files/")) {
            auto it = files.find(path);
            if (it == files.end()) return status(404);
            return status(200, it->second);
        }
        if (!path.starts_with("/v2/")) return status(404);
        if (auth && authz != "Bearer " + token) {
            w.Header().Set("WWW-Authenticate", gopp::string(std::format(R"(Bearer realm="{}/token",service="test-registry")", server->URL.str())));
            return status(401, R"({"errors":[{"code":"UNAUTHORIZED","message":"authentication required"}]})");
        }
        std::string rest = path.substr(4);
        if (auto k = rest.find("/manifests/"); k != std::string::npos) {
            std::string repo = rest.substr(0, k), ref = rest.substr(k + 11);
            if (method == "PUT") {
                manifests[repo + "@" + ref] = {r.Header.Get("Content-Type").str(), std::string(gopp::asStringView(body))};
                manifests[repo + "@" + digestOf(std::string(gopp::asStringView(body)))] = manifests[repo + "@" + ref];
                return status(201);
            }
            auto it = manifests.find(repo + "@" + ref);
            if (it == manifests.end()) return status(404, R"({"errors":[{"code":"MANIFEST_UNKNOWN","message":"manifest unknown"}]})");
            w.Header().Set("Content-Type", gopp::string(it->second.first));
            return status(200, it->second.second);
        }
        if (auto k = rest.find("/blobs/uploads/"); k != std::string::npos) {
            std::string repo = rest.substr(0, k), id = rest.substr(k + 15);
            if (method == "POST" && id.empty()) {
                std::string n = std::to_string(++uploadSeq);
                uploads[n] = repo;
                w.Header().Set("Location", gopp::string("/v2/" + repo + "/blobs/uploads/" + n));
                return status(202);
            }
            if (method == "PUT" && uploads.contains(id)) {
                std::string digest = r.URL.Query().Get("digest").str();
                std::string data(gopp::asStringView(body));
                if (digestOf(data) != digest) return status(400, R"({"errors":[{"code":"DIGEST_INVALID","message":"digest invalid"}]})");
                blobs[digest] = data;
                return status(201);
            }
            return status(404);
        }
        if (auto k = rest.find("/blobs/"); k != std::string::npos) {
            auto it = blobs.find(rest.substr(k + 7));
            if (it == blobs.end()) return status(404, R"({"errors":[{"code":"BLOB_UNKNOWN","message":"blob unknown"}]})");
            return status(200, it->second);
        }
        return status(404);
    }

    SessionResult run(std::vector<std::string> requests, int verbosity = 0) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.verbosity = verbosity;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = server->Client().Transport;
        o.http.waits = {};
        return RunSession(o);
    }
    std::size_t count(const std::string& method, const std::string& pathPart) {
        std::lock_guard lock(mu);
        std::size_t n = 0;
        for (const auto& x : received) n += x.method == method && x.path.find(pathPart) != std::string::npos;
        return n;
    }
    void clearReceived() {
        std::lock_guard lock(mu);
        received.clear();
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::size_t executed(const SessionResult& r) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) n += j.kind == "job";
        return n;
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64-gcc", rel); }
};

}  // namespace

// ---- DOCKER-002: rule.oci.pull

TEST_F(OciTest, DOCKER002_S01_TheImageIsFetchedAndPublishedAsAnOciArchive) {
    auto r = run({"busybox"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The index, then linux/amd64's manifest, config and layer.
    EXPECT_EQ(count("GET", "/manifests/" + digestOf(index)), 1u);
    EXPECT_EQ(count("GET", "/manifests/" + amd64.digest()), 1u);
    EXPECT_EQ(count("GET", "/blobs/" + digestOf(amd64.config)), 1u);
    EXPECT_EQ(count("GET", "/blobs/" + digestOf(amd64.layer)), 1u);
    EXPECT_EQ(count("GET", "/manifests/" + arm64.digest()), 0u);
    // The archive holds the image of linux/amd64.
    auto files = untar(out("busybox/image/busybox.oci.tar"));
    ASSERT_TRUE(files.contains("index.json")) << printed;
    EXPECT_NE(files["index.json"].find(amd64.digest()), std::string::npos) << files["index.json"];
    EXPECT_EQ(files["blobs/sha256/" + amd64.digest().substr(7)], amd64.manifest);
    EXPECT_EQ(files["blobs/sha256/" + digestOf(amd64.layer).substr(7)], amd64.layer);
    EXPECT_EQ(files["blobs/sha256/" + digestOf(amd64.config).substr(7)], amd64.config);
    EXPECT_TRUE(files.contains("oci-layout"));
    EXPECT_EQ(readFile(out("busybox/image/busybox.digest")), amd64.digest() + "\n");
    // Its artifact has the name Dockerfiles use and the platform.
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto in = InspectTask(o, "busybox", InspectLevel::debug);
    ASSERT_TRUE(in.inspection) << (in.errors.empty() ? "" : in.errors[0]);
    const auto& image = in.inspection->artifacts.at("image");
    EXPECT_EQ(image.at("name").Plain(), "busybox:1.36");
    EXPECT_EQ(image.at("platform").Plain(), "linux/amd64");
    EXPECT_NE(printed.find("succeeded busybox@linux-amd64-gcc oci.pull busybox.oci.tar"), std::string::npos) << printed;
}

TEST_F(OciTest, DOCKER002_S02_APulledImageIsFoundInTheCacheAndNotFetchedAgain) {
    ASSERT_EQ(run({"busybox"}).exit_code, 0) << printed;
    clearReceived();
    auto r = run({"busybox"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(executed(r), 0u);
    std::lock_guard lock(mu);
    EXPECT_TRUE(received.empty());
}

// The platform the configuration gives, when the task sets none, is in the
// declared job's own fields, so that a worker, which has neither the
// configuration nor the task, pulls the same image (DIST-001).
TEST_F(OciTest, DOCKER002_TheDefaultPlatformIsInTheJobsOwnFields) {
    auto r = run({"busybox"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::size_t pulls = 0;
    for (const auto& i : r.instances) {
        if (i.name != "busybox@linux-amd64-gcc") continue;
        for (const auto& j : i.jobs) {
            if (j.kind != "oci.pull") continue;
            ++pulls;
            ASSERT_TRUE(j.fields.contains("platform"));
            EXPECT_EQ(j.fields.at("platform").Plain(), "linux/amd64");
        }
    }
    EXPECT_EQ(pulls, 1u);
}

TEST_F(OciTest, DOCKER002_S03_ARegistryThatServesAnotherDigestFailsTheJob) {
    // The digest names content the registry serves differently.
    std::string expected = digestOf(index);
    manifests["library/busybox@" + expected] = {"application/vnd.oci.image.index.v1+json", index + " "};
    auto r = run({"busybox"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {host() + "/library/busybox", expected, digestOf(index + " ")}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_FALSE(Exists(out("busybox/image")));
    // Nothing published: building again fetches again.
    clearReceived();
    run({"busybox"});
    EXPECT_EQ(count("GET", "/manifests/" + expected), 1u);
}

TEST_F(OciTest, DOCKER002_S04_AnIndexWithoutTheRequestedPlatformFailsTheJob) {
    std::string armOnly = makeIndex({{"linux/arm64", &arm64}});
    publish("library/busybox", armOnly, "application/vnd.oci.image.index.v1+json");
    busybox(digestOf(armOnly));
    auto r = run({"busybox"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {host() + "/library/busybox", std::string("linux/amd64"), std::string("linux/arm64")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(OciTest, DOCKER002_S05_AMalformedDigestIsAnEvaluationError) {
    busybox("latest");
    auto r = run({"busybox"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("digest (oci.digest) \"latest\""), std::string("\"latest\""), std::string("base/jolt.build:4:")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    std::lock_guard lock(mu);
    EXPECT_TRUE(received.empty());
}

TEST_F(OciTest, DOCKER002_AnImageManifestDigestIsPulledWithoutAnIndex) {
    busybox(amd64.digest());
    auto r = run({"busybox"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(readFile(out("busybox/image/busybox.digest")), amd64.digest() + "\n");
}

TEST_F(OciTest, DOCKER002_ALayerWhoseDigestDiffersFailsTheJob) {
    blobs[digestOf(amd64.layer)] = "tampered";
    auto r = run({"busybox"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(digestOf(amd64.layer)), std::string::npos) << e;
    EXPECT_NE(e.find(digestOf("tampered")), std::string::npos) << e;
    EXPECT_FALSE(Exists(out("busybox/image")));
}

TEST_F(OciTest, DOCKER002_TheRegistrysCredentialsAreUsedOnlyWhenItAsks) {
    // Anonymous first: without auth, no request carries credentials.
    ASSERT_EQ(run({"busybox"}).exit_code, 0) << printed;
    {
        std::lock_guard lock(mu);
        for (const auto& x : received) EXPECT_EQ(x.authorization, "") << x.path;
    }
    // With auth, the token service gets the Docker config file's credentials.
    auth = true;
    clearReceived();
    RemoveAll(cache);
    auto r = run({"busybox"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    std::lock_guard lock(mu);
    bool asked = false;
    for (const auto& x : received) asked = asked || (x.path == "/token" && x.authorization == "Basic " + auth64());
    EXPECT_TRUE(asked);
}

// ---- DOCKER-003: rule.oci.push

TEST_F(OciTest, DOCKER003_S01_TheImageIsPushedUnderItsTags) {
    JOLT_SKIP_LINUX_WORKSPACE();
    app();
    auto r = run({"app.push"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_TRUE(manifests.contains("app@1.0"));
    EXPECT_EQ(manifests["app@1.0"].second, appImage.manifest);
    EXPECT_EQ(manifests["app@1.0"].first, "application/vnd.oci.image.manifest.v1+json");
    EXPECT_EQ(blobs[digestOf(appImage.layer)], appImage.layer);
    EXPECT_EQ(blobs[digestOf(appImage.config)], appImage.config);
    // Its line names the reference and the image's digest.
    EXPECT_NE(printed.find("oci.push app.oci.tar " + host() + "/app:1.0@" + appImage.digest()), std::string::npos) << printed;
}

TEST_F(OciTest, DOCKER003_S02_APushJobRunsInEveryBuildNeverFromTheCache) {
    app();
    ASSERT_EQ(run({"app.push"}).exit_code, 0) << printed;
    EXPECT_EQ(count("POST", "/blobs/uploads/"), 2u);
    clearReceived();
    auto r = run({"app.push"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The image's job is found in the cache; the push runs again and
    // uploads only what the registry doesn't have: nothing but the manifest.
    EXPECT_NE(printed.find("oci.push app.oci.tar"), std::string::npos) << printed;
    EXPECT_EQ(executed(r), 1u);
    EXPECT_EQ(count("POST", "/blobs/uploads/"), 0u);
    EXPECT_EQ(count("HEAD", "/blobs/"), 2u);
    EXPECT_EQ(count("PUT", "/manifests/1.0"), 1u);
}

TEST_F(OciTest, DOCKER003_S03_ThePushGoesToOtherReferencesThanTheImagesTags) {
    JOLT_SKIP_LINUX_WORKSPACE();
    app("  use rule.oci.push {\n    refs = [\"" + host() + "/app:latest\"]\n  }\n");
    auto r = run({"app.push"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(manifests.contains("app@latest"));
    EXPECT_FALSE(manifests.contains("app@1.0"));
}

TEST_F(OciTest, DOCKER003_S04_CredentialsAreNeverShown) {
    JOLT_SKIP_LINUX_WORKSPACE();
    // Security: with a registry that needs the token, a pull and a push at
    // the debug level; neither the output, the logs, any artifact nor any
    // fingerprint holds the password, the auth entry or the token.
    auth = true;
    app();
    write("app/jolt.build", readFile(Join(ws, "app/jolt.build")) + "\ntask app.all {\n  requires = [app.push, busybox]\n}\n");
    auto r = run({"app.all"}, 2);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_TRUE(manifests.contains("app@1.0"));
    std::vector<std::string> secrets = {password, auth64(), token};
    auto noSecret = [&](const std::string& where, const std::string& text) {
        for (const auto& s : secrets) EXPECT_EQ(text.find(s), std::string::npos) << where << " holds a secret";
    };
    noSecret("the output", printed);
    noSecret("the errors", errors(r));
    std::size_t files = 0;
    for (const std::string& dir : {Join(ws, ".jolt"), cache}) {
        for (const auto& rel : WalkTree(dir)) {
            std::string p = Join(dir, rel);
            if (!IsRegular(p)) continue;
            ++files;
            std::string text = readFile(p);
            noSecret(p, text);
            // Archives in the cache may be compressed: their entries too.
            if (gopp::filepath::Ext(p) == ".tar") {
                for (const auto& [name, data] : untar(p)) noSecret(p + ":" + name, data);
            }
        }
    }
    EXPECT_GT(files, 0u);
    // The logs are at the debug level.
    EXPECT_TRUE(Exists(Join(ws, ".jolt/log/latest")));
    // The fingerprints' influences.
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    for (const char* task : {"app.push", "busybox"}) {
        auto in = InspectTask(o, task, InspectLevel::debug);
        ASSERT_TRUE(in.inspection);
        for (const auto& j : in.inspection->jobs) {
            if (!j.influences) continue;
            std::string all;
            for (const auto& arg : j.influences->run) {
                for (const auto& p : arg) all += p.text + "\n";
            }
            all += j.influences->task;
            noSecret(std::string(task) + "'s influences", all);
        }
    }
}

TEST_F(OciTest, DOCKER003_S05_ARegistryThatRefusesTheCredentialsFailsTheBuild) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auth = true;
    credentials("wrong-password");
    app();
    auto r = run({"app.push"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {host() + "/app:1.0", std::string("refused the credentials")}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_EQ(e.find("wrong-password"), std::string::npos) << e;
    EXPECT_FALSE(manifests.contains("app@1.0"));
}

TEST_F(OciTest, DOCKER003_S06_APushTaskWithoutAnImageDependencyIsAnEvaluationError) {
    write("app/jolt.build", "task app.push {\n  use rule.oci.push\n}\n");
    auto r = run({"app.push"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("\"app.push\""), std::string("requires no task with an image to push")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(OciTest, DOCKER003_ARefThatIsntAReferenceIsAnEvaluationError) {
    app("  use rule.oci.push {\n    refs = [\"app:latest\"]\n  }\n");
    auto r = run({"app.push"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("\"app:latest\""), std::string("refs (oci.refs)"), std::string("app/jolt.build:")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(OciTest, DOCKER003_APulledImageIsPushedToTheRefsItIsGiven) {
    write("app/jolt.build", "task app.push {\n  requires = [busybox]\n  use rule.oci.push {\n    refs = [\"" + host() + "/mirror/busybox:1.36\"]\n  }\n}\n");
    auto r = run({"app.push"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_TRUE(manifests.contains("mirror/busybox@1.36"));
    EXPECT_EQ(manifests["mirror/busybox@1.36"].second, amd64.manifest);
}

// A workspace rule whose param file is a path: its job copies the file
// (DSL-008-S51).
const char* const copyRules = R"(rule test.copy {
  param file: path
  use host.jolttest
  job {
    inputs  = [file]
    outputs = ["copy.tar"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", file, "${out}/copy.tar"]
  }
  export copied {
    file: path = outputs("copy.tar")[0]
  }
}
)";

// DSL-008-S51, oci.pull: a later use line of the same task reads
// base.archive, the image archive rule.oci.pull provides, through a path
// param: its job waits for the oci.pull job and reads the archive, and runs
// again when the pull does.
TEST_F(OciTest, DSL008_S51_OciPullArchiveFeedsALaterRuleOfTheSameTask) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("build/rules/copy.rules", copyRules);
    auto task = [this](const std::string& digest) {
        write("app/jolt.build", std::format("task app {{\n  base = use rule.oci.pull {{\n    image  = \"{}/library/busybox\"\n    digest = \"{}\"\n"
                                            "    name   = \"busybox:1.36\"\n  }}\n  use rule.test.copy {{ file = base.archive }}\n}}\n",
                                            host(), digest));
    };
    task(digestOf(index));
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string inst = "app@linux-amd64-gcc";
    auto pull = DeclaredJobs(r, inst, "oci.pull"), copy = DeclaredJobs(r, inst, "job");
    ASSERT_EQ(pull.size(), 1u);
    ASSERT_EQ(copy.size(), 1u);
    EXPECT_TRUE(ReadsOutputOf(*copy[0], *pull[0]));
    EXPECT_TRUE(RanBefore(r, inst + " oci.pull", inst + " job")) << printed;
    const std::string pulled = readFile(out("app/image/app.oci.tar"));
    ASSERT_FALSE(pulled.empty()) << printed;
    EXPECT_EQ(readFile(out("app/copied/copy.tar")), pulled);
    r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(executed(r), 0u);
    // Pulled by the digest of its image manifest instead of the index's:
    // both jobs run again.
    task(amd64.digest());
    r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r), 2u);
    EXPECT_EQ(readFile(out("app/copied/copy.tar")), readFile(out("app/image/app.oci.tar")));
}

// ---- the registry client on its own, against the test registry

TEST_F(OciTest, DOCKER002_Integration_PullWritesAnArchiveOfOnePlatform) {
    jolt::download::Options o;
    o.transport = server->Client().Transport;
    o.waits = {};
    jolt::oci::PullJob j;
    j.image = host() + "/library/busybox";
    j.ref = *jolt::oci::ParseReference(j.image);
    j.digest = digestOf(index);
    j.platform = "linux/arm64";
    MkdirAll(Join(base, "pull"));
    auto got = jolt::oci::Pull(j, Join(base, "pull/image.oci.tar"), Join(base, "pull"), o);
    ASSERT_EQ(got.index(), 0u) << std::get<1>(got);
    EXPECT_EQ(std::get<0>(got), arm64.digest());
    auto files = untar(Join(base, "pull/image.oci.tar"));
    EXPECT_TRUE(files.contains("blobs/sha256/" + digestOf(arm64.layer).substr(7)));
    EXPECT_FALSE(files.contains("blobs/sha256/" + digestOf(amd64.layer).substr(7)));
    // The same image gives the same archive.
    auto again = jolt::oci::Pull(j, Join(base, "pull/again.oci.tar"), Join(base, "pull"), o);
    ASSERT_EQ(again.index(), 0u);
    EXPECT_EQ(readFile(Join(base, "pull/image.oci.tar")), readFile(Join(base, "pull/again.oci.tar")));
}

TEST_F(OciTest, DOCKER003_Integration_PushUploadsOnlyMissingBlobs) {
    jolt::download::Options o;
    o.transport = server->Client().Transport;
    o.waits = {};
    MkdirAll(Join(base, "push"));
    WriteFile(Join(base, "push/app.oci.tar"), archiveOf(appImage, {host() + "/app:2.0"}));
    blobs[digestOf(appImage.config)] = appImage.config;  // already there
    auto got = jolt::oci::Push(Join(base, "push/app.oci.tar"), {}, Join(base, "push"), o);
    ASSERT_EQ(got.index(), 0u) << std::get<1>(got);
    const auto& pushed = std::get<0>(got);
    ASSERT_EQ(pushed.size(), 1u);
    EXPECT_EQ(pushed[0].ref, host() + "/app:2.0");
    EXPECT_EQ(pushed[0].digest, appImage.digest());
    EXPECT_EQ(pushed[0].uploaded, 1u);
    EXPECT_EQ(manifests["app@2.0"].second, appImage.manifest);
}

// ---- DOCKER-001: rule.oci.build

namespace {

// A layer's entries: name, mode, owner, time and content.
struct LayerEntry {
    std::string name;
    std::int64_t mode = 0;
    long uid = 0, gid = 0;
    std::int64_t mtime = 0;
    std::string content;
    char type = 0;
    std::string link;
};

std::vector<LayerEntry> layerEntries(const std::string& data) {
    std::vector<LayerEntry> out;
    gopp::ptr<gopp::io::Reader> r = gopp::strings::NewReader(gopp::string(data));
    if (data.size() > 2 && static_cast<unsigned char>(data[0]) == 0x1f) {
        auto [zr, zerr] = gopp::gzip::NewReader(r);
        if (zerr) return out;
        r = zr;
    }
    auto tr = gopp::tar::NewReader(r);
    for (;;) {
        auto [h, e] = tr->Next();
        if (e) break;
        auto [b, re] = gopp::io::ReadAll(*tr);
        out.push_back(LayerEntry{h.Name.str(), h.Mode, static_cast<long>(h.Uid), static_cast<long>(h.Gid), h.ModTime.Unix(),
                                 std::string(gopp::asStringView(b)), static_cast<char>(h.Typeflag), h.Linkname.str()});
    }
    return out;
}

// A built image: its archive's files, index, manifest and config.
struct Built {
    std::map<std::string, std::string> files;
    json::Value index, manifest, config;
    std::string digest;
    std::vector<std::string> layers;  // layer digests
    std::string blob(const std::string& digest) { return files["blobs/sha256/" + digest.substr(7)]; }
};

Built readImage(const std::string& archive) {
    Built b;
    b.files = untar(archive);
    (void)json::Unmarshal(std::string_view(b.files["index.json"]), &b.index);
    if (!b.index["manifests"].IsArray() || b.index["manifests"].size() == 0) return b;
    b.digest = std::as_const(b.index)["manifests"][std::size_t{0}]["digest"].AsString().str();
    (void)json::Unmarshal(std::string_view(b.blob(b.digest)), &b.manifest);
    (void)json::Unmarshal(std::string_view(b.blob(b.manifest["config"]["digest"].AsString().str())), &b.config);
    for (std::size_t k = 0; k < b.manifest["layers"].size(); ++k) b.layers.push_back(std::as_const(b.manifest)["layers"][k]["digest"].AsString().str());
    return b;
}

}  // namespace

class OciBuildTest : public OciTest {
protected:
    // app/: the Dockerfile and app.image, which builds it on busybox:1.36
    // (DOCKER-001's Background); use holds more of its use block.
    void buildApp(const std::string& dockerfile = "FROM busybox:1.36\nCOPY hello.sh /hello.sh\n", const std::string& use = "") {
        write("app/hello.sh", "echo hello\n");
        if (!dockerfile.empty()) write("app/Dockerfile", dockerfile);
        // In canonical format: the use block's assignments aligned (DSL-017).
        std::vector<std::pair<std::string, std::string>> lines = {{"tags", "[\"registry.example/app:1.0\"]"}};
        std::istringstream in(use);
        for (std::string line; std::getline(in, line);) {
            auto eq = line.find(" = ");
            if (eq == std::string::npos) continue;
            std::string name = line.substr(0, eq);
            name = name.substr(name.find_first_not_of(' '));
            while (!name.empty() && name.back() == ' ') name.pop_back();
            lines.emplace_back(name, line.substr(eq + 3));
        }
        std::size_t width = 0;
        for (const auto& [n, v] : lines) width = std::max(width, n.size());
        std::string block;
        for (const auto& [n, v] : lines) block += "    " + n + std::string(width - n.size(), ' ') + " = " + v + "\n";
        write("app/jolt.build", "task app.image {\n  requires = [busybox]\n  use rule.oci.build {\n" + block + "  }\n}\n");
    }
    std::string archive() const { return out("app.image/image/app.image.oci.tar"); }
    static std::vector<std::string> ran(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& j : r.jobs) {
            if (j.kind == "job") out.push_back(j.name);
        }
        return out;
    }
};

TEST_F(OciBuildTest, DOCKER001_S01_JoltAssemblesTheImageAndPublishesItAsAnOciArchive) {
    buildApp();
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded app.image@linux-amd64-gcc oci.build 0"), std::string::npos) << printed;
    Built b = readImage(archive());
    ASSERT_FALSE(b.digest.empty()) << printed;
    EXPECT_NE(b.files["index.json"].find("\"org.opencontainers.image.ref.name\":\"registry.example/app:1.0\""), std::string::npos) << b.files["index.json"];
    // The layers of busybox:1.36, then one holding /hello.sh, owned by 0:0, time 0.
    ASSERT_EQ(b.layers.size(), 2u);
    EXPECT_EQ(b.layers[0], digestOf(amd64.layer));
    auto entries = layerEntries(b.blob(b.layers[1]));
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].name, "hello.sh");
    EXPECT_EQ(entries[0].content, "echo hello\n");
    EXPECT_EQ(entries[0].uid, 0);
    EXPECT_EQ(entries[0].gid, 0);
    EXPECT_EQ(entries[0].mtime, 0);
    EXPECT_EQ(entries[0].mode & 0777, 0644);
    EXPECT_EQ(b.config["created"].AsString().str(), "1970-01-01T00:00:00Z");
    EXPECT_EQ(b.config["architecture"].AsString().str(), "amd64");
    EXPECT_EQ(readFile(out("app.image/image/app.image.digest")), b.digest + "\n");
    // It runs no command: nothing is executed in a sandbox, no job has a command line.
    for (const auto& i : r.instances) {
        for (const auto& j : i.jobs) {
            if (j.kind == "oci.build") {
                EXPECT_TRUE(j.run.empty());
            }
        }
    }
}

// The build context is the tree a rule.tree of the same task lays out from
// the Dockerfile and the program of the task app (FILES-001, DSL-008 rule
// 36): the oci.build job waits for the tree job and reads the context from
// its output.
TEST_F(OciBuildTest, DOCKER001_S21_TheBuildContextIsATreeThatARuleOfTheSameTaskAssembles) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("build/rules/test.rules", std::string(imageRules) +
                                        "\nrule test.program {\n  param program: path\n  use host.jolttest\n  job {\n    inputs  = [program]\n"
                                        "    outputs = [\"app\"]\n    run     = [\"${host.jolttest}\", \"__jolt-test\", \"copy\", program, \"${out}/app\"]\n  }\n"
                                        "  export bin {\n    program = outputs(\"app\")\n  }\n}\n");
    write("program/jolt.build", "task app {\n  use rule.test.program { program = \"app.sh\" }\n}\n");
    write("program/app.sh", "#!/bin/sh\necho app 1\n");
    write("app/Dockerfile", "FROM busybox:1.36\nCOPY bin/app /usr/bin/app\n");
    write("app/jolt.build", "task app.image {\n  requires = [busybox, app]\n  t = use rule.tree {\n    files = {\n      \"Dockerfile\" = \"Dockerfile\",\n"
                            "      \"bin/app\" = app.bin.program,\n    }\n  }\n  use rule.oci.build {\n    context = t.dir\n    source  = \"Dockerfile\"\n  }\n}\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::size_t treeDone = 0, buildStarted = 0;
    for (const auto& j : r.jobs) {
        if (j.kind != "job") continue;
        if (j.name == "app.image@linux-amd64-gcc tree") treeDone = j.finished;
        if (j.name.starts_with("app.image@linux-amd64-gcc oci.build")) buildStarted = j.started;
    }
    ASSERT_GT(treeDone, 0u) << printed;
    EXPECT_GT(buildStarted, treeDone) << printed;
    Built b = readImage(out("app.image/image/app.image.oci.tar"));
    ASSERT_EQ(b.layers.size(), 2u) << printed;
    bool copied = false;
    for (const auto& e : layerEntries(b.blob(b.layers[1]))) {
        if (e.name == "usr/bin/app") copied = e.content == "#!/bin/sh\necho app 1\n";
    }
    EXPECT_TRUE(copied);
    // A new program builds the tree and the image again.
    write("program/app.sh", "#!/bin/sh\necho app 2\n");
    r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded app.image@linux-amd64-gcc tree"), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded app.image@linux-amd64-gcc oci.build"), std::string::npos) << printed;
    b = readImage(out("app.image/image/app.image.oci.tar"));
    ASSERT_EQ(b.layers.size(), 2u);
    copied = false;
    for (const auto& e : layerEntries(b.blob(b.layers[1]))) {
        if (e.name == "usr/bin/app") copied = e.content == "#!/bin/sh\necho app 2\n";
    }
    EXPECT_TRUE(copied);
}

// The defaults of platform and tags, from the configuration and the task's
// name, are in each declared job's own fields, so that a worker, which has
// neither, builds the same image (DIST-001).
TEST_F(OciBuildTest, DOCKER001_TheDefaultPlatformAndTagsAreInTheJobsOwnFields) {
    write("app/hello.sh", "echo hello\n");
    write("app/Dockerfile", "FROM scratch AS files\nCOPY hello.sh /hello.sh\nFROM scratch\nCOPY --from=files /hello.sh /srv/hello.sh\n");
    write("app/jolt.build", "task app.image {\n  use rule.oci.build\n}\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::size_t builds = 0;
    for (const auto& i : r.instances) {
        if (i.name != "app.image@linux-amd64-gcc") continue;
        for (const auto& j : i.jobs) {
            if (j.kind != "oci.build") continue;
            ++builds;
            ASSERT_TRUE(j.fields.contains("platform"));
            EXPECT_EQ(j.fields.at("platform").Plain(), "linux/amd64");
            ASSERT_TRUE(j.fields.contains("tags"));
            ASSERT_EQ(j.fields.at("tags").items.size(), 1u);
            EXPECT_EQ(j.fields.at("tags").items[0].Plain(), "app.image");
        }
    }
    EXPECT_EQ(builds, 2u);
    Built b = readImage(archive());
    EXPECT_NE(b.files["index.json"].find("\"org.opencontainers.image.ref.name\":\"app.image\""), std::string::npos) << b.files["index.json"];
}

TEST_F(OciBuildTest, DOCKER001_S02_BuildingAgainWithTheSameInputsFindsTheImageInTheCache) {
    buildApp();
    ASSERT_EQ(run({"app.image"}).exit_code, 0) << printed;
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(executed(r), 0u) << printed;
}

TEST_F(OciBuildTest, DOCKER001_S03_EditingAFileOfTheContextBuildsTheImageAgainWithAnotherDigest) {
    buildApp();
    ASSERT_EQ(run({"app.image"}).exit_code, 0) << printed;
    std::string before = readImage(archive()).digest;
    write("app/hello.sh", "echo changed\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(ran(r).size(), 1u) << printed;
    EXPECT_NE(readImage(archive()).digest, before);
}

TEST_F(OciBuildTest, DOCKER001_S04_TheSameInputsGiveTheSameDigest) {
    buildApp();
    ASSERT_EQ(run({"app.image"}).exit_code, 0) << printed;
    std::string bytes = readFile(archive());
    std::string before = readImage(archive()).digest;
    RemoveAll(cache);
    RemoveAll(Join(ws, ".jolt"));
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(readImage(archive()).digest, before);
    EXPECT_EQ(readFile(archive()), bytes);
}

TEST_F(OciBuildTest, DOCKER001_S05_AFromImageNoDependencyProvidesIsAnError) {
    buildApp("FROM alpine:3.20\nCOPY hello.sh /hello.sh\n");
    auto r = run({"app.image"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("alpine:3.20"), std::string("app/Dockerfile:1:"), std::string("no dependency provides")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(executed(r), 0u);
}

TEST_F(OciBuildTest, DOCKER001_S07_BuildOptionsReachTheBuilder) {
    buildApp("ARG VERSION=0\nFROM busybox:1.36 AS build\nARG VERSION\nCOPY hello.sh /v-${VERSION}.sh\n"
             "FROM scratch AS runtime\nARG VERSION\nCOPY --from=build /v-${VERSION}.sh /hello.sh\nLABEL version=$VERSION\n"
             "FROM busybox:1.36 AS last\n",
             "    buildargs = { VERSION = \"1.0\" }\n    labels    = { team = \"infra\" }\n    target    = \"runtime\"\n    platform  = \"linux/arm64\"\n");
    // The stage build is for linux/arm64 too: busybox provides its image of
    // linux/arm64 (DOCKER-006 rule 4).
    write("base/jolt.build", std::format("task busybox {{\n  use rule.oci.pull {{\n    image    = \"{}/library/busybox\"\n    digest   = \"{}\"\n"
                                         "    name     = \"busybox:1.36\"\n    platform = \"linux/arm64\"\n  }}\n}}\n",
                                         host(), digestOf(index)));
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    // The stage runtime, from scratch: one layer, its file copied from the
    // stage build, where ARG VERSION was 1.0.
    ASSERT_EQ(b.layers.size(), 1u);
    auto entries = layerEntries(b.blob(b.layers[0]));
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].name, "hello.sh");
    EXPECT_EQ(b.config["architecture"].AsString().str(), "arm64");
    EXPECT_NE(b.files["index.json"].find("\"architecture\":\"arm64\""), std::string::npos);
    EXPECT_EQ(b.config["config"]["Labels"]["team"].AsString().str(), "infra");
    EXPECT_EQ(b.config["config"]["Labels"]["version"].AsString().str(), "1.0");
    // The stage last isn't needed: it gets no job.
    for (const auto& n : ran(r)) EXPECT_EQ(n.find("oci.build last"), std::string::npos) << n;
}

TEST_F(OciBuildTest, DOCKER001_S08_ACompressedArchive) {
    buildApp("FROM busybox:1.36\nCOPY hello.sh /hello.sh\n", "    compression = \"gz\"\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string gz = out("app.image/image/app.image.oci.tar.gz");
    ASSERT_TRUE(Exists(gz));
    EXPECT_FALSE(Exists(archive()));
    std::string data = readFile(gz);
    ASSERT_GT(data.size(), 2u);
    EXPECT_EQ(static_cast<unsigned char>(data[0]), 0x1f);
    bool index = false;
    for (const auto& e : layerEntries(data)) index = index || e.name == "index.json";
    EXPECT_TRUE(index);
}

// S18: the archive, compressed with bzip2, xz, zstd or lz4, decompresses
// with that format's decoder (go++'s, which the tools' formats are) to the
// image's OCI archive, whose image is the uncompressed build's.
TEST_F(OciBuildTest, DOCKER001_S18_TheImageArchiveIsCompressedAsCompressionSays) {
    buildApp();
    auto plain = run({"app.image"});
    ASSERT_EQ(plain.exit_code, 0) << errors(plain) << printed;
    const std::string uncompressed = readFile(archive());
    ASSERT_FALSE(uncompressed.empty());
    for (std::string c : {"bz2", "xz", "zst", "lz4"}) {
        SCOPED_TRACE(c);
        buildApp("FROM busybox:1.36\nCOPY hello.sh /hello.sh\n", "    compression = \"" + c + "\"\n");
        auto r = run({"app.image"});
        ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
        // The field archive names app.image.oci.tar.<compression>.
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        auto in = InspectTask(o, "app.image", InspectLevel::debug);
        ASSERT_TRUE(in.inspection) << (in.errors.empty() ? "" : in.errors[0]);
        const auto& field = in.inspection->artifacts.at("image").at("archive");
        ASSERT_EQ(field.items.size(), 1u) << field.String();
        EXPECT_EQ(Base(field.items[0].text), "app.image.oci.tar." + c) << field.String();
        const std::string file = out("app.image/image/app.image.oci.tar." + c);
        ASSERT_TRUE(Exists(file));
        EXPECT_FALSE(Exists(archive()));
        gopp::ptr<gopp::io::Reader> data = gopp::strings::NewReader(gopp::string(readFile(file)));
        gopp::ptr<gopp::io::Reader> zr;
        if (c == "bz2") {
            zr = gopp::bzip2::NewReader(data);
        } else if (c == "xz") {
            auto [x, err] = gopp::xz::NewReader(data);
            ASSERT_FALSE(err) << err;
            zr = x;
        } else if (c == "zst") {
            auto [z, err] = gopp::zstd::NewReader(data);
            ASSERT_FALSE(err) << err;
            zr = z;
        } else {
            zr = gopp::lz4::NewReader(data);
        }
        auto [tarData, err] = gopp::io::ReadAll(*zr);
        ASSERT_FALSE(err) << err;
        EXPECT_EQ(std::string(gopp::asStringView(tarData)), uncompressed);
    }
}

TEST_F(OciBuildTest, DOCKER001_S09_AnExtractedRootFileSystemInsteadOfAnArchive) {
    buildApp("FROM busybox:1.36\nCOPY hello.sh /hello.sh\n", "    extract = true\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(out("app.image/image/rootfs/hello.sh")), "echo hello\n");
    EXPECT_EQ(readFile(out("app.image/image/rootfs/hello.txt")), "hello amd64\n");
    EXPECT_FALSE(Exists(archive()));
}

// An image whose layer holds "bin/busybox", the link "bin/sh" with
// target and the empty directories dirs, as makeImage builds one.
static Image busyboxImage(const std::string& target, const std::vector<std::string>& dirs = {}) {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = gopp::gzip::NewWriter(buf);
    auto tw = tar::NewWriter(zw);
    tar::Header f;
    f.Name = gopp::string("bin/busybox");
    f.Typeflag = tar::TypeReg;
    f.Mode = 0755;
    f.Size = 7;
    EXPECT_FALSE(tw->WriteHeader(f));
    EXPECT_FALSE(gopp::io::WriteString(*tw, "busybox").second);
    tar::Header l;
    l.Name = gopp::string("bin/sh");
    l.Typeflag = tar::TypeSymlink;
    l.Linkname = gopp::string(target);
    l.Mode = 0777;
    EXPECT_FALSE(tw->WriteHeader(l));
    for (const auto& d : dirs) {
        tar::Header h;
        h.Name = gopp::string(d);
        h.Typeflag = tar::TypeDir;
        h.Mode = 0755;
        EXPECT_FALSE(tw->WriteHeader(h));
    }
    EXPECT_FALSE(tw->Close());
    EXPECT_FALSE(zw->Close());
    Image i;
    i.layer = std::string(gopp::asStringView(buf->Bytes()));
    i.config = std::format(R"({{"architecture":"amd64","os":"linux","config":{{"Labels":{{"layer":"{}"}}}},"rootfs":{{"type":"layers","diff_ids":[]}}}})",
                           digestOf(i.layer));
    i.manifest = std::format(
        R"({{"schemaVersion":2,"mediaType":"application/vnd.oci.image.manifest.v1+json","config":{{"mediaType":"application/vnd.oci.image.config.v1+json","digest":"{}","size":{}}},"layers":[{{"mediaType":"application/vnd.oci.image.layer.v1.tar+gzip","digest":"{}","size":{}}}]}})",
        digestOf(i.config), i.config.size(), digestOf(i.layer), i.layer.size());
    return i;
}

TEST_F(OciBuildTest, CACHE004_S09_AnExtractedImageRootFileSystemKeepsItsLinks) {
    Image bb = busyboxImage("busybox");
    addImage("library/busybox", bb);
    busybox(bb.digest());
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string sh = out("app.image/image/rootfs/bin/sh");
    ASSERT_TRUE(IsSymlink(sh)) << sh;
    EXPECT_EQ(Readlink(sh), std::string("busybox"));
    EXPECT_EQ(readFile(sh), "busybox");
}

// The image's empty directories stay in rootfs/, empty (CACHE-005).
TEST_F(OciBuildTest, CACHE005_AnExtractedImageRootFileSystemKeepsItsEmptyDirectories) {
    Image bb = busyboxImage("busybox", {"tmp/", "usr/lib/"});
    addImage("library/busybox", bb);
    busybox(bb.digest());
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const char* d : {"tmp", "usr/lib"}) {
        std::string p = out(std::string("app.image/image/rootfs/") + d);
        EXPECT_TRUE(LstatIsDir(p)) << p;
        EXPECT_TRUE(IsEmptyDir(p)) << p;
    }
    EXPECT_EQ(readFile(out("app.image/image/rootfs/bin/busybox")), "busybox");
}

// An absolute target is rewritten as relative (S12), and the rewritten
// link still keeps the target rule: one that names nothing in rootfs/ fails
// the job, naming the link and its rewritten target.
TEST_F(OciBuildTest, CACHE004_S12_ARewrittenImageLinkThatNamesNothingFailsTheJob) {
    Image bb = busyboxImage("/bin/ash");
    addImage("library/busybox", bb);
    busybox(bb.digest());
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {std::string("app.image@linux-amd64-gcc"), std::string("\"rootfs/bin/sh\""), std::string("\"ash\"")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(OciBuildTest, DOCKER001_S10_AnImageBuiltByAnotherTaskIsABaseImage) {
    write("base2/base.txt", "base\n");
    write("base2/Dockerfile", "FROM busybox:1.36\nCOPY base.txt /base.txt\n");
    write("base2/jolt.build", "task app.base {\n  requires = [busybox]\n  use rule.oci.build {\n    tags = [\"app-base:1\"]\n  }\n}\n");
    buildApp("FROM app-base:1\nCOPY hello.sh /hello.sh\n");
    write("app/jolt.build", "task app.image {\n  requires = [app.base]\n  use rule.oci.build {\n    tags = [\"registry.example/app:1.0\"]\n  }\n}\n");
    auto r = run({"app.image", "app.base"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built base = readImage(out("app.base/image/app.base.oci.tar"));
    Built b = readImage(archive());
    ASSERT_EQ(base.layers.size(), 2u);
    ASSERT_EQ(b.layers.size(), 3u);
    EXPECT_EQ(b.layers[0], base.layers[0]);
    EXPECT_EQ(b.layers[1], base.layers[1]);
}

// DSL-008 (rule on builtin rules): rule.oci.build provides its image's
// files, archive or rootfs, and digest, so that a later use line of the same
// task reads them through a path param.
TEST_F(OciBuildTest, DSL008_OciBuildProvidesItsArchiveAndRootfsToALaterRule) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    buildApp();
    write("build/rules/copy.rules", copyRules);
    write("app/add.patch", "--- /dev/null\n+++ b/extra.txt\n@@ -0,0 +1 @@\n+extra\n");
    write("app/jolt.build", "task app.image {\n  requires = [busybox]\n  img = use rule.oci.build {\n    tags = [\"registry.example/app:1.0\"]\n  }\n"
                            "  use rule.test.copy { file = img.archive }\n}\n\n"
                            "task app.rootfs {\n  requires = [busybox]\n  img = use rule.oci.build {\n    tags    = [\"registry.example/app:1.0\"]\n"
                            "    extract = true\n  }\n  use rule.patch {\n    dir     = img.rootfs\n    patches = [\"add.patch\"]\n    strip   = 1\n  }\n}\n");
    auto r = run({"app.image", "app.rootfs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The archive, copied by a job that waited for the build.
    auto build = DeclaredJobs(r, "app.image@linux-amd64-gcc", "oci.build"), copy = DeclaredJobs(r, "app.image@linux-amd64-gcc", "job");
    ASSERT_EQ(build.size(), 1u);
    ASSERT_EQ(copy.size(), 1u);
    EXPECT_TRUE(ReadsOutputOf(*copy[0], *build[0]));
    EXPECT_TRUE(RanBefore(r, "app.image@linux-amd64-gcc oci.build", "app.image@linux-amd64-gcc job")) << printed;
    EXPECT_EQ(readFile(out("app.image/copied/copy.tar")), readFile(archive()));
    // The root file system, patched by a job that waited for the build.
    build = DeclaredJobs(r, "app.rootfs@linux-amd64-gcc", "oci.build");
    auto patch = DeclaredJobs(r, "app.rootfs@linux-amd64-gcc", "patch");
    ASSERT_EQ(build.size(), 1u);
    ASSERT_EQ(patch.size(), 1u);
    EXPECT_TRUE(ReadsOutputOf(*patch[0], *build[0]));
    EXPECT_TRUE(RanBefore(r, "app.rootfs@linux-amd64-gcc oci.build", "app.rootfs@linux-amd64-gcc patch")) << printed;
    const std::string tree = out("app.rootfs/patched/tree");
    EXPECT_EQ(readFile(Join(tree, "hello.sh")), "echo hello\n");
    EXPECT_EQ(readFile(Join(tree, "extra.txt")), "extra\n");
}

TEST_F(OciBuildTest, DSL008_OciBuildProvidesItsCompressedArchiveToALaterRule) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    buildApp();
    write("build/rules/copy.rules", copyRules);
    write("app/jolt.build", "task app.image {\n  requires = [busybox]\n  img = use rule.oci.build {\n    tags        = [\"registry.example/app:1.0\"]\n"
                            "    compression = \"xz\"\n  }\n  use rule.test.copy { file = img.archive }\n}\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // archive names the xz-compressed archive, which the later rule copies.
    EXPECT_EQ(readFile(out("app.image/copied/copy.tar")), readFile(archive() + ".xz"));
}

TEST_F(OciBuildTest, DOCKER001_S11_ADockerfileGivenAsText) {
    buildApp("", "    source = \"FROM busybox:1.36\\nCMD [\\\"true\\\"]\"\n");
    ASSERT_FALSE(Exists(Join(ws, "app/Dockerfile")));
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    ASSERT_TRUE(b.config["config"]["Cmd"].IsArray());
    EXPECT_EQ(std::as_const(b.config)["config"]["Cmd"][std::size_t{0}].AsString().str(), "true");
    EXPECT_EQ(b.layers.size(), 1u);
}

TEST_F(OciBuildTest, DOCKER001_S13_AnInstructionOutsideTheStableSyntaxIsAnEvaluationError) {
    buildApp("FROM busybox:1.36\nCOPY hello.sh /hello.sh\nRUN --network=host wget -O /x https://files.example/x\n");
    auto r = run({"app.image"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("app/Dockerfile:3:"), std::string("--network=host")}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_EQ(executed(r), 0u);
}

TEST_F(OciBuildTest, DOCKER001_S14_IndependentStagesAreBuiltInParallel) {
    write("app/docs/index.html", "<p>docs</p>\n");
    write("app/assets/logo.svg", "<svg/>\n");
    buildApp("FROM busybox:1.36 AS docs\nCOPY docs/ /docs/\nFROM busybox:1.36 AS assets\nCOPY assets/ /assets/\n"
             "FROM scratch\nCOPY --from=docs /docs /srv/docs\nCOPY --from=assets /assets /srv/assets\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // Three jobs, the final stage's after both, which depend on nothing
    // but the base image, so they may run at the same time.
    std::map<std::string, const JobInfo*> jobs;
    for (const auto& j : r.jobs) {
        if (j.kind == "job") jobs[j.name] = &j;
    }
    ASSERT_TRUE(jobs.contains("app.image@linux-amd64-gcc oci.build docs")) << printed;
    ASSERT_TRUE(jobs.contains("app.image@linux-amd64-gcc oci.build assets")) << printed;
    ASSERT_TRUE(jobs.contains("app.image@linux-amd64-gcc oci.build 2")) << printed;
    for (const auto& i : r.instances) {
        if (i.name != "app.image@linux-amd64-gcc") continue;
        std::map<std::string, const jolt::dsl::DeclaredJob*> byLabel;
        for (const auto& j : i.jobs) {
            if (j.kind == "oci.build") byLabel[j.fields.at("stage_label").Plain()] = &j;
        }
        ASSERT_EQ(byLabel.size(), 3u);
        auto reads = [&](const std::string& reader, const std::string& stage) {
            for (const auto& in : byLabel[reader]->inputs) {
                if (in.producer == byLabel[stage]->id) return true;
            }
            return false;
        };
        EXPECT_TRUE(reads("2", "docs"));
        EXPECT_TRUE(reads("2", "assets"));
        EXPECT_FALSE(reads("docs", "assets"));
        EXPECT_FALSE(reads("assets", "docs"));
    }
    Built b = readImage(archive());
    ASSERT_EQ(b.layers.size(), 2u);
    auto docs = layerEntries(b.blob(b.layers[0]));
    bool found = false;
    for (const auto& e : docs) found = found || (e.name == "srv/docs/index.html" && e.content == "<p>docs</p>\n");
    EXPECT_TRUE(found);
}

TEST_F(OciBuildTest, DOCKER001_S15_OnlyTheStagesWhoseInputsChangedAreBuiltAgain) {
    write("app/docs/index.html", "<p>docs</p>\n");
    write("app/assets/logo.svg", "<svg/>\n");
    buildApp("FROM busybox:1.36 AS docs\nCOPY docs/ /docs/\nFROM busybox:1.36 AS assets\nCOPY assets/ /assets/\n"
             "FROM scratch\nCOPY --from=docs /docs /srv/docs\nCOPY --from=assets /assets /srv/assets\n");
    ASSERT_EQ(run({"app.image"}).exit_code, 0) << printed;
    write("app/docs/index.html", "<p>new docs</p>\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto names = ran(r);
    std::sort(names.begin(), names.end());
    EXPECT_EQ(names, (std::vector<std::string>{"app.image@linux-amd64-gcc oci.build 2", "app.image@linux-amd64-gcc oci.build docs"})) << printed;
}

TEST_F(OciBuildTest, DOCKER001_InstructionsSetTheConfigurationAndLayers) {
    write("app/bin/tool", "#!/bin/sh\n");
    Chmod(Join(ws, "app/bin/tool"), 0755);
    // An archive for ADD to unpack.
    write("app/data.tar", archiveOf(arm64, {}));
    buildApp("FROM busybox:1.36\nENV APP=/opt/app PATH=/bin\nWORKDIR $APP\nCOPY --chown=1000:1000 --chmod=750 bin/ bin/\nADD data.tar /data/\n"
             "USER 1000:1000\nEXPOSE 8080 53/udp\nVOLUME /var/data\nSTOPSIGNAL SIGTERM\nENTRYPOINT [\"/opt/app/bin/tool\"]\nCMD --help\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    const json::Value& c = b.config["config"];
    EXPECT_EQ(c["WorkingDir"].AsString().str(), "/opt/app");
    EXPECT_EQ(c["User"].AsString().str(), "1000:1000");
    EXPECT_TRUE(c["ExposedPorts"]["8080/tcp"].IsObject());
    EXPECT_TRUE(c["ExposedPorts"]["53/udp"].IsObject());
    EXPECT_TRUE(c["Volumes"]["/var/data"].IsObject());
    EXPECT_EQ(c["StopSignal"].AsString().str(), "SIGTERM");
    EXPECT_EQ(c["Entrypoint"][0].AsString().str(), "/opt/app/bin/tool");
    EXPECT_EQ(c["Cmd"][2].AsString().str(), "--help");
    bool env = false;
    for (const auto& e : c["Env"].AsArray()) env = env || e.AsString().str() == "APP=/opt/app";
    EXPECT_TRUE(env);
    ASSERT_EQ(b.layers.size(), 3u);
    auto copied = layerEntries(b.blob(b.layers[1]));
    bool tool = false;
    for (const auto& e : copied) {
        if (e.name != "opt/app/bin/tool") continue;
        tool = true;
        EXPECT_EQ(e.uid, 1000);
        EXPECT_EQ(e.gid, 1000);
        EXPECT_EQ(e.mode & 0777, 0750);
    }
    EXPECT_TRUE(tool);
    // Entries are sorted: parents before what is in them.
    for (std::size_t k = 1; k < copied.size(); ++k) EXPECT_LT(copied[k - 1].name, copied[k].name);
    auto added = layerEntries(b.blob(b.layers[2]));
    bool index = false;
    for (const auto& e : added) index = index || e.name == "data/index.json";
    EXPECT_TRUE(index);
}

TEST_F(OciBuildTest, DOCKER001_AnUnsupportedInstructionIsAnErrorNamingItsLine) {
    buildApp("FROM busybox:1.36\nCROSSBUILD true\n");
    auto r = run({"app.image"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    EXPECT_NE(e.find("app/Dockerfile:2:"), std::string::npos) << e;
    EXPECT_NE(e.find("CROSSBUILD isn't supported"), std::string::npos) << e;
    buildApp("FROM busybox:1.36\nCOPY --colour hello.sh /\n");
    e = errors(run({"app.image"}));
    EXPECT_NE(e.find("COPY --colour isn't supported"), std::string::npos) << e;
}

TEST_F(OciBuildTest, DOCKER001_ParamErrorsNameTheTaskAndTheParam) {
    buildApp("FROM busybox:1.36\n", "");
    write("app/jolt.build", "task app.image {\n  requires = [busybox]\n  use rule.oci.build {\n    tags = []\n  }\n}\n");
    std::string e = errors(run({"app.image"}));
    EXPECT_NE(e.find("tags (oci.tags)"), std::string::npos) << e;
    EXPECT_NE(e.find("app/jolt.build:4:"), std::string::npos) << e;
    write("app/jolt.build", "task app.image {\n  requires = [busybox]\n  use rule.oci.build {\n    source = \"Missing\"\n  }\n}\n");
    e = errors(run({"app.image"}));
    EXPECT_NE(e.find("source (oci.source)"), std::string::npos) << e;
    write("app/jolt.build", "task app.image {\n  requires = [busybox]\n  use rule.oci.build {\n    platform = \"linux\"\n  }\n}\n");
    e = errors(run({"app.image"}));
    EXPECT_NE(e.find("platform (oci.platform)"), std::string::npos) << e;
}

// A rule whose param for the field tags has another name: the task sets it
// to [], in its use block or in task scope, so an empty tags list is an
// error naming the param, not the default tag (DOCKER-001, DSL-008).
TEST_F(OciBuildTest, DOCKER001_EmptyTagsSetThroughAParamOfAnotherNameIsAnError) {
    buildApp("FROM busybox:1.36\n", "");
    write("build/rules/img.rules",
          "rule img.build {\n  param dir: path\n  param names: list<string> = [\"x:1\"]\n\n  job oci.build {\n    context = dir\n    tags    = names\n  }\n}\n");
    write("app/jolt.build", "task app.image {\n  requires = [busybox]\n  use rule.img.build {\n    names = []\n    dir   = \".\"\n  }\n}\n");
    std::string e = errors(run({"app.image"}));
    EXPECT_NE(e.find("app/jolt.build:4:"), std::string::npos) << e;
    EXPECT_NE(e.find("names (img.names) is empty; an image needs a tag"), std::string::npos) << e;
    write("app/jolt.build", "task app.image {\n  requires  = [busybox]\n  img.names = []\n  img.dir   = \".\"\n  use rule.img.build\n}\n");
    e = errors(run({"app.image"}));
    EXPECT_NE(e.find("app/jolt.build:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("img.names is empty; an image needs a tag"), std::string::npos) << e;
}

TEST_F(OciBuildTest, DOCKER001_TheDefaultTagIsTheTasksName) {
    buildApp();
    write("app/jolt.build", "task app.image {\n  requires = [busybox]\n  use rule.oci.build\n}\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(readImage(archive()).files["index.json"].find("\"org.opencontainers.image.ref.name\":\"app.image\""), std::string::npos);
}

TEST_F(OciBuildTest, DOCKER003_ABuiltImageIsPushedUnderItsTags) {
    buildApp("FROM busybox:1.36\nCOPY hello.sh /hello.sh\n");
    write("app/jolt.build", "task app.image {\n  requires = [busybox]\n  use rule.oci.build {\n    tags = [\"" + host() +
                                "/app:3.0\"]\n  }\n}\n\ntask app.push {\n  requires = [app.image]\n  use rule.oci.push\n}\n");
    auto r = run({"app.push", "app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_TRUE(manifests.contains("app@3.0"));
    EXPECT_EQ(manifests["app@3.0"].second, readImage(archive()).blob(readImage(archive()).digest));
}

// ---- Layers are applied within rootfs/ (DOCKER-001, CACHE-004): an entry
// below a link that an earlier entry or layer made goes through the link
// when it names a directory inside rootfs/; a link that leads outside or
// names nothing fails the job, naming the job, the layer, the entry and the
// link, and nothing is written, removed or read outside rootfs/.

namespace {

// An entry of a test layer: a file ('0') with its content, a directory
// ('5'), a symbolic link ('2') or a hard link ('1') with its target.
struct TarEntry {
    std::string name;
    char type;
    std::string text;
    int mode = 0;  // 0: 0755 for a directory, else 0644
};

std::string tarLayer(const std::vector<TarEntry>& entries) {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = gopp::gzip::NewWriter(buf);
    auto tw = tar::NewWriter(zw);
    for (const auto& e : entries) {
        tar::Header h;
        h.Name = gopp::string(e.name);
        h.Typeflag = static_cast<decltype(h.Typeflag)>(e.type);
        h.Mode = e.mode ? e.mode : e.type == '5' ? 0755 : 0644;
        if (e.type == '2' || e.type == '1') h.Linkname = gopp::string(e.text);
        if (e.type == '0') h.Size = static_cast<gopp::int64>(e.text.size());
        EXPECT_FALSE(tw->WriteHeader(h));
        if (e.type == '0') {
            EXPECT_FALSE(gopp::io::WriteString(*tw, e.text).second);
        }
    }
    EXPECT_FALSE(tw->Close());
    EXPECT_FALSE(zw->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

}  // namespace

class LayerLinkTest : public OciBuildTest {
protected:
    std::string outside;  // a directory outside rootfs/ that no layer may touch
    void SetUp() override {
        OciBuildTest::SetUp();
        outside = Join(base, "outside");
        MkdirAll(outside);
        WriteFile(Join(outside, "victim"), "victim\n");
        WriteFile(Join(outside, "secret"), "secret\n");
    }
    // busybox:1.36 as an image of these layers, in order; their digests.
    std::vector<std::string> baseImage(const std::vector<std::vector<TarEntry>>& layers) {
        std::vector<std::string> digests;
        std::string ls;
        for (const auto& l : layers) {
            std::string data = tarLayer(l);
            digests.push_back(digestOf(data));
            ls += std::format(R"({}{{"mediaType":"application/vnd.oci.image.layer.v1.tar+gzip","digest":"{}","size":{}}})", ls.empty() ? "" : ",",
                              digests.back(), data.size());
            blobs[digests.back()] = data;
        }
        std::string config = std::format(R"({{"architecture":"amd64","os":"linux","config":{{"Labels":{{"layers":"{}"}}}},"rootfs":{{"type":"layers","diff_ids":[]}}}})",
                                         digestOf(ls));
        std::string manifest = std::format(
            R"({{"schemaVersion":2,"mediaType":"application/vnd.oci.image.manifest.v1+json","config":{{"mediaType":"application/vnd.oci.image.config.v1+json","digest":"{}","size":{}}},"layers":[{}]}})",
            digestOf(config), config.size(), ls);
        blobs[digestOf(config)] = config;
        publish("library/busybox", manifest, "application/vnd.oci.image.manifest.v1+json");
        busybox(digestOf(manifest));
        return digests;
    }
    // The outside directory holds exactly what SetUp put there.
    void expectOutsideUntouched() {
        std::set<std::string> names;
        for (const auto& name : ReadDirNames(outside)) names.insert(name);
        EXPECT_EQ(names, (std::set<std::string>{"victim", "secret"}));
        EXPECT_EQ(readFile(Join(outside, "victim")), "victim\n");
        EXPECT_EQ(readFile(Join(outside, "secret")), "secret\n");
    }
    // The build fails naming the job, the layer, the entry and the link.
    void expectFails(const SessionResult& r, const std::string& layer, const std::string& entry, const std::string& link) {
        EXPECT_EQ(r.exit_code, 1) << printed;
        std::string e = errors(r);
        for (const std::string& s : {std::string("app.image@linux-amd64-gcc"), "the layer " + layer, "\"" + entry + "\"", "\"" + link + "\""}) {
            EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
        }
    }
    // A relative target that climbs out of any directory and then names
    // outside/.
    std::string climbing() const {
        std::string t;
        for (int k = 0; k < 64; ++k) t += "../";
        return t + outside.substr(outside.find_first_not_of('/'));  // relative to /
    }
};

// S16: an entry below a link that names a directory inside rootfs/ goes
// through it, and the link stays a link.
TEST_F(LayerLinkTest, DOCKER001_S16_ALayerEntryBelowALinkInsideRootfsGoesThroughTheLink) {
    baseImage({{{"usr/lib/", '5', ""}, {"lib", '2', "usr/lib"}}, {{"lib/libx.so", '0', "x\n"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string rootfs = out("app.image/image/rootfs");
    EXPECT_TRUE(LstatIsRegular(Join(rootfs, "usr/lib/libx.so")));
    EXPECT_EQ(readFile(Join(rootfs, "usr/lib/libx.so")), "x\n");
    ASSERT_TRUE(IsSymlink(Join(rootfs, "lib")));
    EXPECT_EQ(Readlink(Join(rootfs, "lib")), std::string("usr/lib"));
    expectOutsideUntouched();
}

// S16: within one layer too, and for a directory entry, a whiteout, an
// opaque whiteout and a hard link's target; a chain of links and an
// absolute target, counted from rootfs/, go through as well.
TEST_F(LayerLinkTest, DOCKER001_S16_EveryKindOfEntryGoesThroughALinkInsideRootfs) {
    baseImage({{{"usr/lib/", '5', ""},
                {"usr/lib/old.so", '0', "old\n"},
                {"usr/share/doc/", '5', ""},
                {"usr/share/doc/x", '0', "doc\n"},
                {"lib", '2', "usr/lib"},
                {"lib64", '2', "lib"},  // a chain
                {"abs", '2', "/usr/lib"},
                {"lib/same.so", '0', "same\n"}},
               {{"lib64/sub/", '5', ""},
                {"abs/sub/deep.so", '0', "deep\n"},
                {"lib/.wh.old.so", '0', ""},
                {"hard", '1', "lib64/same.so"},
                {"docs", '2', "usr/share/doc"},
                {"docs/.wh..wh..opq", '0', ""},
                {"docs/new", '0', "new\n"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string rootfs = out("app.image/image/rootfs");
    EXPECT_EQ(readFile(Join(rootfs, "usr/lib/same.so")), "same\n");
    EXPECT_TRUE(LstatIsDir(Join(rootfs, "usr/lib/sub")));
    EXPECT_EQ(readFile(Join(rootfs, "usr/lib/sub/deep.so")), "deep\n");
    EXPECT_FALSE(LstatExists(Join(rootfs, "usr/lib/old.so")));
    EXPECT_FALSE(IsSymlink(Join(rootfs, "hard")));
    EXPECT_EQ(readFile(Join(rootfs, "hard")), "same\n");
    EXPECT_FALSE(LstatExists(Join(rootfs, "usr/share/doc/x")));
    EXPECT_EQ(readFile(Join(rootfs, "usr/share/doc/new")), "new\n");
    for (const auto& [l, target] : std::vector<std::pair<std::string, std::string>>{{"lib", "usr/lib"}, {"lib64", "lib"}, {"abs", "usr/lib"}}) {
        ASSERT_TRUE(IsSymlink(Join(rootfs, l))) << l;
        EXPECT_EQ(Readlink(Join(rootfs, l)), std::string(target)) << l;
    }
    expectOutsideUntouched();
}

// S17: a link that leads outside rootfs/ fails the job, naming it, the
// second layer's digest, the entry and the link; nothing is written outside.
TEST_F(LayerLinkTest, DOCKER001_S17_ALayerEntryBelowALinkThatLeadsOutsideRootfsFailsTheJob) {
    auto layers = baseImage({{{"a", '2', "../../outside"}}, {{"a/evil", '0', "evil\n"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    expectFails(r, layers[1], "a/evil", "a");
    std::string rootfs = out("app.image/image/rootfs");
    EXPECT_FALSE(Exists(Join(Dir(Dir(rootfs)), "outside")));
    expectOutsideUntouched();
}

// ---- Security: no walk leaves rootfs/ (DOCKER-001, CACHE-004).

TEST_F(LayerLinkTest, DOCKER001_S17_AnEntryBelowARelativeLinkOutOfRootfsFailsAndWritesNothingOutsideRootfs) {
    auto layers = baseImage({{{"a", '2', climbing()}, {"a/evil", '0', "evil\n"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    expectFails(r, layers[0], "a/evil", "a");
    EXPECT_FALSE(Exists(Join(outside, "evil")));
    expectOutsideUntouched();
}

// An absolute target counts from rootfs/: the host's outside/ is a path
// that rootfs/ doesn't hold, so the link names nothing.
TEST_F(LayerLinkTest, DOCKER001_S17_AnAbsoluteLinkCountsFromRootfsNeverFromTheHost) {
    auto layers = baseImage({{{"a", '2', outside}, {"a/evil", '0', "evil\n"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    expectFails(r, layers[0], "a/evil", "a");
    EXPECT_NE(errors(r).find("names nothing"), std::string::npos) << errors(r);
    EXPECT_FALSE(Exists(Join(outside, "evil")));
    expectOutsideUntouched();
}

// A link to / is rootfs/ itself: an entry below it lands in rootfs/.
TEST_F(LayerLinkTest, DOCKER001_S16_AnAbsoluteLinkToTheRootNamesRootfs) {
    baseImage({{{"etc/", '5', ""}, {"a", '2', "/"}}, {{"a/etc/x", '0', "x\n"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string rootfs = out("app.image/image/rootfs");
    EXPECT_EQ(readFile(Join(rootfs, "etc/x")), "x\n");
    EXPECT_EQ(Readlink(Join(rootfs, "a")), std::string("."));
    expectOutsideUntouched();
}

// An absolute target with ".." above the root still leads outside rootfs/.
TEST_F(LayerLinkTest, DOCKER001_S17_AnAbsoluteLinkThatClimbsAboveTheRootFails) {
    auto layers = baseImage({{{"a", '2', "/../.." + outside}}, {{"a/evil", '0', "evil\n"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    expectFails(r, layers[1], "a/evil", "a");
    EXPECT_NE(errors(r).find("leads outside rootfs/"), std::string::npos) << errors(r);
    EXPECT_FALSE(Exists(Join(outside, "evil")));
    expectOutsideUntouched();
}

// A chain of links whose last link leads out fails at the first link of
// the entry's path, however the chain mixes relative and absolute links.
TEST_F(LayerLinkTest, DOCKER001_S17_AChainOfLinksThatLeadsOutFails) {
    auto layers = baseImage({{{"d/", '5', ""}, {"c", '2', climbing()}, {"b", '2', "/d/../c"}, {"a", '2', "b"}}, {{"a/evil", '0', "evil\n"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    expectFails(r, layers[1], "a/evil", "a");
    EXPECT_FALSE(Exists(Join(outside, "evil")));
    expectOutsideUntouched();
}

// ".." in a link's target goes up from where the walk is, physically: a
// chain of ".." links climbs out once it passes rootfs/.
TEST_F(LayerLinkTest, DOCKER001_S17_ADotDotChainThatClimbsOutFails) {
    auto layers = baseImage({{{"d/e/", '5', ""}, {"d/e/u", '2', "../.."}, {"d/e/v", '2', "u/.."}},
                             {{"d/e/u/ok", '0', "ok\n"}, {"d/e/v/" + Base(outside) + "/evil", '0', "evil\n"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    expectFails(r, layers[1], "d/e/v/" + Base(outside) + "/evil", "d/e/v");
    EXPECT_NE(errors(r).find("leads outside rootfs/"), std::string::npos) << errors(r);
    EXPECT_FALSE(Exists(Join(outside, "evil")));
    expectOutsideUntouched();
}

TEST_F(LayerLinkTest, DOCKER001_S16_ADotDotChainInsideRootfsGoesThrough) {
    baseImage({{{"d/e/", '5', ""}, {"d/e/u", '2', "../.."}, {"d/e/w", '2', "u/d/e/u/d"}}, {{"d/e/u/ok", '0', "ok\n"}, {"d/e/w/e/ok2", '0', "ok2\n"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string rootfs = out("app.image/image/rootfs");
    EXPECT_EQ(readFile(Join(rootfs, "ok")), "ok\n");
    EXPECT_EQ(readFile(Join(rootfs, "d/e/ok2")), "ok2\n");
    expectOutsideUntouched();
}

// A cycle of links names nothing; so does a link to a file, which is no
// directory to go through.
TEST_F(LayerLinkTest, DOCKER001_S17_ACycleOrALinkToAFileOnTheWayFails) {
    for (const auto& [entries, link] : std::vector<std::pair<std::vector<TarEntry>, std::string>>{
             {{{"a", '2', "b"}, {"b", '2', "a"}, {"a/x", '0', "x\n"}}, "a"},
             {{{"s", '2', "s"}, {"s/x", '0', "x\n"}}, "s"},
             {{{"f", '0', "f\n"}, {"l", '2', "f"}, {"l/x", '0', "x\n"}}, "l"}}) {
        auto layers = baseImage({entries});
        buildApp("FROM busybox:1.36\n", "    extract = true\n");
        auto r = run({"app.image"});
        expectFails(r, layers[0], link + "/x", link);
        expectOutsideUntouched();
    }
}

TEST_F(LayerLinkTest, DOCKER001_S17_AnEntryBelowALinkOfAnEarlierLayerFails) {
    auto layers = baseImage({{{"a", '2', climbing()}}, {{"a/b/evil", '0', "evil\n"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    expectFails(r, layers[1], "a/b/evil", "a");
    EXPECT_FALSE(Exists(Join(outside, "b")));
    expectOutsideUntouched();
}

// An entry that replaces a directory with a link in the same layer can't
// redirect the entries after it out of rootfs/.
TEST_F(LayerLinkTest, DOCKER001_S17_ALaterEntryThatTurnsADirectoryIntoALinkCantRedirectTheNext) {
    auto layers = baseImage({{{"a/", '5', ""}, {"a/f", '0', "f\n"}, {"a", '2', climbing()}, {"a/evil", '0', "evil\n"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    expectFails(r, layers[0], "a/evil", "a");
    EXPECT_FALSE(Exists(Join(outside, "evil")));
    EXPECT_FALSE(Exists(Join(outside, "f")));
    expectOutsideUntouched();
}

TEST_F(LayerLinkTest, DOCKER001_S17_AWhiteoutBelowALinkThatLeadsOutFailsAndRemovesNothingOutsideRootfs) {
    for (const std::string& target : {outside, climbing()}) {
        for (const std::string& wh : {std::string("a/.wh.victim"), std::string("a/.wh..wh..opq")}) {
            auto layers = baseImage({{{"a", '2', target}}, {{wh, '0', ""}}});
            buildApp("FROM busybox:1.36\n", "    extract = true\n");
            auto r = run({"app.image"});
            expectFails(r, layers[1], wh, "a");
            expectOutsideUntouched();
        }
    }
}

TEST_F(LayerLinkTest, DOCKER001_S17_AHardLinkBelowALinkThatLeadsOutFailsAndReadsNothingOutsideRootfs) {
    auto layers = baseImage({{{"a", '2', climbing()}, {"stolen", '1', "a/secret"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    expectFails(r, layers[0], "stolen", "a");
    EXPECT_FALSE(Exists(out("app.image/image/rootfs/stolen")));
    expectOutsideUntouched();
}

TEST_F(LayerLinkTest, DOCKER001_ADirectoryEntryReplacesALinkAndFilesGoBelowIt) {
    baseImage({{{"a", '2', climbing()}}, {{"a/", '5', ""}, {"a/f", '0', "f\n"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string a = out("app.image/image/rootfs/a");
    EXPECT_FALSE(IsSymlink(a));
    EXPECT_EQ(readFile(Join(a, "f")), "f\n");
    EXPECT_FALSE(Exists(Join(outside, "f")));
    expectOutsideUntouched();
}

// The stage roots that COPY --from reads are applied the same way: through
// a link inside the stage's root, never through one that leads out.
TEST_F(LayerLinkTest, DOCKER001_S16_COPYFromAStageReadsWhatALayerWroteThroughALinkInsideItsRoot) {
    baseImage({{{"usr/lib/", '5', ""}, {"lib", '2', "/usr/lib"}}, {{"lib/x", '0', "x\n"}}});
    buildApp("FROM busybox:1.36 AS b\nFROM scratch\nCOPY --from=b /usr/lib/x /x\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    expectOutsideUntouched();
}

TEST_F(LayerLinkTest, DOCKER001_S17_COPYFromAStageWhoseLayerWritesThroughALinkThatLeadsOutFails) {
    auto layers = baseImage({{{"a", '2', climbing()}, {"a/evil", '0', "evil\n"}, {"x", '0', "x\n"}}});
    buildApp("FROM busybox:1.36 AS b\nFROM scratch\nCOPY --from=b /x /x\n");
    auto r = run({"app.image"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    for (const std::string& s : {"the layer " + layers[0], std::string("\"a/evil\""), std::string("\"a\"")}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_FALSE(Exists(Join(outside, "evil")));
    expectOutsideUntouched();
}

// ---- CACHE-004 S12: rule.oci.build's extract rewrites an absolute link
// as the relative target of the same path counted from rootfs/.

TEST_F(LayerLinkTest, CACHE004_S12_AnExtractedImagesAbsoluteLinksAreRewrittenAsRelative) {
    baseImage({{{"bin/busybox", '0', "busybox\n"},
                {"bin/sh", '2', "/bin/busybox"},
                {"usr/lib/", '5', ""},
                {"usr/lib/libc.so", '0', "libc\n"},
                {"lib", '2', "/usr/lib"},
                {"usr/sbin/sh", '2', "/bin/busybox"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string rootfs = out("app.image/image/rootfs");
    for (const auto& [l, target] : std::vector<std::pair<std::string, std::string>>{{"bin/sh", "busybox"}, {"lib", "usr/lib"}, {"usr/sbin/sh", "../../bin/busybox"}}) {
        ASSERT_TRUE(IsSymlink(Join(rootfs, l))) << l;
        EXPECT_EQ(Readlink(Join(rootfs, l)), std::string(target)) << l;
    }
    EXPECT_EQ(readFile(Join(rootfs, "bin/sh")), "busybox\n");
    EXPECT_EQ(readFile(Join(rootfs, "lib/libc.so")), "libc\n");
}

// Counted from where the link lands: a link written through another link
// is rewritten relative to its real directory.
TEST_F(LayerLinkTest, CACHE004_S12_ALinkWrittenThroughALinkIsRewrittenFromWhereItLands) {
    baseImage({{{"usr/lib/", '5', ""}, {"usr/share/", '5', ""}, {"usr/share/f", '0', "f\n"}, {"lib", '2', "usr/lib"}}, {{"lib/f", '2', "/usr/share/f"}}});
    buildApp("FROM busybox:1.36\n", "    extract = true\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string rootfs = out("app.image/image/rootfs");
    ASSERT_TRUE(IsSymlink(Join(rootfs, "usr/lib/f")));
    EXPECT_EQ(Readlink(Join(rootfs, "usr/lib/f")), std::string("../share/f"));
    EXPECT_EQ(readFile(Join(rootfs, "lib/f")), "f\n");
}

// Only extract rewrites: a stage root that COPY --from reads keeps the
// layer's absolute target, which the copied layer then holds as it is.
TEST_F(LayerLinkTest, CACHE004_S12_COPYFromCopiesALinkWithTheLayersTarget) {
    baseImage({{{"bin/busybox", '0', "busybox\n"}, {"bin/sh", '2', "/bin/busybox"}}});
    buildApp("FROM busybox:1.36 AS b\nFROM scratch\nCOPY --from=b /bin/sh /sh\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    ASSERT_FALSE(b.layers.empty());
    bool link = false;
    for (const auto& e : layerEntries(b.blob(b.layers.back()))) {
        if (e.name == "sh") link = e.type == gopp::tar::TypeSymlink && e.link == "/bin/busybox";
    }
    EXPECT_TRUE(link);
}

// ---- COPY and ADD to a destination without a trailing slash that is an
// existing directory of the stage copy into it, as Docker does (DOCKER-001
// rule 2, DOCKER-005 rule 1: the Dockerfile's meaning as Docker's reference
// gives it); a destination that isn't a directory is the file's new path.

namespace {

// The entries of a layer by name, without a directory's trailing slash.
std::map<std::string, LayerEntry> entriesByName(const std::string& blob) {
    std::map<std::string, LayerEntry> out;
    for (auto& e : layerEntries(blob)) {
        std::string name = e.name;
        while (name.ends_with("/")) name.pop_back();
        out[name] = e;
    }
    return out;
}

std::string names(const std::map<std::string, LayerEntry>& entries) {
    std::string s;
    for (const auto& [n, e] : entries) s += n + " ";
    return s;
}

}  // namespace

TEST_F(OciBuildTest, DOCKER001_CopyAndAddIntoAnExistingDirectoryWithoutATrailingSlash) {
    write("app/other.txt", "other\n");
    write("app/more.txt", "more\n");
    write("app/sub/inner.txt", "inner\n");
    buildApp("FROM scratch\nCOPY hello.sh /opt/\nCOPY other.txt /opt\nADD more.txt /opt\nCOPY sub /opt\nCOPY other.txt /new\n"
             "WORKDIR /opt\nCOPY more.txt .\nCOPY hello.sh /opt/sub2/\nCOPY other.txt sub2\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    ASSERT_EQ(b.layers.size(), 8u);
    auto copied = entriesByName(b.blob(b.layers[1]));
    ASSERT_TRUE(copied.contains("opt/other.txt")) << names(copied);
    EXPECT_FALSE(copied.contains("opt") && copied["opt"].type != gopp::tar::TypeDir) << names(copied);
    EXPECT_EQ(copied["opt/other.txt"].content, "other\n");
    auto added = entriesByName(b.blob(b.layers[2]));
    EXPECT_TRUE(added.contains("opt/more.txt")) << names(added);
    // A directory source: its files, into the directory.
    auto dir = entriesByName(b.blob(b.layers[3]));
    EXPECT_TRUE(dir.contains("opt/inner.txt")) << names(dir);
    // A destination that doesn't exist is the file's path.
    auto file = entriesByName(b.blob(b.layers[4]));
    ASSERT_TRUE(file.contains("new")) << names(file);
    EXPECT_EQ(file["new"].type, gopp::tar::TypeReg);
    EXPECT_EQ(file["new"].content, "other\n");
    // Relative to the working directory too.
    auto rel = entriesByName(b.blob(b.layers[7]));
    EXPECT_TRUE(rel.contains("opt/sub2/other.txt")) << names(rel);
}

TEST_F(LayerLinkTest, DOCKER001_CopyIntoAnExistingDirectoryOfTheBaseOrThroughALinkKeepsWhatIsThere) {
    baseImage({{{"usr/", '5', ""}, {"usr/bin/", '5', ""}, {"bin", '2', "usr/bin"}, {"tmp/", '5', "", 01777}, {"etc/", '5', ""}, {"etc/conf", '0', "c\n"}}});
    write("app/other.txt", "other\n");
    buildApp("FROM scratch AS b\nCOPY other.txt /tool\nFROM busybox:1.36\nCOPY --from=b /tool /usr/bin\nCOPY hello.sh /bin\nCOPY hello.sh /tmp\n"
             "COPY other.txt /etc/conf\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    ASSERT_EQ(b.layers.size(), 5u);
    // COPY --from: a file into the base's directory.
    auto from = entriesByName(b.blob(b.layers[1]));
    EXPECT_TRUE(from.contains("usr/bin/tool")) << names(from);
    EXPECT_FALSE(from.contains("usr/bin") && from["usr/bin"].type != gopp::tar::TypeDir) << names(from);
    // A link to a directory: through it, and the link stays.
    auto link = entriesByName(b.blob(b.layers[2]));
    EXPECT_TRUE(link.contains("usr/bin/hello.sh")) << names(link);
    EXPECT_FALSE(link.contains("bin")) << names(link);
    // The directory keeps its mode.
    auto tmp = entriesByName(b.blob(b.layers[3]));
    ASSERT_TRUE(tmp.contains("tmp/hello.sh")) << names(tmp);
    ASSERT_TRUE(tmp.contains("tmp")) << names(tmp);
    EXPECT_EQ(tmp["tmp"].mode & 07777, 01777);
    // An existing file is replaced.
    auto conf = entriesByName(b.blob(b.layers[4]));
    ASSERT_TRUE(conf.contains("etc/conf")) << names(conf);
    EXPECT_EQ(conf["etc/conf"].content, "other\n");
}

// ---- A symbolic link in the build context is listed and copied as a link,
// never followed (DOCKER-001, CACHE-004).

TEST_F(OciBuildTest, DOCKER001_ALinkInTheContextIsCopiedAsALink) {
    buildApp("FROM busybox:1.36\nCOPY hello.sh sh /\n");
    Symlink("hello.sh", Join(ws, "app/sh"));
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    ASSERT_EQ(b.layers.size(), 2u);
    bool link = false, file = false;
    for (const auto& e : layerEntries(b.blob(b.layers[1]))) {
        if (e.name == "sh") link = e.type == gopp::tar::TypeSymlink && e.link == "hello.sh" && e.content.empty();
        if (e.name == "hello.sh") file = e.type == gopp::tar::TypeReg && e.content == "echo hello\n";
    }
    EXPECT_TRUE(link);
    EXPECT_TRUE(file);
}

TEST_F(OciBuildTest, DOCKER001_ALinkInTheContextStaysALinkInAnExtractedRootfs) {
    buildApp("FROM busybox:1.36\nCOPY hello.sh sh /\n", "    extract = true\n");
    Symlink("hello.sh", Join(ws, "app/sh"));
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string sh = out("app.image/image/rootfs/sh");
    ASSERT_TRUE(IsSymlink(sh)) << sh;
    EXPECT_EQ(Readlink(sh), std::string("hello.sh"));
}

TEST_F(OciBuildTest, DOCKER001_ChangingOnlyAContextLinksTargetBuildsTheImageAgain) {
    buildApp("FROM busybox:1.36\nCOPY sh /\n");
    write("app/other.sh", "echo other\n");
    Symlink("hello.sh", Join(ws, "app/sh"));
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Remove(Join(ws, "app/sh"));
    Symlink("other.sh", Join(ws, "app/sh"));
    r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r), 1u) << printed;
    Built b = readImage(archive());
    auto entries = layerEntries(b.blob(b.layers.back()));
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].link, "other.sh");
}

// ---- one task pulls an image and builds on it (DOCKER-002 rule 8,
// DOCKER-001 rule 5, DSL-008)

namespace {

class OciSameTaskTest : public OciBuildTest {
protected:
    // app/: the Dockerfile, which builds on busybox:1.36, and app.image,
    // whose body is given.
    void task(const std::string& body, const std::string& dockerfile = "FROM busybox:1.36\nCOPY hello.sh /hello.sh\n") {
        write("app/hello.sh", "echo hello\n");
        write("app/Dockerfile", dockerfile);
        write("app/jolt.build", "task app.image {\n" + body + "}\n");
    }
    // A use of rule.oci.pull on busybox, pulled by the digest of its index,
    // named busybox:1.36, with a platform if one is given; its block in
    // canonical format (DSL-017).
    std::string pull(const std::string& result = "base = ", const std::string& platform = "") {
        const char* pad = platform.empty() ? "" : "  ";
        std::string block = std::format("    image{0}  = \"{1}/library/busybox\"\n    digest{0} = \"{2}\"\n    name{0}   = \"busybox:1.36\"\n", pad,
                                        host(), digestOf(index));
        if (!platform.empty()) block += "    platform = \"" + platform + "\"\n";
        return "  " + result + "use rule.oci.pull {\n" + block + "  }\n";
    }
    static constexpr const char* inst = "app.image@linux-amd64-gcc";
};

}  // namespace

// DOCKER-002-S06: the pull job runs first, and the build uses the pulled
// image without pulling anything.
TEST_F(OciSameTaskTest, DOCKER002_S06_TheSameTaskPullsAnImageAndBuildsOnIt) {
    task(pull() + "  use rule.oci.build {\n    tags = [\"registry.example/app:1.0\"]\n  }\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto pulls = DeclaredJobs(r, inst, "oci.pull"), builds = DeclaredJobs(r, inst, "oci.build");
    ASSERT_EQ(pulls.size(), 1u);
    ASSERT_EQ(builds.size(), 1u);
    EXPECT_TRUE(ReadsOutputOf(*builds[0], *pulls[0]));
    EXPECT_TRUE(RanBefore(r, std::string(inst) + " oci.pull", std::string(inst) + " oci.build")) << printed;
    // Built on the pulled busybox: its layer, then the one holding /hello.sh.
    Built b = readImage(archive());
    ASSERT_EQ(b.layers.size(), 2u) << printed;
    EXPECT_EQ(b.layers[0], digestOf(amd64.layer));
    EXPECT_EQ(layerEntries(b.blob(b.layers[1])).at(0).name, "hello.sh");
    // Building again after a change to the context: the build runs, the
    // pull is found in the cache, and the registry isn't asked anything.
    write("app/hello.sh", "echo changed\n");
    clearReceived();
    r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ran(r), std::vector<std::string>{std::string(inst) + " oci.build 0"}) << printed;
    EXPECT_EQ(count("GET", "/v2/"), 0u);
    EXPECT_EQ(count("HEAD", "/v2/"), 0u);
    EXPECT_EQ(readImage(archive()).layers.at(0), digestOf(amd64.layer));
}

// DOCKER-002 rule 8: the result's fields archive, name, digest and
// platform: the image archive, its name, the file holding the digest of its
// image manifest, and its platform.
TEST_F(OciSameTaskTest, DOCKER002_TheResultHoldsArchiveNameDigestAndPlatform) {
    write("build/rules/copy.rules", copyRules);
    task(pull("base = ", "linux/arm64") +
         "  use rule.test.copy { file = base.digest }\n"
         "  use rule.oci.build {\n    labels   = { name = base.name, platform = base.platform }\n    platform = \"linux/arm64\"\n  }\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    EXPECT_EQ(b.config["config"]["Labels"]["name"].AsString().str(), "busybox:1.36");
    EXPECT_EQ(b.config["config"]["Labels"]["platform"].AsString().str(), "linux/arm64");
    EXPECT_EQ(readFile(out("app.image/copied/copy.tar")), arm64.digest() + "\n");
    ASSERT_EQ(b.layers.size(), 2u);
    EXPECT_EQ(b.layers[0], digestOf(arm64.layer));
}

// DOCKER-002 rule 8: without an assigned result, the fields are provided
// into the family as oci.archive, oci.name, oci.digest and oci.platform,
// and a rule.oci.build of a later use line still finds the image by its
// name. It inherits oci.platform, the pulled image's platform, as any later
// rule of the family receives a provided value (DSL-008). oci.digest, the
// address of rule.oci.pull's string param digest, can't be declared as a
// path by another rule (DSL-008 rule 14), so a use block reads it.
TEST_F(OciSameTaskTest, DOCKER002_WithoutAResultTheFieldsAreProvidedIntoTheFamily) {
    write("build/rules/copy.rules", copyRules);
    write("build/rules/probe.rules", R"(rule test.probe {
  param archive: path from oci.archive
  use host.jolttest
  job {
    inputs  = [archive]
    outputs = ["archive.tar"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", archive, "${out}/archive.tar"]
  }
  export probed {
    archive: path = outputs("archive.tar")[0]
  }
}
)");
    task(pull("", "linux/arm64") + "  use rule.test.probe\n  use rule.test.copy { file = oci.digest }\n" +
         "  use rule.oci.build {\n    labels = { name = oci.name, platform = oci.platform }\n  }\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    EXPECT_EQ(b.config["config"]["Labels"]["name"].AsString().str(), "busybox:1.36");
    EXPECT_EQ(b.config["config"]["Labels"]["platform"].AsString().str(), "linux/arm64");
    // The pulled image's platform: the build is for linux/arm64 too.
    EXPECT_EQ(b.config["architecture"].AsString().str(), "arm64");
    EXPECT_EQ(b.layers.at(0), digestOf(arm64.layer));
    EXPECT_EQ(readFile(out("app.image/copied/copy.tar")), arm64.digest() + "\n");
    EXPECT_FALSE(readFile(out("app.image/probed/archive.tar")).empty());
}

// A task that pulls an image and builds another publishes the built image:
// its image artifact has the build's archive and tags, not the pulled
// image's name, so a task that requires it can't name the built image as
// busybox:1.36.
TEST_F(OciSameTaskTest, DOCKER002_ATaskThatPullsAndBuildsPublishesTheBuiltImage) {
    task(pull() + "  use rule.oci.build {\n    tags = [\"registry.example/app:1.0\"]\n  }\n");
    write("app2/Dockerfile", "FROM busybox:1.36\n");
    write("app2/jolt.build", "task app2 {\n  requires = [app.image]\n  use rule.oci.build\n}\n");
    auto r = run({"app2"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("busybox:1.36"), std::string("app2/Dockerfile:1:"), std::string("no dependency provides")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    write("app2/Dockerfile", "FROM registry.example/app:1.0\n");
    r = run({"app2", "app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built built = readImage(archive());
    Built b = readImage(out("app2/image/app2.oci.tar"));
    EXPECT_EQ(b.layers, built.layers);
    EXPECT_EQ(readFile(out("app.image/image/app.image.digest")), built.digest + "\n");
}

// DOCKER-001 rule 5: a FROM that names neither a dependency's image nor
// one the task pulls on an earlier use line is an error saying so; a pull
// on a later use line doesn't count.
TEST_F(OciSameTaskTest, DOCKER001_AnImagePulledOnALaterUseLineIsntFound) {
    task("  use rule.oci.build\n" + pull());
    auto r = run({"app.image"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("busybox:1.36"), std::string("app/Dockerfile:1:"), std::string("no dependency provides"),
                                 std::string("rule.oci.pull on an earlier use line")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(executed(r), 0u);
}

// DOCKER-002 rule 9: a second unassigned rule.oci.pull doesn't receive the
// first's oci.digest, nor a task-scope oci.digest: without a digest in its
// own use block it needs one, an error naming the use line and the param.
TEST_F(OciSameTaskTest, DOCKER002_APullTakesItsDigestOnlyFromItsOwnUseBlock) {
    for (const std::string& scope : {std::string(), "  oci.digest = \"" + amd64.digest() + "\"\n"}) {
        SCOPED_TRACE(scope);
        task(pull("") + "  use rule.oci.pull {\n    image = \"" + host() + "/library/other\"\n    name  = \"other:1\"\n  }\n" + scope);
        auto r = run({"app.image"});
        EXPECT_NE(r.exit_code, 0);
        std::string e = errors(r);
        for (const std::string& s : {std::string("app/jolt.build:7:"), std::string("needs a value for \"digest\" in its use block"),
                                     std::string("never from task scope (oci.digest)")}) {
            EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
        }
        EXPECT_EQ(executed(r), 0u);
    }
}

// Two pulls of one task under one name, as their use blocks give it, would
// leave a FROM naming it ambiguous: an error naming both use lines. A
// second pull without a name of its own takes its default, the image, not
// the first's oci.name (DOCKER-002 rule 9).
TEST_F(OciSameTaskTest, DOCKER002_TwoImagesOfOneTaskUnderOneNameAreAnError) {
    const std::string second = "  use rule.oci.pull {\n    image  = \"" + host() + "/library/busybox\"\n    digest = \"" + amd64.digest() + "\"\n";
    task(pull("") + second + "    name   = \"busybox:1.36\"\n  }\n");
    auto r = run({"app.image"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("app/jolt.build:7:"), std::string("\"busybox:1.36\""), std::string("app/jolt.build:2")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(executed(r), 0u);
    task(pull("") + second + "  }\n  use rule.oci.build\n");
    r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readImage(archive()).layers.at(0), digestOf(amd64.layer));
}

// DOCKER-002-S07: a second unassigned pull replaces the first as the
// task's one image artifact: it fetches its own image under its own digest
// for the configuration's linux/amd64, without the digest, name or platform
// the first provided as oci.digest, oci.name and oci.platform, and the
// first pull's job produces no part of a requested artifact, so it isn't
// needed and doesn't run (ENGINE-004).
TEST_F(OciSameTaskTest, DOCKER002_S07_ASecondUnassignedPullReplacesTheFirstAsTheTasksImage) {
    // Another image, only for linux/amd64: pulled for linux/arm64 it fails.
    Image other = makeImage("amd64", "hello other\n");
    const std::string otherIndex = makeIndex({{"linux/amd64", &other}});
    publish("library/other", otherIndex, "application/vnd.oci.image.index.v1+json");
    addImage("library/other", other);
    write("bases/jolt.build", std::format("task bases {{\n  use rule.oci.pull {{\n    image    = \"{0}/library/busybox\"\n    digest   = \"{1}\"\n"
                                          "    platform = \"linux/arm64\"\n  }}\n  use rule.oci.pull {{\n    image  = \"{0}/library/other\"\n"
                                          "    digest = \"{2}\"\n  }}\n}}\n",
                                          host(), digestOf(index), digestOf(otherIndex)));
    auto r = run({"bases"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto pulls = DeclaredJobs(r, "bases@linux-amd64-gcc", "oci.pull");
    ASSERT_EQ(pulls.size(), 2u);
    auto field = [](const jolt::dsl::DeclaredJob& j, const char* n) { return j.fields.at(n).Plain(); };
    EXPECT_EQ(field(*pulls[0], "platform"), "linux/arm64");
    EXPECT_EQ(field(*pulls[1], "platform"), "linux/amd64");
    EXPECT_EQ(field(*pulls[1], "digest"), digestOf(otherIndex));
    EXPECT_EQ(field(*pulls[1], "image"), host() + "/library/other");
    // Its name is its own default, the image, not the first's.
    EXPECT_NE(field(*pulls[1], "name"), host() + "/library/busybox");
    // The second fetched its own image, by its own digest, for
    // linux/amd64, and the task's image artifact is that image.
    EXPECT_EQ(count("GET", "/manifests/" + digestOf(otherIndex)), 1u);
    EXPECT_EQ(count("GET", "/manifests/" + other.digest()), 1u);
    EXPECT_EQ(count("GET", "/blobs/" + digestOf(other.layer)), 1u);
    Built b = readImage(out("bases/image/bases.oci.tar"));
    ASSERT_EQ(b.layers.size(), 1u);
    EXPECT_EQ(b.layers[0], digestOf(other.layer));
    EXPECT_EQ(readFile(out("bases/image/bases.digest")), other.digest() + "\n");
    // The first pull's job isn't needed and doesn't run: nothing of
    // busybox is fetched, for either platform, and one job ran.
    EXPECT_EQ(count("GET", "/manifests/" + digestOf(index)), 0u);
    EXPECT_EQ(count("GET", "/manifests/" + arm64.digest()), 0u);
    EXPECT_EQ(count("GET", "/blobs/" + digestOf(arm64.layer)), 0u);
    EXPECT_EQ(count("GET", "/blobs/" + digestOf(amd64.layer)), 0u);
    EXPECT_EQ(executed(r), 1u) << printed;
}

// DOCKER-002-S08: a later rule.oci.build still gets the platform an
// unassigned pull provided as oci.platform.
TEST_F(OciSameTaskTest, DOCKER002_S08_ALaterImageBuildGetsThePlatformAPullProvided) {
    task(pull("", "linux/arm64") + "  use rule.oci.build\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    EXPECT_EQ(b.config["architecture"].AsString().str(), "arm64");
    ASSERT_EQ(b.layers.size(), 2u);
    EXPECT_EQ(b.layers[0], digestOf(arm64.layer));
}

// DOCKER-001-S19: a task that pulls and builds publishes the built image,
// whichever use line comes first: its image artifact holds the archive and
// digest of the built image, not of the pulled one.
TEST_F(OciSameTaskTest, DOCKER001_S19_ATaskThatPullsAndBuildsPublishesTheBuiltImage) {
    task(pull() + "  use rule.oci.build\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    ASSERT_EQ(b.layers.size(), 2u) << printed;
    EXPECT_EQ(b.layers[0], digestOf(amd64.layer));
    EXPECT_NE(b.digest, amd64.digest());
    EXPECT_EQ(readFile(out("app.image/image/app.image.digest")), b.digest + "\n");
    // A build from scratch before the pull: still the built image.
    task("  use rule.oci.build\n" + pull(), "FROM scratch\nCOPY hello.sh /hello.sh\n");
    r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    b = readImage(archive());
    ASSERT_EQ(b.layers.size(), 1u) << printed;
    EXPECT_EQ(layerEntries(b.blob(b.layers[0])).at(0).name, "hello.sh");
    EXPECT_EQ(readFile(out("app.image/image/app.image.digest")), b.digest + "\n");
}

// DOCKER-001-S20: two direct dependencies that publish images under the
// same name are an evaluation error naming the image and both tasks.
TEST_F(OciBuildTest, DOCKER001_S20_TwoDependenciesWithImagesOfTheSameNameAreAnError) {
    buildApp();
    write("old/jolt.build", std::format("task busybox.old {{\n  use rule.oci.pull {{\n    image  = \"{}/library/busybox\"\n    digest = \"{}\"\n"
                                        "    name   = \"busybox:1.36\"\n  }}\n}}\n",
                                        host(), amd64.digest()));
    write("app/jolt.build", "task app.image {\n  requires = [busybox, busybox.old]\n  use rule.oci.build\n}\n");
    auto r = run({"app.image"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("\"busybox:1.36\""), std::string("\"busybox\""), std::string("\"busybox.old\""), std::string("app/jolt.build:3:")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(Exists(archive()));
    // A tag of a built image counts as its name too.
    write("old/jolt.build", "task busybox.old {\n  requires = [busybox]\n  use rule.oci.build {\n    source = \"FROM busybox:1.36\\n\"\n"
                            "    tags   = [\"busybox:1.36\"]\n  }\n}\n");
    r = run({"app.image"});
    EXPECT_NE(r.exit_code, 0);
    e = errors(r);
    for (const std::string& s : {std::string("\"busybox:1.36\""), std::string("\"busybox\""), std::string("\"busybox.old\"")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

// DOCKER-003-S07: a task pushes an image it builds itself, with archive
// from the result of an earlier use line: the push job runs after the
// task's oci.build job and uploads its image, and only that image.
TEST_F(OciBuildTest, DOCKER003_S07_ATaskPushesAnImageItBuildsItself) {
    buildApp();
    write("app/jolt.build", "task app.release {\n  requires = [busybox]\n  img = use rule.oci.build { tags = [\"" + host() +
                                "/app:2.0\"] }\n  use rule.oci.push { archive = [img.archive] }\n}\n");
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string inst = "app.release@linux-amd64-gcc";
    auto builds = DeclaredJobs(r, inst, "oci.build"), pushes = DeclaredJobs(r, inst, "oci.push");
    ASSERT_EQ(builds.size(), 1u);
    ASSERT_EQ(pushes.size(), 1u);
    EXPECT_TRUE(ReadsOutputOf(*pushes[0], *builds[0]));
    EXPECT_TRUE(RanBefore(r, inst + " oci.build", inst + " oci.push")) << printed;
    ASSERT_TRUE(manifests.contains("app@2.0")) << printed;
    Built b = readImage(out("app.release/image/app.release.oci.tar"));
    EXPECT_EQ(manifests["app@2.0"].second, b.blob(b.digest));
}

// DOCKER-003-S08: after an unassigned rule.oci.build, which provides
// oci.archive, rule.oci.push's archive defaults to the task's own image,
// not to its dependencies' images, and the provided path is no type error
// (DOCKER-003 rule 3).
TEST_F(OciBuildTest, DOCKER003_S08_ATaskBuildsAnImageAndPushesItWithoutAResult) {
    buildApp();
    write("app/jolt.build", "task app.release {\n  requires = [busybox]\n  use rule.oci.build { tags = [\"" + host() +
                                "/app:2.0\"] }\n  use rule.oci.push\n}\n");
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string inst = "app.release@linux-amd64-gcc";
    auto builds = DeclaredJobs(r, inst, "oci.build"), pushes = DeclaredJobs(r, inst, "oci.push");
    ASSERT_EQ(builds.size(), 1u);
    ASSERT_EQ(pushes.size(), 1u);
    EXPECT_TRUE(ReadsOutputOf(*pushes[0], *builds[0]));
    EXPECT_TRUE(RanBefore(r, inst + " oci.build", inst + " oci.push")) << printed;
    ASSERT_TRUE(manifests.contains("app@2.0")) << printed;
    Built b = readImage(out("app.release/image/app.release.oci.tar"));
    EXPECT_EQ(manifests["app@2.0"].second, b.blob(b.digest));
    // The image of busybox isn't pushed: one manifest was uploaded.
    EXPECT_EQ(count("PUT", "/manifests/"), 1u);
}

// DOCKER-003-S09: after an unassigned rule.oci.pull, rule.oci.push's
// archive defaults to the pulled image, the task's own image artifact.
TEST_F(OciTest, DOCKER003_S09_ATaskPullsAnImageAndPushesItToAnotherRegistry) {
    write("mirror/jolt.build", std::format("task mirror {{\n  use rule.oci.pull {{\n    image  = \"{0}/library/busybox\"\n    digest = \"{1}\"\n"
                                           "    name   = \"busybox:1.36\"\n  }}\n  use rule.oci.push {{ refs = [\"{0}/mirror/busybox:1.36\"] }}\n}}\n",
                                           host(), digestOf(index)));
    auto r = run({"mirror"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string inst = "mirror@linux-amd64-gcc";
    auto pulls = DeclaredJobs(r, inst, "oci.pull"), pushes = DeclaredJobs(r, inst, "oci.push");
    ASSERT_EQ(pulls.size(), 1u);
    ASSERT_EQ(pushes.size(), 1u);
    EXPECT_TRUE(ReadsOutputOf(*pushes[0], *pulls[0]));
    EXPECT_TRUE(RanBefore(r, inst + " oci.pull", inst + " oci.push")) << printed;
    ASSERT_TRUE(manifests.contains("mirror/busybox@1.36")) << printed;
    EXPECT_EQ(manifests["mirror/busybox@1.36"].second, amd64.manifest);
}

// DSL-008 rule 36: source of rule.oci.build takes workspace paths only: a
// path a job produces is an evaluation error naming the rule, the param and
// the line. context accepts one since DOCKER-001's amendment (rule 1,
// DOCKER001_S21).
TEST_F(OciBuildTest, DSL008_S61_APathAJobProducesIsAnErrorForSource) {
    buildApp();
    for (const auto& [param, value] : std::vector<std::pair<std::string, std::string>>{{"source","\"${src.dir}/Dockerfile\""}}) {
        SCOPED_TRACE(param);
        write("app/jolt.build", "task app.image {\n  src = use rule.http.get\n  use rule.oci.build { " + param + " = " + value +
                                    " }\n  http.url    = \"https://files.example/app.tar.gz\"\n  http.sha256 = \"" + std::string(64, 'a') + "\"\n}\n");
        auto r = run({"app.image"});
        EXPECT_NE(r.exit_code, 0);
        std::string e = errors(r);
        for (const std::string& s : {std::string("rule.oci.build"), "\"" + param + "\" (oci." + param + ")", std::string("app/jolt.build:3:"),
                                     std::string("workspace paths only")}) {
            EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
        }
        EXPECT_EQ(executed(r), 0u);
    }
}

// ---- DOCKER-004: RUN steps, each an oci.run job in the sandbox, as root
// of a user namespace mapped onto the user's subordinate ids (ADR-0022).
// The images they run in are made of the test program, as /bin/sh (whose
// shell knows a few commands, tests/sandbox/helper.cpp), and of tiny
// programs of another platform; no image of the internet.

namespace {

// The test program as the kernel loads it: cut at the end of its last
// loadable segment, without section headers (its debug information makes
// it hundreds of MB). Made once.
std::string strippedSelf() {
    static gopp::sync::Mutex mu;
    static std::string made;
    std::lock_guard lock(mu);
    if (!made.empty()) return made;
    auto [f, err] = gopp::os::Open("/proc/self/exe");
    if (err) return {};
    std::string head(4096, '\0');
    auto [n, rerr] = gopp::io::ReadFull(*f, std::span<gopp::byte>(reinterpret_cast<gopp::byte*>(head.data()), head.size()));
    (void)rerr;
    auto u = [&](std::size_t at, int size) {
        std::uint64_t v = 0;
        for (int k = size - 1; k >= 0; --k) v = (v << 8) | static_cast<unsigned char>(head[at + static_cast<std::size_t>(k)]);
        return v;
    };
    if (n < 64 || head.compare(0, 4, "\x7f" "ELF") != 0) return {};
    const std::uint64_t phoff = u(0x20, 8), phentsize = u(0x36, 2), phnum = u(0x38, 2);
    std::uint64_t end = 0;
    for (std::uint64_t k = 0; k < phnum && phoff + (k + 1) * phentsize <= head.size(); ++k) {
        const std::size_t p = static_cast<std::size_t>(phoff + k * phentsize);
        if (u(p, 4) == 1) end = std::max(end, u(p + 8, 8) + u(p + 0x20, 8));
    }
    std::string rest(end > head.size() ? end - head.size() : 0, '\0');
    (void)gopp::io::ReadFull(*f, std::span<gopp::byte>(reinterpret_cast<gopp::byte*>(rest.data()), rest.size()));
    f->Close();
    made = head.substr(0, static_cast<std::size_t>(std::min<std::uint64_t>(end, head.size()))) + rest;
    for (std::size_t at : {std::size_t{0x28}, std::size_t{0x3c}, std::size_t{0x3e}}) {
        for (std::size_t k = 0; k < (at == 0x28 ? 8u : 2u); ++k) made[at + k] = '\0';
    }
    return made;
}

// A static aarch64 program that writes "aarch64\n" to /arch.
std::string aarch64Program() {
    std::string elf(64 + 56, '\0');
    auto put = [&](std::size_t at, std::uint64_t v, int size) {
        for (int k = 0; k < size; ++k) elf[at + static_cast<std::size_t>(k)] = static_cast<char>((v >> (8 * k)) & 0xff);
    };
    put(0, 0x00010102464c457fULL, 8);  // \x7fELF, 64-bit, little-endian, version 1
    put(16, 2, 2);                       // ET_EXEC
    put(18, 183, 2);                     // EM_AARCH64
    put(20, 1, 4);
    put(24, 0x400078, 8);  // entry
    put(32, 64, 8);        // phoff
    put(52, 64, 2);
    put(54, 56, 2);
    put(56, 1, 2);
    const std::uint32_t code[] = {0x92800C60, 0x10000181, 0xD2804822, 0xD2803483, 0xD2800708, 0xD4000001, 0x50000101,
                                  0xD2800102, 0xD2800808, 0xD4000001, 0xD2800000, 0xD2800BA8, 0xD4000001};
    for (std::uint32_t c : code) {
        for (int k = 0; k < 4; ++k) elf += static_cast<char>((c >> (8 * k)) & 0xff);
    }
    elf += std::string("/arch\0", 6) + "aarch64\n";
    put(64, 1, 4);           // PT_LOAD
    put(68, 5, 4);           // R+X
    put(72, 0, 8);           // offset
    put(80, 0x400000, 8);    // vaddr
    put(88, 0x400000, 8);    // paddr
    put(96, elf.size(), 8);  // filesz
    put(104, elf.size(), 8); // memsz
    put(112, 0x1000, 8);
    return elf;
}

struct RunTarEntry {
    std::string name;
    char type;  // 'd', 'f'
    std::int64_t mode;
    std::string content = {};
};

std::string tarOf(const std::vector<RunTarEntry>& entries) {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto tw = tar::NewWriter(buf);
    for (const auto& e : entries) {
        tar::Header h;
        h.Name = gopp::string(e.name);
        h.Typeflag = e.type == 'd' ? tar::TypeDir : tar::TypeReg;
        h.Mode = e.mode;
        h.Size = e.type == 'd' ? 0 : static_cast<gopp::int64>(e.content.size());
        h.Format = tar::FormatPAX;
        EXPECT_FALSE(tw->WriteHeader(h));
        if (e.type != 'd') {
            EXPECT_FALSE(gopp::io::WriteString(*tw, e.content).second);
        }
    }
    EXPECT_FALSE(tw->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

// An image of one uncompressed layer for RUN steps: /bin/sh, root's
// /etc/passwd and /etc/group, and the directories a step uses; for arm64,
// /bin/arch too.
Image runImage(const std::string& arch) {
    std::vector<RunTarEntry> entries = {
        {"bin/", 'd', 0755}, {"bin/sh", 'f', 0755, strippedSelf()}, {"etc/", 'd', 0755}, {"etc/group", 'f', 0644, "root:x:0:\n"},
        {"etc/passwd", 'f', 0644, "root:x:0:0:root:/root:/bin/sh\n"}, {"home/", 'd', 0755}, {"root/", 'd', 0700}, {"tmp/", 'd', 01777},
        {"usr/", 'd', 0755}, {"usr/local/", 'd', 0755}, {"usr/local/bin/", 'd', 0755}, {"var/", 'd', 0755},
    };
    if (arch == "arm64") entries.insert(entries.begin() + 1, RunTarEntry{"bin/arch", 'f', 0755, aarch64Program()});
    Image i;
    i.layer = tarOf(entries);
    i.config = std::format(R"({{"architecture":"{}","os":"linux","config":{{"Env":["PATH=/usr/local/bin:/usr/bin:/bin"]}},"rootfs":{{"type":"layers","diff_ids":["{}"]}}}})",
                           arch, digestOf(i.layer));
    i.manifest = std::format(
        R"({{"schemaVersion":2,"mediaType":"application/vnd.oci.image.manifest.v1+json","config":{{"mediaType":"application/vnd.oci.image.config.v1+json","digest":"{}","size":{}}},"layers":[{{"mediaType":"application/vnd.oci.image.layer.v1.tar","digest":"{}","size":{}}}]}})",
        digestOf(i.config), i.config.size(), digestOf(i.layer), i.layer.size());
    return i;
}

}  // namespace

class OciRunTest : public OciBuildTest {
protected:
    std::string cannotRun;  // why this machine can't run RUN steps, if it can't
    SessionOptions extra;   // the machine's files the tests give
    std::map<std::string, Image> bases;

    void SetUp() override {
        OciBuildTest::SetUp();
        const unsigned uid = static_cast<unsigned>(gopp::os::Getuid());
        auto s = jolt::oci::CheckRunSupport(gopp::os::Getenv("PATH").str(), "/etc/subuid", "/etc/subgid", jolt::oci::UserName(uid), uid);
        if (s.missing) cannotRun = *s.missing + " (inside a Jolt job's sandbox, as in jolt.verify, neither is there)";
        else if (auto why = jolt::sandbox::Unavailable()) cannotRun = *why;
        std::string text = ReadFile(Join(ws, "base/jolt.build"));
        for (const std::string arch : {"amd64", "arm64"}) {
            Image img = runImage(arch);
            publish("library/runbase-" + arch, img.manifest, "application/vnd.oci.image.manifest.v1+json");
            addImage("library/runbase-" + arch, img);
            bases[arch] = img;
            text += std::format("\ntask runbase.{0} {{\n  use rule.oci.pull {{\n    image    = \"{1}/library/runbase-{0}\"\n    digest   = \"{2}\"\n"
                                "    name     = \"runbase:1\"\n    platform = \"linux/{0}\"\n  }}\n}}\n",
                                arch, host(), img.digest());
        }
        write("base/jolt.build", text);
    }

    // app.image on runbase:1 of arch, with more of its use block.
    void runApp(const std::string& dockerfile, const std::string& use = "", const std::string& arch = "amd64") {
        buildApp(dockerfile, use);
        std::string t = ReadFile(Join(ws, "app/jolt.build"));
        t.replace(t.find("requires = [busybox]"), 20, "requires = [runbase." + arch + "]");
        write("app/jolt.build", t);
    }
    // A use line more in app.image's use block of rule.oci.build.
    void grant(const std::string& line) {
        std::string t = ReadFile(Join(ws, "app/jolt.build"));
        t.replace(t.rfind("  }\n}"), 4, "    " + line + "\n  }\n");
        write("app/jolt.build", t);
    }
    SessionResult build() {
        printed.clear();
        SessionOptions o = extra;
        o.cwd = ws;
        o.requests = {"app.image"};
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = server->Client().Transport;
        o.http.waits = {};
        return RunSession(o);
    }
    // The entries of the image's layer k, by path.
    static std::map<std::string, LayerEntry> layerOf(const Built& b, std::size_t k) {
        std::map<std::string, LayerEntry> out;
        if (k >= b.layers.size()) return out;
        Built copy = b;
        for (auto& e : layerEntries(copy.blob(b.layers[k]))) out[e.name] = e;
        return out;
    }
    static bool ranJob(const SessionResult& r, const std::string& part) {
        for (const auto& n : ran(r)) {
            if (n.find(part) != std::string::npos) return true;
        }
        return false;
    }
    // A machine that has newuidmap and newgidmap and a range for the user,
    // as files the test makes, whatever the machine has.
    void fakeRunSupport() {
        const std::string dir = Join(base, "machine");
        const unsigned uid = static_cast<unsigned>(gopp::os::Getuid());
        for (const char* p : {"newuidmap", "newgidmap"}) {
            WriteFile(Join(dir, "bin", p), "#!/bin/false\n");
            gopp::os::Chmod(Join(dir, "bin", p), 0755);
        }
        WriteFile(Join(dir, "subuid"), std::format("{}:100000:65536\n", uid));
        WriteFile(Join(dir, "subgid"), std::format("{}:100000:65536\n", uid));
        extra.machine_path = Join(dir, "bin");
        extra.subuid_file = Join(dir, "subuid");
        extra.subgid_file = Join(dir, "subgid");
    }
};

#define SKIP_UNLESS_RUN_STEPS() \
    if (!cannotRun.empty()) GTEST_SKIP() << "this machine can't run Dockerfile RUN steps: " << cannotRun

const char* runDockerfile = "FROM runbase:1\nRUN useradd -m builder\nCOPY hello.sh /usr/local/bin/hello\n"
                            "RUN chown builder:builder /usr/local/bin/hello && chmod 755 /usr/local/bin/hello\n";

TEST_F(OciRunTest, DOCKER004_S01_EachRunStepRunsAsItsOwnJobAndBecomesALayer) {
    SKIP_UNLESS_RUN_STEPS();
    runApp(runDockerfile);
    auto r = build();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // Both ran, line 2's before line 4's, which reads its layer.
    EXPECT_TRUE(ranJob(r, "app.image@linux-amd64-gcc oci.run 0 line 2")) << printed;
    EXPECT_TRUE(ranJob(r, "app.image@linux-amd64-gcc oci.run 0 line 4")) << printed;
    const auto two = printed.find("succeeded app.image@linux-amd64-gcc oci.run 0 line 2"), four = printed.find("succeeded app.image@linux-amd64-gcc oci.run 0 line 4");
    ASSERT_NE(two, std::string::npos) << printed;
    ASSERT_NE(four, std::string::npos) << printed;
    EXPECT_LT(two, four) << printed;
    Built b = readImage(archive());
    // The base image's layer, then one per instruction of lines 2 to 4.
    ASSERT_EQ(b.layers.size(), 4u) << printed;
    EXPECT_EQ(b.layers[0], digestOf(bases["amd64"].layer));
    auto useradd = layerOf(b, 1);
    ASSERT_TRUE(useradd.contains("etc/passwd")) << printed;
    EXPECT_NE(useradd["etc/passwd"].content.find("builder:x:1000:1000:"), std::string::npos) << useradd["etc/passwd"].content;
    ASSERT_TRUE(useradd.contains("home/builder/"));
    EXPECT_EQ(useradd["home/builder/"].uid, 1000);
    EXPECT_EQ(useradd["etc/passwd"].mtime, 0);
    auto chown = layerOf(b, 3);
    ASSERT_TRUE(chown.contains("usr/local/bin/hello")) << printed;
    EXPECT_EQ(chown["usr/local/bin/hello"].uid, 1000);
    EXPECT_EQ(chown["usr/local/bin/hello"].gid, 1000);
    EXPECT_EQ(chown["usr/local/bin/hello"].mode & 07777, 0755);
    EXPECT_EQ(chown["usr/local/bin/hello"].content, "echo hello\n");
    // Nothing the sandbox mounted is part of a layer.
    for (const auto& layer : {useradd, chown}) {
        for (const auto& [name, e] : layer) EXPECT_FALSE(name.starts_with("proc") || name.starts_with("dev")) << name;
    }
}

TEST_F(OciRunTest, DOCKER004_S02_ChangingACopyRebuildsTheStepsAfterItOnly) {
    SKIP_UNLESS_RUN_STEPS();
    runApp(runDockerfile);
    auto first = build();
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    write("app/hello.sh", "echo changed\n");
    auto r = build();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ranJob(r, "oci.run 0 line 2")) << printed;
    EXPECT_TRUE(ranJob(r, "oci.run 0 line 4")) << printed;
    EXPECT_EQ(layerOf(readImage(archive()), 3)["usr/local/bin/hello"].content, "echo changed\n");
}

TEST_F(OciRunTest, DOCKER004_S03_AStepWithoutNetworkCantReachTheNetwork) {
    SKIP_UNLESS_RUN_STEPS();
    auto ip = NonLoopbackAddress();
    if (!ip) GTEST_SKIP() << "the machine has no non-loopback address";
    TcpServer server(*ip, "from the network\n");
    ASSERT_TRUE(server.Ok());
    runApp(std::format("FROM runbase:1\nRUN fetch {} {} /fetched\n", *ip, server.Port()));
    auto r = build();
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("oci.run 0 line 2"), std::string("app/Dockerfile:2"), std::string("exited with code 1")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e << printed;
    }
}

TEST_F(OciRunTest, DOCKER004_S04_ATaskThatGrantsCapsNetworkGivesItsRunStepsNetwork) {
    SKIP_UNLESS_RUN_STEPS();
    auto ip = NonLoopbackAddress();
    if (!ip) GTEST_SKIP() << "the machine has no non-loopback address";
    TcpServer server(*ip, "from the network\n");
    ASSERT_TRUE(server.Ok());
    runApp(std::format("FROM runbase:1\nRUN fetch {} {} /fetched\n", *ip, server.Port()));
    grant("use caps.network");
    auto r = build();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto layer = layerOf(readImage(archive()), 1);
    EXPECT_EQ(layer["fetched"].content, "from the network\n");
    EXPECT_FALSE(layer.contains("etc/resolv.conf"));
    EXPECT_FALSE(layer.contains("etc/hosts"));
}

TEST_F(OciRunTest, DOCKER004_S05_ACacheMountIsKeptBetweenBuildsAndIsNotInTheImage) {
    SKIP_UNLESS_RUN_STEPS();
    runApp("FROM runbase:1\nRUN --mount=type=cache,target=/var/cache/apt cat /var/cache/apt/seen > /found ; echo one > /var/cache/apt/seen\n");
    auto first = build();
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_EQ(layerOf(readImage(archive()), 1)["found"].content, "");
    runApp("FROM runbase:1\nRUN --mount=type=cache,target=/var/cache/apt cat /var/cache/apt/seen > /found ; echo two > /var/cache/apt/seen\n");
    auto r = build();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto layer = layerOf(readImage(archive()), 1);
    EXPECT_EQ(layer["found"].content, "one\n");
    for (const auto& [name, e] : layer) EXPECT_FALSE(name.starts_with("var/cache")) << name;
}

TEST_F(OciRunTest, DOCKER004_S06_ASecretMountReadsAGrantedSecretThatNeverReachesTheImageOrTheFingerprint) {
    SKIP_UNLESS_RUN_STEPS();
    // Made as the test runs: the test program, which the image holds,
    // has no copy of it.
    const std::string value = std::format("npm-{}-{}", gopp::os::Getpid(), digestOf(base).substr(7, 12));
    gopp::os::Setenv("JOLT_SECRET_NPMRC", value);
    runApp("FROM runbase:1\nRUN --mount=type=secret,id=npmrc test -s /run/secrets/npmrc && echo ok > /checked\n");
    grant("use caps.secret.npmrc");
    auto r = build();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    EXPECT_EQ(layerOf(b, 1)["checked"].content, "ok\n");
    for (const auto& [name, data] : b.files) EXPECT_EQ(data.find(value), std::string::npos) << name;
    for (const auto& [name, e] : layerOf(b, 1)) EXPECT_FALSE(name.starts_with("run")) << name;
    // Another value: the same fingerprint, so the step is found in the cache.
    gopp::os::Setenv("JOLT_SECRET_NPMRC", "another-value");
    auto again = build();
    gopp::os::Unsetenv("JOLT_SECRET_NPMRC");
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_FALSE(ranJob(again, "oci.run")) << printed;
}

TEST_F(OciRunTest, DOCKER004_S07_ASecretMountOfASecretTheTaskDoesntGrantIsAnError) {
    runApp("FROM runbase:1\nRUN --mount=type=secret,id=npmrc cat /run/secrets/npmrc\n");
    auto r = build();
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("\"npmrc\""), std::string("app/Dockerfile:2"), std::string("caps.secret.npmrc")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(executed(r), 0u);
}

TEST_F(OciRunTest, DOCKER004_S08_AnSshMountIsAnError) {
    runApp("FROM runbase:1\nRUN --mount=type=ssh git clone git@example.org:x.git\n");
    auto r = build();
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("app/Dockerfile:2"), std::string("ssh")}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_EQ(executed(r), 0u);
}

TEST_F(OciRunTest, DOCKER004_S09_AMachineWithoutASubordinateUidRangeFailsTheRunJobAndSaysWhy) {
    fakeRunSupport();
    WriteFile(*extra.subuid_file, "someone-else:100000:65536\n");
    runApp(runDockerfile);
    auto r = build();
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    const unsigned uid = static_cast<unsigned>(gopp::os::Getuid());
    const std::string name = jolt::oci::UserName(uid);
    for (const std::string& s : {std::string("oci.run 0 line 2"), *extra.subuid_file, name.empty() ? std::format("uid {}", uid) : name,
                                 std::string("RUN needs a subordinate uid range")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(OciRunTest, DOCKER004_S10_AFailingRunStepFailsItsJobWithTheDockerfilesLine) {
    SKIP_UNLESS_RUN_STEPS();
    runApp("FROM runbase:1\nRUN useradd -m builder\nCOPY hello.sh /usr/local/bin/hello\nRUN false\n");
    auto r = build();
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("oci.run 0 line 4"), std::string("app/Dockerfile:4"), std::string("exited with code 1")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_NE(printed.find("succeeded app.image@linux-amd64-gcc oci.run 0 line 2"), std::string::npos) << printed;
    auto again = build();
    EXPECT_FALSE(ranJob(again, "oci.run 0 line 2")) << printed;
}

TEST_F(OciRunTest, DOCKER004_S11_AStepForAForeignPlatformRunsUnderARegisteredEmulator) {
    SKIP_UNLESS_RUN_STEPS();
    if (!jolt::oci::RunsPlatform("linux/arm64")) GTEST_SKIP() << "no emulator for linux/arm64 is registered with binfmt_misc with the F flag";
    runApp("FROM runbase:1\nRUN [\"/bin/arch\"]\n", "    platform = \"linux/arm64\"\n", "arm64");
    auto r = build();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    EXPECT_EQ(b.config["architecture"].AsString().str(), "arm64");
    EXPECT_EQ(layerOf(b, 1)["arch"].content, "aarch64\n");
}

TEST_F(OciRunTest, DOCKER004_S12_AStepForAForeignPlatformWithoutAnEmulatorFailsNamingThePlatform) {
    fakeRunSupport();
    extra.binfmt_dir = Join(base, "machine", "binfmt_misc");
    MkdirAll(*extra.binfmt_dir);
    runApp("FROM runbase:1\nRUN [\"/bin/arch\"]\n", "    platform = \"linux/arm64\"\n", "arm64");
    auto r = build();
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("oci.run 0 line 2"), std::string("linux/arm64"), std::string("no emulator is registered for it")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

// ---- DOCKER-005: the whole stable Dockerfile syntax

namespace {

// The content of a file in a layer, if the layer holds it.
std::optional<std::string> layerFile(const std::string& blob, const std::string& name) {
    for (const auto& e : layerEntries(blob)) {
        if (e.name == name) return e.content;
    }
    return std::nullopt;
}

std::string hexSha256(const std::string& data) { return digestOf(data).substr(7); }

}  // namespace

TEST_F(OciBuildTest, DOCKER005_S01_ShellHealthcheckAndAHereDocumentBuild) {
    buildApp("FROM busybox:1.36\nSHELL [\"/bin/sh\", \"-ec\"]\nCOPY <<EOF /etc/motd\nhello\nEOF\n"
             "HEALTHCHECK --interval=30s CMD wget -q -O- http://localhost/ || exit 1\nCMD echo ready\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    ASSERT_EQ(b.layers.size(), 2u);
    EXPECT_EQ(layerFile(b.blob(b.layers[1]), "etc/motd"), std::optional<std::string>("hello\n"));
    const json::Value& c = std::as_const(b.config)["config"];
    EXPECT_EQ(c["Healthcheck"]["Interval"].AsNumber(), 30e9);
    EXPECT_EQ(c["Healthcheck"]["Test"][0].AsString().str(), "CMD-SHELL");
    EXPECT_EQ(c["Healthcheck"]["Test"][1].AsString().str(), "wget -q -O- http://localhost/ || exit 1");
    ASSERT_EQ(c["Cmd"].size(), 3u);
    EXPECT_EQ(c["Cmd"][0].AsString().str(), "/bin/sh");
    EXPECT_EQ(c["Cmd"][1].AsString().str(), "-ec");
    EXPECT_EQ(c["Cmd"][2].AsString().str(), "echo ready");
    EXPECT_EQ(c["Shell"][1].AsString().str(), "-ec");
}

TEST_F(OciBuildTest, DOCKER005_S02_OnbuildTriggersOfABaseImageRunInTheStageThatUsesIt) {
    write("base2/Dockerfile", "FROM busybox:1.36\nONBUILD COPY app.conf /etc/app.conf\n");
    write("base2/jolt.build", "task base.image {\n  requires = [busybox]\n  use rule.oci.build\n}\n");
    buildApp("FROM base.image\n");
    write("app/app.conf", "port = 80\n");
    write("app/jolt.build", "task app.image {\n  requires = [base.image]\n  use rule.oci.build {\n    tags = [\"registry.example/app:1.0\"]\n  }\n}\n");
    auto r = run({"app.image", "base.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built base = readImage(out("base.image/image/base.image.oci.tar"));
    ASSERT_EQ(base.config["config"]["OnBuild"].size(), 1u);
    EXPECT_EQ(std::as_const(base.config)["config"]["OnBuild"][std::size_t{0}].AsString().str(), "COPY app.conf /etc/app.conf");
    Built b = readImage(archive());
    ASSERT_EQ(b.layers.size(), 2u);
    EXPECT_EQ(layerFile(b.blob(b.layers[1]), "etc/app.conf"), std::optional<std::string>("port = 80\n"));
    // The image keeps no trigger of its base.
    EXPECT_FALSE(std::as_const(b.config)["config"]["OnBuild"].IsArray());
    // The file the trigger copies is an input: editing it builds again.
    write("app/app.conf", "port = 8080\n");
    r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    b = readImage(archive());
    EXPECT_EQ(layerFile(b.blob(b.layers[1]), "etc/app.conf"), std::optional<std::string>("port = 8080\n"));
}

TEST_F(OciBuildTest, DOCKER005_S03_AddOfAUrlWithAChecksumIsFetchedByJoltAndCachedByTheChecksum) {
    files["/files/test.txt"] = "test";
    ASSERT_EQ(hexSha256("test"), "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08");
    buildApp("FROM busybox:1.36\nADD --checksum=sha256:" + hexSha256("test") + " " + server->URL.str() + "/files/test.txt /test.txt\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    ASSERT_EQ(b.layers.size(), 2u);
    auto entries = layerEntries(b.blob(b.layers[1]));
    auto it = std::find_if(entries.begin(), entries.end(), [](const LayerEntry& e) { return e.name == "test.txt"; });
    ASSERT_NE(it, entries.end());
    EXPECT_EQ(it->content, "test");
    EXPECT_EQ(it->mode & 0777, 0600);
    // Built again, the job is found in the cache by the URL and the
    // checksum: nothing is fetched.
    EXPECT_EQ(count("GET", "/files/test.txt"), 1u);
    r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r).empty()) << printed;
    EXPECT_EQ(count("GET", "/files/test.txt"), 1u);
}

TEST_F(OciBuildTest, DOCKER005_AnAddWhoseDownloadHasAnotherDigestFailsTheJob) {
    files["/files/test.txt"] = "tampered";
    buildApp("FROM busybox:1.36\nADD --checksum=sha256:" + hexSha256("test") + " " + server->URL.str() + "/files/test.txt /test.txt\n");
    auto r = run({"app.image"});
    ASSERT_NE(r.exit_code, 0) << printed;
    std::string e = errors(r);
    for (const std::string& s : {std::string("app/Dockerfile:2"), server->URL.str() + "/files/test.txt", hexSha256("test"), hexSha256("tampered")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(OciBuildTest, DOCKER005_S04_AddOfAUrlWithoutAChecksumIsAnError) {
    buildApp("FROM busybox:1.36\nADD https://files.example/test.txt /test.txt\n");
    auto r = run({"app.image"});
    ASSERT_NE(r.exit_code, 0) << printed;
    for (const auto& n : ran(r)) EXPECT_EQ(n.find("app.image"), std::string::npos) << n;  // an evaluation error
    std::string e = errors(r);
    for (const std::string& s : {std::string("app/Dockerfile:2:"), std::string("--checksum is required")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(OciBuildTest, DOCKER005_S05_AddOfAGitRepositoryNotPinnedToACommitIsAnError) {
    buildApp("FROM busybox:1.36\nADD https://git.example/lib.git#main /src/lib\n");
    auto r = run({"app.image"});
    ASSERT_NE(r.exit_code, 0) << printed;
    std::string e = errors(r);
    for (const std::string& s : {std::string("app/Dockerfile:2:"), std::string("the ref must be a full commit id")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(OciBuildTest, DOCKER005_S06_AFileDockerignoreExcludesIsNeitherAnInputNorInTheImage) {
    write("app/.dockerignore", "*.log\n");
    write("app/debug.log", "one\n");
    buildApp("FROM busybox:1.36\nCOPY . /app\n");
    ASSERT_EQ(run({"app.image"}).exit_code, 0) << printed;
    write("app/debug.log", "two\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r).empty()) << printed;
    Built b = readImage(archive());
    ASSERT_EQ(b.layers.size(), 2u);
    EXPECT_FALSE(layerFile(b.blob(b.layers[1]), "app/debug.log"));
    EXPECT_TRUE(layerFile(b.blob(b.layers[1]), "app/hello.sh"));
    // The .dockerignore file is an input: editing it builds again.
    write("app/.dockerignore", "*.txt\n");
    r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ran(r).empty()) << printed;
    b = readImage(archive());
    EXPECT_TRUE(layerFile(b.blob(b.layers[1]), "app/debug.log"));
}

TEST_F(OciBuildTest, DOCKER005_DockerignoreExceptionsAndASourceOfOnlyExcludedFiles) {
    write("app/.dockerignore", "logs/**\n!logs/keep.log\n");
    write("app/logs/a.log", "a\n");
    write("app/logs/keep.log", "keep\n");
    buildApp("FROM busybox:1.36\nCOPY logs/ /logs/\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    EXPECT_TRUE(layerFile(b.blob(b.layers[1]), "logs/keep.log"));
    EXPECT_FALSE(layerFile(b.blob(b.layers[1]), "logs/a.log"));
    buildApp("FROM busybox:1.36\nCOPY logs/a.log /a.log\n");
    r = run({"app.image"});
    ASSERT_NE(r.exit_code, 0) << printed;
    std::string e = errors(r);
    for (const std::string& s : {std::string("app/Dockerfile:2:"), std::string("matches no file")}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(OciBuildTest, DOCKER005_S07_CopyExcludeAndParentsCopyWhatTheySay) {
    write("app/docs/a/x.txt", "x\n");
    write("app/docs/a/README.md", "readme\n");
    buildApp("FROM busybox:1.36\nCOPY --parents --exclude=*.md docs/a/x.txt docs/a/README.md /out/\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    ASSERT_EQ(b.layers.size(), 2u);
    EXPECT_EQ(layerFile(b.blob(b.layers[1]), "out/docs/a/x.txt"), std::optional<std::string>("x\n"));
    EXPECT_FALSE(layerFile(b.blob(b.layers[1]), "out/docs/a/README.md"));
    // The excluded file isn't an input either.
    write("app/docs/a/README.md", "edited\n");
    r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r).empty()) << printed;
}

TEST_F(OciBuildTest, DOCKER005_S08_SquashMergesTheStagesOwnLayersIntoOne) {
    write("app/a.txt", "a\n");
    write("app/b.txt", "b\n");
    buildApp("FROM busybox:1.36\nCOPY a.txt /a.txt\nENV X=1\nCOPY b.txt /b.txt\n", "    squash = true\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    ASSERT_EQ(b.layers.size(), 2u);
    EXPECT_EQ(b.layers[0], digestOf(amd64.layer));
    EXPECT_EQ(layerFile(b.blob(b.layers[1]), "a.txt"), std::optional<std::string>("a\n"));
    EXPECT_EQ(layerFile(b.blob(b.layers[1]), "b.txt"), std::optional<std::string>("b\n"));
    // One history entry per instruction, the first COPY's now empty.
    const json::Value& h = std::as_const(b.config)["history"];
    ASSERT_EQ(h.size(), 3u);
    EXPECT_TRUE(h[std::size_t{0}]["empty_layer"].IsBool());
    EXPECT_TRUE(h[std::size_t{1}]["empty_layer"].IsBool());
    EXPECT_FALSE(h[std::size_t{2}]["empty_layer"].IsBool());
    // squash counts in the fingerprint.
    buildApp("FROM busybox:1.36\nCOPY a.txt /a.txt\nENV X=1\nCOPY b.txt /b.txt\n");
    r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ran(r).empty());
    EXPECT_EQ(readImage(archive()).layers.size(), 3u);
}

TEST_F(OciBuildTest, DOCKER005_S09_AnOnbuildOfFromIsAnError) {
    buildApp("FROM busybox:1.36\nONBUILD FROM busybox:1.36\n");
    auto r = run({"app.image"});
    ASSERT_NE(r.exit_code, 0) << printed;
    for (const auto& n : ran(r)) EXPECT_EQ(n.find("app.image"), std::string::npos) << n;  // an evaluation error
    std::string e = errors(r);
    EXPECT_NE(e.find("app/Dockerfile:2:"), std::string::npos) << e;
}

TEST_F(OciBuildTest, DOCKER005_ChownByNameResolvesThroughTheStagesPasswdAndGroup) {
    write("app/etc/passwd", "root:x:0:0:root:/root:/bin/sh\napp:x:1001:1002:app:/home/app:/bin/sh\n");
    write("app/etc/group", "root:x:0:\nstaff:x:50:\n");
    buildApp("FROM busybox:1.36\nCOPY etc/ /etc/\nCOPY --chown=app hello.sh /a.sh\nCOPY --chown=app:staff hello.sh /b.sh\n"
             "MAINTAINER Jolt <jolt@example.org>\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    ASSERT_EQ(b.layers.size(), 4u);
    bool a = false, bb = false;
    for (const auto& e : layerEntries(b.blob(b.layers[2]))) {
        if (e.name != "a.sh") continue;
        a = true;
        EXPECT_EQ(e.uid, 1001);
        EXPECT_EQ(e.gid, 1002);
    }
    for (const auto& e : layerEntries(b.blob(b.layers[3]))) {
        if (e.name != "b.sh") continue;
        bb = true;
        EXPECT_EQ(e.uid, 1001);
        EXPECT_EQ(e.gid, 50);
    }
    EXPECT_TRUE(a && bb);
    EXPECT_EQ(std::as_const(b.config)["author"].AsString().str(), "Jolt <jolt@example.org>");
    buildApp("FROM busybox:1.36\nCOPY etc/ /etc/\nCOPY --chown=nobody hello.sh /a.sh\n");
    r = run({"app.image"});
    ASSERT_NE(r.exit_code, 0) << printed;
    std::string e = errors(r);
    for (const std::string& s : {std::string("app/Dockerfile:3:"), std::string("\"nobody\"")}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(OciBuildTest, DOCKER005_EscapeDirectiveAndSyntaxAreAccepted) {
    buildApp("# syntax=docker/dockerfile:1\n# escape=`\nFROM busybox:1.36\nCOPY hello.sh `\n  /hello.sh\nHEALTHCHECK NONE\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    ASSERT_EQ(b.layers.size(), 2u);
    EXPECT_TRUE(layerFile(b.blob(b.layers[1]), "hello.sh"));
    EXPECT_EQ(std::as_const(b.config)["config"]["Healthcheck"]["Test"][0].AsString().str(), "NONE");
}

// ---- DOCKER-006: one image for several platforms, as an image index

namespace {

// An image index archive: the index and each platform's image, in order.
struct BuiltIndex {
    std::map<std::string, std::string> files;
    json::Value index;
    std::string digest;                                   // the index's
    std::vector<std::pair<std::string, Built>> images;   // by platform
    std::string blob(const std::string& d) { return files["blobs/sha256/" + d.substr(7)]; }
};

BuiltIndex readIndex(const std::string& archive) {
    BuiltIndex x;
    x.files = untar(archive);
    json::Value top;
    (void)json::Unmarshal(std::string_view(x.files["index.json"]), &top);
    if (!top["manifests"].IsArray() || top["manifests"].size() == 0) return x;
    x.digest = std::as_const(top)["manifests"][std::size_t{0}]["digest"].AsString().str();
    (void)json::Unmarshal(std::string_view(x.blob(x.digest)), &x.index);
    const json::Value& ms = std::as_const(x.index)["manifests"];
    for (std::size_t k = 0; k < ms.size(); ++k) {
        const json::Value& m = ms[k];
        std::string platform = m["platform"]["os"].AsString().str() + "/" + m["platform"]["architecture"].AsString().str();
        Built b;
        b.files = x.files;
        b.digest = m["digest"].AsString().str();
        (void)json::Unmarshal(std::string_view(b.blob(b.digest)), &b.manifest);
        (void)json::Unmarshal(std::string_view(b.blob(b.manifest["config"]["digest"].AsString().str())), &b.config);
        for (std::size_t l = 0; l < b.manifest["layers"].size(); ++l) b.layers.push_back(std::as_const(b.manifest)["layers"][l]["digest"].AsString().str());
        x.images.emplace_back(platform, std::move(b));
    }
    return x;
}

// The file of a layer, by its path.
std::string fileOfLayer(Built& b, const std::string& layer, const std::string& path) {
    for (const auto& e : layerEntries(b.blob(layer))) {
        if (e.name == path) return e.content;
    }
    return "<none>";
}

}  // namespace

class OciIndexTest : public OciBuildTest {
protected:
    // base/jolt.build: busybox:1.36 pulled for platforms (DOCKER-002).
    void pullFor(const std::string& platforms) {
        write("base/jolt.build", std::format("task busybox {{\n  use rule.oci.pull {{\n    image     = \"{}/library/busybox\"\n    digest    = \"{}\"\n"
                                             "    name      = \"busybox:1.36\"\n    platforms = {}\n  }}\n}}\n",
                                             host(), digestOf(index), platforms));
    }
    // DOCKER-006's Background, with more of the use block.
    void indexApp(const std::string& dockerfile = "FROM busybox:1.36\nARG TARGETARCH\nCOPY hello-${TARGETARCH} /hello\n", const std::string& use = "") {
        pullFor("[\"linux/amd64\", \"linux/arm64\"]");
        buildApp(dockerfile, "    platforms = [\"linux/amd64\", \"linux/arm64\"]\n" + use);
        write("app/hello-amd64", "hello amd64\n");
        write("app/hello-arm64", "hello arm64\n");
    }
};

// DOCKER-002-S09
TEST_F(OciIndexTest, DOCKER002_S09_PullingAnIndexForSeveralPlatformsKeepsOneImagePerPlatform) {
    pullFor("[\"linux/amd64\", \"linux/arm64\"]");
    auto r = run({"busybox"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    BuiltIndex x = readIndex(out("busybox/image/busybox.oci.tar"));
    ASSERT_EQ(x.images.size(), 2u) << x.files["index.json"];
    EXPECT_EQ(x.images[0].first, "linux/amd64");
    EXPECT_EQ(x.images[0].second.digest, amd64.digest());
    EXPECT_EQ(x.images[1].first, "linux/arm64");
    EXPECT_EQ(x.images[1].second.digest, arm64.digest());
    EXPECT_EQ(x.images[1].second.blob(digestOf(arm64.layer)), arm64.layer);
    // Its digest is that of the index Jolt writes of those images (here
    // the same bytes as the registry's, which lists just these two).
    EXPECT_EQ(readFile(out("busybox/image/busybox.digest")), x.digest + "\n");
    EXPECT_EQ(x.digest, digestOf(x.blob(x.digest)));
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto in = InspectTask(o, "busybox", InspectLevel::debug);
    ASSERT_TRUE(in.inspection) << (in.errors.empty() ? "" : in.errors[0]);
    const auto& image = in.inspection->artifacts.at("image");
    ASSERT_EQ(image.at("platforms").items.size(), 2u);
    EXPECT_EQ(image.at("platforms").items[1].Plain(), "linux/arm64");
}

TEST_F(OciIndexTest, DOCKER002_APlatformTheIndexLacksFailsThePull) {
    pullFor("[\"linux/amd64\", \"linux/s390x\"]");
    auto r = run({"busybox"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("linux/s390x"), std::string::npos) << errors(r);
}

TEST_F(OciIndexTest, DOCKER002_PlatformsWithPlatformOrADuplicateIsAnError) {
    write("base/jolt.build", std::format("task busybox {{\n  use rule.oci.pull {{\n    image     = \"{}/library/busybox\"\n    digest    = \"{}\"\n"
                                         "    name      = \"busybox:1.36\"\n    platform  = \"linux/amd64\"\n    platforms = [\"linux/arm64\"]\n  }}\n}}\n",
                                         host(), digestOf(index)));
    auto r = run({"busybox"});
    EXPECT_NE(r.exit_code, 0);
    for (std::string s : {"busybox", "platform", "platforms"}) EXPECT_NE(errors(r).find(s), std::string::npos) << s << "\n" << errors(r);
    pullFor("[\"linux/amd64\", \"linux/amd64\"]");
    r = run({"busybox"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("\"linux/amd64\" twice"), std::string::npos) << errors(r);
    pullFor("[\"linux\"]");
    r = run({"busybox"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("\"linux\""), std::string::npos) << errors(r);
}

// DOCKER-006-S01
TEST_F(OciIndexTest, DOCKER006_S01_OneTaskBuildsAnImageIndexWithOneImagePerPlatform) {
    indexApp();
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (std::string p : {"linux/amd64", "linux/arm64"}) {
        EXPECT_NE(printed.find("succeeded app.image@linux-amd64-gcc oci.build 0 " + p), std::string::npos) << p << "\n" << printed;
    }
    BuiltIndex x = readIndex(archive());
    ASSERT_EQ(x.images.size(), 2u) << x.files["index.json"];
    EXPECT_NE(x.files["index.json"].find("\"org.opencontainers.image.ref.name\":\"registry.example/app:1.0\""), std::string::npos) << x.files["index.json"];
    EXPECT_EQ(readFile(out("app.image/image/app.image.digest")), x.digest + "\n");
    const std::vector<std::pair<std::string, const Image*>> want = {{"linux/amd64", &amd64}, {"linux/arm64", &arm64}};
    for (std::size_t k = 0; k < 2; ++k) {
        auto& [platform, b] = x.images[k];
        EXPECT_EQ(platform, want[k].first);
        const std::string arch = platform.substr(6);
        EXPECT_EQ(b.config["architecture"].AsString().str(), arch);
        ASSERT_EQ(b.layers.size(), 2u);
        EXPECT_EQ(b.layers[0], digestOf(want[k].second->layer));
        EXPECT_EQ(fileOfLayer(b, b.layers[1], "hello"), "hello " + arch + "\n");
    }
    // The artifact names the platforms.
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto in = InspectTask(o, "app.image", InspectLevel::debug);
    ASSERT_TRUE(in.inspection) << (in.errors.empty() ? "" : in.errors[0]);
    const auto& image = in.inspection->artifacts.at("image");
    ASSERT_EQ(image.at("platforms").items.size(), 2u);
    EXPECT_EQ(image.at("platforms").items[0].Plain(), "linux/amd64");
}

// DOCKER-006-S02
TEST_F(OciIndexTest, DOCKER006_S02_ChangingAFileOfOnePlatformBuildsThatPlatformsImageOnly) {
    indexApp();
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string before = readIndex(archive()).digest;
    write("app/hello-arm64", "hello again arm64\n");
    r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto names = ran(r);
    auto has = [&](const std::string& part) {
        return std::any_of(names.begin(), names.end(), [&](const std::string& n) { return n.find(part) != std::string::npos; });
    };
    EXPECT_FALSE(has("oci.build 0 linux/amd64")) << printed;
    EXPECT_TRUE(has("oci.build 0 linux/arm64")) << printed;
    BuiltIndex x = readIndex(archive());
    EXPECT_NE(x.digest, before);
    ASSERT_EQ(x.images.size(), 2u);
    EXPECT_EQ(fileOfLayer(x.images[1].second, x.images[1].second.layers[1], "hello"), "hello again arm64\n");
}

// The same inputs give the same index (DOCKER-006 rule 7).
TEST_F(OciIndexTest, DOCKER006_TheIndexDigestDependsOnlyOnTheImagesAndTheirOrder) {
    indexApp();
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string first = readIndex(archive()).digest;
    RemoveAll(cache);
    RemoveAll(Join(ws, ".jolt"));
    r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readIndex(archive()).digest, first);
}

// DOCKER-006-S03
TEST_F(OciIndexTest, DOCKER006_S03_ABaseImageThatHasNoImageForAPlatformIsAnError) {
    indexApp();
    pullFor("[\"linux/amd64\"]");
    auto r = run({"app.image"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (std::string s : {"busybox:1.36", "linux/arm64", "Dockerfile:1", "\"busybox\" provides it for linux/amd64"}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    // Nothing ran: it is an evaluation error.
    EXPECT_EQ(executed(r), 0u) << printed;
}

// DOCKER-006-S04
TEST_F(OciIndexTest, DOCKER006_S04_SettingBothPlatformAndPlatformsIsAnError) {
    indexApp("FROM busybox:1.36\nARG TARGETARCH\nCOPY hello-${TARGETARCH} /hello\n", "    platform = \"linux/amd64\"\n");
    auto r = run({"app.image"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (std::string s : {"app.image", "platform", "platforms"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_NE(e.find("sets both"), std::string::npos) << e;
}

TEST_F(OciIndexTest, DOCKER006_ExtractOrADuplicateOrMalformedPlatformIsAnError) {
    indexApp("FROM busybox:1.36\nARG TARGETARCH\nCOPY hello-${TARGETARCH} /hello\n", "    extract = true\n");
    auto r = run({"app.image"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("an image index has no single root file system"), std::string::npos) << errors(r);
    pullFor("[\"linux/amd64\", \"linux/arm64\"]");
    buildApp("FROM busybox:1.36\n", "    platforms = [\"linux/arm64\", \"linux/arm64\"]\n");
    r = run({"app.image"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("\"linux/arm64\" twice"), std::string::npos) << errors(r);
    buildApp("FROM busybox:1.36\n", "    platforms = [\"arm64\"]\n");
    r = run({"app.image"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("\"arm64\", which isn't of the form"), std::string::npos) << errors(r);
}

// The automatic platform arguments (DOCKER-006 rule 3), without RUN: the
// stage tools is built for BUILDPLATFORM, the configuration's, in both
// images, and TARGETPLATFORM is each image's.
TEST_F(OciIndexTest, DOCKER006_AutomaticPlatformArgumentsAndFromPlatform) {
    indexApp("FROM --platform=$BUILDPLATFORM busybox:1.36 AS tools\nARG BUILDPLATFORM\nARG TARGETPLATFORM\nARG TARGETOS\nARG TARGETVARIANT\n"
             "ENV B=$BUILDPLATFORM T=$TARGETPLATFORM O=$TARGETOS V=x$TARGETVARIANT\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    BuiltIndex x = readIndex(archive());
    ASSERT_EQ(x.images.size(), 2u);
    for (auto& [platform, b] : x.images) {
        // Built for linux/amd64, from busybox's linux/amd64 image.
        EXPECT_EQ(b.config["architecture"].AsString().str(), "amd64") << platform;
        ASSERT_FALSE(b.layers.empty());
        EXPECT_EQ(b.layers[0], digestOf(amd64.layer)) << platform;
        std::string env;
        const json::Value& e = std::as_const(b.config)["config"]["Env"];
        for (std::size_t k = 0; k < e.size(); ++k) env += e[k].AsString().str() + ";";
        EXPECT_NE(env.find("B=linux/amd64;"), std::string::npos) << env;
        EXPECT_NE(env.find("T=" + platform + ";"), std::string::npos) << env;
        EXPECT_NE(env.find("O=linux;"), std::string::npos) << env;
        EXPECT_NE(env.find("V=x;"), std::string::npos) << env;
    }
}

TEST_F(OciIndexTest, DOCKER006_FromPlatformOfASingleImageBuild) {
    // An image of linux/amd64 only has none for linux/arm64.
    buildApp("FROM --platform=linux/arm64 busybox:1.36\nARG TARGETARCH\nENV A=$TARGETARCH\n");
    auto r = run({"app.image"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("\"busybox\" provides it for linux/amd64"), std::string::npos) << errors(r);
    pullFor("[\"linux/amd64\", \"linux/arm64\"]");
    r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Built b = readImage(archive());
    EXPECT_EQ(b.config["architecture"].AsString().str(), "arm64");
    ASSERT_FALSE(b.layers.empty());
    EXPECT_EQ(b.layers[0], digestOf(arm64.layer));
    buildApp("FROM --platform=arm64 busybox:1.36\n");
    r = run({"app.image"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("FROM --platform=arm64 isn't of the form"), std::string::npos) << errors(r);
}

// DOCKER-006-S06
TEST_F(OciIndexTest, DOCKER006_S06_PushingAnIndexPushesEveryPlatformsImageAndTheIndex) {
    indexApp();
    write("app/jolt.build", ReadFile(Join(ws, "app/jolt.build")) + "\ntask app.push {\n  requires = [app.image]\n  use rule.oci.push { refs = [\"" +
                                host() + "/app:1.0\"] }\n}\n");
    auto r = run({"app.image", "app.push"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    BuiltIndex x = readIndex(archive());
    ASSERT_EQ(x.images.size(), 2u);
    ASSERT_TRUE(manifests.contains("app@1.0")) << printed;
    EXPECT_EQ(manifests["app@1.0"].first, "application/vnd.oci.image.index.v1+json");
    EXPECT_EQ(manifests["app@1.0"].second, x.blob(x.digest));
    for (auto& [platform, b] : x.images) {
        ASSERT_TRUE(manifests.contains("app@" + b.digest)) << platform;
        EXPECT_EQ(manifests["app@" + b.digest].second, b.blob(b.digest));
        for (const auto& l : b.layers) EXPECT_TRUE(blobs.contains(l)) << platform << " " << l;
    }
}

// ---- DOCKER-006 with RUN steps

class OciIndexRunTest : public OciRunTest {
protected:
    // runbase:1 pulled as an index of linux/amd64 and linux/arm64, and
    // app.image built for both on it.
    void indexRunApp(const std::string& dockerfile) {
        const std::string idx = makeIndex({{"linux/amd64", &bases["amd64"]}, {"linux/arm64", &bases["arm64"]}});
        publish("library/runbase", idx, "application/vnd.oci.image.index.v1+json");
        for (const auto& [arch, img] : bases) addImage("library/runbase", img);
        write("base/jolt.build", ReadFile(Join(ws, "base/jolt.build")) +
                                     std::format("\ntask runbase.index {{\n  use rule.oci.pull {{\n    image     = \"{}/library/runbase\"\n"
                                                 "    digest    = \"{}\"\n    name      = \"runbase:1\"\n    platforms = [\"linux/amd64\", \"linux/arm64\"]\n  }}\n}}\n",
                                                 host(), digestOf(idx)));
        buildApp(dockerfile, "    platforms = [\"linux/amd64\", \"linux/arm64\"]\n");
        std::string t = ReadFile(Join(ws, "app/jolt.build"));
        t.replace(t.find("requires = [busybox]"), 20, "requires = [runbase.index]");
        write("app/jolt.build", t);
    }
};

// DOCKER-006-S05
TEST_F(OciIndexRunTest, DOCKER006_S05_BuildplatformIsTheConfigurationsPlatformNotTheMachines) {
    SKIP_UNLESS_RUN_STEPS();
    indexRunApp("FROM --platform=$BUILDPLATFORM runbase:1 AS tools\nARG BUILDPLATFORM\nRUN echo $BUILDPLATFORM > /build.txt\n"
                "FROM runbase:1\nCOPY --from=tools /build.txt /build.txt\n");
    auto r = build();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The step of tools runs for each platform's image, both for linux/amd64.
    EXPECT_TRUE(ranJob(r, "oci.run tools line 3 linux/amd64")) << printed;
    EXPECT_TRUE(ranJob(r, "oci.run tools line 3 linux/arm64")) << printed;
    BuiltIndex x = readIndex(archive());
    ASSERT_EQ(x.images.size(), 2u) << printed;
    for (auto& [platform, b] : x.images) {
        EXPECT_EQ(b.config["architecture"].AsString().str(), platform.substr(6));
        ASSERT_FALSE(b.layers.empty());
        EXPECT_EQ(fileOfLayer(b, b.layers.back(), "build.txt"), "linux/amd64\n") << platform;
    }
}

// DOCKER-006-S07
TEST_F(OciIndexRunTest, DOCKER006_S07_OneMachineWithAnEmulatorBuildsRunStepsForEveryPlatform) {
    SKIP_UNLESS_RUN_STEPS();
    if (!jolt::oci::RunsPlatform("linux/arm64")) GTEST_SKIP() << "no emulator for linux/arm64 is registered with binfmt_misc with the F flag";
    // /bin/arch, which only the image of linux/arm64 has, an aarch64
    // program, writes /arch; the image of linux/amd64 gets it from echo.
    indexRunApp("FROM runbase:1\nRUN /bin/arch || echo x86_64 > /arch\n");
    auto r = build();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    BuiltIndex x = readIndex(archive());
    ASSERT_EQ(x.images.size(), 2u) << printed;
    EXPECT_EQ(fileOfLayer(x.images[0].second, x.images[0].second.layers.back(), "arch"), "x86_64\n");
    EXPECT_EQ(fileOfLayer(x.images[1].second, x.images[1].second.layers.back(), "arch"), "aarch64\n");
}
