// Tests of Jolt's Helm chart (DIST-010): the repository's chart
// deploy/helm/jolt (tests/dist/deploy.hpp), rendered with rule.helm.template
// (K8S-002) for Kubernetes 1.33 as the release "jolt" in the namespace
// "build", and validated with rule.k8s.validate (K8S-006) against the
// Kubernetes 1.33 API schemas and cert-manager's CustomResourceDefinitions,
// which shell.nix pins (JOLT_TEST_K8S_SCHEMAS, JOLT_TEST_CERT_MANAGER_CRDS):
// offline, without a cluster (ADR-0024). The chart's release,
// jolt.chart.release of deploy/jolt.build, pushes to a registry double served
// by the test program over HTTPS. S12 and S13 need a cluster: they are manual
// checks (docs/deploy.md).
#include "dist/deploy.hpp"
#include "engine/session.hpp"
#include "k8s/manifests.hpp"
#include "sandbox/helper.hpp"

#include <gopp/archive/tar.hpp>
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
namespace yaml = gopp::yaml;

namespace {

// The values of the Background: the servers' TLS Secret and the worker
// token's Secret.
const char* requiredValues = "tls:\n  secretName: jolt-tls\nworkers:\n  tokenSecret:\n    secretName: jolt-worker-token\n";

// A template the tests add to their copy of the chart: the chart's notes,
// which helm template doesn't print, as a ConfigMap.
const char* notesTemplate = R"(apiVersion: v1
kind: ConfigMap
metadata:
  name: test-notes
data:
  notes: {{ include "jolt/templates/NOTES.txt" . | quote }}
)";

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

// The chart's appVersion, as its Chart.yaml has it.
std::string appVersion() {
    std::string c = jolt::testing::deploy::chartYaml;
    auto k = c.find("\nappVersion: ");
    if (k == std::string::npos) return "";
    k += 13;
    return c.substr(k, c.find('\n', k) - k);
}

// ---- Reading rendered objects

const yaml::Node* at(const yaml::Node* n, std::string_view path) {
    while (n && !path.empty()) {
        if (n->Kind == yaml::AliasNode) n = n->Alias.get();
        if (path.front() == '.') path.remove_prefix(1);
        if (path.front() == '[') {
            auto end = path.find(']');
            std::size_t k = std::stoul(std::string(path.substr(1, end - 1)));
            path.remove_prefix(end + 1);
            if (n->Kind != yaml::SequenceNode || k >= n->Content.size()) return nullptr;
            n = n->Content[k].get();
            continue;
        }
        auto end = path.find_first_of(".[");
        std::string key(path.substr(0, end));
        path.remove_prefix(end == std::string_view::npos ? path.size() : end);
        n = jolt::k8s::Get(n, key);
    }
    return n;
}

std::string str(const yaml::Node* n) { return n && n->Kind == yaml::ScalarNode ? n->Value.str() : std::string("<none>"); }
std::string str(const yaml::Node* n, std::string_view path) { return str(at(n, path)); }
std::size_t size(const yaml::Node* n) { return n ? n->Content.size() : 0; }

// A sequence of scalars, as one string with a space between them.
std::string words(const yaml::Node* n) {
    std::string out;
    for (std::size_t k = 0; n && k < n->Content.size(); ++k) out += (out.empty() ? "" : " ") + str(n->Content[k].get());
    return out;
}

// A scalar's integer: decimal, or octal with a leading 0, as YAML 1.1 reads
// a file mode such as 0400.
long number(const yaml::Node* n) {
    std::string s = str(n);
    try {
        return std::stol(s, nullptr, s.size() > 1 && s[0] == '0' ? 8 : 10);
    } catch (...) {
        return -1;
    }
}

// Every scalar of a node, depth first.
void scalars(const yaml::Node* n, std::vector<std::string>& out) {
    if (!n) return;
    if (n->Kind == yaml::ScalarNode) out.push_back(n->Value.str());
    for (const auto& c : n->Content) scalars(c.get(), out);
}

struct Rendered {
    int exit_code = -1;
    std::string errors, printed, text;
    std::vector<jolt::k8s::Object> objects;
    bool produced = false;  // the manifests file exists

    const yaml::Node* find(const std::string& kind, const std::string& name) const {
        for (const auto& o : objects) {
            if (o.kind == kind && o.name == name) return o.root.get();
        }
        return nullptr;
    }
    std::size_t count(const std::string& kind) const {
        std::size_t n = 0;
        for (const auto& o : objects) n += o.kind == kind;
        return n;
    }
    std::string configFile(const std::string& name, const std::string& file) const { return str(jolt::k8s::Get(at(find("ConfigMap", name), "data"), file)); }
    std::string notes() const { return str(find("ConfigMap", "test-notes"), "data.notes"); }
};

// The containers and init containers of a pod spec.
std::vector<const yaml::Node*> containersOf(const yaml::Node* podSpec) {
    std::vector<const yaml::Node*> out;
    for (const char* list : {"initContainers", "containers"}) {
        const yaml::Node* l = at(podSpec, list);
        for (std::size_t k = 0; l && k < l->Content.size(); ++k) out.push_back(l->Content[k].get());
    }
    return out;
}

const yaml::Node* named(const yaml::Node* seq, const std::string& name) {
    for (std::size_t k = 0; seq && k < seq->Content.size(); ++k) {
        if (str(seq->Content[k].get(), "name") == name) return seq->Content[k].get();
    }
    return nullptr;
}

// A request the registry double received.
struct Received {
    std::string method, path;
};

const std::string user = "jolt-release";
const std::string password = "pa55-Chart-word";
const std::string token = "tok-chart-registry";

class JoltChartTest : public ::testing::Test {
protected:
    std::string base, ws, cache, dockerConfig, printed;
    std::string schemas, crds;  // as shell.nix pins them, if set
    int renders = 0;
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
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "chart-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        jolt::testing::deploy::LayOutDeploy(ws);
        WriteFile(Join(ws, "deploy/helm/jolt/templates/zz-test-notes.yaml"), notesTemplate);
        WriteFile(Join(ws, "render/required.yaml"), requiredValues);
        schemas = std::string(gopp::os::Getenv("JOLT_TEST_K8S_SCHEMAS").view());
        crds = std::string(gopp::os::Getenv("JOLT_TEST_CERT_MANAGER_CRDS").view());
        if (!schemas.empty()) {
            for (const auto& name : ReadDirNames(schemas)) {
                if (name.ends_with("_openapi.json")) WriteFile(Join(ws, "render/schemas", name), ReadFile(Join(schemas, name)));
            }
        }
        if (!crds.empty()) WriteFile(Join(ws, "render/crds/cert-manager.crds.yaml"), ReadFile(crds));
    }
    void TearDown() override {
        if (server) {
            server->Close();
            if (savedDockerConfig) gopp::os::Setenv("DOCKER_CONFIG", savedDockerConfigValue);
            else gopp::os::Unsetenv("DOCKER_CONFIG");
        }
        if (!base.empty()) RemoveAll(base);
    }

    SessionResult run(const std::string& dir, const std::string& cacheDir, std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = dir;
        o.requests = std::move(requests);
        o.cache_dir = cacheDir;
        o.print = [this](const std::string& s) { printed += s; };
        if (server) {
            o.http.transport = server->Client().Transport;
            o.http.waits = {};
        }
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }

    // The chart rendered as the release "jolt" in the namespace "build" for
    // Kubernetes 1.33, with the values of required (the Background's) and
    // more (YAML), and with validate, validated against the Kubernetes 1.33
    // schemas, and cert-manager's CRDs, with strict = true.
    Rendered render(const std::string& more = "", bool required = true, bool validate = false) {
        const std::string task = std::format("rendered{}", ++renders);
        std::vector<std::string> values;
        if (required) values.push_back("\"required.yaml\"");
        if (!more.empty()) {
            WriteFile(Join(ws, "render", task + ".yaml"), more);
            values.push_back(std::format("\"{}.yaml\"", task));
        }
        std::string valuesList;
        for (const auto& v : values) valuesList += (valuesList.empty() ? "" : ", ") + v;
        std::string recipe = std::format(
            "task {} {{\n  use rule.helm.template {{\n    chart        = \"../deploy/helm/jolt\"\n    release      = \"jolt\"\n"
            "    namespace    = \"build\"\n    kube_version = \"1.33\"\n    values       = [{}]\n  }}\n",
            task, valuesList);
        if (validate) recipe += "  use rule.k8s.validate {\n    schemas = \"schemas\"\n    crds    = [\"crds/cert-manager.crds.yaml\"]\n    strict  = true\n  }\n";
        recipe += "}\n";
        WriteFile(Join(ws, "render/jolt.build"), recipe);
        auto r = run(ws, cache, {task});
        Rendered out;
        out.exit_code = r.exit_code;
        out.errors = errors(r);
        out.printed = printed;
        const std::string file = Join(ws, ".jolt/out/linux-amd64-gcc", task, "manifests", task + ".yaml");
        out.produced = Exists(file);
        if (!out.produced) return out;
        out.text = ReadFile(file);
        auto objects = jolt::k8s::ReadObjects(out.text, file);
        if (auto* e = std::get_if<std::string>(&objects)) {
            out.errors += *e;
            return out;
        }
        out.objects = std::get<std::vector<jolt::k8s::Object>>(std::move(objects));
        return out;
    }
    bool canValidate() const { return !schemas.empty() && !crds.empty(); }

    // ---- The registry double of S15, as tests/dist/image_test.cpp's.
    std::string host() const { return server->URL.str().substr(std::string("https://").size()); }
    std::string auth64() const {
        std::string up = user + ":" + password;
        return gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view(up))).str();
    }
    void startRegistry() {
        server = gopp::httptest::NewTLSServer(
            gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) { serve(w, r); }));
        dockerConfig = Join(base, "docker");
        if (auto [d, ok] = gopp::os::LookupEnv("DOCKER_CONFIG"); ok) {
            savedDockerConfig = true;
            savedDockerConfigValue = d.view();
        }
        gopp::os::Setenv("DOCKER_CONFIG", dockerConfig);
        WriteFile(Join(dockerConfig, "config.json"), std::format(R"({{"auths":{{"{}":{{"auth":"{}"}}}}}})", host(), auth64()));
    }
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
            w.Header().Set("Docker-Content-Digest", gopp::string(digestOf(it->second.second)));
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
};

// The files of a gzip-compressed tar archive, by name.
std::map<std::string, std::string> untgz(const std::string& data) {
    std::map<std::string, std::string> out;
    auto [zr, zerr] = gopp::gzip::NewReader(gopp::strings::NewReader(gopp::string(data)));
    if (zerr) return out;
    auto tr = gopp::tar::NewReader(zr);
    for (;;) {
        auto [h, e] = tr->Next();
        if (e) break;
        auto [b, re] = gopp::io::ReadAll(*tr);
        out[h.Name.str()] = std::string(gopp::asStringView(b));
    }
    return out;
}

}  // namespace

// ---- DIST-010: Jolt's Helm chart

TEST_F(JoltChartTest, DIST010_S01_TheDefaultsDeployBothServersAndAWorkerDaemonSetAndValidateAgainstKubernetes133) {
    auto r = render();
    ASSERT_EQ(r.exit_code, 0) << r.errors << r.printed;
    for (const auto& [name, port] : {std::pair{std::string("jolt-scheduler"), std::string("9091")}, {"jolt-cache", "9090"}}) {
        const yaml::Node* s = r.find("StatefulSet", name);
        ASSERT_TRUE(s) << name << "\n" << r.text;
        EXPECT_EQ(str(s, "spec.replicas"), "1") << name;
        const yaml::Node* svc = r.find("Service", name);
        ASSERT_TRUE(svc) << name;
        EXPECT_EQ(str(svc, "spec.type"), "ClusterIP") << name;
        ASSERT_EQ(size(at(svc, "spec.ports")), 1u) << name;
        EXPECT_EQ(str(svc, "spec.ports[0].port"), port) << name;
    }
    const yaml::Node* d = r.find("DaemonSet", "jolt-worker");
    ASSERT_TRUE(d) << r.text;
    EXPECT_EQ(str(jolt::k8s::Get(at(d, "spec.template.spec.nodeSelector"), "kubernetes.io/os")), "linux");
    EXPECT_EQ(r.count("StatefulSet"), 2u);
    EXPECT_EQ(r.count("DaemonSet"), 1u);
    // Every container runs the chart's image with the tag of its appVersion.
    const std::string image = "ghcr.io/srand/jolt:" + appVersion();
    std::size_t containers = 0;
    for (const auto& [kind, name] : {std::pair{std::string("StatefulSet"), std::string("jolt-scheduler")}, {"StatefulSet", "jolt-cache"}, {"DaemonSet", "jolt-worker"}}) {
        for (const yaml::Node* c : containersOf(at(r.find(kind, name), "spec.template.spec"))) {
            ++containers;
            EXPECT_EQ(str(c, "image"), image) << name << " " << str(c, "name");
            EXPECT_EQ(words(at(c, "command")), "/usr/bin/jolt") << name << " " << str(c, "name");
        }
    }
    // The servers' import of the worker token, and the three servers.
    EXPECT_EQ(containers, 5u);
    if (!canValidate()) GTEST_SKIP() << "JOLT_TEST_K8S_SCHEMAS and JOLT_TEST_CERT_MANAGER_CRDS aren't set (shell.nix sets them): not validated";
    auto v = render("", true, true);
    EXPECT_EQ(v.exit_code, 0) << v.errors << v.printed;
}

TEST_F(JoltChartTest, DIST010_S02_TheConfigurationFilesNameTheMountedCertificateTokenStoresAndTheServersServices) {
    auto r = render();
    ASSERT_EQ(r.exit_code, 0) << r.errors << r.printed;
    EXPECT_EQ(r.configFile("jolt-scheduler", "scheduler.conf"),
              "scheduler {\n  listen = \":9091\"\n  certificate = \"/etc/jolt/tls/tls.crt\"\n  key = \"/etc/jolt/tls/tls.key\"\n"
              "  token_store = \"/var/lib/jolt/scheduler/token-store\"\n}\n");
    EXPECT_EQ(r.configFile("jolt-cache", "cache.conf"),
              "cache {\n  listen = \":9090\"\n  storage = \"/var/lib/jolt/cache\"\n  certificate = \"/etc/jolt/tls/tls.crt\"\n"
              "  key = \"/etc/jolt/tls/tls.key\"\n  token_store = \"/var/lib/jolt/cache/token-store\"\n}\n");
    EXPECT_EQ(r.configFile("jolt-worker", "worker.conf"),
              "worker {\n  scheduler = \"https://jolt-scheduler.build.svc:9091\"\n  cache = \"https://jolt-cache.build.svc:9090\"\n"
              "  token_file = \"/etc/jolt/token/token\"\n  cache_dir = \"/var/lib/jolt/worker\"\n}\n");
    const yaml::Node* spec = at(r.find("DaemonSet", "jolt-worker"), "spec.template.spec");
    const yaml::Node* worker = named(at(spec, "containers"), "worker");
    ASSERT_TRUE(worker) << r.text;
    EXPECT_EQ(words(at(worker, "command")) + " " + words(at(worker, "args")), "/usr/bin/jolt worker --config /etc/jolt/worker.conf --id $(NODE_NAME)");
    const yaml::Node* env = named(at(worker, "env"), "NODE_NAME");
    ASSERT_TRUE(env) << r.text;
    EXPECT_EQ(str(env, "valueFrom.fieldRef.fieldPath"), "spec.nodeName");
    // Each server runs with its file, mounted from its ConfigMap at /etc/jolt.
    for (const auto& [name, args] : {std::pair{std::string("scheduler"), std::string("scheduler --config /etc/jolt/scheduler.conf")},
                                     {"cache", "cache serve --config /etc/jolt/cache.conf"}}) {
        const yaml::Node* pod = at(r.find("StatefulSet", "jolt-" + name), "spec.template.spec");
        const yaml::Node* c = named(at(pod, "containers"), name);
        ASSERT_TRUE(c) << name;
        EXPECT_EQ(words(at(c, "command")) + " " + words(at(c, "args")), "/usr/bin/jolt " + args);
        EXPECT_EQ(str(named(at(c, "volumeMounts"), "config"), "mountPath"), "/etc/jolt") << name;
        EXPECT_EQ(str(named(at(pod, "volumes"), "config"), "configMap.name"), "jolt-" + name);
    }
    EXPECT_EQ(str(named(at(worker, "volumeMounts"), "config"), "mountPath"), "/etc/jolt");
    EXPECT_EQ(str(named(at(spec, "volumes"), "config"), "configMap.name"), "jolt-worker");
}

TEST_F(JoltChartTest, DIST010_S03_SettingsFromTheValuesAreWrittenIntoTheConfigurationFilesAsDslValues) {
    auto r = render("scheduler:\n  settings:\n    retention: 300 s\ncache:\n  settings:\n    size_limit: 2 TiB\n"
                    "workers:\n  settings:\n    cpus: 16\n    nix_caches: [\"https://nix.example\", \"https://cache.nixos.org\"]\n  ca:\n    secretName: jolt-ca\n");
    ASSERT_EQ(r.exit_code, 0) << r.errors << r.printed;
    // Each as the DSL writes it; the settings that aren't set are left out.
    EXPECT_EQ(r.configFile("jolt-scheduler", "scheduler.conf"),
              "scheduler {\n  listen = \":9091\"\n  certificate = \"/etc/jolt/tls/tls.crt\"\n  key = \"/etc/jolt/tls/tls.key\"\n"
              "  token_store = \"/var/lib/jolt/scheduler/token-store\"\n  retention = 300 s\n}\n");
    EXPECT_EQ(r.configFile("jolt-cache", "cache.conf"),
              "cache {\n  listen = \":9090\"\n  storage = \"/var/lib/jolt/cache\"\n  certificate = \"/etc/jolt/tls/tls.crt\"\n"
              "  key = \"/etc/jolt/tls/tls.key\"\n  token_store = \"/var/lib/jolt/cache/token-store\"\n  size_limit = 2 TiB\n}\n");
    EXPECT_EQ(r.configFile("jolt-worker", "worker.conf"),
              "worker {\n  scheduler = \"https://jolt-scheduler.build.svc:9091\"\n  cache = \"https://jolt-cache.build.svc:9090\"\n"
              "  ca = \"/etc/jolt/ca/ca.crt\"\n  token_file = \"/etc/jolt/token/token\"\n  cache_dir = \"/var/lib/jolt/worker\"\n  cpus = 16\n"
              "  nix_caches = [\"https://nix.example\", \"https://cache.nixos.org\"]\n}\n");
    // The CA's Secret, its key ca.crt by default, at /etc/jolt/ca/ca.crt.
    const yaml::Node* spec = at(r.find("DaemonSet", "jolt-worker"), "spec.template.spec");
    const yaml::Node* ca = named(at(spec, "volumes"), "ca");
    ASSERT_TRUE(ca) << r.text;
    EXPECT_EQ(str(ca, "secret.secretName"), "jolt-ca");
    EXPECT_EQ(str(ca, "secret.items[0].key"), "ca.crt");
    EXPECT_EQ(str(ca, "secret.items[0].path"), "ca.crt");
    EXPECT_EQ(str(named(at(named(at(spec, "containers"), "worker"), "volumeMounts"), "ca"), "mountPath"), "/etc/jolt/ca");
}

TEST_F(JoltChartTest, DIST010_S04_AChangedSettingReplacesOnlyThePodsOfTheComponentWhoseFileChanged) {
    auto before = render();
    ASSERT_EQ(before.exit_code, 0) << before.errors << before.printed;
    auto after = render("cache:\n  settings:\n    min_free: 50 GiB\n");
    ASSERT_EQ(after.exit_code, 0) << after.errors << after.printed;
    auto checksum = [](const Rendered& r, const std::string& kind, const std::string& name) {
        return str(r.find(kind, name), "spec.template.metadata.annotations.checksum/config");
    };
    for (const Rendered* r : {&before, &after}) {
        // The sha256 of the component's file.
        EXPECT_EQ("sha256:" + checksum(*r, "StatefulSet", "jolt-cache"), digestOf(r->configFile("jolt-cache", "cache.conf")));
        EXPECT_EQ("sha256:" + checksum(*r, "StatefulSet", "jolt-scheduler"), digestOf(r->configFile("jolt-scheduler", "scheduler.conf")));
        EXPECT_EQ("sha256:" + checksum(*r, "DaemonSet", "jolt-worker"), digestOf(r->configFile("jolt-worker", "worker.conf")));
    }
    EXPECT_NE(checksum(before, "StatefulSet", "jolt-cache"), checksum(after, "StatefulSet", "jolt-cache"));
    EXPECT_EQ(checksum(before, "StatefulSet", "jolt-scheduler"), checksum(after, "StatefulSet", "jolt-scheduler"));
    EXPECT_EQ(checksum(before, "DaemonSet", "jolt-worker"), checksum(after, "DaemonSet", "jolt-worker"));
    EXPECT_NE(after.configFile("jolt-cache", "cache.conf").find("\n  min_free = 50 GiB\n"), std::string::npos);
}

TEST_F(JoltChartTest, DIST010_S05_EachServersPodImportsEveryTokenFromItsSecretBeforeTheServerStarts) {
    auto r = render("tokens:\n  - secretName: ci-token\n    role: ci\n");
    ASSERT_EQ(r.exit_code, 0) << r.errors << r.printed;
    // Which containers of the release mount each Secret, by the Secret.
    std::map<std::string, std::set<std::string>> mounters;
    for (const auto& [name, conf] : {std::pair{std::string("scheduler"), std::string("scheduler.conf")}, {"cache", "cache.conf"}}) {
        SCOPED_TRACE(name);
        const yaml::Node* pod = at(r.find("StatefulSet", "jolt-" + name), "spec.template.spec");
        const yaml::Node* inits = at(pod, "initContainers");
        ASSERT_EQ(size(inits), 2u) << r.text;
        const std::vector<std::pair<std::string, std::string>> tokens = {{"worker", "jolt-worker-token"}, {"ci", "ci-token"}};
        for (std::size_t k = 0; k < 2; ++k) {
            const yaml::Node* c = inits->Content[k].get();
            EXPECT_EQ(words(at(c, "command")) + " " + words(at(c, "args")),
                      std::format("/usr/bin/jolt token --config /etc/jolt/{} import --role {} --if-absent --file /etc/jolt/import/token", conf, tokens[k].first));
        }
        // Each Secret's key, mode 0400, only in its own init container.
        for (const yaml::Node* c : containersOf(pod)) {
            const yaml::Node* mounts = at(c, "volumeMounts");
            for (std::size_t m = 0; mounts && m < mounts->Content.size(); ++m) {
                const yaml::Node* volume = named(at(pod, "volumes"), str(mounts->Content[m].get(), "name"));
                const std::string secret = str(volume, "secret.secretName");
                if (secret != "<none>") mounters[secret].insert(name + "/" + str(c, "name") + ":" + str(mounts->Content[m].get(), "mountPath"));
                if (secret == "jolt-worker-token" || secret == "ci-token") {
                    EXPECT_EQ(str(volume, "secret.items[0].key"), "token");
                    EXPECT_EQ(str(volume, "secret.items[0].path"), "token");
                    EXPECT_EQ(number(at(volume, "secret.items[0].mode")), 0400);
                }
            }
        }
    }
    const yaml::Node* wpod = at(r.find("DaemonSet", "jolt-worker"), "spec.template.spec");
    for (const yaml::Node* c : containersOf(wpod)) {
        const yaml::Node* mounts = at(c, "volumeMounts");
        for (std::size_t m = 0; mounts && m < mounts->Content.size(); ++m) {
            const yaml::Node* volume = named(at(wpod, "volumes"), str(mounts->Content[m].get(), "name"));
            const std::string secret = str(volume, "secret.secretName");
            if (secret != "<none>") mounters[secret].insert("worker/" + str(c, "name") + ":" + str(mounts->Content[m].get(), "mountPath"));
            if (secret == "jolt-worker-token") {
                EXPECT_EQ(number(at(volume, "secret.items[0].mode")), 0400);
            }
        }
    }
    EXPECT_EQ(mounters["jolt-worker-token"], (std::set<std::string>{"scheduler/import-token-0:/etc/jolt/import", "cache/import-token-0:/etc/jolt/import",
                                                                     "worker/worker:/etc/jolt/token"}));
    EXPECT_EQ(mounters["ci-token"], (std::set<std::string>{"scheduler/import-token-1:/etc/jolt/import", "cache/import-token-1:/etc/jolt/import"}));
}

TEST_F(JoltChartTest, DIST010_S06_NoTokenAppearsInTheRenderedManifests) {
    // The Secrets' tokens, which only the cluster holds: the chart never
    // reads them, and nothing it renders refers to them but Secret volumes.
    auto r = render("tokens:\n  - secretName: ci-token\n    role: ci\n");
    ASSERT_EQ(r.exit_code, 0) << r.errors << r.printed;
    EXPECT_EQ(r.count("Secret"), 0u);
    EXPECT_EQ(r.text.find("jolt_"), std::string::npos) << r.text;
    EXPECT_EQ(r.text.find("secretKeyRef"), std::string::npos) << r.text;
    EXPECT_EQ(r.text.find("envFrom"), std::string::npos) << r.text;
    ASSERT_NE(r.notes(), "<none>") << r.text;
    EXPECT_EQ(r.notes().find("jolt_"), std::string::npos) << r.notes();
    for (const std::string secret : {"jolt-worker-token", "ci-token"}) {
        EXPECT_EQ(r.notes().find(secret), std::string::npos) << r.notes();
        // Named only as a volume's Secret.
        std::size_t uses = 0, volumes = 0;
        for (const auto& o : r.objects) {
            std::vector<std::string> all;
            scalars(o.root.get(), all);
            for (const auto& s : all) uses += s.find(secret) != std::string::npos;
            const yaml::Node* pod = at(o.root.get(), "spec.template.spec.volumes");
            for (std::size_t k = 0; pod && k < pod->Content.size(); ++k) volumes += str(pod->Content[k].get(), "secret.secretName") == secret;
        }
        EXPECT_EQ(uses, volumes) << secret;
        EXPECT_GT(volumes, 0u) << secret;
    }
    // Every environment variable is the worker's NODE_NAME.
    for (const auto& o : r.objects) {
        for (const yaml::Node* c : containersOf(at(o.root.get(), "spec.template.spec"))) {
            const yaml::Node* env = at(c, "env");
            for (std::size_t k = 0; env && k < env->Content.size(); ++k) EXPECT_EQ(str(env->Content[k].get(), "name"), "NODE_NAME") << o.name;
        }
    }
}

TEST_F(JoltChartTest, DIST010_S07_AWorkersPodRunsTheSandboxInItsOwnUserNamespaceNotPrivileged) {
    auto r = render();
    ASSERT_EQ(r.exit_code, 0) << r.errors << r.printed;
    const yaml::Node* spec = at(r.find("DaemonSet", "jolt-worker"), "spec.template.spec");
    ASSERT_TRUE(spec) << r.text;
    EXPECT_EQ(str(spec, "hostUsers"), "false");
    EXPECT_EQ(str(spec, "securityContext.runAsUser"), "0");
    EXPECT_EQ(str(spec, "securityContext.runAsGroup"), "0");
    for (const char* ns : {"hostNetwork", "hostPID", "hostIPC"}) EXPECT_NE(str(spec, ns), "true") << ns;
    const yaml::Node* c = named(at(spec, "containers"), "worker");
    ASSERT_TRUE(c);
    EXPECT_EQ(str(c, "securityContext.privileged"), "false");
    EXPECT_EQ(str(c, "securityContext.allowPrivilegeEscalation"), "false");
    EXPECT_EQ(words(at(c, "securityContext.capabilities.drop")), "ALL");
    EXPECT_EQ(at(c, "securityContext.capabilities.add"), nullptr);
    EXPECT_EQ(str(c, "securityContext.procMount"), "Unmasked");
    EXPECT_EQ(str(c, "securityContext.seccompProfile.type"), "Unconfined");
    EXPECT_EQ(str(c, "securityContext.appArmorProfile.type"), "Unconfined");
    EXPECT_EQ(str(spec, "terminationGracePeriodSeconds"), "3900");
    const yaml::Node* cache = named(at(spec, "volumes"), str(named(at(c, "volumeMounts"), "cache"), "name"));
    EXPECT_EQ(str(cache, "hostPath.path"), "/var/lib/jolt/worker");
    EXPECT_EQ(str(cache, "hostPath.type"), "DirectoryOrCreate");
    EXPECT_EQ(str(named(at(c, "volumeMounts"), "cache"), "mountPath"), "/var/lib/jolt/worker");
    // Workers have no probes, devices or Nix store.
    for (const char* p : {"startupProbe", "readinessProbe", "livenessProbe"}) EXPECT_EQ(at(c, p), nullptr) << p;
    const yaml::Node* volumes = at(spec, "volumes");
    for (std::size_t k = 0; volumes && k < volumes->Content.size(); ++k) {
        const std::string path = str(volumes->Content[k].get(), "hostPath.path");
        EXPECT_TRUE(path == "<none>" || path == "/var/lib/jolt/worker") << path;
    }
    // Jolt's AppArmor profile, where the nodes have it loaded.
    auto l = render("workers:\n  appArmorProfile: Localhost/jolt\n");
    ASSERT_EQ(l.exit_code, 0) << l.errors << l.printed;
    const yaml::Node* lc = named(at(l.find("DaemonSet", "jolt-worker"), "spec.template.spec.containers"), "worker");
    EXPECT_EQ(str(lc, "securityContext.appArmorProfile.type"), "Localhost");
    EXPECT_EQ(str(lc, "securityContext.appArmorProfile.localhostProfile"), "jolt");
}

TEST_F(JoltChartTest, DIST010_S08_TheServersRunAsANonRootUserWithTheirStateOnPersistentVolumes) {
    auto r = render();
    ASSERT_EQ(r.exit_code, 0) << r.errors << r.printed;
    struct Server {
        std::string name, size, state, check, grace;
    };
    for (const Server& s : {Server{"scheduler", "1Gi", "/var/lib/jolt/scheduler", "/usr/bin/jolt scheduler check --config /etc/jolt/scheduler.conf", "30"},
                            Server{"cache", "100Gi", "/var/lib/jolt/cache", "/usr/bin/jolt cache check --config /etc/jolt/cache.conf", "45"}}) {
        SCOPED_TRACE(s.name);
        const yaml::Node* set = r.find("StatefulSet", "jolt-" + s.name);
        const yaml::Node* pod = at(set, "spec.template.spec");
        ASSERT_TRUE(pod) << r.text;
        EXPECT_EQ(str(pod, "securityContext.runAsUser"), "65532");
        EXPECT_EQ(str(pod, "securityContext.runAsGroup"), "65532");
        EXPECT_EQ(str(pod, "securityContext.fsGroup"), "65532");
        EXPECT_EQ(str(pod, "securityContext.runAsNonRoot"), "true");
        EXPECT_EQ(str(pod, "terminationGracePeriodSeconds"), s.grace);
        for (const yaml::Node* c : containersOf(pod)) {
            EXPECT_EQ(str(c, "securityContext.readOnlyRootFilesystem"), "true") << str(c, "name");
            EXPECT_EQ(str(c, "securityContext.allowPrivilegeEscalation"), "false") << str(c, "name");
            EXPECT_EQ(words(at(c, "securityContext.capabilities.drop")), "ALL") << str(c, "name");
            EXPECT_EQ(str(c, "securityContext.seccompProfile.type"), "RuntimeDefault") << str(c, "name");
        }
        // The state's volume claim template, mounted at the state's directory.
        ASSERT_EQ(size(at(set, "spec.volumeClaimTemplates")), 1u);
        const std::string claim = str(set, "spec.volumeClaimTemplates[0].metadata.name");
        EXPECT_EQ(str(set, "spec.volumeClaimTemplates[0].spec.resources.requests.storage"), s.size);
        EXPECT_EQ(at(set, "spec.volumeClaimTemplates[0].spec.storageClassName"), nullptr);
        const yaml::Node* c = named(at(pod, "containers"), s.name);
        ASSERT_TRUE(c);
        EXPECT_EQ(str(named(at(c, "volumeMounts"), claim), "mountPath"), s.state);
        // Its probes, every 10 s; startup allows 60 failures, liveness 3.
        for (const char* probe : {"startupProbe", "readinessProbe", "livenessProbe"}) {
            EXPECT_EQ(words(at(c, std::string(probe) + ".exec.command")), s.check) << probe;
            EXPECT_EQ(str(c, std::string(probe) + ".periodSeconds"), "10") << probe;
        }
        EXPECT_EQ(str(c, "startupProbe.failureThreshold"), "60");
        EXPECT_EQ(str(c, "livenessProbe.failureThreshold"), "3");
        // The TLS Secret, a directory at /etc/jolt/tls, not by subPath.
        const yaml::Node* tls = named(at(c, "volumeMounts"), "tls");
        ASSERT_TRUE(tls);
        EXPECT_EQ(str(tls, "mountPath"), "/etc/jolt/tls");
        EXPECT_EQ(at(tls, "subPath"), nullptr);
        EXPECT_EQ(str(named(at(pod, "volumes"), "tls"), "secret.secretName"), "jolt-tls");
        EXPECT_EQ(at(named(at(pod, "volumes"), "tls"), "secret.items"), nullptr);
    }
}

TEST_F(JoltChartTest, DIST010_S09_ADigestPinsEveryContainerAndWorkersCanRunTheirOwnImage) {
    const std::string digest = "sha256:e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    auto r = render(std::format("image:\n  digest: \"{}\"\nworkers:\n  image:\n    repository: registry.example/jolt-worker-gcc\n    tag: \"14\"\n", digest));
    ASSERT_EQ(r.exit_code, 0) << r.errors << r.printed;
    for (const std::string name : {"jolt-scheduler", "jolt-cache"}) {
        const auto cs = containersOf(at(r.find("StatefulSet", name), "spec.template.spec"));
        EXPECT_EQ(cs.size(), 2u) << name;
        for (const yaml::Node* c : cs) EXPECT_EQ(str(c, "image"), "ghcr.io/srand/jolt:" + appVersion() + "@" + digest) << name << " " << str(c, "name");
    }
    EXPECT_EQ(str(named(at(r.find("DaemonSet", "jolt-worker"), "spec.template.spec.containers"), "worker"), "image"), "registry.example/jolt-worker-gcc:14@" + digest);
}

TEST_F(JoltChartTest, DIST010_S10_WorkersAloneJoinServersThatRunElsewhere) {
    auto r = render("scheduler:\n  enabled: false\ncache:\n  enabled: false\nworkers:\n  tokenSecret:\n    secretName: jolt-worker-token\n"
                    "  schedulerUrl: https://build.example:9091\n  cacheUrl: https://build.example:9090\n",
                    false);
    ASSERT_EQ(r.exit_code, 0) << r.errors << r.printed;
    std::set<std::string> objects;
    for (const auto& o : r.objects) {
        if (o.name != "test-notes") objects.insert(o.kind + "/" + o.name);
    }
    EXPECT_EQ(objects, (std::set<std::string>{"ConfigMap/jolt-worker", "DaemonSet/jolt-worker"}));
    const std::string conf = r.configFile("jolt-worker", "worker.conf");
    EXPECT_NE(conf.find("\n  scheduler = \"https://build.example:9091\"\n"), std::string::npos) << conf;
    EXPECT_NE(conf.find("\n  cache = \"https://build.example:9090\"\n"), std::string::npos) << conf;
}

TEST_F(JoltChartTest, DIST010_S11_InvalidValuesFailTheRenderNamingTheValue) {
    struct Example {
        std::string values;
        bool required;
        std::vector<std::string> named;
    };
    const std::vector<Example> examples = {
        {"workers:\n  tokenSecret:\n    secretName: jolt-worker-token\n", false, {"tls.secretName"}},
        {"tls:\n  secretName: jolt-tls\n", false, {"workers.tokenSecret.secretName"}},
        {"tokens:\n  - secretName: i\n    role: inspect\n", true, {"tokens[0].role"}},
        {"scheduler:\n  settings:\n    listen: \":8000\"\n", true, {"scheduler.settings", "listen"}},
        {"cache:\n  enabled: false\n", true, {"workers.cacheUrl"}},
        {"scheduler:\n  enabled: false\nworkers:\n  schedulerUrl: http://build.example:9091\n", true, {"workers.schedulerUrl"}},
        {"image:\n  digest: sha256:abc\n", true, {"image.digest"}},
        {"workers:\n  appArmorProfile: Privileged\n", true, {"workers.appArmorProfile"}},
        // And the other values rule 18 checks.
        {"tokens:\n  - role: ci\n", true, {"tokens[0].secretName"}},
        {"workers:\n  image:\n    digest: sha256:ABC\n", true, {"workers.image.digest"}},
        {"tls:\n  certManager:\n    issuerRef:\n      kind: ClusterIssuer\n", true, {"tls.certManager.issuerRef.name"}},
        {"tls:\n  certManager:\n    issuerRef:\n      name: ca\n      kind: Vault\n", true, {"tls.certManager.issuerRef.kind"}},
        {"tls:\n  certManager:\n    dnsNames: [\"build example\"]\n", true, {"tls.certManager.dnsNames[0]"}},
    };
    for (const auto& e : examples) {
        SCOPED_TRACE(e.values);
        auto r = render(e.values, e.required);
        EXPECT_NE(r.exit_code, 0) << r.text;
        for (const auto& n : e.named) EXPECT_NE((r.errors + r.printed).find(n), std::string::npos) << n << "\n" << r.errors << r.printed;
        EXPECT_FALSE(r.produced);
    }
}

TEST_F(JoltChartTest, DIST010_S14_CertManagerIssuesTheServersCertificateWhenAnIssuerIsNamed) {
    auto r = render("tls:\n  certManager:\n    issuerRef:\n      name: internal-ca\n      kind: ClusterIssuer\n    dnsNames: [\"build.example\"]\n");
    ASSERT_EQ(r.exit_code, 0) << r.errors << r.printed;
    const yaml::Node* c = r.find("Certificate", "jolt-tls");
    ASSERT_TRUE(c) << r.text;
    EXPECT_EQ(str(c, "apiVersion"), "cert-manager.io/v1");
    EXPECT_EQ(str(c, "spec.secretName"), "jolt-tls");
    EXPECT_EQ(str(c, "spec.issuerRef.name"), "internal-ca");
    EXPECT_EQ(str(c, "spec.issuerRef.kind"), "ClusterIssuer");
    EXPECT_EQ(str(c, "spec.issuerRef.group"), "cert-manager.io");
    EXPECT_EQ(str(c, "spec.privateKey.algorithm"), "ECDSA");
    EXPECT_EQ(str(c, "spec.privateKey.size"), "256");
    EXPECT_EQ(str(c, "spec.privateKey.rotationPolicy"), "Always");
    EXPECT_EQ(words(at(c, "spec.dnsNames")),
              "jolt-scheduler jolt-scheduler.build jolt-scheduler.build.svc jolt-cache jolt-cache.build jolt-cache.build.svc build.example");
    // cert-manager's defaults for its duration and renewal.
    EXPECT_EQ(at(c, "spec.duration"), nullptr);
    EXPECT_EQ(at(c, "spec.renewBefore"), nullptr);
    // Without an issuer, no Certificate.
    EXPECT_EQ(render().count("Certificate"), 0u);
    if (!canValidate()) GTEST_SKIP() << "JOLT_TEST_K8S_SCHEMAS and JOLT_TEST_CERT_MANAGER_CRDS aren't set (shell.nix sets them): not validated";
    auto v = render("tls:\n  certManager:\n    issuerRef:\n      name: internal-ca\n      kind: ClusterIssuer\n    dnsNames: [\"build.example\"]\n", true, true);
    EXPECT_EQ(v.exit_code, 0) << v.errors << v.printed;
}

TEST_F(JoltChartTest, DIST010_S15_AReleasePushesTheChartToTheOciRegistry) {
    // The chart as the repository has it, without the tests' template.
    RemoveAll(Join(ws, "deploy/helm/jolt/templates/zz-test-notes.yaml"));
    startRegistry();
    // The registry double stands for ghcr.io, under srand/charts as there.
    const std::string request = std::format("jolt.chart.release:version=1.2.0,registry='{}/srand/charts'", host());
    auto r = run(ws, cache, {request});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The chart archive, the release task's artifact chart in its out
    // directory, which the next build replaces.
    auto packaged = [](const std::string& dir) {
        std::string out;
        for (const auto& name : ReadDirNames(Join(dir, ".jolt/out/linux-amd64-gcc"))) {
            if (name.starts_with("jolt.chart.release")) out = ReadFile(Join(dir, ".jolt/out/linux-amd64-gcc", name, "chart/jolt-1.2.0.tgz"));
        }
        return out;
    };
    const std::string first = packaged(ws);
    std::string manifest, config, layer;
    {
        std::lock_guard lock(mu);
        ASSERT_TRUE(manifests.contains("srand/charts/jolt@1.2.0")) << printed;
        EXPECT_EQ(manifests["srand/charts/jolt@1.2.0"].first, "application/vnd.oci.image.manifest.v1+json");
        manifest = manifests["srand/charts/jolt@1.2.0"].second;
        json::Value m;
        ASSERT_FALSE(json::Unmarshal(std::string_view(manifest), &m)) << manifest;
        EXPECT_EQ(m["config"]["mediaType"].AsString().str(), "application/vnd.cncf.helm.config.v1+json");
        ASSERT_EQ(m["layers"].size(), 1u) << manifest;
        EXPECT_EQ(std::as_const(m)["layers"][std::size_t{0}]["mediaType"].AsString().str(), "application/vnd.cncf.helm.chart.content.v1.tar+gzip");
        config = blobs[m["config"]["digest"].AsString().str()];
        layer = blobs[std::as_const(m)["layers"][std::size_t{0}]["digest"].AsString().str()];
        // No other tag was written.
        std::set<std::string> refs;
        for (const auto& x : received) {
            if (x.method != "PUT" || x.path.find("/manifests/") == std::string::npos) continue;
            EXPECT_TRUE(x.path.starts_with("/v2/srand/charts/jolt/manifests/")) << x.path;
            std::string ref = x.path.substr(x.path.find("/manifests/") + 11);
            if (!ref.starts_with("sha256:")) refs.insert(ref);
        }
        EXPECT_EQ(refs, (std::set<std::string>{"1.2.0"}));
    }
    // The config holds Chart.yaml's fields as JSON.
    json::Value c;
    ASSERT_FALSE(json::Unmarshal(std::string_view(config), &c)) << config;
    EXPECT_EQ(c["name"].AsString().str(), "jolt");
    EXPECT_EQ(c["version"].AsString().str(), "1.2.0");
    EXPECT_EQ(c["appVersion"].AsString().str(), "1.2.0");
    EXPECT_EQ(c["apiVersion"].AsString().str(), "v2");
    // The layer is jolt-1.2.0.tgz: Chart.yaml at 1.2.0, values.yaml with
    // Jolt's image.
    auto files = untgz(layer);
    ASSERT_TRUE(files.contains("jolt/Chart.yaml")) << files.size();
    EXPECT_NE(files["jolt/Chart.yaml"].find("\nversion: 1.2.0\n"), std::string::npos) << files["jolt/Chart.yaml"];
    EXPECT_NE(files["jolt/Chart.yaml"].find("\nappVersion: 1.2.0\n"), std::string::npos) << files["jolt/Chart.yaml"];
    EXPECT_NE(files["jolt/values.yaml"].find("\n  repository: ghcr.io/srand/jolt\n"), std::string::npos) << files["jolt/values.yaml"];
    // The pushed chart, pulled from the registry, renders what the chart of
    // the commit renders at version 1.2.0.
    WriteFile(Join(ws, "pulled/jolt.build"),
              std::format("task pulled {{\n  use rule.helm.pull {{\n    chart   = \"oci://{}/srand/charts/jolt\"\n    version = \"1.2.0\"\n    digest  = \"{}\"\n  }}\n}}\n\n"
                          "task pulled.rendered {{\n  requires = [pulled]\n  use rule.helm.template {{\n    chart        = pulled.chart.dir\n    release      = \"jolt\"\n"
                          "    namespace    = \"build\"\n    kube_version = \"1.33\"\n    values       = [\"../render/required.yaml\"]\n  }}\n}}\n",
                          host(), digestOf(manifest)));
    std::string chartYaml = jolt::testing::deploy::chartYaml;
    for (const char* key : {"\nversion: ", "\nappVersion: "}) {
        auto k = chartYaml.find(key) + std::string_view(key).size();
        chartYaml.replace(k, chartYaml.find('\n', k) - k, "1.2.0");
    }
    for (const auto& [path, text] : jolt::testing::deploy::ChartFiles()) WriteFile(Join(ws, "commit/jolt", path), path == "Chart.yaml" ? std::string_view(chartYaml) : text);
    WriteFile(Join(ws, "commit/jolt.build"),
              "task commit.rendered {\n  use rule.helm.template {\n    chart        = \"jolt\"\n    release      = \"jolt\"\n    namespace    = \"build\"\n"
              "    kube_version = \"1.33\"\n    values       = [\"../render/required.yaml\"]\n  }\n}\n");
    r = run(ws, cache, {"pulled.rendered", "commit.rendered"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string pulled = ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/pulled.rendered/manifests/pulled.rendered.yaml"));
    const std::string commit = ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/commit.rendered/manifests/commit.rendered.yaml"));
    EXPECT_FALSE(pulled.empty());
    EXPECT_EQ(pulled, commit);
    EXPECT_NE(pulled.find("image: ghcr.io/srand/jolt:1.2.0\n"), std::string::npos) << pulled;
    // Packaging the same commit again, in another checkout with an empty
    // cache, gives the same archive, byte for byte.
    const std::string other = Join(base, "other");
    jolt::testing::deploy::LayOutDeploy(other);
    r = run(other, Join(base, "cache2"), {request});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string second = packaged(other);
    ASSERT_FALSE(first.empty()) << printed;
    EXPECT_EQ(first, layer);
    EXPECT_EQ(second, first);
}
