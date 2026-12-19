// Tests of Jolt's container image (DIST-009): the image that the task
// jolt.image of deploy/jolt.build builds from image/Dockerfile, and its
// release, jolt.image.release, which pushes it to a registry double served
// by the test program over HTTPS, never to ghcr.io. The tests build the
// repository's own recipe, Dockerfile and directory archives
// (tests/dist/deploy.hpp) in a workspace of their own, where jolt.cli and
// jolt.ca_bundle are stand-ins.
#include "dist/deploy.hpp"
#include "engine/session.hpp"
#include "oci/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/strings.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <map>
#include <set>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;
namespace json = gopp::json;

namespace {

std::string marshal(const json::Value& v) {
    auto [data, err] = json::Marshal(v);
    return err ? std::string("<error>") : std::string(gopp::asStringView(data));
}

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

// The files of a tar archive's data, by name.
std::map<std::string, std::string> untarData(const std::string& data) {
    std::map<std::string, std::string> out;
    auto tr = gopp::tar::NewReader(gopp::strings::NewReader(gopp::string(data)));
    for (;;) {
        auto [h, e] = tr->Next();
        if (e) break;
        auto [b, re] = gopp::io::ReadAll(*tr);
        out[h.Name.str()] = std::string(gopp::asStringView(b));
    }
    return out;
}

// An entry of an image's root file system.
struct Entry {
    char type = 0;  // '5' directory, '0' file, '2' link
    long mode = 0, uid = -1, gid = -1;
    std::string content;
};

// The image of one platform of an index archive.
struct Platform {
    std::string platform, digest;
    json::Value config;
    std::map<std::string, Entry> files;  // the layers applied in order, by path without a trailing "/"
    std::vector<std::string> layers;     // their files, in order
};

struct Index {
    std::string digest;  // the index's
    std::vector<Platform> images;
    std::string error;
};

Index readIndex(const std::string& archive) {
    Index x;
    auto files = untarData(ReadFile(archive));
    auto blob = [&](const std::string& d) { return files["blobs/sha256/" + (d.size() > 7 ? d.substr(7) : d)]; };
    json::Value top, index;
    if (json::Unmarshal(std::string_view(files["index.json"]), &top) || !top["manifests"].IsArray() || top["manifests"].size() != 1) {
        x.error = "index.json: " + files["index.json"];
        return x;
    }
    x.digest = std::as_const(top)["manifests"][std::size_t{0}]["digest"].AsString().str();
    if (json::Unmarshal(std::string_view(blob(x.digest)), &index) || index["mediaType"].AsString().str() != "application/vnd.oci.image.index.v1+json") {
        x.error = "not an index: " + blob(x.digest);
        return x;
    }
    const json::Value& ms = std::as_const(index)["manifests"];
    for (std::size_t k = 0; k < ms.size(); ++k) {
        Platform p;
        p.platform = ms[k]["platform"]["os"].AsString().str() + "/" + ms[k]["platform"]["architecture"].AsString().str();
        p.digest = ms[k]["digest"].AsString().str();
        json::Value manifest;
        (void)json::Unmarshal(std::string_view(blob(p.digest)), &manifest);
        (void)json::Unmarshal(std::string_view(blob(manifest["config"]["digest"].AsString().str())), &p.config);
        const json::Value& ls = std::as_const(manifest)["layers"];
        for (std::size_t l = 0; l < ls.size(); ++l) {
            std::string data = blob(ls[l]["digest"].AsString().str());
            p.layers.push_back(data);
            gopp::ptr<gopp::io::Reader> r = gopp::strings::NewReader(gopp::string(data));
            if (data.size() > 2 && static_cast<unsigned char>(data[0]) == 0x1f) {
                auto [zr, zerr] = gopp::gzip::NewReader(r);
                if (zerr) continue;
                r = zr;
            }
            auto tr = gopp::tar::NewReader(r);
            for (;;) {
                auto [h, e] = tr->Next();
                if (e) break;
                auto [b, re] = gopp::io::ReadAll(*tr);
                std::string name = h.Name.str();
                while (name.ends_with("/")) name.pop_back();
                p.files[name] = Entry{static_cast<char>(h.Typeflag), static_cast<long>(h.Mode & 07777), static_cast<long>(h.Uid),
                                      static_cast<long>(h.Gid), std::string(gopp::asStringView(b))};
            }
        }
        x.images.push_back(std::move(p));
    }
    return x;
}

// A request the registry double received.
struct Received {
    std::string method, path;
};

const std::string user = "jolt-release";
const std::string password = "pa55-Release-word";
const std::string token = "tok-release-registry";

class JoltImageTest : public ::testing::Test {
protected:
    std::string base, ws, cache, dockerConfig, printed;
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::vector<Received> received;
    std::map<std::string, std::pair<std::string, std::string>> manifests;  // "<repo>@<ref>" -> type, bytes
    std::map<std::string, std::string> blobs, uploads;
    int uploadSeq = 0;
    bool savedDockerConfig = false;
    std::string savedDockerConfigValue;

    void SetUp() override {
        HelperOnPath();  // host jolttest
        server = gopp::httptest::NewTLSServer(
            gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) { serve(w, r); }));
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "image-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        dockerConfig = Join(base, "docker");
        layOut(ws, false);
        if (auto [d, ok] = gopp::os::LookupEnv("DOCKER_CONFIG"); ok) {
            savedDockerConfig = true;
            savedDockerConfigValue = d.view();
        }
        gopp::os::Setenv("DOCKER_CONFIG", dockerConfig);
        MkdirAll(dockerConfig);
        std::string up = user + ":" + password;
        WriteFile(Join(dockerConfig, "config.json"),
                  std::format(R"({{"auths":{{"{}":{{"auth":"{}"}}}}}})", host(), gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view(up))).str()));
    }
    void TearDown() override {
        server->Close();
        if (savedDockerConfig) gopp::os::Setenv("DOCKER_CONFIG", savedDockerConfigValue);
        else gopp::os::Unsetenv("DOCKER_CONFIG");
        if (!base.empty()) RemoveAll(base);
    }

    static void layOut(const std::string& dir, bool program) { jolt::testing::deploy::LayOutDeploy(dir, program); }

    std::string host() const { return server->URL.str().substr(std::string("https://").size()); }
    std::string auth64() const {
        std::string up = user + ":" + password;
        return gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view(up))).str();
    }

    // The registry double (OCI distribution API), which asks for a token
    // that the token service gives for user and password.
    void serve(gopp::http::ResponseWriter& w, gopp::http::Request& r) {
        std::string path = r.URL.Path.str();
        std::string method = r.Method.str();
        auto [body, berr] = gopp::io::ReadAll(*r.Body);
        std::string authz = r.Header.Get("Authorization").str();
        std::lock_guard lock(mu);
        received.push_back(Received{method, path});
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
        if (authz != "Bearer " + token) {
            w.Header().Set("WWW-Authenticate", gopp::string(std::format(R"(Bearer realm="{}/token",service="test-registry")", server->URL.str())));
            return status(401, R"({"errors":[{"code":"UNAUTHORIZED","message":"authentication required"}]})");
        }
        std::string rest = path.substr(4);
        if (auto k = rest.find("/manifests/"); k != std::string::npos) {
            std::string repo = rest.substr(0, k), ref = rest.substr(k + 11);
            if (method == "PUT") {
                std::string data(gopp::asStringView(body));
                manifests[repo + "@" + ref] = {r.Header.Get("Content-Type").str(), data};
                manifests[repo + "@" + digestOf(data)] = manifests[repo + "@" + ref];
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

    SessionResult run(const std::string& dir, const std::string& cacheDir, std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = dir;
        o.requests = std::move(requests);
        o.cache_dir = cacheDir;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = server->Client().Transport;
        o.http.waits = {};
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // The archive and digest file jolt.image published in dir's workspace:
    // of the instance with version bound to version, or of the default
    // version if it is empty.
    static std::pair<std::string, std::string> published(const std::string& dir, const std::string& version = "") {
        const std::string out = Join(dir, ".jolt/out/linux-amd64-gcc");
        for (const auto& name : ReadDirNames(out)) {
            if (name != "jolt.image" && !name.starts_with("jolt.image+")) continue;
            if ((name.find("version=") != std::string::npos) != !version.empty()) continue;
            if (!version.empty() && name.find("version=" + version) == std::string::npos) continue;
            return {Join(out, name, "image/jolt.image.oci.tar"), Join(out, name, "image/jolt.image.digest")};
        }
        return {};
    }
};

}  // namespace

// ---- DIST-009: Jolt's container image

TEST_F(JoltImageTest, DIST009_S01_TheImageHoldsOnlyJoltAndTheTrustedRootCertificates) {
    auto r = run(ws, cache, {"jolt.image:revision=0123456789abcdef0123456789abcdef01234567"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto [archive, digestFile] = published(ws);
    ASSERT_FALSE(archive.empty()) << printed;
    Index x = readIndex(archive);
    ASSERT_TRUE(x.error.empty()) << x.error;
    // An index of linux/amd64 alone, until go++ supports arm64 (rule 1).
    ASSERT_EQ(x.images.size(), 1u);
    EXPECT_EQ(ReadFile(digestFile), x.digest + "\n");
    const Platform& p = x.images[0];
    EXPECT_EQ(p.platform, "linux/amd64");
    // Its files: jolt, the bundle and the two directories of the server's
    // state, with the directories above them (rule 2).
    std::set<std::string> paths;
    for (const auto& [path, e] : p.files) paths.insert(path);
    EXPECT_EQ(paths, (std::set<std::string>{"etc", "etc/jolt", "etc/ssl", "etc/ssl/certs", "etc/ssl/certs/ca-certificates.crt", "usr", "usr/bin",
                                            "usr/bin/jolt", "var", "var/lib", "var/lib/jolt"}));
    for (const auto& [path, e] : p.files) {
        if (path == "usr/bin/jolt" || path == "etc/ssl/certs/ca-certificates.crt") continue;
        EXPECT_EQ(e.type, '5') << path;
        EXPECT_EQ(e.mode, 0755) << path;
        const long owner = path == "etc/jolt" || path == "var/lib/jolt" ? 65532 : 0;
        EXPECT_EQ(e.uid, owner) << path;
        EXPECT_EQ(e.gid, owner) << path;
    }
    const Entry& jolt = p.files.at("usr/bin/jolt");
    EXPECT_EQ(jolt.type, '0');
    EXPECT_EQ(jolt.mode, 0755);
    EXPECT_EQ(jolt.uid, 0);
    EXPECT_EQ(jolt.content, "#!jolt stand-in\n");
    const Entry& certs = p.files.at("etc/ssl/certs/ca-certificates.crt");
    EXPECT_EQ(certs.type, '0');
    EXPECT_EQ(certs.mode, 0644);
    EXPECT_EQ(certs.content, jolt::testing::deploy::Bundle + "\n");
    // Its configuration (rule 3).
    const json::Value& c = std::as_const(p.config)["config"];
    EXPECT_EQ(marshal(c["Entrypoint"]), R"(["/usr/bin/jolt"])");
    EXPECT_TRUE(c["Cmd"].IsNull()) << marshal(c);
    EXPECT_EQ(c["User"].AsString().str(), "65532:65532");
    EXPECT_EQ(c["WorkingDir"].AsString().str(), "/");
    EXPECT_EQ(marshal(c["Env"]), R"(["PATH=/usr/bin"])");
    EXPECT_EQ(marshal(c["ExposedPorts"]), R"({"9090/tcp":{},"9091/tcp":{}})");
    EXPECT_TRUE(c["Volumes"].IsNull()) << marshal(c);
    EXPECT_TRUE(c["Healthcheck"].IsNull()) << marshal(c);
    // Its labels (rule 4): the version is JoltVersion by default.
    EXPECT_EQ(c["Labels"]["org.opencontainers.image.version"].AsString().str(), "0.0.0-dev");
    EXPECT_EQ(c["Labels"]["org.opencontainers.image.revision"].AsString().str(), "0123456789abcdef0123456789abcdef01234567");
    EXPECT_EQ(c["Labels"]["org.opencontainers.image.source"].AsString().str(), "https://github.com/srand/jolt-next");
    EXPECT_EQ(c["Labels"]["org.opencontainers.image.licenses"].AsString().str(), "GPL-3.0-or-later");
    EXPECT_EQ(p.config["os"].AsString().str(), "linux");
    EXPECT_EQ(p.config["architecture"].AsString().str(), "amd64");
    // A release's version is its label and its tag.
    r = run(ws, cache, {"jolt.image:version=1.2.0,revision=0123456789abcdef0123456789abcdef01234567"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto [released, releasedDigest] = published(ws, "1.2.0");
    ASSERT_FALSE(released.empty()) << printed;
    Index y = readIndex(released);
    ASSERT_EQ(y.images.size(), 1u) << y.error;
    EXPECT_EQ(std::as_const(y.images[0].config)["config"]["Labels"]["org.opencontainers.image.version"].AsString().str(), "1.2.0");
    EXPECT_NE(untarData(ReadFile(released))["index.json"].find("ghcr.io/srand/jolt:1.2.0"), std::string::npos);
}

TEST_F(JoltImageTest, DIST009_S02_BuildingTheImageAgainFromTheSameCommitGivesTheSameDigest) {
    const std::string request = "jolt.image:revision=0123456789abcdef0123456789abcdef01234567";
    auto r = run(ws, cache, {request});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string first = ReadFile(published(ws).second);
    ASSERT_TRUE(first.starts_with("sha256:")) << first;
    // The same commit in another checkout, with an empty local cache.
    const std::string other = Join(base, "other");
    layOut(other, false);
    r = run(other, Join(base, "cache2"), {request});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(published(other).second), first);
}

TEST_F(JoltImageTest, DIST009_S03_TheContainersArgumentsAreJoltsArguments) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: containers run on Linux";
#else
    const unsigned uid = static_cast<unsigned>(gopp::os::Getuid());
    auto support = jolt::oci::CheckRunSupport(gopp::os::Getenv("PATH").str(), "/etc/subuid", "/etc/subgid", jolt::oci::UserName(uid), uid);
    if (support.missing) GTEST_SKIP() << "this machine can't start a container of the image: " << *support.missing;
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    // jolt is this test program, which acts as jolt under that name.
    layOut(ws, true);
    auto r = run(ws, cache, {"jolt.image:revision=0123456789abcdef0123456789abcdef01234567"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    Index x = readIndex(published(ws).first);
    ASSERT_EQ(x.images.size(), 1u) << x.error;
    const Platform& p = x.images[0];
    const json::Value& c = std::as_const(p.config)["config"];
    // A container as a runtime starts one: the image's layers as its root,
    // its user, working directory and environment, and the entrypoint with
    // the container's arguments.
    std::vector<std::string> layers;
    for (std::size_t k = 0; k < p.layers.size(); ++k) {
        layers.push_back(Join(base, "layers", std::to_string(k) + ".tar"));
        WriteFile(layers.back(), p.layers[k]);
    }
    std::vector<std::pair<std::string, std::string>> env;
    for (std::size_t k = 0; k < c["Env"].size(); ++k) {
        std::string kv = std::as_const(c)["Env"][k].AsString().str();
        env.emplace_back(kv.substr(0, kv.find('=')), kv.substr(kv.find('=') + 1));
    }
    int started = 0;
    auto start = [&](const std::vector<std::string>& args) {
        jolt::sandbox::Spec spec;
        const std::string dir = Join(base, "container-" + std::to_string(++started));
        spec.scratch = Join(dir, "scratch");
        spec.cwd = c["WorkingDir"].AsString().str();
        for (std::size_t k = 0; k < c["Entrypoint"].size(); ++k) spec.argv.push_back(std::as_const(c)["Entrypoint"][k].AsString().str());
        spec.argv.insert(spec.argv.end(), args.begin(), args.end());
        spec.env = env;
        auto& s = spec.step.emplace();
        s.layers = layers;
        s.dir = Join(dir, "root");
        MkdirAll(s.dir);
        MkdirAll(spec.scratch);
        s.layer = Join(dir, "changes.tar");
        s.user = c["User"].AsString().str();
        s.subuid = support.subuid;
        s.subgid = support.subgid;
        s.newuidmap = support.newuidmap;
        s.newgidmap = support.newgidmap;
        return jolt::sandbox::Run(spec);
    };
    auto help = start({"--help"});
    ASSERT_FALSE(help.error) << *help.error;
    EXPECT_EQ(help.exit_code, 0) << help.output;
    for (const char* command : {"scheduler", "cache", "worker", "token"}) EXPECT_NE(help.output.find(std::string("  ") + command + " "), std::string::npos) << command << "\n" << help.output;
    // Its process runs as the image's user, 65532.
    auto ids = start({"__jolt-test", "ids"});
    ASSERT_FALSE(ids.error) << *ids.error;
    EXPECT_EQ(ids.exit_code, 0) << ids.output;
    EXPECT_EQ(ids.output, "65532\n65532\n");
#endif
}

TEST_F(JoltImageTest, DIST009_S04_AReleasePushesTheImageUnderItsVersionOnly) {
    const std::string revision = "0123456789abcdef0123456789abcdef01234567";
    // The registry double stands for ghcr.io, under srand/ as there.
    auto r = run(ws, cache, {std::format("jolt.image.release:version=1.2.0,revision={},registry='{}/srand'", revision, host())});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The index that jolt.build built for that commit and version.
    r = run(ws, cache, {std::format("jolt.image:version=1.2.0,revision={}", revision)});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string built = ReadFile(published(ws, "1.2.0").second);
    ASSERT_TRUE(built.ends_with("\n")) << built;
    built.pop_back();
    std::lock_guard lock(mu);
    ASSERT_TRUE(manifests.contains("srand/jolt@1.2.0")) << printed;
    EXPECT_EQ(digestOf(manifests["srand/jolt@1.2.0"].second), built);
    EXPECT_EQ(manifests["srand/jolt@1.2.0"].first, "application/vnd.oci.image.index.v1+json");
    // No other tag was written: each manifest pushed by digest, the index
    // under 1.2.0 alone.
    std::set<std::string> refs;
    for (const auto& x : received) {
        if (x.method != "PUT" || x.path.find("/manifests/") == std::string::npos) continue;
        EXPECT_TRUE(x.path.starts_with("/v2/srand/jolt/manifests/")) << x.path;
        std::string ref = x.path.substr(x.path.find("/manifests/") + 11);
        if (!ref.starts_with("sha256:")) refs.insert(ref);
    }
    EXPECT_EQ(refs, (std::set<std::string>{"1.2.0"}));
}
