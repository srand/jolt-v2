// Unit tests of the primitive http (DOWNLOAD-001): its field checks, its
// requests against a local HTTPS server, and unpacking.
#include "download/download.hpp"
#include "files/paths.hpp"
#include "download/compressed.hpp"
#include "sandbox/handler_gate.hpp"
#include "sandbox/helper.hpp"
#include "util/clock.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/archive/zip.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <map>

using namespace jolt;
using dsl::Value;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

std::string hexOf(const std::string& data) {
    auto sum = gopp::sha256::Sum256(data);
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (auto c : sum) {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

struct Entry {
    Entry(std::string n, std::string c, gopp::int64 m = 0644, gopp::byte t = gopp::tar::TypeReg, std::string l = {})
        : name(std::move(n)), content(std::move(c)), mode(m), type(t), link(std::move(l)) {}
    std::string name;
    std::string content;
    gopp::int64 mode;
    gopp::byte type;
    std::string link;
};

std::string tarOf(const std::vector<Entry>& entries, bool gz) {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    gopp::ptr<gopp::io::Writer> to = buf;
    gopp::ptr<gopp::gzip::Writer> zw;
    if (gz) {
        zw = gopp::gzip::NewWriter(buf);
        to = zw;
    }
    auto tw = tar::NewWriter(to);
    for (const auto& e : entries) {
        tar::Header h;
        h.Name = gopp::string(e.name);
        h.Typeflag = e.type;
        h.Mode = e.mode;
        h.Linkname = gopp::string(e.link);
        h.Size = e.type == tar::TypeReg ? static_cast<gopp::int64>(e.content.size()) : 0;
        EXPECT_FALSE(tw->WriteHeader(h));
        if (e.type == tar::TypeReg) {
            EXPECT_FALSE(gopp::io::WriteString(*tw, e.content).second);
        }
    }
    EXPECT_FALSE(tw->Close());
    if (zw) {
        EXPECT_FALSE(zw->Close());
    }
    return std::string(gopp::asStringView(buf->Bytes()));
}

std::string zipOf(const std::vector<Entry>& entries) {
    namespace zip = gopp::zip;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = zip::NewWriter(buf);
    for (const auto& e : entries) {
        zip::FileHeader fh;
        fh.Name = gopp::string(e.name);
        fh.Method = zip::Deflate;
        gopp::fs::FileMode mode(static_cast<gopp::uint32>(e.mode));
        if (e.type == gopp::tar::TypeSymlink) mode = mode | gopp::fs::ModeSymlink;
        fh.SetMode(mode);
        auto [w, err] = zw->CreateHeader(fh);
        EXPECT_FALSE(err);
        EXPECT_FALSE(gopp::io::WriteString(*w, e.type == gopp::tar::TypeSymlink ? e.link : e.content).second);
    }
    EXPECT_FALSE(zw->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

std::string readFile(const std::string& p) {
    auto [data, err] = gos::ReadFile(p);
    return std::string(gopp::asStringView(data));
}

bool executable(const std::string& p) {
    auto [fi, err] = gos::Stat(p);
    return !err && (fi->Mode() & gos::FileMode(0100));
}

// Whether p exists, following a symbolic link there.
bool exists(const std::string& p) { return !gos::Stat(p).second; }

bool isSymlink(const std::string& p) {
    auto [fi, err] = gos::Lstat(p);
    return !err && (fi->Mode() & gos::ModeSymlink);
}

// Whether p is a directory: following a link there, or not (Lstat).
bool isDirectory(const std::string& p) {
    auto [fi, err] = gos::Stat(p);
    return !err && fi->IsDir();
}
bool isOwnDirectory(const std::string& p) {
    auto [fi, err] = gos::Lstat(p);
    return !err && fi->IsDir();
}

// Whether the directory p holds nothing.
bool isEmpty(const std::string& p) {
    auto [entries, err] = gos::ReadDir(p);
    return !err && entries.empty();
}

std::string readLink(const std::string& p) { return jolt::paths::Readlink(p).first.str(); }

// What a tree holds, for a failure's message: each entry, its type and a
// link's target.
std::string listing(const std::string& root) {
    std::string out;
    (void)jolt::paths::WalkDir(root, [&](std::string_view p, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (err) {
            out += std::string(p) + ": " + std::string(err.Error().view()) + "\n";
            return nullptr;
        }
        out += std::string(p) + " " + std::string(d->Type().String().view());
        if (d->Type() & gopp::os::ModeSymlink) out += " -> " + readLink(std::string(p));
        out += "\n";
        return nullptr;
    });
    return out;
}

// The fields a task gives rule.http.get, for Check.
cxx::FieldValues getFields(const std::string& url, const std::string& sha256) {
    return {{"method", Value::String("GET")}, {"url", Value::String(url)}, {"sha256", Value::String(sha256)}};
}

download::Job checked(const cxx::FieldValues& f) {
    auto r = download::Check(f, "t");
    if (auto* e = std::get_if<download::FieldError>(&r)) {
        ADD_FAILURE() << e->message;
        return {};
    }
    return std::get<download::Job>(r);
}

std::optional<download::FieldError> errorOf(const cxx::FieldValues& f) {
    auto r = download::Check(f, "t");
    if (auto* e = std::get_if<download::FieldError>(&r)) return *e;
    return std::nullopt;
}

// A local HTTPS server whose handler the test sets, and a scratch directory.
class HttpPrimitiveTest : public ::testing::Test {
protected:
    gopp::ptr<gopp::httptest::Server> server;
    jolt::testing::HandlerGate gate;
    std::function<void(gopp::http::ResponseWriter&, gopp::http::Request&)> handler;
    std::atomic<int> requests{0};
    std::string dir;
    download::Options options;

    void SetUp() override {
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this, gate = gate](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            auto inside = gate.Enter();
            if (!inside) return;
            ++requests;
            handler(w, r);
        }));
        options.transport = server->Client().Transport;
        options.waits = {std::chrono::milliseconds(10), std::chrono::milliseconds(10), std::chrono::milliseconds(10)};
        options.idle = std::chrono::milliseconds(500);
        auto [home, set] = gos::LookupEnv("HOME");
        dir = filepath::Join(set ? home.str() : std::string("."), ".cache", "jolt-tests",
                             "download-" + std::to_string(gos::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name())
                  .str();
        (void)gos::RemoveAll(dir);
        ASSERT_FALSE(gos::MkdirAll(dir, 0777));
    }
    void TearDown() override {
        server->Close();
        gate.Close();
        (void)gos::RemoveAll(dir);
    }
    std::string url(const std::string& path) const { return server->URL.str() + path; }
    static void serve(gopp::http::ResponseWriter& w, const std::string& body) { gopp::io::WriteString(w, body); }
};

}  // namespace

// ---- field checks

TEST(DOWNLOAD001, S08_PlainHttpUrlIsAccepted) {
    auto j = checked(getFields("http://files.example/p.tar.gz", hexOf("x")));
    EXPECT_EQ(j.url, "http://files.example/p.tar.gz");
}

TEST(DOWNLOAD001, UrlMustBeAbsoluteHttpOrHttps) {
    for (const char* u : {"ftp://files.example/p.tar.gz", "files.example/p.tar.gz", "/p.tar.gz", "https:///p.tar.gz"}) {
        auto e = errorOf(getFields(u, hexOf("x")));
        ASSERT_TRUE(e) << u;
        EXPECT_EQ(e->field, "url");
        EXPECT_NE(e->message.find("\"t\""), std::string::npos) << e->message;
        EXPECT_NE(e->message.find(u), std::string::npos) << e->message;
    }
}

TEST(DOWNLOAD001, Sha256MustBe64LowerCaseHexCharacters) {
    std::string upper = hexOf("x");
    for (auto& c : upper) c = static_cast<char>(std::toupper(c));
    for (const std::string& s : {std::string("abc"), upper, hexOf("x") + "0"}) {
        auto e = errorOf(getFields("https://files.example/p.tar.gz", s));
        ASSERT_TRUE(e) << s;
        EXPECT_EQ(e->field, "sha256");
    }
}

TEST(DOWNLOAD001, S14_CredentialHeaderIsRejectedWithoutItsValue) {
    for (const char* h : {"authorization", "Proxy-Authorization", "COOKIE"}) {
        auto f = getFields("https://files.example/p.tar.gz", hexOf("x"));
        f["headers"] = Value::Map({{h, Value::String("Bearer abc")}});
        auto e = errorOf(f);
        ASSERT_TRUE(e) << h;
        EXPECT_EQ(e->field, h);
        EXPECT_NE(e->message.find(h), std::string::npos) << e->message;
        EXPECT_EQ(e->message.find("Bearer abc"), std::string::npos) << e->message;
    }
}

TEST(DOWNLOAD001, GetWithABodyIsAnError) {
    auto f = getFields("https://files.example/p.tar.gz", hexOf("x"));
    f["body"] = Value::String("x");
    auto e = errorOf(f);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "body");
}

TEST(DOWNLOAD001, StripMustBeNonNegativeAndOnlyWhenUnpacking) {
    auto f = getFields("https://files.example/p.tar.gz", hexOf("x"));
    f["strip"] = Value::Int(-1);
    ASSERT_TRUE(errorOf(f));
    EXPECT_EQ(errorOf(f)->field, "strip");
    f["strip"] = Value::Int(1);
    f["extract"] = Value::Bool(false);
    ASSERT_TRUE(errorOf(f));
    EXPECT_EQ(errorOf(f)->field, "strip");
}

TEST(DOWNLOAD001, FilenameDefaultsToTheLastSegmentOfThePath) {
    auto j = checked(getFields("https://files.example/a/b/p.tar.gz?x=1", hexOf("x")));
    EXPECT_EQ(j.filename, "p.tar.gz");
    auto f = getFields("https://files.example/", hexOf("x"));
    ASSERT_TRUE(errorOf(f));
    EXPECT_EQ(errorOf(f)->field, "filename");
    for (const char* bad : {".", "..", "a/b.tar", "a\\b.tar"}) {
        f = getFields("https://files.example/p.tar.gz", hexOf("x"));
        f["filename"] = Value::String(bad);
        ASSERT_TRUE(errorOf(f)) << bad;
        EXPECT_EQ(errorOf(f)->field, "filename");
    }
}

TEST(DOWNLOAD001, S11_UnpackingAnUnknownExtensionIsAnError) {
    auto e = errorOf(getFields("https://files.example/LICENSE", hexOf("x")));
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "filename");
    for (const char* s : {"LICENSE", ".tar", ".tar.gz", ".tgz", ".tar.xz", ".txz", ".tar.bz2", ".tbz2", ".tbz", ".tar.zst", ".tzst", ".tar.lz4", ".zip",
                          ".gz", ".xz", ".bz2", ".zst", ".lz4", "extract = false"}) {
        EXPECT_NE(e->message.find(s), std::string::npos) << s;
    }
    auto f = getFields("https://files.example/LICENSE", hexOf("x"));
    f["extract"] = Value::Bool(false);
    EXPECT_FALSE(errorOf(f));
}

// Rule 10: every archive and compressed-file extension can be unpacked;
// others, such as .lzma and .tar.lzma, are an evaluation error.
TEST(DOWNLOAD001, S19_S20_TheCompressedFormatsCanBeUnpacked) {
    for (const char* name : {"lib.tar.xz", "lib.txz", "lib.tar.bz2", "lib.tbz2", "lib.tbz", "lib.tar.zst", "lib.tzst", "lib.tar.lz4", "words.txt.gz",
                             "words.txt.xz", "words.txt.bz2", "words.txt.zst", "words.txt.lz4"}) {
        EXPECT_FALSE(errorOf(getFields(std::string("https://files.example/") + name, hexOf("x")))) << name;
    }
    for (const char* name : {"lib.tar.lzma", "words.lzma", "lib.tlz4", "x.7z"}) {
        EXPECT_TRUE(errorOf(getFields(std::string("https://files.example/") + name, hexOf("x")))) << name;
    }
}

TEST(DOWNLOAD001, OutputsAreTheTreeOrTheFile) {
    auto j = checked(getFields("https://files.example/p.tar.gz", hexOf("x")));
    EXPECT_EQ(download::Outputs(j), (std::vector<std::string>{"tree/"}));
    auto f = getFields("https://files.example/LICENSE", hexOf("x"));
    f["extract"] = Value::Bool(false);
    EXPECT_EQ(download::Outputs(checked(f)), (std::vector<std::string>{"file/LICENSE", "file/"}));
}

TEST(DOWNLOAD001, S13_InfluencesHoldTheRequestWithHeadersSortedByLowerCasedName) {
    auto f = getFields("https://files.example/r.zip", hexOf("x"));
    f["method"] = Value::String("POST");
    f["headers"] = Value::Map({{"X-B", Value::String("2")}, {"accept", Value::String("application/zip")}});
    f["body"] = Value::String("{\"week\": 47}");
    auto inf = download::Influences(checked(f));
    std::vector<std::vector<std::string>> want = {{"method", "POST"},
                                                  {"url", "https://files.example/r.zip"},
                                                  {"header", "accept", "application/zip"},
                                                  {"header", "x-b", "2"},
                                                  {"body", "{\"week\": 47}"},
                                                  {"redirect", "follow"},
                                                  {"sha256", hexOf("x")},
                                                  {"extract", "true"},
                                                  {"strip", "0"},
                                                  {"filename", "r.zip"}};
    EXPECT_EQ(inf, want);
    f["body"] = Value::String("{\"week\": 48}");
    EXPECT_NE(download::Influences(checked(f)), want);
}

// ---- requests

TEST_F(HttpPrimitiveTest, S01_TheBodyIsWrittenOnceItsHashMatches) {
    handler = [](auto& w, auto& r) {
        EXPECT_EQ(r.Method.str(), "GET");
        serve(w, "contents");
    };
    auto j = checked(getFields(url("/f.tar"), hexOf("contents")));
    EXPECT_FALSE(download::Fetch(j, filepath::Join(dir, "f.tar").str(), options));
    EXPECT_EQ(readFile(filepath::Join(dir, "f.tar").str()), "contents");
}

TEST_F(HttpPrimitiveTest, S03_AHashMismatchNamesTheUrlAndBothHashes) {
    handler = [](auto& w, auto&) { serve(w, "other"); };
    auto j = checked(getFields(url("/f.tar"), hexOf("contents")));
    auto e = download::Fetch(j, filepath::Join(dir, "f.tar").str(), options);
    ASSERT_TRUE(e);
    EXPECT_NE(e->find(url("/f.tar")), std::string::npos) << *e;
    EXPECT_NE(e->find(hexOf("contents")), std::string::npos) << *e;
    EXPECT_NE(e->find(hexOf("other")), std::string::npos) << *e;
    EXPECT_EQ(requests, 1);  // not retried
}

TEST_F(HttpPrimitiveTest, S04_AStatusThatIsntSuccessFailsWithoutRetrying) {
    handler = [](auto& w, auto&) { w.WriteHeader(404); };
    auto e = download::Fetch(checked(getFields(url("/f.tar"), hexOf("x"))), filepath::Join(dir, "f.tar").str(), options);
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("404"), std::string::npos) << *e;
    EXPECT_NE(e->find(url("/f.tar")), std::string::npos) << *e;
    EXPECT_EQ(requests, 1);
}

TEST_F(HttpPrimitiveTest, S05_A503IsRetried) {
    handler = [this](auto& w, auto&) {
        if (requests == 1) w.WriteHeader(503);
        else serve(w, "contents");
    };
    EXPECT_FALSE(download::Fetch(checked(getFields(url("/f.tar"), hexOf("contents"))), filepath::Join(dir, "f.tar").str(), options));
    EXPECT_EQ(requests, 2);
}

TEST_F(HttpPrimitiveTest, TransientFailuresAreRetriedThreeTimesThenNamed) {
    handler = [](auto& w, auto&) { w.WriteHeader(429); };
    auto e = download::Fetch(checked(getFields(url("/f.tar"), hexOf("x"))), filepath::Join(dir, "f.tar").str(), options);
    ASSERT_TRUE(e);
    EXPECT_EQ(requests, 4);
    EXPECT_NE(e->find("4 attempts"), std::string::npos) << *e;
    EXPECT_NE(e->find("429"), std::string::npos) << *e;
}

TEST_F(HttpPrimitiveTest, NoDataForTheIdleTimeFailsTheAttempt) {
    options.waits = {};
    options.idle = std::chrono::milliseconds(200);
    handler = [](auto& w, auto&) {
        w.Header().Set("Content-Length", "10");
        w.WriteHeader(200);
        gopp::io::WriteString(w, "abc");
        if (auto* f = dynamic_cast<gopp::http::Flusher*>(&w)) f->Flush();
        gopp::time::Sleep(std::chrono::milliseconds(1500));
    };
    auto e = download::Fetch(checked(getFields(url("/f.tar"), hexOf("x"))), filepath::Join(dir, "f.tar").str(), options);
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("no data for"), std::string::npos) << *e;
}

TEST_F(HttpPrimitiveTest, ENGINE003_AStoppedContextEndsTheBodysReadAtOnceWithoutRetrying) {
    // A body of 10 bytes that never comes whole, until the test ends.
    auto done = std::make_shared<std::atomic<bool>>(false);
    handler = [done](auto& w, auto&) {
        w.Header().Set("Content-Length", "10");
        w.WriteHeader(200);
        gopp::io::WriteString(w, "abc");
        if (auto* f = dynamic_cast<gopp::http::Flusher*>(&w)) f->Flush();
        for (int k = 0; k < 600 && !done->load(); ++k) gopp::time::Sleep(std::chrono::milliseconds(50));
    };
    options.idle = std::chrono::seconds(60);
    options.waits = {std::chrono::seconds(10)};
    auto [ctx, cancel] = gopp::context::WithCancel(gopp::context::Background());
    options.ctx = ctx;
    auto timer = gopp::time::AfterFunc(std::chrono::milliseconds(300), cancel);
    auto start = jolt::util::SteadyClock::now();
    auto e = download::Fetch(checked(getFields(url("/f.tar"), hexOf("x"))), filepath::Join(dir, "f.tar").str(), options);
    auto took = jolt::util::SteadyClock::now() - start;
    done->store(true);
    ASSERT_TRUE(e);
    EXPECT_LT(took, std::chrono::seconds(2)) << *e;
    EXPECT_EQ(requests, 1) << "no retry once stopped";
}

TEST_F(HttpPrimitiveTest, ENGINE003_AStoppedContextSendsNoRequest) {
    handler = [](auto& w, auto&) { serve(w, "x"); };
    auto [ctx, cancel] = gopp::context::WithCancel(gopp::context::Background());
    cancel();
    options.ctx = ctx;
    EXPECT_TRUE(download::Fetch(checked(getFields(url("/f.tar"), hexOf("x"))), filepath::Join(dir, "f.tar").str(), options));
    EXPECT_EQ(requests, 0);
}

TEST_F(HttpPrimitiveTest, S06_RedirectsAreFollowedRelativeOrAbsolute) {
    handler = [this](auto& w, auto& r) {
        std::string p = r.URL.Path.str();
        if (p == "/a/f.tar") {
            w.Header().Set("Location", "../b/f.tar");
            w.WriteHeader(302);
        } else if (p == "/b/f.tar") {
            w.Header().Set("Location", gopp::string(url("/c/f.tar")));
            w.WriteHeader(301);
        } else {
            serve(w, "contents");
        }
    };
    EXPECT_FALSE(download::Fetch(checked(getFields(url("/a/f.tar"), hexOf("contents"))), filepath::Join(dir, "f.tar").str(), options));
    EXPECT_EQ(requests, 3);
}

TEST_F(HttpPrimitiveTest, S07_WithRedirectErrorARedirectFails) {
    handler = [](auto& w, auto&) {
        w.Header().Set("Location", "https://mirror.example/p.tar.gz");
        w.WriteHeader(302);
    };
    auto f = getFields(url("/f.tar"), hexOf("x"));
    f["redirect"] = Value::String("error");
    auto e = download::Fetch(checked(f), filepath::Join(dir, "f.tar").str(), options);
    ASSERT_TRUE(e);
    for (const std::string& s : {url("/f.tar"), std::string("302"), std::string("https://mirror.example/p.tar.gz")}) EXPECT_NE(e->find(s), std::string::npos) << *e;
}

TEST_F(HttpPrimitiveTest, ElevenRedirectsAreTooMany) {
    handler = [](auto& w, auto&) {
        w.Header().Set("Location", "/again");
        w.WriteHeader(302);
    };
    auto e = download::Fetch(checked(getFields(url("/f.tar"), hexOf("x"))), filepath::Join(dir, "f.tar").str(), options);
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("more than 10 redirects"), std::string::npos) << *e;
    EXPECT_EQ(requests, 11);
}

TEST_F(HttpPrimitiveTest, ARedirectToAnotherSchemeFails) {
    handler = [](auto& w, auto&) {
        w.Header().Set("Location", "ftp://files.example/f.tar");
        w.WriteHeader(302);
    };
    auto e = download::Fetch(checked(getFields(url("/f.tar"), hexOf("x"))), filepath::Join(dir, "f.tar").str(), options);
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("ftp://files.example/f.tar"), std::string::npos) << *e;
}

TEST_F(HttpPrimitiveTest, S13_PostSendsItsHeadersAndBody) {
    std::string got, accept, method;
    handler = [&](auto& w, auto& r) {
        method = r.Method.str();
        accept = r.Header.Get("Accept").str();
        auto [b, err] = gopp::io::ReadAll(*r.Body);
        got = std::string(gopp::asStringView(b));
        serve(w, "report");
    };
    auto f = getFields(url("/report.zip"), hexOf("report"));
    f["method"] = Value::String("POST");
    f["headers"] = Value::Map({{"Accept", Value::String("application/zip")}});
    f["body"] = Value::String("{\"week\": 47}");
    EXPECT_FALSE(download::Fetch(checked(f), filepath::Join(dir, "report.zip").str(), options));
    EXPECT_EQ(method, "POST");
    EXPECT_EQ(accept, "application/zip");
    EXPECT_EQ(got, "{\"week\": 47}");
}

// ---- unpacking

TEST_F(HttpPrimitiveTest, S01_AGzipTarIsUnpackedWithStrip) {
    std::string data = tarOf({{"p-1/", "", 0755, gopp::tar::TypeDir}, {"p-1/CMakeLists.txt", "project(p)\n"}, {"p-1/src/a.c", "int a;\n"}, {"top", "x"}}, true);
    (void)gos::WriteFile(filepath::Join(dir, "p.tar.gz").str(), data, 0666);
    auto f = getFields("https://files.example/p.tar.gz", hexOf(data));
    f["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(f), filepath::Join(dir, "p.tar.gz").str(), filepath::Join(dir, "tree").str()));
    EXPECT_EQ(readFile(filepath::Join(dir, "tree/CMakeLists.txt").str()), "project(p)\n");
    EXPECT_EQ(readFile(filepath::Join(dir, "tree/src/a.c").str()), "int a;\n");
    EXPECT_FALSE(exists(filepath::Join(dir, "tree/top").str()));  // no more than strip parts: skipped
}

TEST_F(HttpPrimitiveTest, APlainTarAndAZipAreUnpacked) {
    std::string t = tarOf({{"a.txt", "tar"}}, false);
    (void)gos::WriteFile(filepath::Join(dir, "a.tar").str(), t, 0666);
    ASSERT_FALSE(download::Unpack(checked(getFields("https://files.example/a.tar", hexOf(t))), filepath::Join(dir, "a.tar").str(), filepath::Join(dir, "t").str()));
    EXPECT_EQ(readFile(filepath::Join(dir, "t/a.txt").str()), "tar");
    std::string z = zipOf({{"d/", "", 0755 | 0x80000000u}, {"d/b.txt", "zip"}});
    (void)gos::WriteFile(filepath::Join(dir, "b.zip").str(), z, 0666);
    ASSERT_FALSE(download::Unpack(checked(getFields("https://files.example/b.zip", hexOf(z))), filepath::Join(dir, "b.zip").str(), filepath::Join(dir, "z").str()));
    EXPECT_EQ(readFile(filepath::Join(dir, "z/d/b.txt").str()), "zip");
}

// S19: a tar archive compressed with xz, bzip2, zstd or lz4 is unpacked
// like a gzip-compressed one, with strip and executable bits.
TEST_F(HttpPrimitiveTest, S19_ACompressedTarIsUnpacked) {
    const std::string plain = tarOf({{"p-1/lib/a.c", "int a;\n"}, {"p-1/lib/b.c", "int b;\n"}, {"p-1/run.sh", "#!/bin/sh\n", 0755}}, false);
    for (std::string name : {"p.tar.xz", "p.txz", "p.tar.bz2", "p.tbz2", "p.tbz", "p.tar.zst", "p.tzst", "p.tar.lz4"}) {
        SCOPED_TRACE(name);
        const std::string data = jolt::testing::Compressed(plain, jolt::testing::CompressionOf(name));
        ASSERT_NE(data, plain);
        (void)gos::WriteFile(filepath::Join(dir, name).str(), data, 0666);
        auto f = getFields("https://files.example/" + name, hexOf(data));
        f["strip"] = Value::Int(1);
        const std::string tree = filepath::Join(dir, "tree-" + name).str();
        ASSERT_FALSE(download::Unpack(checked(f), filepath::Join(dir, name).str(), tree));
        EXPECT_EQ(readFile(filepath::Join(tree, "lib/a.c").str()), "int a;\n");
        EXPECT_EQ(readFile(filepath::Join(tree, "lib/b.c").str()), "int b;\n");
        EXPECT_EQ(executable(filepath::Join(tree, "run.sh").str()), jolt::testing::FilesCanBeExecutable);
        // Entries lists them, as DSL-024 reads a remote include.
        auto entries = download::Entries(checked(f), filepath::Join(dir, name).str());
        ASSERT_TRUE(std::get_if<std::vector<download::Entry>>(&entries));
        EXPECT_EQ(std::get<std::vector<download::Entry>>(entries).size(), 3u);
    }
}

// S20: a single compressed file is decompressed to tree/<name without the
// extension>; the longest extension decides, so a .tar.gz stays an archive.
TEST_F(HttpPrimitiveTest, S20_ASingleCompressedFileIsDecompressed) {
    const std::string words = "alpha\nbeta\ngamma\n";
    for (std::string ext : {"gz", "xz", "bz2", "zst", "lz4"}) {
        SCOPED_TRACE(ext);
        const std::string name = "words.txt." + ext;
        const std::string data = jolt::testing::Compressed(words, ext);
        (void)gos::WriteFile(filepath::Join(dir, name).str(), data, 0666);
        const std::string tree = filepath::Join(dir, "tree-" + ext).str();
        ASSERT_FALSE(download::Unpack(checked(getFields("https://files.example/" + name, hexOf(data))), filepath::Join(dir, name).str(), tree));
        EXPECT_EQ(readFile(filepath::Join(tree, "words.txt").str()), words);
        EXPECT_FALSE(executable(filepath::Join(tree, "words.txt").str()));
        EXPECT_FALSE(exists(filepath::Join(tree, name).str()));
    }
}

// S21: a file that isn't in the format of its extension fails, naming the
// format.
TEST_F(HttpPrimitiveTest, S21_AFileThatIsntInTheFormatOfItsExtensionFails) {
    const std::string gz = tarOf({{"lib/a.c", "int a;\n"}}, true);
    for (auto [name, format] : std::vector<std::pair<std::string, std::string>>{
             {"lib.tar.xz", "xz"}, {"lib.tar.bz2", "bzip2"}, {"lib.tar.zst", "zstd"}, {"lib.tar.lz4", "lz4"}, {"words.txt.xz", "xz"}, {"words.txt.zst", "zstd"}}) {
        SCOPED_TRACE(name);
        (void)gos::WriteFile(filepath::Join(dir, name).str(), gz, 0666);
        auto e = download::Unpack(checked(getFields("https://files.example/" + name, hexOf(gz))), filepath::Join(dir, name).str(), filepath::Join(dir, "t-" + name).str());
        ASSERT_TRUE(e);
        EXPECT_NE(e->find(format + "-compressed"), std::string::npos) << *e;
    }
    // A truncated stream fails too.
    const std::string xz = jolt::testing::Compressed(tarOf({{"lib/a.c", std::string(100000, 'a')}}, false), "xz");
    const std::string cut = xz.substr(0, xz.size() / 2);
    (void)gos::WriteFile(filepath::Join(dir, "cut.tar.xz").str(), cut, 0666);
    auto e = download::Unpack(checked(getFields("https://files.example/cut.tar.xz", hexOf(cut))), filepath::Join(dir, "cut.tar.xz").str(), filepath::Join(dir, "cut").str());
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("xz"), std::string::npos) << *e;
}

TEST_F(HttpPrimitiveTest, S16_ExecutableBitsSurvive) {
    std::string data = tarOf({{"p/autogen.sh", "#!/bin/sh\n", 0755}, {"p/README.md", "hi", 0644}}, true);
    (void)gos::WriteFile(filepath::Join(dir, "p.tar.gz").str(), data, 0666);
    auto f = getFields("https://files.example/p.tar.gz", hexOf(data));
    f["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(f), filepath::Join(dir, "p.tar.gz").str(), filepath::Join(dir, "tree").str()));
    EXPECT_EQ(executable(filepath::Join(dir, "tree/autogen.sh").str()), jolt::testing::FilesCanBeExecutable);
    EXPECT_FALSE(executable(filepath::Join(dir, "tree/README.md").str()));
    std::string z = zipOf({{"run.sh", "#!/bin/sh\n", 0755}, {"doc.txt", "d", 0644}});
    (void)gos::WriteFile(filepath::Join(dir, "z.zip").str(), z, 0666);
    ASSERT_FALSE(download::Unpack(checked(getFields("https://files.example/z.zip", hexOf(z))), filepath::Join(dir, "z.zip").str(), filepath::Join(dir, "z").str()));
    EXPECT_EQ(executable(filepath::Join(dir, "z/run.sh").str()), jolt::testing::FilesCanBeExecutable);
    EXPECT_FALSE(executable(filepath::Join(dir, "z/doc.txt").str()));
}

TEST_F(HttpPrimitiveTest, S12_EntriesThatLeaveTheTreeFail) {
    struct Case {
        std::vector<Entry> entries;
        std::string named;
    };
    std::vector<Case> cases = {
        {{{"p/../../etc/passwd", "x"}}, "p/../../etc/passwd"},
        {{{"/etc/passwd", "x"}}, "/etc/passwd"},
        // An absolute target is counted from tree/ (CACHE-004), so only one
        // that climbs above it leaves the tree.
        {{{"p/l", "", 0777, gopp::tar::TypeSymlink, "/../../etc/passwd"}}, "p/l"},
        {{{"p/l", "", 0777, gopp::tar::TypeSymlink, "../../x"}}, "p/l"},
        {{{"p/h", "", 0644, gopp::tar::TypeLink, "../x"}}, "p/h"},
        {{{"p/dev", "", 0644, gopp::tar::TypeChar}}, "p/dev"},
        {{{"p/fifo", "", 0644, gopp::tar::TypeFifo}}, "p/fifo"},
    };
    int k = 0;
    for (const auto& c : cases) {
        std::string data = tarOf(c.entries, false);
        std::string file = filepath::Join(dir, std::to_string(k) + ".tar").str();
        (void)gos::WriteFile(file, data, 0666);
        auto f = getFields("https://files.example/a.tar", hexOf(data));
        f["strip"] = Value::Int(1);
        auto e = download::Unpack(checked(f), file, filepath::Join(dir, "t" + std::to_string(k++)).str());
        ASSERT_TRUE(e) << c.named;
        EXPECT_NE(e->find(c.named), std::string::npos) << *e;
    }
}

// Symbolic links stay links with the archive's targets (CACHE-004); hard
// links become copies.
TEST_F(HttpPrimitiveTest, CACHE004_S08_SymbolicLinksStayLinksAndHardLinksBecomeCopies) {
    std::string data = tarOf({{"p/real/f.txt", "content", 0755},
                              {"p/file-link", "", 0777, gopp::tar::TypeSymlink, "real/f.txt"},
                              {"p/dir-link", "", 0777, gopp::tar::TypeSymlink, "real"},
                              {"p/chain", "", 0777, gopp::tar::TypeSymlink, "file-link"},
                              {"p/hard", "", 0644, gopp::tar::TypeLink, "p/real/f.txt"}},
                             false);
    (void)gos::WriteFile(filepath::Join(dir, "p.tar").str(), data, 0666);
    auto f = getFields("https://files.example/p.tar", hexOf(data));
    f["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(f), filepath::Join(dir, "p.tar").str(), filepath::Join(dir, "tree").str()));
    for (const auto& [p, target] : std::vector<std::pair<std::string, std::string>>{{"file-link", "real/f.txt"}, {"dir-link", "real"}, {"chain", "file-link"}}) {
        ASSERT_TRUE(isSymlink(filepath::Join(dir, "tree", p).str())) << p;
        EXPECT_EQ(readLink(filepath::Join(dir, "tree", p).str()), std::string(target)) << p;
    }
    for (const char* p : {"file-link", "dir-link/f.txt", "chain", "hard"}) EXPECT_EQ(readFile(filepath::Join(dir, "tree", p).str()), "content") << p;
    EXPECT_FALSE(isSymlink(filepath::Join(dir, "tree/hard").str()));
    EXPECT_EQ(executable(filepath::Join(dir, "tree/file-link").str()), jolt::testing::FilesCanBeExecutable);
}

// An archive's empty directories stay in tree/, empty (CACHE-005), in a
// tar and a zip; a link may name one.
TEST_F(HttpPrimitiveTest, CACHE005_S05_UnpackingKeepsAnArchivesEmptyDirectories) {
    std::string data = tarOf({{"p/bin/busybox", "busybox", 0755},
                              {"p/proc/", "", 0755, gopp::tar::TypeDir},
                              {"p/usr/lib/", "", 0755, gopp::tar::TypeDir},
                              {"p/lib", "", 0777, gopp::tar::TypeSymlink, "usr/lib"}},
                             true);
    (void)gos::WriteFile(filepath::Join(dir, "p.tar.gz").str(), data, 0666);
    auto f = getFields("https://files.example/p.tar.gz", hexOf(data));
    f["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(f), filepath::Join(dir, "p.tar.gz").str(), filepath::Join(dir, "tree").str()));
    for (const char* d : {"proc", "usr/lib"}) {
        EXPECT_TRUE(isOwnDirectory(filepath::Join(dir, "tree", d).str())) << d;
        EXPECT_TRUE(isEmpty(filepath::Join(dir, "tree", d).str())) << d;
    }
    EXPECT_EQ(readLink(filepath::Join(dir, "tree/lib").str()), std::string("usr/lib"));

    std::string z = zipOf({{"p/bin/busybox", "busybox", 0755}, {"p/proc/", "", 0755}});
    (void)gos::WriteFile(filepath::Join(dir, "p.zip").str(), z, 0666);
    auto zf = getFields("https://files.example/p.zip", hexOf(z));
    zf["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(zf), filepath::Join(dir, "p.zip").str(), filepath::Join(dir, "ztree").str()));
    EXPECT_TRUE(isDirectory(filepath::Join(dir, "ztree/proc").str()));
    EXPECT_TRUE(isEmpty(filepath::Join(dir, "ztree/proc").str()));
}

TEST_F(HttpPrimitiveTest, CACHE004_S08_AZipsSymbolicLinksStayLinks) {
    std::string data = zipOf({{"p/real.txt", "content", 0644}, {"p/link", "", 0777, gopp::tar::TypeSymlink, "real.txt"}});
    (void)gos::WriteFile(filepath::Join(dir, "p.zip").str(), data, 0666);
    auto f = getFields("https://files.example/p.zip", hexOf(data));
    f["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(f), filepath::Join(dir, "p.zip").str(), filepath::Join(dir, "tree").str()));
    ASSERT_TRUE(isSymlink(filepath::Join(dir, "tree/link").str()));
    EXPECT_EQ(readLink(filepath::Join(dir, "tree/link").str()), std::string("real.txt"));
}

// An absolute target is rewritten as the relative target of the same path
// counted from tree/ (CACHE-004), after strip, in a tar and a zip.
TEST_F(HttpPrimitiveTest, CACHE004_S11_AnAbsoluteLinkIsRewrittenAsRelative) {
    std::string data = tarOf({{"p/bin/busybox", "busybox", 0755},
                              {"p/usr/lib/libc.so", "libc", 0644},
                              {"p/bin/sh", "", 0777, gopp::tar::TypeSymlink, "/bin/busybox"},
                              {"p/lib", "", 0777, gopp::tar::TypeSymlink, "/usr/lib"},
                              {"p/usr/sbin/sh", "", 0777, gopp::tar::TypeSymlink, "/bin/busybox"}},
                             false);
    (void)gos::WriteFile(filepath::Join(dir, "p.tar").str(), data, 0666);
    auto f = getFields("https://files.example/p.tar", hexOf(data));
    f["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(f), filepath::Join(dir, "p.tar").str(), filepath::Join(dir, "tree").str()));
    for (const auto& [p, target] : std::vector<std::pair<std::string, std::string>>{{"bin/sh", "busybox"}, {"lib", "usr/lib"}, {"usr/sbin/sh", "../../bin/busybox"}}) {
        ASSERT_TRUE(isSymlink(filepath::Join(dir, "tree", p).str())) << p;
        EXPECT_EQ(readLink(filepath::Join(dir, "tree", p).str()), std::string(target)) << p;
    }
    EXPECT_EQ(readFile(filepath::Join(dir, "tree/lib/libc.so").str()), "libc");

    std::string z = zipOf({{"p/bin/busybox", "busybox", 0755}, {"p/bin/sh", "", 0777, gopp::tar::TypeSymlink, "/bin/busybox"}});
    (void)gos::WriteFile(filepath::Join(dir, "p.zip").str(), z, 0666);
    auto zf = getFields("https://files.example/p.zip", hexOf(z));
    zf["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(zf), filepath::Join(dir, "p.zip").str(), filepath::Join(dir, "ztree").str()));
    EXPECT_EQ(readLink(filepath::Join(dir, "ztree/bin/sh").str()), std::string("busybox"));
}

// Rewritten, an absolute link still meets the target rule: one that names
// nothing in the tree fails, naming the link; nothing is followed outside.
TEST_F(HttpPrimitiveTest, CACHE004_S11_ARewrittenLinkThatNamesNothingFails) {
    std::string data = tarOf({{"p/l", "", 0777, gopp::tar::TypeSymlink, "/etc/passwd"}}, false);
    (void)gos::WriteFile(filepath::Join(dir, "p.tar").str(), data, 0666);
    auto f = getFields("https://files.example/p.tar", hexOf(data));
    f["strip"] = Value::Int(1);
    auto e = download::Unpack(checked(f), filepath::Join(dir, "p.tar").str(), filepath::Join(dir, "tree").str());
    ASSERT_TRUE(e) << listing(filepath::Join(dir, "tree").str());
    EXPECT_NE(e->find("\"l\""), std::string::npos) << *e;
    EXPECT_NE(e->find("names nothing"), std::string::npos) << *e;
}

TEST_F(HttpPrimitiveTest, CACHE004_ALinkToALinkThatLeavesTheTreeOrACycleFails) {
    for (const auto& entries : std::vector<std::vector<Entry>>{{{"l", "", 0777, gopp::tar::TypeSymlink, "m"}, {"m", "", 0777, gopp::tar::TypeSymlink, "l"}}}) {
        std::string data = tarOf(entries, false);
        (void)gos::WriteFile(filepath::Join(dir, "c.tar").str(), data, 0666);
        auto e = download::Unpack(checked(getFields("https://files.example/c.tar", hexOf(data))), filepath::Join(dir, "c.tar").str(), filepath::Join(dir, "cycle").str());
        ASSERT_TRUE(e);
        EXPECT_NE(e->find("names nothing"), std::string::npos) << *e;
    }
}

TEST_F(HttpPrimitiveTest, ALinkToNothingInTheArchiveFails) {
    std::string data = tarOf({{"l", "", 0777, gopp::tar::TypeSymlink, "missing"}}, false);
    (void)gos::WriteFile(filepath::Join(dir, "p.tar").str(), data, 0666);
    auto e = download::Unpack(checked(getFields("https://files.example/p.tar", hexOf(data))), filepath::Join(dir, "p.tar").str(), filepath::Join(dir, "tree").str());
    ASSERT_TRUE(e) << listing(filepath::Join(dir, "tree").str());
    EXPECT_NE(e->find("\"l\""), std::string::npos) << *e;
}

TEST_F(HttpPrimitiveTest, AFileThatIsntAnArchiveFails) {
    (void)gos::WriteFile(filepath::Join(dir, "p.tar.gz").str(), "not gzip", 0666);
    auto e = download::Unpack(checked(getFields("https://files.example/p.tar.gz", hexOf("not gzip"))), filepath::Join(dir, "p.tar.gz").str(), filepath::Join(dir, "tree").str());
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("gzip"), std::string::npos) << *e;
}
