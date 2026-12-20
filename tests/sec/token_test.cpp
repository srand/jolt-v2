// Tests of tokens and token stores (SEC-001), on real files.
#include "sec/token.hpp"
#include "cli/token.hpp"
#include "files/paths.hpp"

#include <gtest/gtest.h>

#include <gopp/chan.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <regex>
#include <set>
#include <sstream>

using namespace jolt::sec;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

// What a command writes.
struct Text final : gopp::io::Writer {
    std::string text;
    std::pair<gopp::isize, gopp::error> Write(std::span<const gopp::byte> p) override {
        text.append(reinterpret_cast<const char*>(p.data()), p.size());
        return {static_cast<gopp::isize>(p.size()), nullptr};
    }
};

class TokenTest : public ::testing::Test {
protected:
    std::string dir;

    void SetUp() override {
        dir = filepath::Join(os::TempDir(), "jolt-token-" + std::to_string(os::Getpid()) + "-" +
                                                ::testing::UnitTest::GetInstance()->current_test_info()->name())
                  .str();
        (void)os::RemoveAll(dir);
        ASSERT_FALSE(os::MkdirAll(dir, 0777));
    }
    void TearDown() override { (void)os::RemoveAll(dir); }

    static std::string read(const std::string& p) {
        auto [data, err] = os::ReadFile(p);
        if (err) return {};
        return std::string(gopp::asStringView(data));
    }
    // The permission bits of the file's mode, or ~0 if it can't be stat'ed.
    static std::uint32_t perm(const std::string& p) {
        auto [fi, err] = os::Stat(p);
        if (err) return ~0u;
        return static_cast<std::uint32_t>(fi->Mode().Perm());
    }
    template <class T>
    static T ok(Result<T> r) {
        if (auto* e = std::get_if<StoreError>(&r)) {
            ADD_FAILURE() << e->message;
            return T{};
        }
        return std::get<T>(std::move(r));
    }
    static std::string accepted(Verifier& v, const std::string& token) {
        auto r = v.Verify(token);
        if (auto* id = std::get_if<Identity>(&r)) return id->token_id + " " + std::string(RoleName(id->role));
        return "refused";
    }
};

}  // namespace

TEST_F(TokenTest, SEC001_S01_TokenIsCreatedOnceStoredAsHashAndImportedOnTheOtherServer) {
    TokenStore sched(dir + "/scheduler/tokens");
    TokenStore cache(dir + "/cache/token-store");
    auto created = ok(sched.Create(Role::ci));
    // "jolt_" followed by 43 base64url characters.
    EXPECT_TRUE(std::regex_match(created.token, std::regex("jolt_[A-Za-z0-9_-]{43}"))) << created.token;
    EXPECT_TRUE(IsToken(created.token));
    EXPECT_EQ(created.info.role, Role::ci);

    // The store holds its id and role but never the token.
    std::string stored = read(sched.File());
    EXPECT_EQ(stored.find(created.token), std::string::npos);
    EXPECT_EQ(stored.find(created.token.substr(5)), std::string::npos);
    auto listed = ok(sched.List());
    ASSERT_EQ(listed.size(), 1u);
    EXPECT_EQ(listed[0].id, created.info.id);
    EXPECT_EQ(listed[0].role, Role::ci);

    // Store files are readable only by their owner.
    ASSERT_FALSE(os::Stat(sched.File()).second);
    EXPECT_EQ(perm(sched.File()), 0600u);
    ASSERT_FALSE(os::Stat(filepath::Dir(sched.File())).second);
    EXPECT_EQ(perm(filepath::Dir(sched.File()).str()), 0700u);

    ok(cache.Import(Role::ci, created.token));
    Verifier onSched(sched.File()), onCache(cache.File());
    EXPECT_NE(accepted(onSched, created.token), "refused");
    EXPECT_NE(accepted(onCache, created.token), "refused");
}

TEST_F(TokenTest, SEC001_S02_RevokedTokenIsRefusedOnItsNextRequest) {
    TokenStore sched(dir + "/sched-tokens");
    TokenStore cache(dir + "/cache-tokens");
    auto created = ok(cache.Create(Role::developer));
    ok(sched.Import(Role::developer, created.token));
    Verifier onCache(cache.File()), onSched(sched.File());
    ASSERT_EQ(accepted(onCache, created.token), created.info.id + " developer");

    ok(cache.Revoke(created.info.id));
    auto r = onCache.Verify(created.token);
    ASSERT_TRUE(std::holds_alternative<Refused>(r));
    EXPECT_EQ(std::get<Refused>(r).reason, Refusal::revoked);
    // The revoked token's id stays known, for the server's log (CACHE-003).
    EXPECT_EQ(std::get<Refused>(r).token_id, created.info.id);
    EXPECT_TRUE(ok(cache.List()).empty());
    // Revoking on one server doesn't affect the other.
    EXPECT_NE(accepted(onSched, created.token), "refused");
}

TEST_F(TokenTest, SEC001_TokensAreRandomAndWellFormed) {
    std::set<std::string> seen;
    for (int i = 0; i < 100; ++i) {
        std::string t = NewToken();
        EXPECT_TRUE(IsToken(t)) << t;
        EXPECT_TRUE(seen.insert(t).second);
    }
    EXPECT_FALSE(IsToken(""));
    EXPECT_FALSE(IsToken("jolt_"));
    EXPECT_FALSE(IsToken("jolt_EXAMPLEexampleEXAMPLEexampleEXAMPLEexampleEx"));  // 44 characters
    EXPECT_FALSE(IsToken("jolt_EXAMPLEexampleEXAMPLEexampleEXAMPLEexample"));    // 42 characters
    EXPECT_FALSE(IsToken("jolt_EXAMPLEexampleEXAMPLEexampleEXAMPLEexampl+E"));  // not base64url
    EXPECT_FALSE(IsToken("joltXEXAMPLEexampleEXAMPLEexampleEXAMPLEexampleE"));
    // 43 characters carry 258 bits: the last one's two low bits are zero.
    EXPECT_TRUE(IsToken("jolt_EXAMPLEexampleEXAMPLEexampleEXAMPLEexampleE"));
    EXPECT_FALSE(IsToken("jolt_EXAMPLEexampleEXAMPLEexampleEXAMPLEexampleF"));
}

TEST_F(TokenTest, SEC001_StoreChangesAndErrors) {
    TokenStore s(dir + "/tokens");
    auto a = ok(s.Create(Role::worker));
    auto b = ok(s.Create(Role::developer));
    EXPECT_EQ(a.info.id, "t-1");
    EXPECT_EQ(b.info.id, "t-2");
    // Ids are never reused.
    ok(s.Revoke("t-2"));
    EXPECT_EQ(ok(s.Create(Role::ci)).info.id, "t-3");
    // Errors name what is wrong, never a token.
    auto again = s.Revoke("t-2");
    ASSERT_TRUE(std::holds_alternative<StoreError>(again));
    EXPECT_NE(std::get<StoreError>(again).message.find("t-2"), std::string::npos);
    auto unknown = s.Revoke("t-9");
    ASSERT_TRUE(std::holds_alternative<StoreError>(unknown));
    auto dup = s.Import(Role::ci, a.token);
    ASSERT_TRUE(std::holds_alternative<StoreError>(dup));
    EXPECT_EQ(std::get<StoreError>(dup).message.find(a.token), std::string::npos);
    EXPECT_TRUE(std::holds_alternative<StoreError>(s.Import(Role::ci, "not-a-token")));

    // A store that isn't one is an error naming the file; a server refuses
    // every token while it can't read its store.
    ASSERT_FALSE(os::WriteFile(dir + "/bad", "something else\n", 0666));
    auto bad = TokenStore(dir + "/bad").List();
    ASSERT_TRUE(std::holds_alternative<StoreError>(bad));
    EXPECT_NE(std::get<StoreError>(bad).message.find((dir + "/bad")), std::string::npos);
    std::vector<std::string> logged;
    Verifier v(dir + "/bad", {.log = [&](const std::string& l) { logged.push_back(l); }, .now = {}});
    EXPECT_EQ(accepted(v, a.token), "refused");
    ASSERT_EQ(logged.size(), 1u);
    EXPECT_NE(logged[0].find("refusing every token"), std::string::npos);
}

TEST_F(TokenTest, SEC001_VerifierRereadsTheStoreAndRecordsLastUse) {
    TokenStore s(dir + "/tokens");
    std::vector<std::string> logged;
    auto now = std::chrono::system_clock::time_point(std::chrono::seconds(1764363600));
    Verifier v(s.File(), {.log = [&](const std::string& l) { logged.push_back(l); }, .now = [&] { return now; }});
    auto t = ok(s.Create(Role::ci));
    // Created after the verifier started: accepted without a restart.
    EXPECT_EQ(accepted(v, t.token), "t-1 ci");
    v.Flush();  // written by another fiber
    auto listed = ok(s.List());
    ASSERT_EQ(listed.size(), 1u);
    ASSERT_TRUE(listed[0].last_use.has_value());
    EXPECT_EQ(*listed[0].last_use, now);
    for (const auto& l : logged) EXPECT_EQ(l.find(t.token), std::string::npos);

    // authorization metadata: exactly one "Bearer <token>".
    EXPECT_TRUE(std::holds_alternative<Identity>(v.VerifyAuthorization({"Bearer " + t.token})));
    auto missing = v.VerifyAuthorization({});
    EXPECT_EQ(std::get<Refused>(missing).reason, Refusal::missing);
    auto basic = v.VerifyAuthorization({"Basic " + t.token});
    EXPECT_EQ(std::get<Refused>(basic).reason, Refusal::malformed);
    auto two = v.VerifyAuthorization({"Bearer " + t.token, "Bearer " + t.token});
    EXPECT_EQ(std::get<Refused>(two).reason, Refusal::malformed);
    auto unknown = v.Verify(NewToken());
    EXPECT_EQ(std::get<Refused>(unknown).reason, Refusal::unknown);
    EXPECT_FALSE(std::get<Refused>(unknown).token_id.has_value());
}

// The token store details of SEC-001 that the scenarios don't pin down.
TEST_F(TokenTest, SEC001_LastUseIsRecordedAtMostOnceAMinuteAndImportNamesTheIdItHas) {
    TokenStore s(dir + "/tokens");
    auto t = ok(s.Create(Role::ci));
    auto now = std::chrono::system_clock::time_point(std::chrono::seconds(1764363600));
    Verifier v(s.File(), {.log = {}, .now = [&] { return now; }});
    auto lastUse = [&] {
        v.Flush();
        return ok(s.List()).at(0).last_use;
    };
    EXPECT_EQ(accepted(v, t.token), "t-1 ci");
    EXPECT_EQ(lastUse(), now);
    auto first = now;
    now += std::chrono::seconds(59);
    EXPECT_EQ(accepted(v, t.token), "t-1 ci");
    EXPECT_EQ(lastUse(), first);
    now += std::chrono::seconds(2);
    EXPECT_EQ(accepted(v, t.token), "t-1 ci");
    EXPECT_EQ(lastUse(), now);

    // Importing a token the store holds names the id it has.
    auto dup = s.Import(Role::developer, t.token);
    ASSERT_TRUE(std::holds_alternative<StoreError>(dup));
    EXPECT_NE(std::get<StoreError>(dup).message.find("t-1"), std::string::npos) << std::get<StoreError>(dup).message;
}

// SEC-001 rule 5 (last use at most once a minute per token): it is written
// by another fiber, outside the verifier's lock and without fsync, so that a
// slow write holds up no request (decision of 2026-12-20).
TEST_F(TokenTest, SEC001_AVerifyDoesntWaitOnASlowLastUseWrite) {
#ifdef _WIN32
    GTEST_SKIP() << "the slow write is a named pipe's open";
#else
    TokenStore s(dir + "/tokens");
    auto a = ok(s.Create(Role::ci));
    auto b = ok(s.Create(Role::ci));
    // The writer's temporary file is a named pipe that nothing reads yet:
    // opening it to write blocks until the test reads it.
    const std::string tmp = s.File() + ".last-use.tmp-" + std::to_string(os::Getpid());
    ASSERT_FALSE(gopp::syscall::Mkfifo(tmp, 0600));
    auto now = std::chrono::system_clock::time_point(std::chrono::seconds(1764363600));
    Verifier v(s.File(), {.log = {}, .now = [&] { return now; }});
    auto done = gopp::make_chan<std::string>(1);
    gopp::go([&v, &a, &b, done] {
        std::string r = accepted(v, a.token);  // starts the write
        r += ", " + accepted(v, b.token);      // while it is blocked
        r += ", " + accepted(v, a.token);
        done.send(r);
    });
    std::string verified;
    auto timeout = gopp::time::After(std::chrono::seconds(10));
    gopp::select(gopp::recv(done, [&](std::string r) { verified = std::move(r); }), gopp::recv(timeout, [] {}));
    EXPECT_EQ(verified, "t-1 ci, t-2 ci, t-1 ci") << "Verify waited on the last-use write";
    // Unblocks the write: what it wrote is a complete file.
    auto [data, err] = os::ReadFile(tmp);
    ASSERT_FALSE(err);
    EXPECT_NE(std::string(gopp::asStringView(data)).find("t-1 "), std::string::npos);
    if (verified.empty()) verified = done.recv();
    // A use a minute later is written again, now to a regular file, with
    // both tokens' last uses.
    now += std::chrono::minutes(1);
    EXPECT_EQ(accepted(v, b.token), "t-2 ci");
    v.Flush();
    auto listed = ok(s.List());
    ASSERT_EQ(listed.size(), 2u);
    EXPECT_EQ(listed[0].last_use, std::optional<Time>(now - std::chrono::minutes(1)));
    EXPECT_EQ(listed[1].last_use, std::optional<Time>(now));
    auto [fi, serr] = os::Lstat(s.File() + ".last-use");
    ASSERT_FALSE(serr);
    EXPECT_TRUE(fi->Mode().IsRegular());
#endif
}

TEST_F(TokenTest, SEC001_AServerWhoseStoreCantBeReadRefusesEveryTokenUntilItCan) {
    if (os::Geteuid() == 0) GTEST_SKIP() << "root reads files whatever their mode";
    TokenStore s(dir + "/tokens");
    auto t = ok(s.Create(Role::ci));
    ASSERT_FALSE(os::Chmod(s.File(), 0));
    std::vector<std::string> logged;
    Verifier v(s.File(), {.log = [&](const std::string& l) { logged.push_back(l); }, .now = {}});
    EXPECT_EQ(accepted(v, t.token), "refused");
    EXPECT_EQ(accepted(v, t.token), "refused");
    ASSERT_EQ(logged.size(), 1u);  // logged once, not on every request
    EXPECT_NE(logged[0].find("refusing every token"), std::string::npos) << logged[0];
    EXPECT_NE(logged[0].find(s.File()), std::string::npos) << logged[0];
    // Restoring its mode changes neither its contents nor its time.
    ASSERT_FALSE(os::Chmod(s.File(), 0600));
    EXPECT_EQ(accepted(v, t.token), "t-1 ci");
}

// SEC-001 rules 5 and 7, DIST-008: tokens of enrollment, in both stores of
// a cluster under the same id, with the machine that enrolled them.
TEST_F(TokenTest, SEC001_DIST008_EnrollmentCreatesOneTokenInBothStoresUnderTheNextIdNeitherHasUsed) {
    const std::string sched = dir + "/scheduler.tokens", cache = dir + "/cache.tokens";
    // jolt token used t-1 and t-2 on the scheduler, t-1 on the cache.
    ok(TokenStore(sched).Create(Role::ci));
    ok(TokenStore(sched).Create(Role::ci));
    ok(TokenStore(cache).Create(Role::ci));
    EnrolledTokens both(sched, cache);
    auto c = ok(both.Enroll(Role::worker, "w 1%"));
    EXPECT_EQ(c.info.id, "t-3");
    EXPECT_EQ(c.info.machine, std::optional<std::string>("w 1%"));
    EXPECT_TRUE(IsToken(c.token));
    // Valid on both, under the same id; the stores hold only its hash and
    // the machine name, escaped.
    Verifier vs(sched), vc(cache);
    EXPECT_EQ(accepted(vs, c.token), "t-3 worker");
    EXPECT_EQ(accepted(vc, c.token), "t-3 worker");
    vs.Flush();
    vc.Flush();
    EXPECT_EQ(read(sched).find(c.token), std::string::npos);
    EXPECT_NE(read(sched).find("machine w%201%25"), std::string::npos) << read(sched);
    EXPECT_EQ(perm(sched), 0600u);
    EXPECT_EQ(perm(cache), 0600u);
    // The next one of either store is after it.
    EXPECT_EQ(ok(TokenStore(cache).Create(Role::developer)).info.id, "t-4");
    EXPECT_EQ(ok(both.Enroll(Role::developer, "laptop")).info.id, "t-5");

    // jolt token list names the machine; jolt cluster tokens lists only
    // the enrolled tokens.
    auto listed = ok(TokenStore(sched).List());
    ASSERT_EQ(listed.size(), 4u);
    EXPECT_EQ(listed[2].machine, std::optional<std::string>("w 1%"));
    EXPECT_FALSE(listed[0].machine);
    auto enrolled = ok(both.List());
    ASSERT_EQ(enrolled.size(), 2u);
    EXPECT_EQ(enrolled[0].id, "t-3");
    EXPECT_EQ(enrolled[1].id, "t-5");
    EXPECT_EQ(enrolled[1].machine, std::optional<std::string>("laptop"));
    // Its last use is the later of the two servers'.
    EXPECT_TRUE(enrolled[0].last_use.has_value());
}

TEST_F(TokenTest, SEC001_DIST008_RevokingAnEnrolledTokenRefusesItOnBothStores) {
    const std::string sched = dir + "/scheduler.tokens", cache = dir + "/cache.tokens";
    EnrolledTokens both(sched, cache);
    auto laptop = ok(both.Enroll(Role::developer, "laptop"));
    auto desktop = ok(both.Enroll(Role::developer, "desktop"));
    auto other = ok(TokenStore(sched).Create(Role::ci));  // jolt token's
    ok(both.Revoke(laptop.info.id));
    Verifier vs(sched), vc(cache);
    EXPECT_EQ(accepted(vs, laptop.token), "refused");
    EXPECT_EQ(accepted(vc, laptop.token), "refused");
    EXPECT_EQ(accepted(vs, desktop.token), desktop.info.id + " developer");
    EXPECT_EQ(accepted(vc, desktop.token), desktop.info.id + " developer");
    auto left = ok(both.List());
    ASSERT_EQ(left.size(), 1u);
    EXPECT_EQ(left[0].machine, std::optional<std::string>("desktop"));
    // Again, or a token of jolt token, is an error naming the id.
    auto again = both.Revoke(laptop.info.id);
    ASSERT_TRUE(std::holds_alternative<StoreError>(again));
    EXPECT_NE(std::get<StoreError>(again).message.find(laptop.info.id), std::string::npos);
    auto notEnrolled = both.Revoke(other.info.id);
    ASSERT_TRUE(std::holds_alternative<StoreError>(notEnrolled));
    EXPECT_NE(std::get<StoreError>(notEnrolled).message.find("jolt token revoke"), std::string::npos);
    EXPECT_EQ(accepted(vs, other.token), other.info.id + " ci");
}

TEST_F(TokenTest, SEC001_DIST008_AnEnrollmentThatCantWriteTheSecondStoreLeavesTheFirstAsItWas) {
    const std::string sched = dir + "/scheduler.tokens";
    ok(TokenStore(sched).Create(Role::ci));
    const std::string before = read(sched);
    // The cache's store is in a directory that can't be created.
    ASSERT_FALSE(os::WriteFile(dir + "/file", "x", 0600));
    EnrolledTokens both(sched, dir + "/file/cache.tokens");
    EXPECT_TRUE(std::holds_alternative<StoreError>(both.Enroll(Role::worker, "w1")));
    EXPECT_EQ(read(sched), before);
}

TEST_F(TokenTest, SEC001_InitCreatesAnEmptyOwnerOnlyStoreOnce) {
    const std::string store = dir + "/new/tokens";
    EXPECT_FALSE(TokenStore(store).Init());
    EXPECT_EQ(perm(store), 0600u);
    EXPECT_TRUE(ok(TokenStore(store).List()).empty());
    auto c = ok(TokenStore(store).Create(Role::ci));
    EXPECT_FALSE(TokenStore(store).Init());  // keeps what it holds
    EXPECT_EQ(ok(TokenStore(store).List()).size(), 1u);
    (void)c;
}

// SEC-001 rules 4 and 5, DIST-008: an inspect token is enrolled in both
// stores like the others' tokens, and only by enrollment: jolt token create
// and import refuse --role inspect, naming the inspect join string.
TEST_F(TokenTest, SEC001_DIST008_AnInspectTokenIsEnrolledInBothStores) {
    const std::string sched = dir + "/scheduler.tokens", cache = dir + "/cache.tokens";
    EnrolledTokens both(sched, cache);
    auto c = ok(both.Enroll(Role::inspect, "ops"));
    Verifier vs(sched), vc(cache);
    EXPECT_EQ(accepted(vs, c.token), c.info.id + " inspect");
    EXPECT_EQ(accepted(vc, c.token), c.info.id + " inspect");
    EXPECT_NE(read(sched).find(" inspect "), std::string::npos) << read(sched);
    auto listed = ok(both.List());
    ASSERT_EQ(listed.size(), 1u);
    EXPECT_EQ(listed[0].role, Role::inspect);
    EXPECT_EQ(ParseRole("inspect"), std::optional(Role::inspect));
    EXPECT_EQ(RoleName(Role::inspect), "inspect");
}

TEST_F(TokenTest, SEC001_TokenCreateAndImportRefuseTheRoleInspect) {
    const std::string conf = dir + "/cache.conf";
    ASSERT_FALSE(os::WriteFile(conf,
                               "cache {\n  listen = \"127.0.0.1:0\"\n  storage = \"storage\"\n  certificate = \"c.pem\"\n  key = \"c.key\"\n"
                               "  token_store = \"tokens\"\n}\n",
                               0644));
    jolt::cli::TokenOptions o;
    o.config = conf;
    o.role = "inspect";
    Text out, err;
    EXPECT_EQ(jolt::cli::TokenCreate(o, out, err), 1);
    EXPECT_EQ(out.text, "");
    EXPECT_NE(err.text.find("inspect join string of jolt cluster init"), std::string::npos) << err.text;

    const std::string token = NewToken();
    std::istringstream in(token + "\n");
    o.in = &in;
    Text out2, err2;
    EXPECT_EQ(jolt::cli::TokenImport(o, out2, err2), 1);
    EXPECT_NE(err2.text.find("inspect join string of jolt cluster init"), std::string::npos) << err2.text;
    EXPECT_EQ((out2.text + err2.text).find(token), std::string::npos);
    // Nothing was added to the store.
    EXPECT_EQ(read(dir + "/tokens").find("inspect"), std::string::npos);

    // The other roles are still created.
    o.role = "ci";
    Text out3, err3;
    EXPECT_EQ(jolt::cli::TokenCreate(o, out3, err3), 0) << err3.text;
    EXPECT_TRUE(IsToken(out3.text.substr(0, out3.text.size() - 1))) << out3.text;
}

namespace {

// The scheduler's configuration in dir, whose token store is dir/tokens,
// holding three tokens and then token as t-4 with role; revoked if revoked.
std::string storeWithT4(const std::string& dir, const std::string& token, Role role, bool revoked) {
    const std::string conf = dir + "/scheduler.conf";
    EXPECT_FALSE(os::WriteFile(conf, "scheduler {\n  listen = \"127.0.0.1:0\"\n  certificate = \"c.pem\"\n  key = \"c.key\"\n  token_store = \"tokens\"\n}\n", 0644));
    TokenStore store(dir + "/tokens");
    for (int k = 0; k < 3; ++k) EXPECT_TRUE(std::holds_alternative<TokenStore::Created>(store.Create(Role::developer)));
    auto t4 = store.Import(role, token);
    EXPECT_TRUE(std::holds_alternative<TokenInfo>(t4));
    if (std::holds_alternative<TokenInfo>(t4)) {
        EXPECT_EQ(std::get<TokenInfo>(t4).id, "t-4");
    }
    if (revoked) {
        EXPECT_TRUE(std::holds_alternative<TokenInfo>(store.Revoke("t-4")));
    }
    return conf;
}

}  // namespace

TEST_F(TokenTest, SEC001_S14_ImportIfAbsentAcceptsATokenTheStoreAlreadyHoldsWithoutChangingIt) {
    for (bool revoked : {false, true}) {
        SCOPED_TRACE(revoked ? "revoked" : "not revoked");
        (void)os::RemoveAll(dir);
        ASSERT_FALSE(os::MkdirAll(dir + "/import", 0777));
        const std::string token = NewToken();
        const std::string conf = storeWithT4(dir, token, Role::worker, revoked);
        ASSERT_FALSE(os::WriteFile(dir + "/import/token", token, 0400));
        const std::string before = read(dir + "/tokens");
        jolt::cli::TokenOptions o;
        o.config = conf;
        o.role = "worker";
        o.file = dir + "/import/token";
        o.if_absent = true;
        Text out, err;
        EXPECT_EQ(jolt::cli::TokenImport(o, out, err), 0) << err.text;
        if (revoked) {
            EXPECT_NE(err.text.find("warning"), std::string::npos) << err.text;
            EXPECT_NE(err.text.find("t-4, which is revoked: it stays revoked"), std::string::npos) << err.text;
        } else {
            EXPECT_NE(out.text.find("as t-4 with role worker"), std::string::npos) << out.text;
        }
        EXPECT_EQ((out.text + err.text).find(token), std::string::npos);
        // The store is as it was: t-4, still revoked or not, and no other token.
        EXPECT_EQ(read(dir + "/tokens"), before);
        auto listed = ok(TokenStore(dir + "/tokens").List());
        EXPECT_EQ(listed.size(), revoked ? 3u : 4u);
        Verifier v(dir + "/tokens");
        EXPECT_EQ(accepted(v, token), revoked ? "refused" : "t-4 worker");
    }
}

TEST_F(TokenTest, SEC001_S15_ImportIfAbsentFailsForATokenTheStoreHoldsWithAnotherRole) {
    ASSERT_FALSE(os::MkdirAll(dir + "/import", 0777));
    const std::string token = NewToken();
    const std::string conf = storeWithT4(dir, token, Role::developer, false);
    // A trailing newline isn't part of the token.
    ASSERT_FALSE(os::WriteFile(dir + "/import/token", token + "\n", 0400));
    jolt::cli::TokenOptions o;
    o.config = conf;
    o.role = "ci";
    o.file = dir + "/import/token";
    o.if_absent = true;
    Text out, err;
    EXPECT_NE(jolt::cli::TokenImport(o, out, err), 0);
    EXPECT_NE(err.text.find("t-4 with the role developer, not ci"), std::string::npos) << err.text;
    EXPECT_EQ((out.text + err.text).find(token), std::string::npos);
    Verifier v(dir + "/tokens");
    EXPECT_EQ(accepted(v, token), "t-4 developer");
    // A token it doesn't hold is added, once.
    const std::string other = NewToken();
    ASSERT_FALSE(os::Remove(dir + "/import/token"));
    ASSERT_FALSE(os::WriteFile(dir + "/import/token", other, 0400));
    Text out2, err2;
    EXPECT_EQ(jolt::cli::TokenImport(o, out2, err2), 0) << err2.text;
    EXPECT_NE(out2.text.find("imported token t-5 with role ci"), std::string::npos) << out2.text;
    Text out3, err3;
    EXPECT_EQ(jolt::cli::TokenImport(o, out3, err3), 0) << err3.text;
    EXPECT_NE(out3.text.find("as t-5 with role ci"), std::string::npos) << out3.text;
    EXPECT_EQ(ok(TokenStore(dir + "/tokens").List()).size(), 5u);
}
