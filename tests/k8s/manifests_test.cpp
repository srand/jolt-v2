// Unit tests of src/k8s/manifests: YAML streams split into documents and
// checked as Kubernetes objects (K8S-001), image pinning (K8S-004) and
// validation against OpenAPI v3 schemas and CRDs (K8S-006).
#include "k8s/manifests.hpp"
#include "k8s/openapi.hpp"

#include <gtest/gtest.h>

#include <string>
#include <variant>
#include <vector>

using namespace jolt::k8s;

namespace {

bool has(const std::string& text, const std::string& s) { return text.find(s) != std::string::npos; }

// text with its first from replaced by to.
std::string sub(std::string text, const std::string& from, const std::string& to) {
    auto at = text.find(from);
    EXPECT_NE(at, std::string::npos) << from;
    if (at != std::string::npos) text.replace(at, from.size(), to);
    return text;
}

std::vector<Object> objects(const std::string& text, const std::string& source = "deploy/app.yaml") {
    auto r = ReadObjects(text, source);
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<std::vector<Object>>(r);
}

std::string error(const std::string& text, const std::string& source = "deploy/app.yaml") {
    auto r = ReadObjects(text, source);
    if (auto* e = std::get_if<std::string>(&r)) return *e;
    return "(no error)";
}

const char* deployment = R"(# The app.
apiVersion: apps/v1
kind: Deployment
metadata:
  name: app
  namespace: prod
spec:
  replicas: 3
  selector:
    matchLabels: {app: app}
  template:
    metadata:
      labels: {app: app}
    spec:
      initContainers:
        - name: init
          image: busybox:1.36   # the init container
      containers:
        - name: app
          image: "registry.example/app:1.0"
          ports:
            - containerPort: 8080
        - name: cache
          image: 'redis:7.4'
)";

}  // namespace

// ---- K8S-001 rules 3 and 4

TEST(K8S001, SplitStreamKeepsEachDocumentsTextAndPosition) {
    const std::string text = "# a comment before the first marker\n---\na: 1\n---\n# only a comment\n---\nb: 2\n...\n";
    auto docs = SplitStream(text);
    // The comments before the first marker are a comment-only document.
    ASSERT_EQ(docs.size(), 4u);
    EXPECT_TRUE(docs[0].blank);
    EXPECT_EQ(docs[0].position, 1);
    EXPECT_EQ(docs[1].text, "a: 1\n");
    EXPECT_EQ(docs[1].position, 2);
    EXPECT_EQ(docs[1].line, 3);
    EXPECT_TRUE(docs[2].blank);
    EXPECT_EQ(docs[3].text, "b: 2\n");
    EXPECT_EQ(docs[3].position, 4);
    EXPECT_EQ(docs[3].line, 7);
    // White space alone before it is none.
    EXPECT_EQ(SplitStream("\n---\na: 1\n").front().position, 1);
}

TEST(K8S001, ObjectsLeaveOutEmptyDocumentsAndKeepTheirText) {
    auto objs = objects(std::string("---\n# nothing\n---\n") + deployment + "---\napiVersion: v1\nkind: Service\nmetadata: {name: app}\n");
    ASSERT_EQ(objs.size(), 2u);
    EXPECT_EQ(objs[0].kind, "Deployment");
    EXPECT_EQ(objs[0].name, "app");
    EXPECT_EQ(objs[0].ns, "prod");
    EXPECT_EQ(objs[0].Label(), "Deployment prod/app");
    EXPECT_EQ(objs[0].position, 2);
    EXPECT_EQ(objs[1].Label(), "Service app");
    const std::string stream = WriteStream(objs);
    EXPECT_TRUE(stream.starts_with("---\n# The app.\napiVersion: apps/v1\n")) << stream;
    EXPECT_TRUE(has(stream, "\n---\napiVersion: v1\nkind: Service\n")) << stream;
}

TEST(K8S001, AMissingFieldNamesTheFileDocumentFirstLineAndField) {
    const std::string e = error("---\napiVersion: v1\nkind: ConfigMap\nmetadata: {name: a}\n---\napiVersion: v1\nmetadata:\n  name: b\n");
    EXPECT_TRUE(has(e, "deploy/app.yaml")) << e;
    EXPECT_TRUE(has(e, "document 2")) << e;
    EXPECT_TRUE(has(e, "\"apiVersion: v1\"")) << e;
    EXPECT_TRUE(has(e, "kind")) << e;
}

TEST(K8S001, AYamlErrorNamesItsLineAndColumn) {
    const std::string e = error("apiVersion: v1\nkind: ConfigMap\nmetadata:\n  name: [a\n");
    EXPECT_TRUE(has(e, "document 1")) << e;
    EXPECT_TRUE(has(e, "isn't valid YAML")) << e;
    EXPECT_TRUE(has(e, "line ")) << e;
    EXPECT_TRUE(has(e, "column ")) << e;
}

// K8S-001 S04: x/yaml's line and column, counted in the file.
TEST(K8S001, S04_AYamlErrorNamesTheColumnOfTheProblem) {
    std::string e = error("apiVersion: v1\nkind: ConfigMap\nmetadata:\n  \tname: a\n");
    EXPECT_TRUE(has(e, "document 1")) << e;
    EXPECT_TRUE(has(e, "line 4, column 3: found character that cannot start any token")) << e;
    // In a later document, the file's line.
    e = error("apiVersion: v1\nkind: ConfigMap\nmetadata: {name: a}\n---\napiVersion: v1\nkind: ConfigMap\nmetadata:\n  name: [b, @c]\n");
    EXPECT_TRUE(has(e, "document 2")) << e;
    EXPECT_TRUE(has(e, "line 8, column 13: found character that cannot start any token")) << e;
}

TEST(K8S001, AListIsNotSplitAndIsAnError) {
    const std::string e = error("apiVersion: v1\nkind: List\nmetadata: {name: l}\nitems: []\n");
    EXPECT_TRUE(has(e, "List")) << e;
}

TEST(K8S001, SourcesRoundTrip) {
    auto objs = objects(std::string(deployment));
    auto back = ReadSources(WriteSources(objs));
    ASSERT_EQ(back.size(), 1u);
    EXPECT_EQ(back[0].first, "deploy/app.yaml");
    EXPECT_EQ(back[0].second, 1);
}

// ---- K8S-004 rules 3 and 4

TEST(K8S004, ReferencesSplitIntoRepositoryAndTag) {
    EXPECT_EQ(RepositoryOf("registry.example/app:1.0"), "registry.example/app");
    EXPECT_EQ(TagOf("registry.example/app:1.0"), "1.0");
    EXPECT_EQ(RepositoryOf("localhost:5000/app"), "localhost:5000/app");
    EXPECT_EQ(TagOf("localhost:5000/app"), "");
    EXPECT_EQ(TagOf("redis:7.4"), "7.4");
}

TEST(K8S004, ImagesArePinnedKeepingEveryOtherByteAndTheQuoting) {
    const std::string a(64, 'a'), b(64, 'b');
    std::vector<Image> images = {
        Image{"app.image", {"registry.example/app:1.0"}, false, "", "sha256:" + a},
        Image{"redis", {"redis:7.4"}, true, "docker.io/library/redis", "sha256:" + b},
    };
    auto r = PinImages(objects(deployment), images, {});
    ASSERT_TRUE(std::holds_alternative<Pinned>(r)) << std::get<std::string>(r);
    const Pinned& p = std::get<Pinned>(r);
    ASSERT_EQ(p.objects.size(), 1u);
    const std::string text = p.objects[0].doc.text;
    EXPECT_TRUE(has(text, "image: \"registry.example/app:1.0@sha256:" + a + "\"\n")) << text;
    EXPECT_TRUE(has(text, "image: 'docker.io/library/redis:7.4@sha256:" + b + "'\n")) << text;
    EXPECT_TRUE(has(text, "image: busybox:1.36   # the init container\n")) << text;
    // Every other line is as it was.
    std::string expected = sub(deployment, "\"registry.example/app:1.0\"", "\"registry.example/app:1.0@sha256:" + a + "\"");
    expected = sub(expected, "'redis:7.4'", "'docker.io/library/redis:7.4@sha256:" + b + "'");
    EXPECT_EQ(text, expected);
    ASSERT_EQ(p.unpinned.size(), 1u);
    EXPECT_EQ(p.unpinned[0].ref, "busybox:1.36");
    EXPECT_EQ(p.unpinned[0].object, "Deployment prod/app");
    EXPECT_EQ(p.unpinned[0].path, "spec.template.spec.initContainers[0].image");
}

TEST(K8S004, ARepositoryOverrideAndAPinnedImage) {
    const std::string a(64, 'a'), c(64, 'c');
    std::string text = sub(deployment, "'redis:7.4'", "redis@sha256:" + c);
    std::vector<Image> images = {Image{"app.image", {"registry.example/app:1.0"}, false, "", "sha256:" + a}};
    auto r = PinImages(objects(text), images, {{"registry.example/app:1.0", "prod.example/team/app"}});
    ASSERT_TRUE(std::holds_alternative<Pinned>(r));
    const std::string out = std::get<Pinned>(r).objects[0].doc.text;
    EXPECT_TRUE(has(out, "\"prod.example/team/app:1.0@sha256:" + a + "\"")) << out;
    EXPECT_TRUE(has(out, "image: redis@sha256:" + c + "\n")) << out;
}

TEST(K8S004, CronJobPodTemplatesArePinned) {
    const std::string a(64, 'a');
    const std::string text =
        "apiVersion: batch/v1\nkind: CronJob\nmetadata: {name: nightly}\nspec:\n  schedule: \"@daily\"\n  jobTemplate:\n    spec:\n      template:\n        spec:\n"
        "          containers:\n            - name: job\n              image: registry.example/app:1.0\n";
    auto r = PinImages(objects(text), {Image{"app.image", {"registry.example/app:1.0"}, false, "", "sha256:" + a}}, {});
    ASSERT_TRUE(std::holds_alternative<Pinned>(r));
    EXPECT_TRUE(has(std::get<Pinned>(r).objects[0].doc.text, "image: registry.example/app:1.0@sha256:" + a + "\n"));
}

// ---- K8S-006 rules 2 to 5

namespace {

Schemas schemas() {
    Schemas s;
    EXPECT_EQ(s.AddOpenApi(jolt::testing::k8s::AppsV1OpenApi), std::nullopt);
    return s;
}

std::string joined(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += x + "\n";
    return s;
}

}  // namespace

TEST(K8S006, AValidDeploymentHasNoErrors) {
    auto s = schemas();
    EXPECT_TRUE(s.Has("apps/v1", "Deployment"));
    auto errors = Validate(objects(deployment), s, true, {});
    EXPECT_TRUE(errors.empty()) << joined(errors);
}

TEST(K8S006, AWrongTypeAMissingFieldAndAnUnknownFieldAreAllReported) {
    std::string text = sub(deployment, "containerPort: 8080", "containerPort: http");
    text = sub(text, "  replicas: 3\n  selector:\n    matchLabels: {app: app}\n", "  replica: 3\n");
    auto errors = Validate(objects(text), schemas(), true, {});
    const std::string all = joined(errors);
    EXPECT_EQ(errors.size(), 3u) << all;
    EXPECT_TRUE(has(all, "deploy/app.yaml: document 1 (Deployment prod/app): spec.template.spec.containers[0].ports[0].containerPort")) << all;
    EXPECT_TRUE(has(all, "integer")) << all;
    EXPECT_TRUE(has(all, "spec.selector")) << all;
    EXPECT_TRUE(has(all, "spec.replica: a field the schema doesn't define")) << all;
    // Without strict, the unknown field isn't an error.
    EXPECT_EQ(Validate(objects(text), schemas(), false, {}).size(), 2u);
}

TEST(K8S006, QuantitiesAndEnumsAreChecked) {
    std::string text = sub(deployment, "          ports:\n", "          imagePullPolicy: Sometimes\n          resources: {limits: {cpu: lots}}\n          ports:\n");
    const std::string all = joined(Validate(objects(text), schemas(), true, {}));
    EXPECT_TRUE(has(all, "imagePullPolicy")) << all;
    EXPECT_TRUE(has(all, "resources.limits.cpu")) << all;
}

TEST(K8S006, ACustomResourceIsValidatedAgainstItsCrdOrAllowed) {
    const std::string monitor = "---\napiVersion: monitoring.coreos.com/v1\nkind: ServiceMonitor\nmetadata: {name: app}\nspec:\n  endpoints: \"/metrics\"\n";
    auto objs = objects(std::string(deployment) + monitor);
    auto s = schemas();
    auto none = joined(Validate(objs, s, true, {}));
    EXPECT_TRUE(has(none, "no schema or CRD defines monitoring.coreos.com/v1 ServiceMonitor")) << none;
    EXPECT_TRUE(Validate(objs, s, true, {"monitoring.coreos.com/v1/*"}).empty());
    auto crds = objects(jolt::testing::k8s::ServiceMonitorCrd, "crds/servicemonitor.yaml");
    ASSERT_EQ(crds.size(), 1u);
    EXPECT_TRUE(Schemas::IsCrd(crds[0]));
    EXPECT_EQ(s.AddCrd(crds[0].root.get()), std::nullopt);
    auto withCrd = joined(Validate(objs, s, true, {}));
    EXPECT_TRUE(has(withCrd, "ServiceMonitor app): spec.endpoints")) << withCrd;
    EXPECT_TRUE(has(withCrd, "array")) << withCrd;
}

TEST(K8S006, TwoObjectsWithTheSameIdentityAreAnError) {
    const std::string svc = "apiVersion: v1\nkind: Service\nmetadata: {name: app, namespace: prod}\n";
    auto objs = objects(std::string(deployment) + "---\n" + svc + "---\n" + svc);
    auto all = joined(Validate(objs, schemas(), true, {"v1/Service"}));
    EXPECT_TRUE(has(all, "documents 2 and 3 are both Service prod/app")) << all;
}

TEST(K8S006, AllowEntries) {
    EXPECT_TRUE(IsAllowEntry("apps/v1/Deployment"));
    EXPECT_TRUE(IsAllowEntry("monitoring.coreos.com/v1/*"));
    EXPECT_TRUE(IsAllowEntry("v1/Service"));
    EXPECT_FALSE(IsAllowEntry("Deployment"));
    EXPECT_FALSE(IsAllowEntry("apps/v1/"));
}
