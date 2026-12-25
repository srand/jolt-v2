// Tests of the check jobs that jolt lsp runs in the background (DSL-044
// rule 11, IDE-001 rule 4): its diagnostics run no job, so a check that
// the server has no answer for is an information diagnostic at the call,
// until the check job that the server looks up or runs has its result.
#include "lsp/server.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/encoding/json.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <mutex>
#include <string>
#include <vector>

namespace {

namespace json = gopp::json;
using json::Value;
using namespace jolt::testing;

std::string dump(const Value& v) {
    auto [data, err] = json::Marshal(v);
    return err ? std::string() : std::string(gopp::asStringView(data));
}

const char* netBuild = R"(task net {
  use rule.cxx.library
  let epoll = cc.has_header("sys/epoll.h")
  cxx.sources = ["net.c"] + (epoll ? ["epoll.c"] : ["poll.c"])
  cxx.defines = epoll ? ["HAVE_EPOLL=1"] : []
  cxx.std     = "c++99"
}
)";

class LspChecksTest : public ::testing::Test {
protected:
    std::string ws, cache;
    gopp::sync::Mutex mu;
    std::vector<Value> emitted;  // what the server said between messages; with mu

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "lsp-checks-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        WriteFile(Join(ws, "jolt.workspace"), "workspace {\n  default_config = linux-amd64-gcc\n}\n\n"
                                              "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
        WriteFile(Join(ws, "net/jolt.build"), netBuild);
        WriteFile(Join(ws, "net/net.c"), "int net(void) { return 0; }\n");
        WriteFile(Join(ws, "net/epoll.c"), "int net_poll(void) { return 1; }\n");
        WriteFile(Join(ws, "net/poll.c"), "int net_poll(void) { return 2; }\n");
    }
    void TearDown() override {
        if (ws.empty()) return;
        MakeTreeWritable(Dir(ws));
        RemoveAll(Dir(ws));
    }

    // A server whose sessions use the test's local cache, and whose
    // notifications between messages are kept.
    void start(jolt::lsp::Server& s) {
        jolt::engine::SessionOptions base;
        base.cache_dir = cache;
        s.SetOptions(base);
        s.SetEmit([this](const Value& v) {
            std::lock_guard lock(mu);
            emitted.push_back(v);
        });
    }
    std::vector<Value> said() {
        std::lock_guard lock(mu);
        return emitted;
    }
    std::string uri() const { return "file://" + Join(ws, "net/jolt.build"); }
    Value document(const char* method, const std::string& text) const {
        Value::object doc{{"uri", gopp::string(uri())}, {"languageId", "jolt"}, {"version", 1}};
        Value::object params;
        if (std::string(method) == "textDocument/didOpen") {
            doc["text"] = gopp::string(text);
            params["textDocument"] = Value(doc);
        } else if (std::string(method) == "textDocument/didChange") {
            params["textDocument"] = Value(doc);
            params["contentChanges"] = Value(Value::array{Value(Value::object{{"text", gopp::string(text)}})});
        } else {
            params["textDocument"] = Value(doc);
        }
        return Value(Value::object{{"jsonrpc", "2.0"}, {"method", method}, {"params", Value(params)}});
    }
    // The messages of a publishDiagnostics notification with the severity.
    static std::vector<std::string> messages(const Value& published, int severity) {
        std::vector<std::string> out;
        for (const auto& d : published["params"]["diagnostics"].AsArray()) {
            if (static_cast<int>(d["severity"].AsNumber()) == severity) out.push_back(std::string(d["message"].AsString()));
        }
        return out;
    }
    static int lineOf(const Value& published, int severity) {
        for (const auto& d : published["params"]["diagnostics"].AsArray()) {
            if (static_cast<int>(d["severity"].AsNumber()) == severity) return static_cast<int>(d["range"]["start"]["line"].AsNumber());
        }
        return -1;
    }
    static bool anyHas(const std::vector<std::string>& texts, const std::string& part) {
        for (const auto& t : texts) {
            if (t.find(part) != std::string::npos) return true;
        }
        return false;
    }
    // The results of the check jobs in the local cache.
    std::vector<std::string> cachedResults() {
        std::vector<std::string> out;
        for (const auto& rel : WalkTree(cache)) {
            if (rel.ends_with("/files/result") && IsRegular(Join(cache, rel))) out.push_back(ReadFile(Join(cache, rel)));
        }
        return out;
    }
};

}  // namespace

TEST_F(LspChecksTest, DSL044_S10_TheLanguageServerRunsACheckInTheBackgroundAndThenReports) {
    jolt::lsp::Server s;
    start(s);
    auto out = s.Handle(document("textDocument/didOpen", netBuild));
    ASSERT_EQ(out.size(), 1u);
    // First the information diagnostic at the call, and nothing else of
    // the task.
    auto info = messages(out[0], 3);
    ASSERT_EQ(info.size(), 1u) << dump(out[0]);
    EXPECT_NE(info[0].find("cc.has_header(\"sys/epoll.h\") is running"), std::string::npos) << info[0];
    EXPECT_EQ(lineOf(out[0], 3), 2);
    EXPECT_TRUE(messages(out[0], 1).empty()) << dump(out[0]);
    // One check job runs, and its artifact is in the local cache.
    s.Wait();
    EXPECT_EQ(cachedResults(), std::vector<std::string>{"true\n"});
    // Then the evaluation error, without the information diagnostic.
    auto later = said();
    ASSERT_EQ(later.size(), 1u);
    EXPECT_EQ(std::string(later[0]["method"].AsString()), "textDocument/publishDiagnostics");
    EXPECT_EQ(std::string(later[0]["params"]["uri"].AsString()), uri());
    EXPECT_TRUE(messages(later[0], 3).empty()) << dump(later[0]);
    EXPECT_TRUE(anyHas(messages(later[0], 1), "c++99")) << dump(later[0]);
    // The server has the answer now: a change is evaluated with it.
    auto changed = s.Handle(document("textDocument/didChange", std::string(netBuild) + "\n"));
    ASSERT_EQ(changed.size(), 1u);
    EXPECT_TRUE(messages(changed[0], 3).empty());
    EXPECT_TRUE(anyHas(messages(changed[0], 1), "c++99"));
}

// Rule 11: the server uses the result the local cache has.
TEST_F(LspChecksTest, DSL044_TheServerUsesTheResultTheLocalCacheHas) {
    {
        jolt::lsp::Server first;
        start(first);
        first.Handle(document("textDocument/didOpen", netBuild));
        first.Wait();
    }
    ASSERT_EQ(cachedResults(), std::vector<std::string>{"true\n"});
    {
        std::lock_guard lock(mu);
        emitted.clear();
    }
    // Another server, which is told of a change only: it looks the check
    // up, runs nothing, and has its answer.
    jolt::lsp::Server s;
    start(s);
    const std::string plain = "task net {\n  use rule.cxx.library\n  cxx.sources = [\"net.c\"]\n}\n";
    auto opened = s.Handle(document("textDocument/didOpen", plain));
    ASSERT_EQ(opened.size(), 1u);
    EXPECT_TRUE(opened[0]["params"]["diagnostics"].AsArray().empty()) << dump(opened[0]);
    auto changed = s.Handle(document("textDocument/didChange", netBuild));
    ASSERT_EQ(changed.size(), 1u);
    EXPECT_TRUE(anyHas(messages(changed[0], 3), "has no result yet")) << dump(changed[0]);
    s.Wait();
    auto later = said();
    ASSERT_EQ(later.size(), 1u);
    EXPECT_TRUE(messages(later[0], 3).empty());
    EXPECT_TRUE(anyHas(messages(later[0], 1), "c++99"));
}

// Rule 11: a check runs when the document is opened or saved, not when it
// is changed.
TEST_F(LspChecksTest, DSL044_ACheckRunsWhenTheDocumentIsSavedNotWhenItIsChanged) {
    jolt::lsp::Server s;
    start(s);
    const std::string plain = "task net {\n  use rule.cxx.library\n  cxx.sources = [\"net.c\"]\n}\n";
    s.Handle(document("textDocument/didOpen", plain));
    auto changed = s.Handle(document("textDocument/didChange", netBuild));
    ASSERT_EQ(changed.size(), 1u);
    auto info = messages(changed[0], 3);
    ASSERT_EQ(info.size(), 1u);
    EXPECT_NE(info[0].find("has no result yet: saving the file or building the task runs it"), std::string::npos) << info[0];
    s.Wait();
    EXPECT_TRUE(cachedResults().empty());
    // Still without an answer, and without the task's other diagnostics.
    for (const auto& v : said()) {
        EXPECT_TRUE(messages(v, 1).empty());
        EXPECT_TRUE(anyHas(messages(v, 3), "has no result yet"));
    }
    auto saved = s.Handle(document("textDocument/didSave", {}));
    ASSERT_EQ(saved.size(), 1u);
    EXPECT_TRUE(anyHas(messages(saved[0], 3), "is running")) << dump(saved[0]);
    s.Wait();
    EXPECT_EQ(cachedResults(), std::vector<std::string>{"true\n"});
    auto later = said();
    ASSERT_FALSE(later.empty());
    EXPECT_TRUE(messages(later.back(), 3).empty());
    EXPECT_TRUE(anyHas(messages(later.back(), 1), "c++99"));
}

// Without somewhere to send its diagnostics the server runs no check job.
TEST_F(LspChecksTest, DSL044_AServerThatCantReportLaterRunsNoCheck) {
    jolt::lsp::Server s;
    jolt::engine::SessionOptions base;
    base.cache_dir = cache;
    s.SetOptions(base);
    auto out = s.Handle(document("textDocument/didOpen", netBuild));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_TRUE(anyHas(messages(out[0], 3), "has no result yet"));
    s.Wait();
    EXPECT_TRUE(cachedResults().empty());
}

// A document that is closed has its check jobs cancelled, and gets no
// diagnostics afterwards.
TEST_F(LspChecksTest, DSL044_ClosingTheDocumentCancelsItsChecks) {
    jolt::lsp::Server s;
    start(s);
    s.Handle(document("textDocument/didOpen", netBuild));
    s.Handle(document("textDocument/didClose", {}));
    s.Wait();
    EXPECT_TRUE(said().empty());
}
