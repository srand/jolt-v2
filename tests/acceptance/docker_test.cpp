// End-to-end tests of rule.docker.pull (DOCKER-002) and rule.docker.push
// (DOCKER-003): builds that pull from and push to an OCI registry served by
// the test program over HTTPS with a test certificate, never the internet.
#include "docker/docker.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <unistd.h>

using namespace jolt::engine;
namespace fs = std::filesystem;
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

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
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
std::map<std::string, std::string> untar(const fs::path& file) {
    std::map<std::string, std::string> out;
    auto [f, err] = gopp::os::Open(file.string());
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
// artifact, as rule.docker.build would (DOCKER-001), so that pushes have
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

class DockerTest : public ::testing::Test {
protected:
    fs::path base, ws, cache, dockerConfig;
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
    // With auth, every /v2/ request needs the token, which the token service
    // gives for user and password.
    bool auth = false;
    Image amd64 = makeImage("amd64", "hello amd64\n"), arm64 = makeImage("arm64", "hello arm64\n");
    // The image of app.image, whose blobs the registry doesn't have.
    Image appImage = makeImage("amd64", "hello app\n");
    std::string index;
    const char* savedDockerConfig = nullptr;
    std::string savedDockerConfigValue;

    void SetUp() override {
        jolt::testing::HelperOnPath();  // host jolttest
        server = gopp::httptest::NewTLSServer(
            gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) { serve(w, r); }));
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
               ("docker-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        cache = base / "cache";
        dockerConfig = base / "docker";
        write("jolt.workspace", workspaceText);
        write("build/rules/test.rules", imageRules);
        index = makeIndex({{"linux/amd64", &amd64}, {"linux/arm64", &arm64}});
        publish("library/busybox", index, "application/vnd.oci.image.index.v1+json");
        for (const Image* i : {&amd64, &arm64}) addImage("library/busybox", *i);
        busybox(digestOf(index));
        // The Docker config file of this machine (DOCKER-003).
        if (const char* d = std::getenv("DOCKER_CONFIG")) {
            savedDockerConfig = d;
            savedDockerConfigValue = d;
        }
        ::setenv("DOCKER_CONFIG", dockerConfig.c_str(), 1);
        credentials(password);
    }
    void TearDown() override {
        server->Close();
        if (savedDockerConfig) ::setenv("DOCKER_CONFIG", savedDockerConfigValue.c_str(), 1);
        else ::unsetenv("DOCKER_CONFIG");
        std::error_code ec;
        if (!base.empty()) fs::remove_all(base, ec);
    }

    std::string host() const { return server->URL.str().substr(std::string("https://").size()); }
    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    void credentials(const std::string& pw) {
        fs::create_directories(dockerConfig);
        std::string up = user + ":" + pw;
        std::string auth64 = gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view(up))).str();
        std::ofstream(dockerConfig / "config.json") << std::format(R"({{"auths":{{"{}":{{"auth":"{}"}}}}}})", host(), auth64);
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
        write("base/jolt.build", std::format("task busybox {{\n  use rule.docker.pull {{\n    image  = \"{}/library/busybox\"\n    digest = \"{}\"\n"
                                             "    name   = \"busybox:1.36\"\n{}  }}\n}}\n",
                                             host(), digest, extra));
    }
    // app/: app.image, an image tagged <registry>/app:1.0, and app.push.
    void app(const std::string& pushBody = "  use rule.docker.push\n") {
        write("app/app.oci.tar", archiveOf(appImage, {host() + "/app:1.0"}));
        write("app/jolt.build", "task app.image {\n  use rule.test.image\n  file = \"app.oci.tar\"\n}\n\ntask app.push {\n  requires = [app.image]\n" +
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
    fs::path out(const std::string& rel) const { return ws / ".jolt/out/linux-amd64-gcc" / rel; }
};

}  // namespace

// ---- DOCKER-002: rule.docker.pull

TEST_F(DockerTest, DOCKER002_S01_TheImageIsFetchedAndPublishedAsAnOciArchive) {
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
    EXPECT_NE(printed.find("succeeded busybox@linux-amd64-gcc docker.pull busybox.oci.tar"), std::string::npos) << printed;
}

TEST_F(DockerTest, DOCKER002_S02_APulledImageIsFoundInTheCacheAndNotFetchedAgain) {
    ASSERT_EQ(run({"busybox"}).exit_code, 0) << printed;
    clearReceived();
    auto r = run({"busybox"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(executed(r), 0u);
    std::lock_guard lock(mu);
    EXPECT_TRUE(received.empty());
}

TEST_F(DockerTest, DOCKER002_S03_ARegistryThatServesAnotherDigestFailsTheJob) {
    // The digest names content the registry serves differently.
    std::string expected = digestOf(index);
    manifests["library/busybox@" + expected] = {"application/vnd.oci.image.index.v1+json", index + " "};
    auto r = run({"busybox"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {host() + "/library/busybox", expected, digestOf(index + " ")}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_FALSE(fs::exists(out("busybox/image")));
    // Nothing published: building again fetches again.
    clearReceived();
    run({"busybox"});
    EXPECT_EQ(count("GET", "/manifests/" + expected), 1u);
}

TEST_F(DockerTest, DOCKER002_S04_AnIndexWithoutTheRequestedPlatformFailsTheJob) {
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

TEST_F(DockerTest, DOCKER002_S05_AMalformedDigestIsAnEvaluationError) {
    busybox("latest");
    auto r = run({"busybox"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("docker.digest"), std::string("\"latest\""), std::string("base/jolt.build:4:")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    std::lock_guard lock(mu);
    EXPECT_TRUE(received.empty());
}

TEST_F(DockerTest, DOCKER002_AnImageManifestDigestIsPulledWithoutAnIndex) {
    busybox(amd64.digest());
    auto r = run({"busybox"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(readFile(out("busybox/image/busybox.digest")), amd64.digest() + "\n");
}

TEST_F(DockerTest, DOCKER002_ALayerWhoseDigestDiffersFailsTheJob) {
    blobs[digestOf(amd64.layer)] = "tampered";
    auto r = run({"busybox"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(digestOf(amd64.layer)), std::string::npos) << e;
    EXPECT_NE(e.find(digestOf("tampered")), std::string::npos) << e;
    EXPECT_FALSE(fs::exists(out("busybox/image")));
}

TEST_F(DockerTest, DOCKER002_TheRegistrysCredentialsAreUsedOnlyWhenItAsks) {
    // Anonymous first: without auth, no request carries credentials.
    ASSERT_EQ(run({"busybox"}).exit_code, 0) << printed;
    {
        std::lock_guard lock(mu);
        for (const auto& x : received) EXPECT_EQ(x.authorization, "") << x.path;
    }
    // With auth, the token service gets the Docker config file's credentials.
    auth = true;
    clearReceived();
    fs::remove_all(cache);
    auto r = run({"busybox"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    std::lock_guard lock(mu);
    bool asked = false;
    for (const auto& x : received) asked = asked || (x.path == "/token" && x.authorization == "Basic " + auth64());
    EXPECT_TRUE(asked);
}

// ---- DOCKER-003: rule.docker.push

TEST_F(DockerTest, DOCKER003_S01_TheImageIsPushedUnderItsTags) {
    app();
    auto r = run({"app.push"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_TRUE(manifests.contains("app@1.0"));
    EXPECT_EQ(manifests["app@1.0"].second, appImage.manifest);
    EXPECT_EQ(manifests["app@1.0"].first, "application/vnd.oci.image.manifest.v1+json");
    EXPECT_EQ(blobs[digestOf(appImage.layer)], appImage.layer);
    EXPECT_EQ(blobs[digestOf(appImage.config)], appImage.config);
    // Its line names the reference and the image's digest.
    EXPECT_NE(printed.find("docker.push app.oci.tar " + host() + "/app:1.0@" + appImage.digest()), std::string::npos) << printed;
}

TEST_F(DockerTest, DOCKER003_S02_APushJobRunsInEveryBuildNeverFromTheCache) {
    app();
    ASSERT_EQ(run({"app.push"}).exit_code, 0) << printed;
    EXPECT_EQ(count("POST", "/blobs/uploads/"), 2u);
    clearReceived();
    auto r = run({"app.push"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The image's job is found in the cache; the push runs again and
    // uploads only what the registry doesn't have: nothing but the manifest.
    EXPECT_NE(printed.find("docker.push app.oci.tar"), std::string::npos) << printed;
    EXPECT_EQ(executed(r), 1u);
    EXPECT_EQ(count("POST", "/blobs/uploads/"), 0u);
    EXPECT_EQ(count("HEAD", "/blobs/"), 2u);
    EXPECT_EQ(count("PUT", "/manifests/1.0"), 1u);
}

TEST_F(DockerTest, DOCKER003_S03_ThePushGoesToOtherReferencesThanTheImagesTags) {
    app("  use rule.docker.push {\n    refs = [\"" + host() + "/app:latest\"]\n  }\n");
    auto r = run({"app.push"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(manifests.contains("app@latest"));
    EXPECT_FALSE(manifests.contains("app@1.0"));
}

TEST_F(DockerTest, DOCKER003_S04_CredentialsAreNeverShown) {
    // Security: with a registry that needs the token, a pull and a push at
    // the debug level; neither the output, the logs, any artifact nor any
    // fingerprint holds the password, the auth entry or the token.
    auth = true;
    app();
    write("app/jolt.build", readFile(ws / "app/jolt.build") + "\ntask app.all {\n  requires = [app.push, busybox]\n}\n");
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
    for (const fs::path& dir : {ws / ".jolt", cache}) {
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            ++files;
            std::string text = readFile(it->path());
            noSecret(it->path().string(), text);
            // Archives in the cache may be compressed: their entries too.
            if (it->path().extension() == ".tar") {
                for (const auto& [name, data] : untar(it->path())) noSecret(it->path().string() + ":" + name, data);
            }
        }
    }
    EXPECT_GT(files, 0u);
    // The logs are at the debug level.
    EXPECT_TRUE(fs::exists(ws / ".jolt/log/latest"));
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

TEST_F(DockerTest, DOCKER003_S05_ARegistryThatRefusesTheCredentialsFailsTheBuild) {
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

TEST_F(DockerTest, DOCKER003_S06_APushTaskWithoutAnImageDependencyIsAnEvaluationError) {
    write("app/jolt.build", "task app.push {\n  use rule.docker.push\n}\n");
    auto r = run({"app.push"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("\"app.push\""), std::string("requires no task with an image to push")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(DockerTest, DOCKER003_ARefThatIsntAReferenceIsAnEvaluationError) {
    app("  use rule.docker.push {\n    refs = [\"app:latest\"]\n  }\n");
    auto r = run({"app.push"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("\"app:latest\""), std::string("docker.refs"), std::string("app/jolt.build:")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(DockerTest, DOCKER003_APulledImageIsPushedToTheRefsItIsGiven) {
    write("app/jolt.build", "task app.push {\n  requires = [busybox]\n  use rule.docker.push {\n    refs = [\"" + host() + "/mirror/busybox:1.36\"]\n  }\n}\n");
    auto r = run({"app.push"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_TRUE(manifests.contains("mirror/busybox@1.36"));
    EXPECT_EQ(manifests["mirror/busybox@1.36"].second, amd64.manifest);
}

// ---- the registry client on its own, against the test registry

TEST_F(DockerTest, DOCKER002_Integration_PullWritesAnArchiveOfOnePlatform) {
    jolt::download::Options o;
    o.transport = server->Client().Transport;
    o.waits = {};
    jolt::docker::PullJob j;
    j.image = host() + "/library/busybox";
    j.ref = *jolt::docker::ParseReference(j.image);
    j.digest = digestOf(index);
    j.platform = "linux/arm64";
    fs::create_directories(base / "pull");
    auto got = jolt::docker::Pull(j, base / "pull/image.oci.tar", base / "pull", o);
    ASSERT_EQ(got.index(), 0u) << std::get<1>(got);
    EXPECT_EQ(std::get<0>(got), arm64.digest());
    auto files = untar(base / "pull/image.oci.tar");
    EXPECT_TRUE(files.contains("blobs/sha256/" + digestOf(arm64.layer).substr(7)));
    EXPECT_FALSE(files.contains("blobs/sha256/" + digestOf(amd64.layer).substr(7)));
    // The same image gives the same archive.
    auto again = jolt::docker::Pull(j, base / "pull/again.oci.tar", base / "pull", o);
    ASSERT_EQ(again.index(), 0u);
    EXPECT_EQ(readFile(base / "pull/image.oci.tar"), readFile(base / "pull/again.oci.tar"));
}

TEST_F(DockerTest, DOCKER003_Integration_PushUploadsOnlyMissingBlobs) {
    jolt::download::Options o;
    o.transport = server->Client().Transport;
    o.waits = {};
    fs::create_directories(base / "push");
    std::ofstream(base / "push/app.oci.tar", std::ios::binary) << archiveOf(appImage, {host() + "/app:2.0"});
    blobs[digestOf(appImage.config)] = appImage.config;  // already there
    auto got = jolt::docker::Push(base / "push/app.oci.tar", {}, base / "push", o);
    ASSERT_EQ(got.index(), 0u) << std::get<1>(got);
    const auto& pushed = std::get<0>(got);
    ASSERT_EQ(pushed.size(), 1u);
    EXPECT_EQ(pushed[0].ref, host() + "/app:2.0");
    EXPECT_EQ(pushed[0].digest, appImage.digest());
    EXPECT_EQ(pushed[0].uploaded, 1u);
    EXPECT_EQ(manifests["app@2.0"].second, appImage.manifest);
}
