// Unit tests of src/k8s/helm: semantic versions and constraints, Chart.yaml,
// jolt.helm.lock and index.yaml (K8S-005), and the field checks of the
// Kubernetes rules' primitives (K8S-002, K8S-003, K8S-005).
#include "k8s/helm.hpp"
#include "k8s/k8s.hpp"

#include <gtest/gtest.h>

#include <string>
#include <variant>
#include <vector>

using namespace jolt::k8s;

namespace {

bool matches(const std::string& constraint, const std::string& version) {
    auto c = Constraint::Parse(constraint);
    auto v = ParseVersion(version);
    EXPECT_TRUE(c.has_value()) << constraint;
    EXPECT_TRUE(v.has_value()) << version;
    return c && v && c->Matches(*v);
}

}  // namespace

TEST(K8S005, VersionsCompareAsSemanticVersions) {
    auto v = [](const char* s) { return *ParseVersion(s); };
    EXPECT_LT(Compare(v("1.2.3"), v("1.10.0")), 0);
    EXPECT_LT(Compare(v("1.0.0-rc.1"), v("1.0.0")), 0);
    EXPECT_LT(Compare(v("1.0.0-alpha"), v("1.0.0-alpha.1")), 0);
    EXPECT_LT(Compare(v("1.0.0-alpha.2"), v("1.0.0-alpha.10")), 0);
    EXPECT_EQ(Compare(v("v1.2.3"), v("1.2.3")), 0);
    EXPECT_FALSE(ParseVersion("one").has_value());
}

TEST(K8S005, ConstraintsChooseTheHighestVersionWithin) {
    const std::vector<std::string> versions = {"15.2.0", "15.5.1", "16.0.0", "16.1.0-rc.1"};
    EXPECT_EQ(Highest(*Constraint::Parse("^15.2.0"), versions), "15.5.1");
    EXPECT_EQ(Highest(*Constraint::Parse("~15.2.0"), versions), "15.2.0");
    EXPECT_EQ(Highest(*Constraint::Parse(">=15.0.0 <16.0.0"), versions), "15.5.1");
    EXPECT_EQ(Highest(*Constraint::Parse("15.x"), versions), "15.5.1");
    EXPECT_EQ(Highest(*Constraint::Parse("*"), versions), "16.0.0");
    EXPECT_EQ(Highest(*Constraint::Parse("^15.2.0 || ^16.0.0"), versions), "16.0.0");
    // A version without an operator matches exactly.
    EXPECT_EQ(Highest(*Constraint::Parse("15.2.0"), versions), "15.2.0");
    EXPECT_FALSE(Highest(*Constraint::Parse("^17.0.0"), versions).has_value());
    // Pre-releases only for a constraint that names one.
    EXPECT_FALSE(matches(">=16.0.0", "16.1.0-rc.1"));
    EXPECT_TRUE(matches(">=16.1.0-rc.0", "16.1.0-rc.1"));
    EXPECT_TRUE(matches("^0.2.3", "0.2.9"));
    EXPECT_FALSE(matches("^0.2.3", "0.3.0"));
    EXPECT_TRUE(matches("1.2 - 1.4", "1.4.9"));
    EXPECT_FALSE(matches("1.2 - 1.4", "1.5.0"));
    EXPECT_FALSE(Constraint::Parse("").has_value());
    EXPECT_FALSE(Constraint::Parse(">=x.y").has_value());
}

TEST(K8S005, ChartYamlGivesItsDependenciesAndTheirHash) {
    const std::string a = "apiVersion: v2\nname: app\nversion: 1.0.0\ndependencies:\n  - name: postgresql\n    version: \"^15.2.0\"\n"
                          "    repository: oci://registry.example/charts\n  - name: common\n    version: 2.x\n    repository: https://charts.example\n"
                          "    alias: base\n";
    auto r = ParseChart(a);
    ASSERT_TRUE(std::holds_alternative<Chart>(r)) << std::get<std::string>(r);
    const Chart& c = std::get<Chart>(r);
    EXPECT_EQ(c.name, "app");
    ASSERT_EQ(c.dependencies.size(), 2u);
    EXPECT_EQ(c.dependencies[0].Key(), "postgresql");
    EXPECT_EQ(c.dependencies[1].Key(), "base");
    EXPECT_EQ(c.input_hash.size(), 64u);
    // The same dependencies written otherwise hash the same; another
    // version doesn't.
    const std::string b = "name: app\nversion: 2.0.0\ndependencies: [{repository: \"oci://registry.example/charts\", version: ^15.2.0, name: postgresql},"
                          " {name: common, alias: base, version: 2.x, repository: https://charts.example}]\n";
    EXPECT_EQ(std::get<Chart>(ParseChart(b)).input_hash, c.input_hash);
    std::string changed = a;
    changed.replace(changed.find("^15.2.0"), 7, "^16.0.0");
    EXPECT_NE(std::get<Chart>(ParseChart(changed)).input_hash, c.input_hash);
}

TEST(K8S005, TheLockFileIsCanonicalAndReadsBack) {
    Lock lock;
    lock.input_hash = std::string(64, 'f');
    lock.dependencies["postgresql"] = LockEntry{"oci://registry.example/charts/postgresql", "15.5.1", "sha256:" + std::string(64, '1')};
    lock.dependencies["base"] = LockEntry{"https://charts.example/common", "2.3.0", "sha256:" + std::string(64, '2')};
    const std::string text = WriteLock(lock);
    EXPECT_EQ(text, "{\n  \"dependencies\": {\n    \"base\": {\n      \"chart\": \"https://charts.example/common\",\n      \"digest\": \"sha256:" +
                        std::string(64, '2') + "\",\n      \"version\": \"2.3.0\"\n    },\n    \"postgresql\": {\n      \"chart\": "
                        "\"oci://registry.example/charts/postgresql\",\n      \"digest\": \"sha256:" +
                        std::string(64, '1') + "\",\n      \"version\": \"15.5.1\"\n    }\n  },\n  \"input_hash\": \"" + std::string(64, 'f') +
                        "\",\n  \"version\": 1\n}\n");
    auto back = ParseLock(text);
    ASSERT_TRUE(std::holds_alternative<Lock>(back));
    EXPECT_EQ(WriteLock(std::get<Lock>(back)), text);
    // An invalid one names the line or the field.
    auto bad = ParseLock("{\n  \"version\": 1,\n  oops\n}\n");
    ASSERT_TRUE(std::holds_alternative<LockError>(bad));
    EXPECT_EQ(std::get<LockError>(bad).line, 3);
    auto badDigest = ParseLock("{\"dependencies\": {\"a\": {\"chart\": \"oci://r.example/c/a\", \"version\": \"1.0.0\", \"digest\": \"md5:1\"}}, "
                               "\"input_hash\": \"00\", \"version\": 1}");
    ASSERT_TRUE(std::holds_alternative<LockError>(badDigest));
    EXPECT_EQ(std::get<LockError>(badDigest).field, "dependencies.a.digest");
}

TEST(K8S005, IndexYamlListsEachChartsVersions) {
    auto r = ParseIndex("apiVersion: v1\nentries:\n  postgresql:\n    - version: 15.5.1\n      digest: abc\n      urls: [postgresql-15.5.1.tgz]\n"
                        "    - version: 15.2.0\n      urls: [\"https://cdn.example/postgresql-15.2.0.tgz\"]\n");
    ASSERT_EQ(r.index(), 0u) << std::get<std::string>(r);
    const auto& m = std::get<0>(r);
    ASSERT_EQ(m.at("postgresql").size(), 2u);
    EXPECT_EQ(m.at("postgresql")[0].digest, "abc");
    EXPECT_EQ(m.at("postgresql")[1].urls[0], "https://cdn.example/postgresql-15.2.0.tgz");
}

TEST(K8S005, ChartLocationsAndDigests) {
    EXPECT_TRUE(IsChartLocation("oci://registry.example/charts/postgresql"));
    EXPECT_TRUE(IsChartLocation("https://charts.example/postgresql"));
    EXPECT_FALSE(IsChartLocation("oci://registry.example"));
    EXPECT_FALSE(IsChartLocation("charts/postgresql"));
    EXPECT_EQ(ChartName("oci://registry.example/charts/postgresql"), "postgresql");
    EXPECT_TRUE(IsDigest("sha256:" + std::string(64, 'a')));
    EXPECT_FALSE(IsDigest("sha256:" + std::string(64, 'A')));
    EXPECT_FALSE(IsDigest("sha256:1f2e"));
    EXPECT_EQ(PullOutputs("oci://registry.example/charts/postgresql", "15.5.1"), (std::vector<std::string>{"postgresql-15.5.1.tgz", "chart/"}));
}
