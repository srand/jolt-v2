// End-to-end tests of the Kubernetes rules through the build session on
// real workspaces: rule.k8s.manifests (K8S-001), rule.helm.template
// (K8S-002), rule.kustomize.build (K8S-003), rule.k8s.images (K8S-004),
// rule.helm.pull and jolt generate helm.lock (K8S-005) and rule.k8s.validate
// (K8S-006).
//
// The OCI registry and the chart repository are served by the test program
// over HTTPS with a test certificate, never the internet. rule.helm.template
// and rule.kustomize.build run the machine's helm and kustomize, which
// nix-shell provides; without them, those tests skip with a message naming
// them.
#include "engine/session.hpp"
#include "k8s/openapi.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <format>
#include <map>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

std::string digestOf(std::string_view data) {
    auto sum = gopp::sha256::Sum256(data);
    std::string out = "sha256:";
    for (auto b : sum) out += std::format("{:02x}", static_cast<unsigned>(b));
    return out;
}

std::string errors(const SessionResult& r) {
    std::string s;
    for (const auto& e : r.errors) s += e + "\n";
    return s;
}

bool has(const std::string& text, const std::string& s) { return text.find(s) != std::string::npos; }

std::string sub(std::string text, const std::string& from, const std::string& to) {
    auto at = text.find(from);
    EXPECT_NE(at, std::string::npos) << from;
    if (at != std::string::npos) text.replace(at, from.size(), to);
    return text;
}

// An argument as text: its text, ${placeholder} and path segments.
std::string plain(const jolt::dsl::Value& v) {
    if (v.segments.empty()) return v.text;
    std::string s;
    for (const auto& seg : v.segments) {
        if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
        else s += seg.text;
    }
    return s;
}

// The jobs of a kind that a task instance declares.
std::vector<const jolt::dsl::DeclaredJob*> jobsOf(const SessionResult& r, const std::string& instance, const std::string& kind) {
    std::vector<const jolt::dsl::DeclaredJob*> out;
    for (const auto& i : r.instances) {
        if (i.name != instance) continue;
        for (const auto& j : i.jobs) {
            if (j.kind == kind) out.push_back(&j);
        }
    }
    return out;
}

std::string commandOf(const jolt::dsl::DeclaredJob& j) {
    std::string s;
    for (const auto& a : j.run) s += (s.empty() ? "" : " ") + plain(a);
    return s;
}

// A .tgz of files, each a path and its text.
std::string tgz(const std::vector<std::pair<std::string, std::string>>& files) {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = gopp::gzip::NewWriter(buf);
    auto tw = tar::NewWriter(zw);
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
    EXPECT_FALSE(zw->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

// A Helm chart's archive: <name>/Chart.yaml and one template, a ConfigMap
// named after the chart and its version.
std::string chartArchive(const std::string& name, const std::string& version) {
    return tgz({{name + "/Chart.yaml", std::format("apiVersion: v2\nname: {}\nversion: {}\n", name, version)},
                {name + "/templates/configmap.yaml",
                 std::format("apiVersion: v1\nkind: ConfigMap\nmetadata:\n  name: {}-{{{{ .Release.Name }}}}\ndata:\n  version: \"{}\"\n", name, version)}});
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

// An image artifact as rule.oci.build publishes it (DOCKER-001): its tags,
// and its digest in a file, here one of the workspace, so that a test
// changes it as a rebuild would.
const char* imageRules = R"(rule test.image {
  param digest_file: path
  param tags: list<string>

  export image {
    digest             = [digest_file]
    tags: list<string> = tags
  }
}
)";

const std::string deploymentText = R"(# The app.
apiVersion: apps/v1
kind: Deployment
metadata:
  name: app
spec:
  replicas: 2
  selector:
    matchLabels: {app: app}
  template:
    metadata:
      labels: {app: app}
    spec:
      initContainers:
        - name: init
          image: busybox:1.36
      containers:
        - name: app
          image: registry.example/app:1.0  # built by app.image
          ports:
            - containerPort: 8080
        - name: cache
          image: "redis:7.4"
)";

const std::string serviceText = "# Nothing here yet.\n---\napiVersion: v1\nkind: Service\nmetadata:\n  name: app\nspec:\n  ports:\n    - port: 80\n";

class K8sTest : public ::testing::Test {
protected:
    std::string base, ws, cache, dockerConfig;
    std::string printed;
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    // What the server serves: registry manifests by "<repo>@<ref>" with
    // their media types, blobs by digest, tags by repository, and files by
    // path. requests counts what it received.
    std::map<std::string, std::pair<std::string, std::string>> manifests;
    std::map<std::string, std::string> blobs;
    std::map<std::string, std::vector<std::string>> tags;
    std::map<std::string, std::string> files;
    std::vector<std::string> requests;
    bool savedDockerConfig = false;
    std::string savedDockerConfigValue;

    void SetUp() override {
        server = gopp::httptest::NewTLSServer(
            gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) { serve(w, r); }));
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "k8s-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        dockerConfig = Join(base, "docker");
        MkdirAll(dockerConfig);
        write("jolt.workspace", workspaceText);
        write("build/rules/test.rules", imageRules);
        if (auto [d, ok] = gopp::os::LookupEnv("DOCKER_CONFIG"); ok) {
            savedDockerConfig = true;
            savedDockerConfigValue = d.view();
        }
        gopp::os::Setenv("DOCKER_CONFIG", dockerConfig);
    }
    void TearDown() override {
        if (server) server->Close();
        if (savedDockerConfig) gopp::os::Setenv("DOCKER_CONFIG", savedDockerConfigValue);
        else gopp::os::Unsetenv("DOCKER_CONFIG");
        if (!base.empty()) {
            MakeTreeWritable(base);
            RemoveAll(base);
        }
    }

    std::string host() const { return server->URL.str().substr(std::string("https://").size()); }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    std::string read(const std::string& rel) const { return ReadFile(Join(ws, rel)); }
    // A task's file in .jolt/out, in the directory of the artifact that
    // holds it (manifests, validate): the first one of that name below the
    // task's directory, or the path that isn't there.
    std::string outPath(const std::string& task, const std::string& name) const {
        const std::string dir = Join(ws, ".jolt/out/linux-amd64-gcc", task);
        for (const auto& p : WalkTree(dir)) {
            if (p == name || p.ends_with("/" + name)) return Join(dir, p);
        }
        return Join(dir, name);
    }
    std::string out(const std::string& task, const std::string& name) const { return ReadFile(outPath(task, name)); }
    bool outExists(const std::string& task, const std::string& name) const { return Exists(outPath(task, name)); }

    void serve(gopp::http::ResponseWriter& w, gopp::http::Request& r) {
        const std::string path = r.URL.Path.str();
        const std::string method = r.Method.str();
        gopp::io::ReadAll(*r.Body);
        std::lock_guard lock(mu);
        requests.push_back(method + " " + path);
        auto status = [&](int code, const std::string& text = "") {
            w.WriteHeader(code);
            if (!text.empty() && method != "HEAD") gopp::io::WriteString(w, text);
        };
        if (path.starts_with("/v2/")) {
            const std::string rest = path.substr(4);
            if (rest.empty()) return status(200, "{}");
            if (rest.ends_with("/tags/list")) {
                const std::string repo = rest.substr(0, rest.size() - 10);
                auto it = tags.find(repo);
                if (it == tags.end()) return status(404, R"({"errors":[{"code":"NAME_UNKNOWN","message":"repository name not known"}]})");
                std::string list;
                for (const auto& t : it->second) list += (list.empty() ? "" : ",") + std::format("\"{}\"", t);
                w.Header().Set("Content-Type", "application/json");
                return status(200, std::format(R"({{"name":"{}","tags":[{}]}})", repo, list));
            }
            if (auto k = rest.find("/manifests/"); k != std::string::npos) {
                auto it = manifests.find(rest.substr(0, k) + "@" + rest.substr(k + 11));
                if (it == manifests.end()) return status(404, R"({"errors":[{"code":"MANIFEST_UNKNOWN","message":"manifest unknown"}]})");
                w.Header().Set("Content-Type", gopp::string(it->second.first));
                w.Header().Set("Docker-Content-Digest", gopp::string(digestOf(it->second.second)));
                return status(200, it->second.second);
            }
            if (auto k = rest.find("/blobs/"); k != std::string::npos) {
                auto it = blobs.find(rest.substr(k + 7));
                if (it == blobs.end()) return status(404, R"({"errors":[{"code":"BLOB_UNKNOWN","message":"blob unknown"}]})");
                return status(200, it->second);
            }
            return status(404);
        }
        auto it = files.find(path);
        if (it == files.end()) return status(404, "not found");
        return status(200, it->second);
    }
    std::size_t received(const std::string& part) {
        std::lock_guard lock(mu);
        return static_cast<std::size_t>(std::count_if(requests.begin(), requests.end(), [&](const std::string& s) { return has(s, part); }));
    }

    // A manifest published under its digest and, if given, a tag.
    std::string publish(const std::string& repo, const std::string& bytes, const std::string& type, const std::string& tag = "") {
        std::lock_guard lock(mu);
        manifests[repo + "@" + digestOf(bytes)] = {type, bytes};
        if (!tag.empty()) {
            manifests[repo + "@" + tag] = {type, bytes};
            tags[repo].push_back(tag);
        }
        return digestOf(bytes);
    }
    // A Helm chart in the registry, as helm push writes it: its manifest's
    // digest.
    std::string pushChart(const std::string& repo, const std::string& name, const std::string& version) {
        const std::string config = std::format(R"({{"apiVersion":"v2","name":"{}","version":"{}"}})", name, version);
        const std::string content = chartArchive(name, version);
        {
            std::lock_guard lock(mu);
            blobs[digestOf(config)] = config;
            blobs[digestOf(content)] = content;
        }
        const std::string manifest = std::format(
            R"({{"schemaVersion":2,"config":{{"mediaType":"application/vnd.cncf.helm.config.v1+json","digest":"{}","size":{}}},"layers":[{{"mediaType":"application/vnd.cncf.helm.chart.content.v1.tar+gzip","digest":"{}","size":{}}}]}})",
            digestOf(config), config.size(), digestOf(content), content.size());
        return publish(repo, manifest, "application/vnd.oci.image.manifest.v1+json", version);
    }
    // A container image in the registry: its manifest's digest.
    std::string pushImage(const std::string& repo, const std::string& text) {
        const std::string layer = tgz({{"hello.txt", text}});
        const std::string config =
            std::format(R"({{"architecture":"amd64","os":"linux","config":{{"Labels":{{"layer":"{}"}}}},"rootfs":{{"type":"layers","diff_ids":[]}}}})", digestOf(layer));
        {
            std::lock_guard lock(mu);
            blobs[digestOf(config)] = config;
            blobs[digestOf(layer)] = layer;
        }
        const std::string manifest = std::format(
            R"({{"schemaVersion":2,"mediaType":"application/vnd.oci.image.manifest.v1+json","config":{{"mediaType":"application/vnd.oci.image.config.v1+json","digest":"{}","size":{}}},"layers":[{{"mediaType":"application/vnd.oci.image.layer.v1.tar+gzip","digest":"{}","size":{}}}]}})",
            digestOf(config), config.size(), digestOf(layer), layer.size());
        return publish(repo, manifest, "application/vnd.oci.image.manifest.v1+json");
    }

    SessionResult run(std::vector<std::string> reqs) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(reqs);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = server->Client().Transport;
        o.http.waits = {};
        return RunSession(o);
    }
    struct Generated {
        int code = 0;
        std::string out, err;
    };
    Generated helmLock(const std::vector<std::string>& dirs) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        o.http.transport = server->Client().Transport;
        o.http.waits = {};
        Generated g;
        auto r = HelmLock(o, dirs, [&](const std::string& line) { g.out += line + "\n"; });
        g.code = r.exit_code;
        for (const auto& e : r.errors) g.err += e + "\n";
        return g;
    }
    std::size_t count(const std::string& what) const {
        std::size_t n = 0;
        for (std::size_t at = printed.find(what); at != std::string::npos; at = printed.find(what, at + 1)) ++n;
        return n;
    }
};

// A test that runs helm or kustomize in a job's sandbox: skipped without
// the sandbox or the program.
#define NEEDS(program)                                                                                                         \
    do {                                                                                                                       \
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;                                                     \
        if (!OnPath(program)) GTEST_SKIP() << "no " program " on PATH: run the tests in nix-shell (shell.nix)";                \
    } while (0)

}  // namespace

// ---- rule.k8s.manifests (K8S-001)

namespace {

class ManifestsTest : public K8sTest {
protected:
    void SetUp() override {
        K8sTest::SetUp();
        write("deploy/jolt.build", "task app.manifests {\n  use rule.k8s.manifests {\n    files = [\"deployment.yaml\", \"service.yaml\"]\n  }\n}\n");
        write("deploy/deployment.yaml", deploymentText);
        write("deploy/service.yaml", serviceText);
    }
};

}  // namespace

TEST_F(ManifestsTest, K8S001_S01_TheFilesDocumentsArePublishedInOrderAsOneYamlStream) {
    auto r = run({"app.manifests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded app.manifests@linux-amd64-gcc k8s.manifests"), 1u) << printed;
    const std::string stream = out("app.manifests", "app.manifests.yaml");
    EXPECT_EQ(stream, "---\n" + deploymentText + "---\napiVersion: v1\nkind: Service\nmetadata:\n  name: app\nspec:\n  ports:\n    - port: 80\n");
    EXPECT_FALSE(has(stream, "Nothing here yet")) << stream;
}

TEST_F(ManifestsTest, K8S001_S02_OnlyEditingAListedFilePublishesTheArtifactAgain) {
    ASSERT_EQ(run({"app.manifests"}).exit_code, 0) << printed;
    write("deploy/deployment.yaml", sub(deploymentText, "replicas: 2", "replicas: 3"));
    auto r = run({"app.manifests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded app.manifests@linux-amd64-gcc k8s.manifests"), 1u) << printed;
    EXPECT_TRUE(has(out("app.manifests", "app.manifests.yaml"), "  replicas: 3\n"));
    // An unrelated file of the workspace changes nothing.
    write("deploy/README", "notes\n");
    r = run({"app.manifests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded app.manifests@linux-amd64-gcc k8s.manifests"), 0u) << printed;
}

TEST_F(ManifestsTest, K8S001_S03_ADocumentWithoutAKindFailsTheJob) {
    write("deploy/service.yaml", sub(serviceText, "kind: Service\n", ""));
    auto r = run({"app.manifests"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "deploy/service.yaml")) << e;
    EXPECT_TRUE(has(e, "document 2")) << e;
    EXPECT_TRUE(has(e, "\"apiVersion: v1\"")) << e;
    EXPECT_TRUE(has(e, "kind")) << e;
    EXPECT_FALSE(outExists("app.manifests", "app.manifests.yaml"));
}

TEST_F(ManifestsTest, K8S001_S04_InvalidYamlNamesTheFileLineAndColumn) {
    // Line 7 of deployment.yaml, "  replicas: 2", indented with a tab.
    write("deploy/deployment.yaml", sub(deploymentText, "  replicas: 2\n", "\treplicas: 2\n"));
    auto r = run({"app.manifests"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "deploy/deployment.yaml")) << e;
    EXPECT_TRUE(has(e, "line 7")) << e;
    EXPECT_TRUE(has(e, "column ")) << e;
}

TEST_F(ManifestsTest, K8S001_S05_ARuleThatReadsManifestsWithNoneProvidedIsAnEvaluationError) {
    MkdirAll(Join(ws, "deploy/schemas"));
    write("deploy/schemas/api__v1_openapi.json", jolt::testing::k8s::CoreV1OpenApi);
    write("deploy/jolt.build", read("deploy/jolt.build") + "\ntask app.check {\n  use rule.k8s.validate { schemas = \"schemas\" }\n}\n");
    auto r = run({"app.check"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "app.check")) << e;
    EXPECT_TRUE(has(e, "no use line and no dependency provides manifests")) << e;
}

TEST_F(ManifestsTest, K8S001_TwoUseLinesThatPublishManifestsAreAnError) {
    write("deploy/jolt.build", "task app.manifests {\n  use rule.k8s.manifests { files = [\"deployment.yaml\"] }\n  use rule.k8s.manifests { files = [\"service.yaml\"] }\n}\n");
    auto r = run({"app.manifests"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "publishes manifests from two use lines")) << e;
    EXPECT_TRUE(has(e, "deploy/jolt.build:2")) << e;
    EXPECT_TRUE(has(e, "deploy/jolt.build:3")) << e;
}

// ---- rule.k8s.images (K8S-004)

namespace {

class ImagesTest : public K8sTest {
protected:
    std::string appDigest = "sha256:" + std::string(64, 'a');
    std::string redisDigest;
    void SetUp() override {
        K8sTest::SetUp();
        redisDigest = pushImage("library/redis", "redis\n");
        write("app/app.digest", appDigest + "\n");
        write("app/jolt.build", "task app.image {\n  use rule.test.image {\n    digest_file = \"app.digest\"\n    tags        = [\"registry.example/app:1.0\"]\n  }\n}\n");
        write("redis/jolt.build", std::format("task redis {{\n  use rule.oci.pull {{\n    image  = \"{}/library/redis\"\n    digest = \"{}\"\n    name   = \"redis:7.4\"\n  }}\n}}\n",
                                              host(), redisDigest));
        write("deploy/deployment.yaml", deploymentText);
        release("");
    }
    void release(const std::string& more, const std::string& requires_ = "[app.image, redis]") {
        write("deploy/jolt.build", "task app.release {\n  requires = " + requires_ + "\n  use rule.k8s.manifests { files = [\"deployment.yaml\"] }\n" +
                                       (more.empty() ? std::string("  use rule.k8s.images\n") : more) + "}\n");
    }
    std::string stream() const { return out("app.release", "app.release.yaml"); }
};

}  // namespace

TEST_F(ImagesTest, K8S004_S01_BuiltAndPulledImagesAreReplacedByTheirDigests) {
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string s = stream();
    EXPECT_TRUE(has(s, "          image: registry.example/app:1.0@" + appDigest + "  # built by app.image\n")) << s;
    EXPECT_TRUE(has(s, "          image: \"" + host() + "/library/redis:7.4@" + redisDigest + "\"\n")) << s;
    // Every other line is as it was.
    std::string expected = sub(deploymentText, "registry.example/app:1.0  #", "registry.example/app:1.0@" + appDigest + "  #");
    expected = sub(expected, "\"redis:7.4\"", "\"" + host() + "/library/redis:7.4@" + redisDigest + "\"");
    EXPECT_EQ(s, "---\n" + expected);
}

TEST_F(ImagesTest, K8S004_S02_AnUnmatchedImageIsAWarningOrAnErrorWithStrict) {
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::size_t line = printed.find("succeeded app.release@linux-amd64-gcc k8s.images");
    ASSERT_NE(line, std::string::npos) << printed;
    const std::string after = printed.substr(line);
    EXPECT_TRUE(has(after, "warning: the image \"busybox:1.36\" of Deployment app at spec.template.spec.initContainers[0].image")) << printed;
    release("  use rule.k8s.images\n  k8s.strict = true\n");
    r = run({"app.release"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "busybox:1.36")) << e;
    EXPECT_TRUE(has(e, "Deployment app")) << e;
    EXPECT_TRUE(has(e, "spec.template.spec.initContainers[0].image")) << e;
}

TEST_F(ImagesTest, K8S004_S03_ARepositoryOverrideWritesTheRepositoryTheImageWasPushedTo) {
    release("  use rule.k8s.images {\n    repositories = { \"registry.example/app:1.0\" = \"prod.example/team/app\" }\n  }\n");
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(has(stream(), "image: prod.example/team/app:1.0@" + appDigest + "  #")) << stream();
}

TEST_F(ImagesTest, K8S004_S04_ANewDigestChangesTheManifestsTheSameDigestDoesnt) {
    ASSERT_EQ(run({"app.release"}).exit_code, 0) << printed;
    const std::string other = "sha256:" + std::string(64, 'd');
    write("app/app.digest", other + "\n");
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded app.release@linux-amd64-gcc k8s.images"), 1u) << printed;
    EXPECT_TRUE(has(stream(), "registry.example/app:1.0@" + other)) << stream();
    // The same digest written again, as a rebuild that gives it: found in
    // the cache.
    write("app/app.digest", other + "\n");
    r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded app.release@linux-amd64-gcc k8s.images"), 0u) << printed;
}

TEST_F(ImagesTest, K8S004_S05_AnImageAlreadyPinnedByDigestIsLeftAsItIs) {
    const std::string pinned = "redis@sha256:" + std::string(64, 'c');
    write("deploy/deployment.yaml", sub(deploymentText, "\"redis:7.4\"", pinned));
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(has(stream(), "          image: " + pinned + "\n")) << stream();
}

TEST_F(ImagesTest, K8S004_S06_NoDependencyWithAnImageIsAnEvaluationError) {
    release("", "[]");
    auto r = run({"app.release"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "app.release")) << e;
    EXPECT_TRUE(has(e, "no direct dependency has an image artifact")) << e;
    EXPECT_TRUE(has(e, "deploy/jolt.build:4")) << e;
}

// ---- rule.k8s.validate (K8S-006)

namespace {

// K8S-006's Background: kube.schemas publishes the OpenAPI documents in its
// tree artifact's dir (rule.tree, FILES-001), as a download would; the
// name k8s.schemas would be the task-scope address of rule.k8s.validate's
// param schemas (DSL-009 rule 13).
class ValidateTest : public K8sTest {
protected:
    void SetUp() override {
        K8sTest::SetUp();
        write("openapi/apis__apps__v1_openapi.json", jolt::testing::k8s::AppsV1OpenApi);
        write("openapi/api__v1_openapi.json", jolt::testing::k8s::CoreV1OpenApi);
        write("openapi/jolt.build",
              "task kube.schemas {\n  use rule.tree {\n    files = {\n      \"apis__apps__v1_openapi.json\" = \"apis__apps__v1_openapi.json\",\n"
              "      \"api__v1_openapi.json\" = \"api__v1_openapi.json\",\n    }\n  }\n}\n");
        write("deploy/crds/servicemonitor.yaml", jolt::testing::k8s::ServiceMonitorCrd);
        write("deploy/deployment.yaml", deploymentText);
        checked("");
    }
    // deploy/jolt.build with block's lines after schemas in the use block of
    // rule.k8s.validate, aligned as jolt fmt aligns them (DSL-017), and
    // scope's lines in task scope after requires.
    void checked(const std::string& block, const std::string& scope = "") {
        std::size_t width = std::string("schemas").size();
        for (std::size_t at = 0; at < block.size();) {
            const std::size_t end = block.find('\n', at);
            const std::string line = block.substr(at, end - at);
            if (auto eq = line.find(" ="); eq != std::string::npos) {
                const std::size_t key = line.find_first_not_of(' ');
                width = std::max(width, line.find_last_not_of(' ', eq) + 1 - key);
            }
            at = end == std::string::npos ? block.size() : end + 1;
        }
        const std::string schemas = "    schemas" + std::string(width - 7, ' ') + " = kube.schemas.tree.dir\n";
        write("deploy/jolt.build", "task app.checked {\n  requires = [kube.schemas]\n" + scope +
                                       "  use rule.k8s.manifests { files = [\"deployment.yaml\"] }\n"
                                       "  use rule.k8s.validate {\n" +
                                       schemas + block + "  }\n}\n");
    }
};

const std::string serviceMonitor = "---\napiVersion: monitoring.coreos.com/v1\nkind: ServiceMonitor\nmetadata:\n  name: app\nspec:\n  endpoints: \"/metrics\"\n";

}  // namespace

TEST_F(ValidateTest, K8S006_S01_ValidManifestsPassAndTheResultIsCached) {
    auto r = run({"app.checked"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded app.checked@linux-amd64-gcc k8s.validate"), 1u) << printed;
    EXPECT_TRUE(outExists("app.checked", "app.checked.validated"));
    r = run({"app.checked"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded app.checked@linux-amd64-gcc k8s.validate"), 0u) << printed;
}

TEST_F(ValidateTest, K8S006_S02_AWrongTypeNamesTheDocumentAndTheFieldsPath) {
    write("deploy/deployment.yaml", sub(deploymentText, "containerPort: 8080", "containerPort: http"));
    auto r = run({"app.checked"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "deploy/deployment.yaml: document 1 (Deployment app): spec.template.spec.containers[0].ports[0].containerPort")) << e;
    EXPECT_TRUE(has(e, "integer")) << e;
}

TEST_F(ValidateTest, K8S006_S03_AnUnknownFieldIsAnErrorWithStrictTheDefault) {
    write("deploy/deployment.yaml", sub(deploymentText, "replicas: 2", "replica: 3"));
    auto r = run({"app.checked"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_TRUE(has(errors(r), "spec.replica: a field the schema doesn't define")) << errors(r);
    checked("    strict  = false\n");
    r = run({"app.checked"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
}

TEST_F(ValidateTest, K8S006_S04_EveryErrorIsReportedNotOnlyTheFirst) {
    std::string text = sub(deploymentText, "containerPort: 8080", "containerPort: http");
    text = sub(text, "  selector:\n    matchLabels: {app: app}\n", "");
    write("deploy/deployment.yaml", text);
    auto r = run({"app.checked"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "containerPort")) << e;
    EXPECT_TRUE(has(e, "spec.selector")) << e;
}

TEST_F(ValidateTest, K8S006_S05_ACustomResourceIsValidatedAgainstItsCrd) {
    write("deploy/deployment.yaml", deploymentText + serviceMonitor);
    checked("    crds    = [\"crds/servicemonitor.yaml\"]\n");
    auto r = run({"app.checked"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "ServiceMonitor app): spec.endpoints")) << e;
    EXPECT_TRUE(has(e, "array")) << e;
}

TEST_F(ValidateTest, K8S006_S06_AKindWithNoSchemaIsAnErrorUnlessAllowed) {
    write("deploy/deployment.yaml", deploymentText + serviceMonitor);
    auto r = run({"app.checked"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "no schema or CRD defines monitoring.coreos.com/v1 ServiceMonitor")) << e;
    checked("", "\n  k8s.allow_unknown = [\"monitoring.coreos.com/v1/*\"]\n\n");
    r = run({"app.checked"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
}

TEST_F(ValidateTest, K8S006_S07_TwoObjectsWithTheSameIdentityAreAnError) {
    const std::string svc = "---\napiVersion: v1\nkind: Service\nmetadata:\n  name: app\n  namespace: prod\nspec:\n  ports:\n    - port: 80\n";
    write("deploy/deployment.yaml", deploymentText + svc + svc);
    auto r = run({"app.checked"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "documents 2 and 3 are both Service prod/app")) << e;
}

TEST_F(ValidateTest, K8S006_EvaluationErrorsNameTheParam) {
    checked("    allow_unknown = [\"Deployment\"]\n");
    auto r = run({"app.checked"});
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_TRUE(has(errors(r), "allow_unknown")) << errors(r);
    checked("    crds    = [\"crds/missing.yaml\"]\n");
    r = run({"app.checked"});
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_TRUE(has(errors(r), "crds/missing.yaml")) << errors(r);
}

// ---- rule.helm.template (K8S-002)

namespace {

const char* chartYaml = "apiVersion: v2\nname: app\nversion: 0.1.0\n";
const char* deploymentTemplate = R"(apiVersion: apps/v1
kind: Deployment
metadata:
  name: {{ .Release.Name }}
  namespace: {{ .Release.Namespace }}
spec:
  replicas: {{ .Values.replicas }}
  selector:
    matchLabels: {app: app}
  template:
    metadata:
      labels: {app: app}
    spec:
      containers:
        - name: app
          image: registry.example/app:1.0
)";

class HelmTest : public K8sTest {
protected:
    void SetUp() override {
        K8sTest::SetUp();
        write("deploy/chart/Chart.yaml", chartYaml);
        write("deploy/chart/templates/deployment.yaml", deploymentTemplate);
        write("deploy/chart/values.yaml", "replicas: 1\n");
        write("deploy/prod-values.yaml", "replicas: 3\n");
        rendered("");
    }
    // deploy/jolt.build; more's lines are aligned to kube_version, as jolt
    // fmt aligns a block (DSL-017), and without kube_version, to namespace.
    void rendered(const std::string& more, bool kubeVersion = true) {
        if (!kubeVersion) {
            write("deploy/jolt.build", "task app.rendered {\n  use rule.helm.template {\n    chart     = \"chart\"\n    release   = \"app\"\n"
                                       "    namespace = \"prod\"\n    values    = [\"prod-values.yaml\"]\n  }\n}\n");
            return;
        }
        write("deploy/jolt.build", std::string("task app.rendered {\n  use rule.helm.template {\n    chart        = \"chart\"\n    release      = \"app\"\n"
                                               "    namespace    = \"prod\"\n    values       = [\"prod-values.yaml\"]\n") +
                                       "    kube_version = \"1.31\"\n" + more + "  }\n}\n");
    }
};

}  // namespace

TEST_F(HelmTest, K8S002_S01_TheChartIsRenderedWithTheValuesFilesAppliedInOrder) {
    NEEDS("helm");
    auto r = run({"app.rendered"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto jobs = jobsOf(r, "app.rendered@linux-amd64-gcc", "helm.template");
    ASSERT_EQ(jobs.size(), 1u);
    EXPECT_EQ(commandOf(*jobs[0]), "${host.helm} template app deploy/chart --namespace prod --kube-version 1.31 --include-crds -f deploy/prod-values.yaml");
    const std::string s = out("app.rendered", "app.rendered.yaml");
    EXPECT_TRUE(s.starts_with("---\n")) << s;
    EXPECT_TRUE(has(s, "kind: Deployment")) << s;
    EXPECT_TRUE(has(s, "  replicas: 3\n")) << s;
    EXPECT_TRUE(has(s, "  namespace: prod\n")) << s;
}

TEST_F(HelmTest, K8S002_S02_AValueFromSetOverridesTheValuesFiles) {
    NEEDS("helm");
    rendered("    set          = { \"replicas\" = \"5\" }\n");
    auto r = run({"app.rendered"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto jobs = jobsOf(r, "app.rendered@linux-amd64-gcc", "helm.template");
    ASSERT_EQ(jobs.size(), 1u);
    EXPECT_TRUE(has(commandOf(*jobs[0]), "-f deploy/prod-values.yaml --set-string replicas=5")) << commandOf(*jobs[0]);
    EXPECT_TRUE(has(out("app.rendered", "app.rendered.yaml"), "  replicas: 5\n")) << out("app.rendered", "app.rendered.yaml");
}

TEST_F(HelmTest, K8S002_S03_TheJobRunsWithoutTheMachinesHelmConfiguration) {
    NEEDS("helm");
    // The machine's helm configuration names a repository; the job sees
    // none of it. The template prints what it sees of its environment.
    write("deploy/chart/templates/env.yaml", "apiVersion: v1\nkind: ConfigMap\nmetadata:\n  name: env\ndata:\n"
                                             "  repos: {{ .Files.Get \"repositories.yaml\" | quote }}\n");
    auto r = run({"app.rendered"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto jobs = jobsOf(r, "app.rendered@linux-amd64-gcc", "helm.template");
    ASSERT_EQ(jobs.size(), 1u);
    EXPECT_TRUE(jobs[0]->caps.empty());  // no network (SANDBOX-001)
    EXPECT_TRUE(has(out("app.rendered", "app.rendered.yaml"), "repos: \"\"")) << out("app.rendered", "app.rendered.yaml");
}

TEST_F(HelmTest, K8S002_S04_EditingATemplateRendersAgain) {
    NEEDS("helm");
    ASSERT_EQ(run({"app.rendered"}).exit_code, 0) << printed;
    write("deploy/chart/templates/deployment.yaml", sub(deploymentTemplate, "name: app\n", "name: web\n"));
    auto r = run({"app.rendered"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded app.rendered@linux-amd64-gcc helm.template"), 1u) << printed;
    r = run({"app.rendered"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded app.rendered@linux-amd64-gcc helm.template"), 0u) << printed;
}

TEST_F(HelmTest, K8S002_S05_ATemplateErrorFailsTheJobWithHelmsMessage) {
    NEEDS("helm");
    write("deploy/chart/templates/deployment.yaml",
          sub(deploymentTemplate, "image: registry.example/app:1.0", "image: {{ required \"image is required\" .Values.image }}"));
    auto r = run({"app.rendered"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::size_t line = printed.find("failed app.rendered@linux-amd64-gcc helm.template");
    ASSERT_NE(line, std::string::npos) << printed;
    const std::string after = printed.substr(line);
    EXPECT_TRUE(has(after, "templates/deployment.yaml")) << printed;
    EXPECT_TRUE(has(after, "image is required")) << printed;
    EXPECT_FALSE(outExists("app.rendered", "app.rendered.yaml"));
}

TEST_F(HelmTest, K8S002_S06_AMissingKubeVersionIsAnEvaluationError) {
    rendered("", false);
    auto r = run({"app.rendered"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "app.rendered")) << e;
    EXPECT_TRUE(has(e, "kube_version")) << e;
    EXPECT_TRUE(has(e, "deploy/jolt.build:2")) << e;
}

TEST_F(HelmTest, K8S002_S07_AFlagThatAParamReplacesIsRefusedInArgs) {
    rendered("    args         = [\"--dependency-update\"]\n");
    auto r = run({"app.rendered"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "--dependency-update")) << e;
    EXPECT_TRUE(has(e, "args")) << e;
    EXPECT_TRUE(has(e, "deploy/jolt.build:8")) << e;
}

TEST_F(HelmTest, K8S002_ValuesAndChartMustExist) {
    rendered("", true);
    write("deploy/jolt.build", sub(read("deploy/jolt.build"), "prod-values.yaml", "staging-values.yaml"));
    auto r = run({"app.rendered"});
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_TRUE(has(errors(r), "staging-values.yaml")) << errors(r);
    rendered("");
    write("deploy/jolt.build", sub(read("deploy/jolt.build"), "\"chart\"", "\"nochart\""));
    r = run({"app.rendered"});
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_TRUE(has(errors(r), "nochart")) << errors(r);
}

// ---- rule.kustomize.build (K8S-003)

namespace {

class KustomizeTest : public K8sTest {
protected:
    void SetUp() override {
        K8sTest::SetUp();
        write("deploy/base/kustomization.yaml", "resources:\n  - deployment.yaml\n");
        write("deploy/base/deployment.yaml", deploymentText);
        write("deploy/overlays/prod/kustomization.yaml", "resources:\n  - ../../base\nreplicas:\n  - name: app\n    count: 3\n");
        prod("    inputs = glob(\"../../base/**\") + glob(\"**\")\n");
    }
    void prod(const std::string& block) { write("deploy/overlays/prod/jolt.build", "task app.prod {\n  use rule.kustomize.build {\n" + block + "  }\n}\n"); }
};

}  // namespace

TEST_F(KustomizeTest, K8S003_S01_TheOverlayIsBuiltWithItsBase) {
    NEEDS("kustomize");
    auto r = run({"app.prod"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto jobs = jobsOf(r, "app.prod@linux-amd64-gcc", "kustomize.build");
    ASSERT_EQ(jobs.size(), 1u);
    EXPECT_EQ(commandOf(*jobs[0]), "${host.kustomize} build deploy/overlays/prod");
    const std::string s = out("app.prod", "app.prod.yaml");
    EXPECT_TRUE(s.starts_with("---\n")) << s;
    EXPECT_TRUE(has(s, "kind: Deployment")) << s;
    EXPECT_TRUE(has(s, "replicas: 3")) << s;
}

TEST_F(KustomizeTest, K8S003_S02_AFileLeftOutOfInputsIsntReadable) {
    NEEDS("kustomize");
    prod("    inputs = glob(\"**\")\n");
    auto r = run({"app.prod"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_TRUE(has(errors(r) + printed, "deploy/base")) << errors(r) << printed;
}

TEST_F(KustomizeTest, K8S003_S03_ARemoteResourceFailsTheJob) {
    NEEDS("kustomize");
    write("deploy/overlays/prod/kustomization.yaml",
          "resources:\n  - ../../base\n  - https://github.com/example/config//base?ref=v1\nreplicas:\n  - name: app\n    count: 3\n");
    auto r = run({"app.prod"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::size_t line = printed.find("failed app.prod@linux-amd64-gcc kustomize.build");
    ASSERT_NE(line, std::string::npos) << printed;
    EXPECT_TRUE(has(printed.substr(line), "https://github.com/example/config//base?ref=v1")) << printed;
}

TEST_F(KustomizeTest, K8S003_S04_EditingTheBaseBuildsTheOverlayAgain) {
    NEEDS("kustomize");
    ASSERT_EQ(run({"app.prod"}).exit_code, 0) << printed;
    write("deploy/base/deployment.yaml", sub(deploymentText, "containerPort: 8080", "containerPort: 9090"));
    auto r = run({"app.prod"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded app.prod@linux-amd64-gcc kustomize.build"), 1u) << printed;
    EXPECT_TRUE(has(out("app.prod", "app.prod.yaml"), "9090")) << out("app.prod", "app.prod.yaml");
}

TEST_F(KustomizeTest, K8S003_S05_ADirectoryWithoutAKustomizationIsAnEvaluationError) {
    MkdirAll(Join(ws, "deploy/base/templates"));
    write("deploy/base/templates/x.yaml", "a: 1\n");
    prod("    dir    = \"../../base/templates\"\n    inputs = glob(\"../../base/**\")\n");
    auto r = run({"app.prod"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "app.prod")) << e;
    EXPECT_TRUE(has(e, "dir")) << e;
    EXPECT_TRUE(has(e, "deploy/overlays/prod/jolt.build:3")) << e;
}

// ---- rule.helm.pull and jolt generate helm.lock (K8S-005)

namespace {

// K8S-005's Background: deploy/chart depends on postgresql ^15.2.0 of
// oci://<registry>/charts, which serves 15.2.0, 15.5.1 and 16.0.0.
class HelmLockTest : public K8sTest {
protected:
    std::map<std::string, std::string> digests;  // by version
    void SetUp() override {
        K8sTest::SetUp();
        for (const char* v : {"15.2.0", "15.5.1", "16.0.0"}) digests[v] = pushChart("charts/postgresql", "postgresql", v);
        chart("^15.2.0", "oci://" + host() + "/charts");
        write("deploy/chart/templates/deployment.yaml", deploymentTemplate);
        write("deploy/chart/values.yaml", "replicas: 1\n");
        write("deploy/jolt.build", "task app.rendered {\n  use rule.helm.template {\n    chart        = \"chart\"\n    kube_version = \"1.31\"\n  }\n}\n");
    }
    void chart(const std::string& version, const std::string& repository) {
        write("deploy/chart/Chart.yaml", std::format("apiVersion: v2\nname: app\nversion: 0.1.0\ndependencies:\n  - name: postgresql\n    version: \"{}\"\n"
                                                     "    repository: {}\n",
                                                     version, repository));
    }
};

}  // namespace

TEST_F(HelmLockTest, K8S005_S01_TheHighestVersionWithinTheConstraintIsLockedWithItsDigest) {
    auto g = helmLock({"deploy/chart"});
    ASSERT_EQ(g.code, 0) << g.err;
    const std::string lock = read("deploy/chart/jolt.helm.lock");
    EXPECT_TRUE(has(lock, "\"postgresql\": {\n      \"chart\": \"oci://" + host() + "/charts/postgresql\",\n      \"digest\": \"" + digests["15.5.1"] +
                              "\",\n      \"version\": \"15.5.1\"\n    }"))
        << lock;
    EXPECT_TRUE(has(g.out, "deploy/chart/jolt.helm.lock: + postgresql 15.5.1")) << g.out;
    EXPECT_TRUE(has(g.out, "wrote deploy/chart/jolt.helm.lock")) << g.out;
}

TEST_F(HelmLockTest, K8S005_S02_LockingTheSameInputsAgainGivesTheSameFile) {
    ASSERT_EQ(helmLock({"deploy/chart"}).code, 0);
    const std::string first = read("deploy/chart/jolt.helm.lock");
    auto g = helmLock({"deploy/chart"});
    ASSERT_EQ(g.code, 0) << g.err;
    EXPECT_EQ(read("deploy/chart/jolt.helm.lock"), first);
    EXPECT_TRUE(has(g.out, "deploy/chart/jolt.helm.lock is unchanged")) << g.out;
    // Without a name: the chart that app.rendered renders.
    g = helmLock({});
    ASSERT_EQ(g.code, 0) << g.err;
    EXPECT_TRUE(has(g.out, "deploy/chart/jolt.helm.lock is unchanged")) << g.out;
}

TEST_F(HelmLockTest, K8S005_S03_ABuildFetchesTheLockedChartAndStagesItForHelm) {
    NEEDS("helm");
    ASSERT_EQ(helmLock({"deploy/chart"}).code, 0);
    auto r = run({"app.rendered"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto pulls = jobsOf(r, "app.rendered@linux-amd64-gcc", "helm.pull");
    ASSERT_EQ(pulls.size(), 1u);
    EXPECT_EQ(pulls[0]->fields.at("version").Plain(), "15.5.1");
    EXPECT_EQ(pulls[0]->fields.at("digest").Plain(), digests["15.5.1"]);
    auto t = jobsOf(r, "app.rendered@linux-amd64-gcc", "helm.template");
    ASSERT_EQ(t.size(), 1u);
    ASSERT_TRUE(t[0]->fields.contains("staged"));
    EXPECT_EQ(t[0]->fields.at("staged").entries.front().first, "charts/postgresql-15.5.1.tgz");
    EXPECT_EQ(commandOf(*t[0]), "${host.helm} template app.rendered ${tmp}/chart --namespace default --kube-version 1.31 --include-crds");
    // The dependency's template is rendered.
    EXPECT_TRUE(has(out("app.rendered", "app.rendered.yaml"), "name: postgresql-app.rendered")) << out("app.rendered", "app.rendered.yaml");
}

TEST_F(HelmLockTest, K8S005_S04_AStaleLockIsAnEvaluationError) {
    ASSERT_EQ(helmLock({"deploy/chart"}).code, 0);
    chart("^16.0.0", "oci://" + host() + "/charts");
    auto r = run({"app.rendered"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "deploy/chart")) << e;
    EXPECT_TRUE(has(e, "deploy/chart/jolt.helm.lock")) << e;
    EXPECT_TRUE(has(e, "stale")) << e;
    EXPECT_TRUE(has(e, "jolt generate helm.lock deploy/chart")) << e;
    // So is a lock file that doesn't exist.
    Remove(Join(ws, "deploy/chart/jolt.helm.lock"));
    r = run({"app.rendered"});
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_TRUE(has(errors(r), "doesn't exist")) << errors(r);
}

TEST_F(HelmLockTest, K8S005_S05_AChartFromAnHttpsRepositoryIsLockedByTheSha256OfItsArchive) {
    const std::string archive = chartArchive("postgresql", "15.5.1");
    files["/repo/postgresql-15.5.1.tgz"] = archive;
    files["/repo/index.yaml"] = std::format("apiVersion: v1\nentries:\n  postgresql:\n    - version: 15.5.1\n      digest: {}\n"
                                            "      urls: [postgresql-15.5.1.tgz]\n    - version: 16.0.0\n      urls: [postgresql-16.0.0.tgz]\n",
                                            digestOf(archive).substr(7));
    chart("^15.2.0", "https://" + host() + "/repo");
    auto g = helmLock({"deploy/chart"});
    ASSERT_EQ(g.code, 0) << g.err;
    const std::string lock = read("deploy/chart/jolt.helm.lock");
    EXPECT_TRUE(has(lock, "\"chart\": \"https://" + host() + "/repo/postgresql\"")) << lock;
    EXPECT_TRUE(has(lock, "\"digest\": \"" + digestOf(archive) + "\"")) << lock;
    // A served archive whose hash differs from index.yaml's fails.
    files["/repo/postgresql-15.5.1.tgz"] = chartArchive("postgresql", "15.5.2");
    g = helmLock({"deploy/chart"});
    EXPECT_EQ(g.code, 1);
    EXPECT_TRUE(has(g.err, "index.yaml gives")) << g.err;
}

TEST_F(HelmLockTest, K8S005_S06_NoVersionWithinTheConstraintFailsAndLeavesTheLockAsItWas) {
    ASSERT_EQ(helmLock({"deploy/chart"}).code, 0);
    const std::string before = read("deploy/chart/jolt.helm.lock");
    chart("^17.0.0", "oci://" + host() + "/charts");
    auto g = helmLock({"deploy/chart"});
    EXPECT_EQ(g.code, 1);
    for (const char* s : {"deploy/chart", "postgresql", "^17.0.0", "15.2.0, 15.5.1, 16.0.0"}) EXPECT_TRUE(has(g.err, s)) << s << "\n" << g.err;
    EXPECT_EQ(read("deploy/chart/jolt.helm.lock"), before);
    // A name that isn't a chart directory.
    g = helmLock({"deploy"});
    EXPECT_EQ(g.code, 1);
    EXPECT_TRUE(has(g.err, "\"deploy\" isn't a chart directory")) << g.err;
}

TEST_F(HelmLockTest, K8S005_S07_AThirdPartyChartIsPulledByDigestAndRendered) {
    NEEDS("helm");
    write("deploy/jolt.build", std::format("task postgresql {{\n  use rule.helm.pull {{\n    chart   = \"oci://{}/charts/postgresql\"\n"
                                           "    version = \"15.5.1\"\n    digest  = \"{}\"\n  }}\n}}\n\ntask db.rendered {{\n  requires = [postgresql]\n"
                                           "  use rule.helm.template {{\n    chart        = postgresql.chart.dir\n    kube_version = \"1.31\"\n  }}\n}}\n",
                                           host(), digests["15.5.1"]));
    auto r = run({"db.rendered"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded postgresql@linux-amd64-gcc helm.pull"), 1u) << printed;
    EXPECT_TRUE(has(out("db.rendered", "db.rendered.yaml"), "name: postgresql-db.rendered")) << out("db.rendered", "db.rendered.yaml");
    EXPECT_TRUE(outExists("postgresql", "postgresql-15.5.1.tgz"));
    const std::size_t before = received("/v2/");
    r = run({"db.rendered"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(received("/v2/"), before);
}

TEST_F(HelmLockTest, K8S005_S08_AChartServedWithAnotherDigestFailsTheJob) {
    const std::string pinned = "sha256:" + std::string(64, '1');
    {
        std::lock_guard lock(mu);
        manifests["charts/postgresql@" + pinned] = manifests["charts/postgresql@15.5.1"];
    }
    write("deploy/jolt.build", std::format("task postgresql {{\n  use rule.helm.pull {{\n    chart   = \"oci://{}/charts/postgresql\"\n"
                                           "    version = \"15.5.1\"\n    digest  = \"{}\"\n  }}\n}}\n",
                                           host(), pinned));
    auto r = run({"postgresql"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "oci://" + host() + "/charts/postgresql")) << e;
    EXPECT_TRUE(has(e, pinned)) << e;
    EXPECT_TRUE(has(e, digests["15.5.1"])) << e;
    EXPECT_FALSE(outExists("postgresql", "postgresql-15.5.1.tgz"));
}

TEST_F(HelmLockTest, K8S005_PullParamsAreChecked) {
    write("deploy/jolt.build", "task postgresql {\n  use rule.helm.pull {\n    chart   = \"charts/postgresql\"\n    version = \"15.5.1\"\n"
                               "    digest  = \"sha256:1f2e\"\n  }\n}\n");
    auto r = run({"postgresql"});
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_TRUE(has(errors(r), "charts/postgresql")) << errors(r);
}
