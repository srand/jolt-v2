// Unit tests of the primitive http (DOWNLOAD-001): its field checks, its
// requests against a local HTTPS server, and unpacking.
#include "download/download.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/archive/zip.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <unistd.h>

using namespace jolt;
using dsl::Value;
namespace fs = std::filesystem;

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

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool executable(const fs::path& p) { return (fs::status(p).permissions() & fs::perms::owner_exec) != fs::perms::none; }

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
    std::function<void(gopp::http::ResponseWriter&, gopp::http::Request&)> handler;
    std::atomic<int> requests{0};
    fs::path dir;
    download::Options options;

    void SetUp() override {
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            ++requests;
            handler(w, r);
        }));
        options.transport = server->Client().Transport;
        options.waits = {std::chrono::milliseconds(10), std::chrono::milliseconds(10), std::chrono::milliseconds(10)};
        options.idle = std::chrono::milliseconds(500);
        const char* home = std::getenv("HOME");
        dir = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
              ("download-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir);
        fs::create_directories(dir);
    }
    void TearDown() override {
        server->Close();
        std::error_code ec;
        fs::remove_all(dir, ec);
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
    for (const char* s : {"LICENSE", ".tar", ".tar.gz", ".tgz", ".zip", "extract = false"}) EXPECT_NE(e->message.find(s), std::string::npos) << s;
    auto f = getFields("https://files.example/LICENSE", hexOf("x"));
    f["extract"] = Value::Bool(false);
    EXPECT_FALSE(errorOf(f));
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
    EXPECT_FALSE(download::Fetch(j, dir / "f.tar", options));
    EXPECT_EQ(readFile(dir / "f.tar"), "contents");
}

TEST_F(HttpPrimitiveTest, S03_AHashMismatchNamesTheUrlAndBothHashes) {
    handler = [](auto& w, auto&) { serve(w, "other"); };
    auto j = checked(getFields(url("/f.tar"), hexOf("contents")));
    auto e = download::Fetch(j, dir / "f.tar", options);
    ASSERT_TRUE(e);
    EXPECT_NE(e->find(url("/f.tar")), std::string::npos) << *e;
    EXPECT_NE(e->find(hexOf("contents")), std::string::npos) << *e;
    EXPECT_NE(e->find(hexOf("other")), std::string::npos) << *e;
    EXPECT_EQ(requests, 1);  // not retried
}

TEST_F(HttpPrimitiveTest, S04_AStatusThatIsntSuccessFailsWithoutRetrying) {
    handler = [](auto& w, auto&) { w.WriteHeader(404); };
    auto e = download::Fetch(checked(getFields(url("/f.tar"), hexOf("x"))), dir / "f.tar", options);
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
    EXPECT_FALSE(download::Fetch(checked(getFields(url("/f.tar"), hexOf("contents"))), dir / "f.tar", options));
    EXPECT_EQ(requests, 2);
}

TEST_F(HttpPrimitiveTest, TransientFailuresAreRetriedThreeTimesThenNamed) {
    handler = [](auto& w, auto&) { w.WriteHeader(429); };
    auto e = download::Fetch(checked(getFields(url("/f.tar"), hexOf("x"))), dir / "f.tar", options);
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
    auto e = download::Fetch(checked(getFields(url("/f.tar"), hexOf("x"))), dir / "f.tar", options);
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("no data for"), std::string::npos) << *e;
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
    EXPECT_FALSE(download::Fetch(checked(getFields(url("/a/f.tar"), hexOf("contents"))), dir / "f.tar", options));
    EXPECT_EQ(requests, 3);
}

TEST_F(HttpPrimitiveTest, S07_WithRedirectErrorARedirectFails) {
    handler = [](auto& w, auto&) {
        w.Header().Set("Location", "https://mirror.example/p.tar.gz");
        w.WriteHeader(302);
    };
    auto f = getFields(url("/f.tar"), hexOf("x"));
    f["redirect"] = Value::String("error");
    auto e = download::Fetch(checked(f), dir / "f.tar", options);
    ASSERT_TRUE(e);
    for (const std::string& s : {url("/f.tar"), std::string("302"), std::string("https://mirror.example/p.tar.gz")}) EXPECT_NE(e->find(s), std::string::npos) << *e;
}

TEST_F(HttpPrimitiveTest, ElevenRedirectsAreTooMany) {
    handler = [](auto& w, auto&) {
        w.Header().Set("Location", "/again");
        w.WriteHeader(302);
    };
    auto e = download::Fetch(checked(getFields(url("/f.tar"), hexOf("x"))), dir / "f.tar", options);
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("more than 10 redirects"), std::string::npos) << *e;
    EXPECT_EQ(requests, 11);
}

TEST_F(HttpPrimitiveTest, ARedirectToAnotherSchemeFails) {
    handler = [](auto& w, auto&) {
        w.Header().Set("Location", "ftp://files.example/f.tar");
        w.WriteHeader(302);
    };
    auto e = download::Fetch(checked(getFields(url("/f.tar"), hexOf("x"))), dir / "f.tar", options);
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
    EXPECT_FALSE(download::Fetch(checked(f), dir / "report.zip", options));
    EXPECT_EQ(method, "POST");
    EXPECT_EQ(accept, "application/zip");
    EXPECT_EQ(got, "{\"week\": 47}");
}

// ---- unpacking

TEST_F(HttpPrimitiveTest, S01_AGzipTarIsUnpackedWithStrip) {
    std::string data = tarOf({{"p-1/", "", 0755, gopp::tar::TypeDir}, {"p-1/CMakeLists.txt", "project(p)\n"}, {"p-1/src/a.c", "int a;\n"}, {"top", "x"}}, true);
    std::ofstream(dir / "p.tar.gz", std::ios::binary) << data;
    auto f = getFields("https://files.example/p.tar.gz", hexOf(data));
    f["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(f), dir / "p.tar.gz", dir / "tree"));
    EXPECT_EQ(readFile(dir / "tree/CMakeLists.txt"), "project(p)\n");
    EXPECT_EQ(readFile(dir / "tree/src/a.c"), "int a;\n");
    EXPECT_FALSE(fs::exists(dir / "tree/top"));  // no more than strip parts: skipped
}

TEST_F(HttpPrimitiveTest, APlainTarAndAZipAreUnpacked) {
    std::string t = tarOf({{"a.txt", "tar"}}, false);
    std::ofstream(dir / "a.tar", std::ios::binary) << t;
    ASSERT_FALSE(download::Unpack(checked(getFields("https://files.example/a.tar", hexOf(t))), dir / "a.tar", dir / "t"));
    EXPECT_EQ(readFile(dir / "t/a.txt"), "tar");
    std::string z = zipOf({{"d/", "", 0755 | 0x80000000u}, {"d/b.txt", "zip"}});
    std::ofstream(dir / "b.zip", std::ios::binary) << z;
    ASSERT_FALSE(download::Unpack(checked(getFields("https://files.example/b.zip", hexOf(z))), dir / "b.zip", dir / "z"));
    EXPECT_EQ(readFile(dir / "z/d/b.txt"), "zip");
}

TEST_F(HttpPrimitiveTest, S16_ExecutableBitsSurvive) {
    std::string data = tarOf({{"p/autogen.sh", "#!/bin/sh\n", 0755}, {"p/README.md", "hi", 0644}}, true);
    std::ofstream(dir / "p.tar.gz", std::ios::binary) << data;
    auto f = getFields("https://files.example/p.tar.gz", hexOf(data));
    f["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(f), dir / "p.tar.gz", dir / "tree"));
    EXPECT_TRUE(executable(dir / "tree/autogen.sh"));
    EXPECT_FALSE(executable(dir / "tree/README.md"));
    std::string z = zipOf({{"run.sh", "#!/bin/sh\n", 0755}, {"doc.txt", "d", 0644}});
    std::ofstream(dir / "z.zip", std::ios::binary) << z;
    ASSERT_FALSE(download::Unpack(checked(getFields("https://files.example/z.zip", hexOf(z))), dir / "z.zip", dir / "z"));
    EXPECT_TRUE(executable(dir / "z/run.sh"));
    EXPECT_FALSE(executable(dir / "z/doc.txt"));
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
        fs::path file = dir / (std::to_string(k) + ".tar");
        std::ofstream(file, std::ios::binary) << data;
        auto f = getFields("https://files.example/a.tar", hexOf(data));
        f["strip"] = Value::Int(1);
        auto e = download::Unpack(checked(f), file, dir / ("t" + std::to_string(k++)));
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
    std::ofstream(dir / "p.tar", std::ios::binary) << data;
    auto f = getFields("https://files.example/p.tar", hexOf(data));
    f["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(f), dir / "p.tar", dir / "tree"));
    for (const auto& [p, target] : std::vector<std::pair<std::string, std::string>>{{"file-link", "real/f.txt"}, {"dir-link", "real"}, {"chain", "file-link"}}) {
        ASSERT_TRUE(fs::is_symlink(dir / "tree" / p)) << p;
        EXPECT_EQ(fs::read_symlink(dir / "tree" / p), fs::path(target)) << p;
    }
    for (const char* p : {"file-link", "dir-link/f.txt", "chain", "hard"}) EXPECT_EQ(readFile(dir / "tree" / p), "content") << p;
    EXPECT_FALSE(fs::is_symlink(dir / "tree/hard"));
    EXPECT_TRUE(executable(dir / "tree/file-link"));
}

// An archive's empty directories stay in tree/, empty (CACHE-005), in a
// tar and a zip; a link may name one.
TEST_F(HttpPrimitiveTest, CACHE005_S05_UnpackingKeepsAnArchivesEmptyDirectories) {
    std::string data = tarOf({{"p/bin/busybox", "busybox", 0755},
                              {"p/proc/", "", 0755, gopp::tar::TypeDir},
                              {"p/usr/lib/", "", 0755, gopp::tar::TypeDir},
                              {"p/lib", "", 0777, gopp::tar::TypeSymlink, "usr/lib"}},
                             true);
    std::ofstream(dir / "p.tar.gz", std::ios::binary) << data;
    auto f = getFields("https://files.example/p.tar.gz", hexOf(data));
    f["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(f), dir / "p.tar.gz", dir / "tree"));
    for (const char* d : {"proc", "usr/lib"}) {
        EXPECT_TRUE(fs::is_directory(fs::symlink_status(dir / "tree" / d))) << d;
        EXPECT_TRUE(fs::is_empty(dir / "tree" / d)) << d;
    }
    EXPECT_EQ(fs::read_symlink(dir / "tree/lib"), fs::path("usr/lib"));

    std::string z = zipOf({{"p/bin/busybox", "busybox", 0755}, {"p/proc/", "", 0755}});
    std::ofstream(dir / "p.zip", std::ios::binary) << z;
    auto zf = getFields("https://files.example/p.zip", hexOf(z));
    zf["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(zf), dir / "p.zip", dir / "ztree"));
    EXPECT_TRUE(fs::is_directory(dir / "ztree/proc"));
    EXPECT_TRUE(fs::is_empty(dir / "ztree/proc"));
}

TEST_F(HttpPrimitiveTest, CACHE004_S08_AZipsSymbolicLinksStayLinks) {
    std::string data = zipOf({{"p/real.txt", "content", 0644}, {"p/link", "", 0777, gopp::tar::TypeSymlink, "real.txt"}});
    std::ofstream(dir / "p.zip", std::ios::binary) << data;
    auto f = getFields("https://files.example/p.zip", hexOf(data));
    f["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(f), dir / "p.zip", dir / "tree"));
    ASSERT_TRUE(fs::is_symlink(dir / "tree/link"));
    EXPECT_EQ(fs::read_symlink(dir / "tree/link"), fs::path("real.txt"));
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
    std::ofstream(dir / "p.tar", std::ios::binary) << data;
    auto f = getFields("https://files.example/p.tar", hexOf(data));
    f["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(f), dir / "p.tar", dir / "tree"));
    for (const auto& [p, target] : std::vector<std::pair<std::string, std::string>>{{"bin/sh", "busybox"}, {"lib", "usr/lib"}, {"usr/sbin/sh", "../../bin/busybox"}}) {
        ASSERT_TRUE(fs::is_symlink(dir / "tree" / p)) << p;
        EXPECT_EQ(fs::read_symlink(dir / "tree" / p), fs::path(target)) << p;
    }
    EXPECT_EQ(readFile(dir / "tree/lib/libc.so"), "libc");

    std::string z = zipOf({{"p/bin/busybox", "busybox", 0755}, {"p/bin/sh", "", 0777, gopp::tar::TypeSymlink, "/bin/busybox"}});
    std::ofstream(dir / "p.zip", std::ios::binary) << z;
    auto zf = getFields("https://files.example/p.zip", hexOf(z));
    zf["strip"] = Value::Int(1);
    ASSERT_FALSE(download::Unpack(checked(zf), dir / "p.zip", dir / "ztree"));
    EXPECT_EQ(fs::read_symlink(dir / "ztree/bin/sh"), fs::path("busybox"));
}

// Rewritten, an absolute link still meets the target rule: one that names
// nothing in the tree fails, naming the link; nothing is followed outside.
TEST_F(HttpPrimitiveTest, CACHE004_S11_ARewrittenLinkThatNamesNothingFails) {
    std::string data = tarOf({{"p/l", "", 0777, gopp::tar::TypeSymlink, "/etc/passwd"}}, false);
    std::ofstream(dir / "p.tar", std::ios::binary) << data;
    auto f = getFields("https://files.example/p.tar", hexOf(data));
    f["strip"] = Value::Int(1);
    auto e = download::Unpack(checked(f), dir / "p.tar", dir / "tree");
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("\"l\""), std::string::npos) << *e;
    EXPECT_NE(e->find("names nothing"), std::string::npos) << *e;
}

TEST_F(HttpPrimitiveTest, CACHE004_ALinkToALinkThatLeavesTheTreeOrACycleFails) {
    for (const auto& entries : std::vector<std::vector<Entry>>{{{"l", "", 0777, gopp::tar::TypeSymlink, "m"}, {"m", "", 0777, gopp::tar::TypeSymlink, "l"}}}) {
        std::string data = tarOf(entries, false);
        std::ofstream(dir / "c.tar", std::ios::binary) << data;
        auto e = download::Unpack(checked(getFields("https://files.example/c.tar", hexOf(data))), dir / "c.tar", dir / "cycle");
        ASSERT_TRUE(e);
        EXPECT_NE(e->find("names nothing"), std::string::npos) << *e;
    }
}

TEST_F(HttpPrimitiveTest, ALinkToNothingInTheArchiveFails) {
    std::string data = tarOf({{"l", "", 0777, gopp::tar::TypeSymlink, "missing"}}, false);
    std::ofstream(dir / "p.tar", std::ios::binary) << data;
    auto e = download::Unpack(checked(getFields("https://files.example/p.tar", hexOf(data))), dir / "p.tar", dir / "tree");
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("\"l\""), std::string::npos) << *e;
}

TEST_F(HttpPrimitiveTest, AFileThatIsntAnArchiveFails) {
    std::ofstream(dir / "p.tar.gz", std::ios::binary) << "not gzip";
    auto e = download::Unpack(checked(getFields("https://files.example/p.tar.gz", hexOf("not gzip"))), dir / "p.tar.gz", dir / "tree");
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("gzip"), std::string::npos) << *e;
}
