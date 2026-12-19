// Unit tests of the primitive github.release (PUBLISH-001 rules 5, 9 and
// 10): its field checks and its fingerprint's influences.
#include "publish/github.hpp"

#include <gtest/gtest.h>

#include <map>

using namespace jolt;
using dsl::Value;

namespace {

cxx::FieldValues releaseFields(std::vector<std::pair<std::string, Value>> more = {}) {
    cxx::FieldValues f;
    f["repo"] = Value::String("acme/app");
    f["tag"] = Value::String("v1.0");
    f["assets"] = Value::List({Value::Generated("app.pkg/job#0", "dist/app-1.0.tar.gz"), Value::Generated("app.pkg/job#1", "dist/app-1.0.zip")});
    for (auto& [k, v] : more) f[k] = std::move(v);
    return f;
}

std::string errorOf(const std::variant<publish::ReleaseJob, publish::FieldError>& r, std::string* field = nullptr) {
    auto* e = std::get_if<publish::FieldError>(&r);
    if (!e) return {};
    if (field) *field = e->field;
    return e->message;
}

}  // namespace

TEST(PUBLISH001, Rule5_TheDefaultsOfAReleaseJob) {
    auto r = publish::CheckRelease(releaseFields(), "release.github");
    ASSERT_TRUE(std::holds_alternative<publish::ReleaseJob>(r)) << errorOf(r);
    const auto& j = std::get<publish::ReleaseJob>(r);
    EXPECT_EQ(j.name, "v1.0");  // the tag
    EXPECT_EQ(j.secret, "github_token");
    EXPECT_EQ(j.api, "https://api.github.com");
    EXPECT_FALSE(j.draft);
    EXPECT_FALSE(j.replace);
    EXPECT_EQ(j.assets.size(), 2u);
}

TEST(PUBLISH001, Rule5_AnEnterpriseAPIKeepsItsPathWithoutATrailingSlash) {
    auto r = publish::CheckRelease(releaseFields({{"api", Value::String("https://github.example.com/api/v3/")}}), "release.github");
    ASSERT_TRUE(std::holds_alternative<publish::ReleaseJob>(r)) << errorOf(r);
    EXPECT_EQ(std::get<publish::ReleaseJob>(r).api, "https://github.example.com/api/v3");
}

TEST(PUBLISH001, Rule9_ARepoThatIsntOwnerNameIsAnError) {
    for (const std::string repo : {"app", "acme/", "/app", "acme/app/x", "acme/a pp", "acme/..", ""}) {
        std::string field;
        auto e = errorOf(publish::CheckRelease(releaseFields({{"repo", Value::String(repo)}}), "release.github"), &field);
        EXPECT_EQ(field, "repo") << repo;
        EXPECT_NE(e.find("\"release.github\""), std::string::npos) << e;
        EXPECT_NE(e.find("\"" + repo + "\""), std::string::npos) << e;
    }
    EXPECT_EQ(errorOf(publish::CheckRelease(releaseFields({{"repo", Value::String("my-org/my_app.js")}}), "release.github")), "");
}

TEST(PUBLISH001, Rule9_AnEmptyTagIsAnError) {
    std::string field;
    auto e = errorOf(publish::CheckRelease(releaseFields({{"tag", Value::String("")}}), "release.github"), &field);
    EXPECT_EQ(field, "tag");
    EXPECT_NE(e.find("empty"), std::string::npos) << e;
}

TEST(PUBLISH001, Rule9_AnAPIThatIsntAnAbsoluteHTTPSURLIsAnError) {
    for (const std::string api : {"http://api.github.com", "api.github.com", "https://", "ftp://x"}) {
        std::string field;
        auto e = errorOf(publish::CheckRelease(releaseFields({{"api", Value::String(api)}}), "release.github"), &field);
        EXPECT_EQ(field, "api") << api;
        EXPECT_NE(e.find("https://"), std::string::npos) << e;
    }
}

TEST(PUBLISH001, Rule9_ASecretThatIsntALowerCaseIdentifierIsAnError) {
    for (const std::string secret : {"", "GitHub", "a-b", "1x"}) {
        std::string field;
        errorOf(publish::CheckRelease(releaseFields({{"secret", Value::String(secret)}}), "release.github"), &field);
        EXPECT_EQ(field, "secret") << secret;
    }
}

TEST(PUBLISH001, Rule9_TwoAssetsWithTheSameFileNameAreAnError) {
    std::string field;
    auto e = errorOf(publish::CheckRelease(releaseFields({{"assets", Value::List({Value::Path("a/x.zip"), Value::Path("b/x.zip")})}}), "release.github"),
                     &field);
    EXPECT_EQ(field, "assets");
    for (const std::string s : {"a/x.zip", "b/x.zip", "same file name"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST(PUBLISH001, Rule9_ParamsAreNamedAsTheTaskWritesThem) {
    auto e = errorOf(publish::CheckRelease(releaseFields({{"repo", Value::String("app")}}), "release.github",
                                           [](const std::string& f) { return f + " (github." + f + ")"; }));
    EXPECT_NE(e.find("repo (github.repo)"), std::string::npos) << e;
}

TEST(PUBLISH001, Rule10_TheInfluencesNameTheSecretAndEveryParam) {
    auto r = publish::CheckRelease(releaseFields({{"notes", Value::String("n")}, {"draft", Value::Bool(true)}}), "release.github");
    ASSERT_TRUE(std::holds_alternative<publish::ReleaseJob>(r)) << errorOf(r);
    auto inf = publish::Influences(std::get<publish::ReleaseJob>(r));
    std::map<std::string, std::string> by;
    for (const auto& f : inf) by[f.at(0)] = f.size() > 1 ? f.at(1) : "";
    EXPECT_EQ(by["repo"], "acme/app");
    EXPECT_EQ(by["tag"], "v1.0");
    EXPECT_EQ(by["notes"], "n");
    EXPECT_EQ(by["draft"], "true");
    EXPECT_EQ(by["secret"], "github_token");
    EXPECT_EQ(by["api"], "https://api.github.com");
}

TEST(PUBLISH001, Rule2_GithubReleaseIsAPublishPrimitive) {
    EXPECT_TRUE(publish::IsRelease("github.release"));
    EXPECT_TRUE(publish::IsPrimitive("github.release"));
    EXPECT_TRUE(publish::IsPrimitive("http.put"));
    EXPECT_FALSE(publish::IsRelease("http.put"));
}
