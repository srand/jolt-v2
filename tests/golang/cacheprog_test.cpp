// Unit tests of Jolt's GOCACHEPROG (GO-001 rule 9, golang/cacheprog.hpp):
// go's requests on the helper's stdin, its responses on stdout, the
// read-only caches it serves in place and the job's own cache it puts to.
#include "golang/cacheprog.hpp"
#include "sandbox/helper.hpp"

#include <gopp/bytes.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/encoding/hex.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/os.hpp>
#include <gopp/strings.hpp>

#include <gtest/gtest.h>

#include <format>
#include <map>
#include <sstream>

using namespace jolt::golang;
using namespace jolt::testing;

namespace {

// An ID of 32 bytes, each b.
std::string id(unsigned char b) { return std::string(32, static_cast<char>(b)); }
std::string hexOf(const std::string& s) { return gopp::hex::EncodeToString(gopp::as_bytes(std::string_view(s))).str(); }
std::string b64(const std::string& s) { return gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view(s))).str(); }

class CacheProgTest : public ::testing::Test {
protected:
    std::string base, ro, own;

    void SetUp() override {
        base = Join(TempDir(), std::format("jolt-cacheprog-{}-{}", gopp::os::Getpid(), ::testing::UnitTest::GetInstance()->current_test_info()->name()));
        RemoveAll(base);
        ro = Join(base, "ro");
        own = Join(base, "own");
    }
    void TearDown() override {
        MakeTreeWritable(base);
        RemoveAll(base);
    }

    // An entry of cache dir, as go's DiskCache writes it: the action's
    // entry naming output, and output's file holding body.
    static void entry(const std::string& dir, const std::string& action, const std::string& output, const std::string& body, long long time,
                      long long size = -1) {
        const std::string a = hexOf(action), o = hexOf(output);
        ASSERT_TRUE(WriteFile(Join(dir, a.substr(0, 2), a + "-a"),
                              std::format("v1 {} {} {:>20} {:>20}\n", a, o, size < 0 ? static_cast<long long>(body.size()) : size, time)));
        ASSERT_TRUE(WriteFile(Join(dir, o.substr(0, 2), o + "-d"), body));
    }
    // An action's entry alone, naming an output another cache holds.
    static void entryOnly(const std::string& dir, const std::string& action, const std::string& output, long long size) {
        const std::string a = hexOf(action), o = hexOf(output);
        ASSERT_TRUE(WriteFile(Join(dir, a.substr(0, 2), a + "-a"), std::format("v1 {} {} {:>20} {:>20}\n", a, o, size, 7)));
    }
    // Makes everything below dir read-only, as a job sees its caches.
    static void readOnly(const std::string& dir) {
        for (const auto& rel : WalkTree(dir)) ASSERT_TRUE(Chmod(Join(dir, rel), IsDir(Join(dir, rel)) ? 0555 : 0444));
        ASSERT_TRUE(Chmod(dir, 0555));
    }
    // Each file below dir with its contents.
    static std::map<std::string, std::string> snapshot(const std::string& dir) {
        std::map<std::string, std::string> files;
        for (const auto& rel : WalkTree(dir)) files[rel] = IsDir(Join(dir, rel)) ? std::string("(dir)") : ReadFile(Join(dir, rel));
        return files;
    }

    std::string err;
    // The responses to the requests, one JSON object a line, and the
    // exit code.
    std::pair<std::vector<gopp::json::Value>, int> serve(const std::string& requests, std::vector<std::string> caches) {
        auto in = gopp::strings::NewReader(gopp::string(requests));
        gopp::bytes::Buffer out, errOut;
        int code = ServeCacheProg(*in, out, errOut, CacheProgOptions{std::move(caches), own});
        err = errOut.String().str();
        std::vector<gopp::json::Value> responses;
        std::istringstream lines(out.String().str());
        std::string line;
        while (std::getline(lines, line)) {
            gopp::json::Value v;
            EXPECT_FALSE(gopp::json::Unmarshal(std::string_view(line), &v)) << line;
            responses.push_back(std::move(v));
        }
        return {responses, code};
    }
    static std::string get(int n, const std::string& action) {
        return std::format("{{\"ID\":{},\"Command\":\"get\",\"ActionID\":\"{}\"}}\n\n", n, b64(action));
    }
    static std::string put(int n, const std::string& action, const std::string& output, const std::string& body) {
        // As go writes it: the request, an empty line, the body's line.
        std::string q = std::format("{{\"ID\":{},\"Command\":\"put\",\"ActionID\":\"{}\",\"OutputID\":\"{}\",\"BodySize\":{}}}\n\n", n, b64(action),
                                    b64(output), body.size());
        if (!body.empty()) q += "\"" + b64(body) + "\"\n";
        return q;
    }
    static std::string str(const gopp::json::Value& v) { return v.IsString() ? v.AsString().str() : std::string("(not a string)"); }
};

}  // namespace

// The handshake: the commands it knows, before any request.
TEST_F(CacheProgTest, GO001_Rule9_CacheProgFirstNamesTheCommandsItKnows) {
    auto [r, code] = serve("", {});
    EXPECT_EQ(code, 0) << err;
    ASSERT_EQ(r.size(), 1u);
    EXPECT_EQ(r[0]["ID"].AsNumber(), 0);
    ASSERT_TRUE(r[0]["KnownCommands"].IsArray());
    std::vector<std::string> known;
    for (const auto& c : r[0]["KnownCommands"].AsArray()) known.push_back(str(c));
    EXPECT_EQ(known, (std::vector<std::string>{"get", "put", "close"}));
}

// A get that a read-only cache holds is answered with its output in place:
// its output ID, size, time and the cache's own file, which stays as it was.
TEST_F(CacheProgTest, GO001_Rule9_AGetHitIsServedInPlaceFromAReadOnlyCache) {
    entry(ro, id(0x11), id(0x22), "hello", 1700000000123456789LL);
    readOnly(ro);
    const auto before = snapshot(ro);
    auto [r, code] = serve(get(1, id(0x11)), {ro});
    EXPECT_EQ(code, 0) << err;
    ASSERT_EQ(r.size(), 2u);
    EXPECT_EQ(r[1]["ID"].AsNumber(), 1);
    EXPECT_TRUE(r[1]["Miss"].IsNull());
    EXPECT_EQ(str(r[1]["OutputID"]), b64(id(0x22)));
    EXPECT_EQ(r[1]["Size"].AsNumber(), 5);
    EXPECT_EQ(str(r[1]["Time"]), "2023-11-14T22:13:20.123456789Z");
    EXPECT_EQ(str(r[1]["DiskPath"]), Join(ro, "22", hexOf(id(0x22)) + "-d"));
    EXPECT_EQ(snapshot(ro), before);
    EXPECT_FALSE(Exists(own));
}

// The caches are asked in order, and the job's own last; an action none
// holds, or whose output no cache holds of its size, is a miss. An
// entry's output may be in another cache: a go.depcache output has only
// the files it added to the go.stdcache's, which it started from.
TEST_F(CacheProgTest, GO001_Rule9_AGetMissesWhatNoCacheHoldsWhole) {
    const std::string second = Join(base, "ro2");
    entry(ro, id(0x11), id(0x22), "first", 1);
    entry(second, id(0x11), id(0x23), "second", 2);
    entry(second, id(0x12), id(0x24), "only in the second", 3);
    entry(ro, id(0x13), id(0x25), "short", 4, 99);  // a size its output hasn't
    entry(own, id(0x14), id(0x26), "own", 5);
    entryOnly(second, id(0x15), id(0x22), 5);  // its output "first", in ro
    readOnly(ro);
    readOnly(second);
    auto [r, code] = serve(get(1, id(0x11)) + get(2, id(0x12)) + get(3, id(0x13)) + get(4, id(0x14)) + get(5, id(0x99)) + get(6, id(0x15)), {ro, second});
    EXPECT_EQ(code, 0) << err;
    ASSERT_EQ(r.size(), 7u);
    EXPECT_EQ(str(r[1]["DiskPath"]), Join(ro, "22", hexOf(id(0x22)) + "-d"));
    EXPECT_EQ(str(r[2]["DiskPath"]), Join(second, "24", hexOf(id(0x24)) + "-d"));
    EXPECT_EQ(r[3]["Miss"], gopp::json::Value(true));
    EXPECT_TRUE(r[3]["DiskPath"].IsNull());
    EXPECT_EQ(str(r[4]["DiskPath"]), Join(own, "26", hexOf(id(0x26)) + "-d"));
    EXPECT_EQ(r[5]["ID"].AsNumber(), 5);
    EXPECT_EQ(r[5]["Miss"], gopp::json::Value(true));
    EXPECT_EQ(str(r[6]["DiskPath"]), Join(ro, "22", hexOf(id(0x22)) + "-d"));
    EXPECT_EQ(str(r[6]["OutputID"]), b64(id(0x22)));
}

// A put goes to the job's own cache, in go's layout, never to a read-only
// one, and a later get finds it there; an empty output has no body line.
TEST_F(CacheProgTest, GO001_Rule9_APutIsKeptInTheJobsOwnCacheAndFoundByALaterGet) {
    entry(ro, id(0x11), id(0x22), "hello", 1);
    readOnly(ro);
    const auto before = snapshot(ro);
    auto [r, code] = serve(put(1, id(0x31), id(0x32), "world") + get(2, id(0x31)) + put(3, id(0x33), id(0x34), "") + get(4, id(0x33)), {ro});
    EXPECT_EQ(code, 0) << err;
    ASSERT_EQ(r.size(), 5u);
    const std::string out = Join(own, "32", hexOf(id(0x32)) + "-d");
    EXPECT_EQ(r[1]["ID"].AsNumber(), 1);
    EXPECT_TRUE(r[1]["Err"].IsNull()) << str(r[1]["Err"]);
    EXPECT_EQ(str(r[1]["DiskPath"]), out);
    EXPECT_EQ(ReadFile(out), "world");
    const std::string a = ReadFile(Join(own, "31", hexOf(id(0x31)) + "-a"));
    EXPECT_TRUE(a.starts_with(std::format("v1 {} {} {:>20} ", hexOf(id(0x31)), hexOf(id(0x32)), 5))) << a;
    EXPECT_EQ(a.size(), 175u) << a;
    EXPECT_EQ(str(r[2]["DiskPath"]), out);
    EXPECT_EQ(str(r[2]["OutputID"]), b64(id(0x32)));
    EXPECT_EQ(r[2]["Size"].AsNumber(), 5);
    EXPECT_EQ(str(r[3]["DiskPath"]), Join(own, "34", hexOf(id(0x34)) + "-d"));
    EXPECT_EQ(ReadFile(Join(own, "34", hexOf(id(0x34)) + "-d")), "");
    EXPECT_EQ(str(r[4]["DiskPath"]), Join(own, "34", hexOf(id(0x34)) + "-d"));
    EXPECT_TRUE(r[4]["Size"].IsNull());  // 0, omitted as go omits it
    EXPECT_EQ(snapshot(ro), before);
}

// close is answered and ends it: what follows isn't read.
TEST_F(CacheProgTest, GO001_Rule9_CloseIsAnsweredAndEndsTheHelper) {
    auto [r, code] = serve(get(1, id(0x11)) + "{\"ID\":2,\"Command\":\"close\"}\n" + get(3, id(0x11)), {});
    EXPECT_EQ(code, 0) << err;
    ASSERT_EQ(r.size(), 3u);
    EXPECT_EQ(r[2]["ID"].AsNumber(), 2);
    EXPECT_TRUE(r[2]["Err"].IsNull());
    EXPECT_TRUE(r[2]["Miss"].IsNull());
}

// A command it doesn't know is an error of its request; a request that
// isn't JSON ends it with a message.
TEST_F(CacheProgTest, GO001_Rule9_AnUnknownCommandIsAnErrorAndBadInputEndsIt) {
    auto [r, code] = serve("{\"ID\":1,\"Command\":\"trim\"}\n", {});
    EXPECT_EQ(code, 0) << err;
    ASSERT_EQ(r.size(), 2u);
    EXPECT_NE(str(r[1]["Err"]).find("trim"), std::string::npos);
    auto [r2, code2] = serve("not json\n", {});
    EXPECT_EQ(code2, 1);
    EXPECT_NE(err.find("jolt-go cacheprog"), std::string::npos) << err;
}

// go has GOCACHEPROG from 1.24 on; the job's GOCACHE starts as a copy of
// the caches with an older go, or one whose version isn't a release's.
TEST(GO001, Rule9_GoHasCacheProgFrom1_24) {
    for (const char* v : {"1.24", "1.24.0", "1.24rc1", "1.26.8", "1.30.1", "2.0"}) EXPECT_TRUE(HasCacheProg(v)) << v;
    for (const char* v : {"1.23.4", "1.23", "1.21.0", "1.9", "", "devel", "1", "1.x"}) EXPECT_FALSE(HasCacheProg(v)) << v;
}
