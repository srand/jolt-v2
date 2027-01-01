// End-to-end tests of rule.http.get and rule.http.post (DOWNLOAD-001):
// builds that download from a local HTTPS server, through a transport that
// trusts its test certificate.
#include "cli/main.hpp"
#include "download/compressed.hpp"
#include "engine/session.hpp"
#include "sandbox/workspace.hpp"
#include "util/clock.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <format>
#include <cstdlib>
#include <map>
#include <sstream>

using namespace jolt::engine;
using namespace jolt::testing;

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

// A tar of files, with their modes, gzip-compressed unless gz is false.
std::string tarGz(const std::vector<std::tuple<std::string, std::string, int>>& files, bool gz = true) {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    gopp::ptr<gopp::io::WriteCloser> zw = gz ? gopp::ptr<gopp::io::WriteCloser>(gopp::gzip::NewWriter(buf)) : nullptr;
    auto tw = zw ? tar::NewWriter(zw) : tar::NewWriter(buf);
    for (const auto& [name, text, mode] : files) {
        tar::Header h;
        h.Name = gopp::string(name);
        h.Typeflag = tar::TypeReg;
        h.Mode = mode;
        h.Size = static_cast<gopp::int64>(text.size());
        EXPECT_FALSE(tw->WriteHeader(h));
        EXPECT_FALSE(gopp::io::WriteString(*tw, text).second);
    }
    EXPECT_FALSE(tw->Close());
    if (zw) {
        EXPECT_FALSE(zw->Close());
    }
    return std::string(gopp::asStringView(buf->Bytes()));
}

std::string readFile(const std::string& p) {
    return ReadFile(p);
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
config linux-arm64-gcc {
  os        = "linux"
  arch      = "arm64"
  toolchain = "gcc"
}
)";

// A request the server received.
struct Received {
    std::string method, path, accept, body;
};

class DownloadTest : public WorkspaceTest {
protected:
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::vector<Received> received;
    // What the server answers, by path: a status and a body, and a
    // Location for a redirect. A path it doesn't know is 404.
    struct Answer {
        int status = 200;
        std::string body;
        std::string location;
    };
    std::map<std::string, std::vector<Answer>> answers;  // successive answers; the last repeats
    std::string archive;
    gopp::time::Duration delay{};  // before each answer

    void SetUp() override {
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            auto [b, err] = gopp::io::ReadAll(*r.Body);
            Answer a{404, "", ""};
            {
                std::lock_guard lock(mu);
                std::string path = r.URL.Path.str();
                std::size_t seen = 0;
                for (const auto& x : received) seen += x.path == path;
                received.push_back(Received{r.Method.str(), path, r.Header.Get("Accept").str(), std::string(gopp::asStringView(b))});
                if (auto it = answers.find(path); it != answers.end() && !it->second.empty()) a = it->second[std::min(seen, it->second.size() - 1)];
            }
            if (delay > gopp::time::Duration{}) gopp::time::Sleep(delay);
            if (!a.location.empty()) w.Header().Set("Location", gopp::string(a.location));
            w.WriteHeader(a.status);
            gopp::io::WriteString(w, a.body);
        }));
        makeWorkspace("download-");
        write("jolt.workspace", workspaceText);
        write("build/rules/.keep", "");
        archive = tarGz({{"protobuf-3.21.12/CMakeLists.txt", "project(protobuf)\n", 0644},
                         {"protobuf-3.21.12/autogen.sh", "#!/bin/sh\n", 0755},
                         {"protobuf-3.21.12/README.md", "protobuf\n", 0644}});
        answers["/protobuf-cpp-3.21.12.tar.gz"] = {Answer{200, archive, ""}};
        protobufSrc(url("/protobuf-cpp-3.21.12.tar.gz"), {});
    }
    void TearDown() override {
        server->Close();
        if (!base.empty()) RemoveAll(base);
    }

    std::string url(const std::string& path) const { return server->URL.str() + path; }
    // third_party/protobuf/jolt.build: line 3 sets http.url; more holds other
    // params of rule.http.get, as short name and value, each set by its
    // full name http.<name> (DSL-008). In canonical format (DSL-017).
    void protobufSrc(const std::string& u, std::vector<std::pair<std::string, std::string>> more) {
        std::vector<std::pair<std::string, std::string>> all = {{"url", "\"" + u + "\""}, {"sha256", "\"" + hexOf(archive) + "\""}, {"strip", "1"}};
        all.insert(all.end(), more.begin(), more.end());
        std::size_t width = 0;
        for (const auto& [k, v] : all) width = std::max(width, k.size());
        std::string text = "task protobuf_src {\n  use rule.http.get\n";
        for (const auto& [k, v] : all) text += "  http." + k + std::string(width - k.size(), ' ') + " = " + v + "\n";
        write("third_party/protobuf/jolt.build", text + "}\n");
    }
    // third_party/<task>/jolt.build: the task downloads url, whose body is
    // data, with extract = true. In canonical format (DSL-017).
    void downloadTask(const std::string& task, const std::string& u, const std::string& data) {
        write("third_party/" + task + "/jolt.build", "task " + task + " {\n  use rule.http.get\n  http.url    = \"" + u + "\"\n  http.sha256 = \"" +
                                                         hexOf(data) + "\"\n}\n");
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = server->Client().Transport;
        o.http.waits = {1 * gopp::time::Second, 4 * gopp::time::Second, 10 * gopp::time::Second};
        return RunSession(o);
    }
    std::size_t requestsFor(const std::string& path) {
        std::lock_guard lock(mu);
        std::size_t n = 0;
        for (const auto& x : received) n += x.path == path;
        return n;
    }
    static std::size_t executed(const SessionResult& r) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) n += j.kind == "job";
        return n;
    }
    static std::string fingerprint(const SessionResult& r, const std::string& instance) {
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (std::size_t k = 0; k < i.jobs.size() && k < i.fingerprints.size(); ++k) {
                if (i.jobs[k].kind == "http") return i.fingerprints[k];
            }
        }
        return {};
    }
    // Where an artifact of a task is placed in .jolt/out (ENGINE-004).
    std::string out(const std::string& rel) const {
        return Join(ws, ".jolt/out/linux-amd64-gcc", rel);
    }
};

}  // namespace

TEST_F(DownloadTest, DOWNLOAD001_S01_AnArchiveIsDownloadedCheckedAndUnpacked) {
    auto r = run({"protobuf_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_EQ(received.size(), 1u);
    EXPECT_EQ(received[0].method, "GET");
    EXPECT_EQ(received[0].path, "/protobuf-cpp-3.21.12.tar.gz");
    EXPECT_EQ(readFile(out("protobuf_src/download/tree/CMakeLists.txt")), "project(protobuf)\n");
    for (const auto& rel : WalkTree(out("protobuf_src"))) {
        EXPECT_NE(Base(rel), "protobuf-cpp-3.21.12.tar.gz");
    }
    // Shown like a job that executes commands, named by its file (ENGINE-006).
    EXPECT_NE(printed.find("succeeded protobuf_src@linux-amd64-gcc http protobuf-cpp-3.21.12.tar.gz"), std::string::npos) << printed;
}

TEST_F(DownloadTest, DOWNLOAD001_S02_ACachedDownloadSendsNoRequest) {
    ASSERT_EQ(run({"protobuf_src"}).exit_code, 0) << printed;
    auto r = run({"protobuf_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(received.size(), 1u);
    EXPECT_EQ(executed(r), 0u);
}

TEST_F(DownloadTest, DOWNLOAD001_S03_AFileWhoseHashDoesntMatchFailsTheJob) {
    answers["/protobuf-cpp-3.21.12.tar.gz"] = {Answer{200, "different bytes", ""}};
    auto r = run({"protobuf_src"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {std::string("protobuf_src@linux-amd64-gcc http protobuf-cpp-3.21.12.tar.gz"), url("/protobuf-cpp-3.21.12.tar.gz"),
                                 hexOf(archive), hexOf("different bytes")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(Exists(out("protobuf_src/download")));
    // Nothing published: building again downloads again.
    run({"protobuf_src"});
    EXPECT_EQ(received.size(), 2u);
}

TEST_F(DownloadTest, DOWNLOAD001_S04_AResponseThatIsntSuccessFailsTheJob) {
    answers["/protobuf-cpp-3.21.12.tar.gz"] = {Answer{404, "", ""}};
    auto r = run({"protobuf_src"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {std::string("protobuf_src@linux-amd64-gcc http"), url("/protobuf-cpp-3.21.12.tar.gz"), std::string("404")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(DownloadTest, DOWNLOAD001_S05_ATransientFailureIsRetried) {
    answers["/protobuf-cpp-3.21.12.tar.gz"] = {Answer{503, "", ""}, Answer{200, archive, ""}};
    auto start = jolt::util::SteadyClock::now();
    auto r = run({"protobuf_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(requestsFor("/protobuf-cpp-3.21.12.tar.gz"), 2u);
    EXPECT_GE(jolt::util::SteadyClock::now() - start, std::chrono::seconds(1));
}

TEST_F(DownloadTest, DOWNLOAD001_S06_ARedirectIsFollowed) {
    answers["/protobuf-cpp-3.21.12.tar.gz"] = {Answer{302, "", url("/mirror/p.tar.gz")}};
    answers["/mirror/p.tar.gz"] = {Answer{200, archive, ""}};
    auto r = run({"protobuf_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(Exists(out("protobuf_src/download/tree/CMakeLists.txt")));
}

TEST_F(DownloadTest, DOWNLOAD001_S07_WithRedirectErrorARedirectFailsTheJob) {
    protobufSrc(url("/protobuf-cpp-3.21.12.tar.gz"), {{"redirect", "error"}});
    answers["/protobuf-cpp-3.21.12.tar.gz"] = {Answer{302, "", "https://mirror.example/p.tar.gz"}};
    auto r = run({"protobuf_src"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {std::string("protobuf_src@linux-amd64-gcc http"), url("/protobuf-cpp-3.21.12.tar.gz"), std::string("302"),
                                 std::string("https://mirror.example/p.tar.gz")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(DownloadTest, DOWNLOAD001_S08_APlainHttpUrlIsFetchedAndItsHashChecked) {
    // A plain HTTP server with the same answers.
    auto plain = gopp::httptest::NewServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
        {
            std::lock_guard lock(mu);
            received.push_back(Received{r.Method.str(), r.URL.Path.str(), "", ""});
        }
        gopp::io::WriteString(w, archive);
    }));
    std::string u = plain->URL.str() + "/protobuf-cpp-3.21.12.tar.gz";
    ASSERT_TRUE(u.starts_with("http://"));
    protobufSrc(u, {});
    auto r = run({"protobuf_src"});
    plain->Close();
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_EQ(received.size(), 1u);
    EXPECT_EQ(received[0].method, "GET");
    EXPECT_TRUE(Exists(out("protobuf_src/download/tree/CMakeLists.txt")));
}

TEST_F(DownloadTest, DOWNLOAD001_S09_AMissingSha256IsAnEvaluationError) {
    write("third_party/protobuf/jolt.build", "task protobuf_src {\n  use rule.http.get\n  http.url = \"" + url("/protobuf-cpp-3.21.12.tar.gz") + "\"\n}\n");
    auto r = run({"protobuf_src"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_EQ(executed(r), 0u);
    EXPECT_TRUE(received.empty());
    std::string e = errors(r);
    EXPECT_NE(e.find("\"protobuf_src\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"http.sha256\""), std::string::npos) << e;
}

TEST_F(DownloadTest, DOWNLOAD001_AUrlThatIsntHttpIsAnEvaluationErrorAtTheTasksLine) {
    protobufSrc("ftp://files.example/protobuf-cpp-3.21.12.tar.gz", {});
    auto r = run({"protobuf_src"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_EQ(executed(r), 0u);
    std::string e = errors(r);
    EXPECT_NE(e.find("third_party/protobuf/jolt.build:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"protobuf_src\""), std::string::npos) << e;
    EXPECT_NE(e.find("http.url"), std::string::npos) << e;
}

// The error names the param as the task wrote it: by its short name, and
// its address, when the use block sets it; by its address in task scope
// (DSL-008).
TEST_F(DownloadTest, DOWNLOAD001_AnErrorNamesAParamSetInTheUseBlockByItsShortName) {
    write("third_party/protobuf/jolt.build", "task protobuf_src {\n  use rule.http.get {\n    url    = \"ftp://files.example/p.tar.gz\"\n    sha256 = \"" +
                                                 hexOf(archive) + "\"\n  }\n}\n");
    auto r = run({"protobuf_src"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_EQ(executed(r), 0u);
    std::string e = errors(r);
    EXPECT_NE(e.find("third_party/protobuf/jolt.build:3:"), std::string::npos) << e;
    EXPECT_NE(e.find(": url (http.url) \"ftp://files.example/p.tar.gz\""), std::string::npos) << e;
}

TEST_F(DownloadTest, DOWNLOAD001_S10_AFileKeptAsItIs) {
    answers["/LICENSE"] = {Answer{200, "test", ""}};
    write("license/jolt.build", "task license {\n  use rule.http.get\n  http.url     = \"" + url("/LICENSE") +
                                    "\"\n  http.sha256  = \"9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08\"\n  http.extract = false\n}\n");
    auto r = run({"license"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(readFile(out("license/download/file/LICENSE")), "test");
}

TEST_F(DownloadTest, DOWNLOAD001_S11_UnpackingAFileThatIsntAKnownArchiveIsAnEvaluationError) {
    write("license/jolt.build", "task license {\n  use rule.http.get\n  http.url    = \"" + url("/LICENSE") + "\"\n  http.sha256 = \"" + hexOf("test") + "\"\n}\n");
    auto r = run({"license"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_TRUE(received.empty());
    std::string e = errors(r);
    for (const char* s : {"\"license\"", "LICENSE", ".tar", ".tar.gz", ".tgz", ".zip", "set http.extract = false"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(DownloadTest, DOWNLOAD001_S12_AnArchiveEntryThatLeavesTheTreeFailsTheJob) {
    archive = tarGz({{"protobuf-3.21.12/CMakeLists.txt", "x", 0644}, {"protobuf-3.21.12/../../etc/passwd", "x", 0644}});
    answers["/protobuf-cpp-3.21.12.tar.gz"] = {Answer{200, archive, ""}};
    protobufSrc(url("/protobuf-cpp-3.21.12.tar.gz"), {});
    auto r = run({"protobuf_src"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {std::string("protobuf_src@linux-amd64-gcc http"), url("/protobuf-cpp-3.21.12.tar.gz"),
                                 std::string("protobuf-3.21.12/../../etc/passwd")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(Exists(out("protobuf_src/download")));
}

// A gzip-compressed tar of "bb/bin/busybox" and n symbolic links to it,
// "bb/bin/l<k>" with target target.
static std::string busyboxTarGz(int n, const std::string& target = "busybox") {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = gopp::gzip::NewWriter(buf);
    auto tw = tar::NewWriter(zw);
    tar::Header f;
    f.Name = gopp::string("bb/bin/busybox");
    f.Typeflag = tar::TypeReg;
    f.Mode = 0755;
    f.Size = 7;
    EXPECT_FALSE(tw->WriteHeader(f));
    EXPECT_FALSE(gopp::io::WriteString(*tw, "busybox").second);
    for (int k = 0; k < n; ++k) {
        tar::Header l;
        l.Name = gopp::string("bb/bin/l" + std::to_string(k));
        l.Typeflag = tar::TypeSymlink;
        l.Linkname = gopp::string(target);
        l.Mode = 0777;
        EXPECT_FALSE(tw->WriteHeader(l));
    }
    EXPECT_FALSE(tw->Close());
    EXPECT_FALSE(zw->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

TEST_F(DownloadTest, CACHE004_S08_UnpackingAnArchiveKeepsItsLinks) {
    archive = busyboxTarGz(300);
    answers["/protobuf-cpp-3.21.12.tar.gz"] = {Answer{200, archive, ""}};
    protobufSrc(url("/protobuf-cpp-3.21.12.tar.gz"), {});
    auto r = run({"protobuf_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string tree = out("protobuf_src/download/tree");
    EXPECT_TRUE(LstatIsRegular(Join(tree, "bin/busybox")));
    std::size_t links = 0, files = 0;
    for (const auto& name : ReadDirNames(Join(tree, "bin"))) {
        std::string p = Join(tree, "bin", name);
        if (IsSymlink(p)) {
            ++links;
            EXPECT_EQ(Readlink(p), std::string("busybox")) << p;
        } else {
            ++files;
        }
    }
    EXPECT_EQ(links, 300u);
    EXPECT_EQ(files, 1u);
    EXPECT_EQ(readFile(Join(tree, "bin/l299")), "busybox");
}

TEST_F(DownloadTest, CACHE005_S05_UnpackingAnArchiveKeepsItsEmptyDirectories) {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = gopp::gzip::NewWriter(buf);
    auto tw = tar::NewWriter(zw);
    tar::Header f;
    f.Name = gopp::string("bb/bin/busybox");
    f.Typeflag = tar::TypeReg;
    f.Mode = 0755;
    f.Size = 7;
    EXPECT_FALSE(tw->WriteHeader(f));
    EXPECT_FALSE(gopp::io::WriteString(*tw, "busybox").second);
    tar::Header d;
    d.Name = gopp::string("bb/proc/");
    d.Typeflag = tar::TypeDir;
    d.Mode = 0755;
    EXPECT_FALSE(tw->WriteHeader(d));
    EXPECT_FALSE(tw->Close());
    EXPECT_FALSE(zw->Close());
    archive = std::string(gopp::asStringView(buf->Bytes()));
    answers["/protobuf-cpp-3.21.12.tar.gz"] = {Answer{200, archive, ""}};
    protobufSrc(url("/protobuf-cpp-3.21.12.tar.gz"), {});
    auto r = run({"protobuf_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string tree = out("protobuf_src/download/tree");
    EXPECT_TRUE(LstatIsDir(Join(tree, "proc")));
    EXPECT_TRUE(IsEmptyDir(Join(tree, "proc")));
    EXPECT_EQ(readFile(Join(tree, "bin/busybox")), "busybox");
    // From the local cache again, once .jolt/out is gone.
    RemoveAll(Join(ws, ".jolt/out"));
    auto again = run({"protobuf_src"});
    ASSERT_EQ(again.exit_code, 0) << errors(again);
    EXPECT_EQ(executed(again), 0u);
    EXPECT_TRUE(LstatIsDir(Join(tree, "proc")));
    EXPECT_TRUE(IsEmptyDir(Join(tree, "proc")));
}

TEST_F(DownloadTest, CACHE004_S11_UnpackingRewritesAnAbsoluteLinkAsRelative) {
    archive = busyboxTarGz(1, "/bin/busybox");
    answers["/protobuf-cpp-3.21.12.tar.gz"] = {Answer{200, archive, ""}};
    protobufSrc(url("/protobuf-cpp-3.21.12.tar.gz"), {});
    auto r = run({"protobuf_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string tree = out("protobuf_src/download/tree");
    ASSERT_TRUE(IsSymlink(Join(tree, "bin/l0")));
    EXPECT_EQ(Readlink(Join(tree, "bin/l0")), std::string("busybox"));
    EXPECT_EQ(readFile(Join(tree, "bin/l0")), "busybox");
}

TEST_F(DownloadTest, CACHE004_S11_AnAbsoluteLinkThatClimbsAboveTheTreeStillFailsTheJob) {
    archive = busyboxTarGz(1, "/../../etc/passwd");
    answers["/protobuf-cpp-3.21.12.tar.gz"] = {Answer{200, archive, ""}};
    protobufSrc(url("/protobuf-cpp-3.21.12.tar.gz"), {});
    auto r = run({"protobuf_src"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {std::string("protobuf_src@linux-amd64-gcc http"), std::string("bb/bin/l0"), std::string("outside the tree")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(DownloadTest, CACHE004_S08_AnArchivesDanglingLinkFailsTheJob) {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = gopp::gzip::NewWriter(buf);
    auto tw = tar::NewWriter(zw);
    tar::Header l;
    l.Name = gopp::string("bb/bin/sh");
    l.Typeflag = tar::TypeSymlink;
    l.Linkname = gopp::string("ash");
    l.Mode = 0777;
    EXPECT_FALSE(tw->WriteHeader(l));
    EXPECT_FALSE(tw->Close());
    EXPECT_FALSE(zw->Close());
    archive = std::string(gopp::asStringView(buf->Bytes()));
    answers["/protobuf-cpp-3.21.12.tar.gz"] = {Answer{200, archive, ""}};
    protobufSrc(url("/protobuf-cpp-3.21.12.tar.gz"), {});
    auto r = run({"protobuf_src"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {std::string("protobuf_src@linux-amd64-gcc http"), std::string("\"bin/sh\""), std::string("\"ash\"")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(DownloadTest, DOWNLOAD001_S13_RulePostSendsItsHeadersAndBodyWhichAreFingerprinted) {
    std::string zip = "PK-report";  // kept as it is: only its hash matters here
    answers["/report.zip"] = {Answer{200, zip, ""}};
    auto task = [&](const std::string& week) {
        write("report/jolt.build", "task report {\n  use rule.http.post\n  http.url     = \"" + url("/report.zip") +
                                       "\"\n  http.headers = { \"Accept\" = \"application/zip\" }\n  http.body    = \"{\\\"week\\\": " + week + "}\"\n  http.sha256  = \"" +
                                       hexOf(zip) + "\"\n  http.extract = false\n}\n");
    };
    task("47");
    auto r = run({"report"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_EQ(received.size(), 1u);
    EXPECT_EQ(received[0].method, "POST");
    EXPECT_EQ(received[0].path, "/report.zip");
    EXPECT_EQ(received[0].accept, "application/zip");
    EXPECT_EQ(received[0].body, "{\"week\": 47}");
    std::string fp47 = fingerprint(r, "report@linux-amd64-gcc");
    task("48");
    auto r48 = run({"report"});
    ASSERT_EQ(r48.exit_code, 0) << errors(r48);
    EXPECT_FALSE(fp47.empty());
    EXPECT_NE(fingerprint(r48, "report@linux-amd64-gcc"), fp47);
}

TEST_F(DownloadTest, DOWNLOAD001_S14_ACredentialHeaderIsAnEvaluationError) {
    protobufSrc(url("/protobuf-cpp-3.21.12.tar.gz"), {{"headers", "{ \"authorization\" = \"Bearer abc\" }"}});
    auto r = run({"protobuf_src"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_TRUE(received.empty());
    std::string e = errors(r);
    EXPECT_NE(e.find("\"protobuf_src\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"authorization\""), std::string::npos) << e;
    EXPECT_EQ(e.find("Bearer abc"), std::string::npos) << e;
    EXPECT_EQ(printed.find("Bearer abc"), std::string::npos) << printed;
}

TEST_F(DownloadTest, DOWNLOAD001_S15_ANewUrlGivesANewFingerprint) {
    auto first = run({"protobuf_src"});
    ASSERT_EQ(first.exit_code, 0) << errors(first);
    answers["/mirror/protobuf-cpp-3.21.12.tar.gz"] = {Answer{200, archive, ""}};
    protobufSrc(url("/mirror/protobuf-cpp-3.21.12.tar.gz"), {});
    auto r = run({"protobuf_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(requestsFor("/mirror/protobuf-cpp-3.21.12.tar.gz"), 1u);
    EXPECT_EQ(executed(r), 1u);
    EXPECT_NE(fingerprint(r, "protobuf_src@linux-amd64-gcc"), fingerprint(first, "protobuf_src@linux-amd64-gcc"));
}

TEST_F(DownloadTest, DOWNLOAD001_S16_ExecutableBitsSurviveUnpacking) {
    ASSERT_EQ(run({"protobuf_src"}).exit_code, 0) << printed;
    auto perms = [&](const char* p) { return Perm(out(std::string("protobuf_src/download/tree/") + p)) & 0100; };
    EXPECT_NE(perms("autogen.sh"), 0u);
    EXPECT_EQ(perms("README.md"), 0u);
}

TEST_F(DownloadTest, DOWNLOAD001_S17_OneDownloadServesEveryConfiguration) {
    auto amd = run({"protobuf_src@linux-amd64-gcc"});
    ASSERT_EQ(amd.exit_code, 0) << errors(amd);
    auto arm = run({"protobuf_src@linux-arm64-gcc"});
    ASSERT_EQ(arm.exit_code, 0) << errors(arm);
    EXPECT_EQ(fingerprint(arm, "protobuf_src@linux-arm64-gcc"), fingerprint(amd, "protobuf_src@linux-amd64-gcc"));
    EXPECT_EQ(received.size(), 1u);
}

// Two configurations in one build: the second job waits for the first.
TEST_F(DownloadTest, DOWNLOAD001_Rule16_OneDownloadServesTwoConfigurationsOfABuild) {
    delay = 500 * gopp::time::Millisecond;
    auto r = run({"protobuf_src@linux-amd64-gcc", "protobuf_src@linux-arm64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(requestsFor("/protobuf-cpp-3.21.12.tar.gz"), 1u) << printed;
    for (const char* config : {"linux-amd64-gcc", "linux-arm64-gcc"}) {
        EXPECT_TRUE(Exists(Join(ws, ".jolt/out", config, "protobuf_src/download/tree/README.md"))) << config << "\n" << printed;
    }
}

// The job that waited is cancelled, without a request of its own: the
// error is shown once.
TEST_F(DownloadTest, DOWNLOAD001_Rule16_AFailedDownloadIsntSentAgainForAnotherConfigurationOfTheBuild) {
    delay = 500 * gopp::time::Millisecond;
    answers["/protobuf-cpp-3.21.12.tar.gz"] = {Answer{404, "", ""}};
    auto r = run({"protobuf_src@linux-amd64-gcc", "protobuf_src@linux-arm64-gcc"});
    EXPECT_EQ(r.exit_code, 1) << errors(r) << printed;
    EXPECT_EQ(requestsFor("/protobuf-cpp-3.21.12.tar.gz"), 1u) << printed;
    EXPECT_EQ(r.errors.size(), 1u) << errors(r);
    EXPECT_NE(errors(r).find("status 404"), std::string::npos) << errors(r);
    std::size_t failed = 0;
    for (const auto& j : r.jobs) failed += j.kind == "job" && j.state == State::failed;
    EXPECT_EQ(failed, 1u) << printed;
    // A later build asks again.
    answers["/protobuf-cpp-3.21.12.tar.gz"] = {Answer{200, archive, ""}};
    r = run({"protobuf_src@linux-amd64-gcc", "protobuf_src@linux-arm64-gcc"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(requestsFor("/protobuf-cpp-3.21.12.tar.gz"), 2u) << printed;
}

TEST_F(DownloadTest, DOWNLOAD001_S18_AMethodOtherThanGetOrPostIsAnEvaluationError) {
    write("build/rules/upload.rules", "rule upload {\n  job http {\n    method = \"PUT\"\n    url    = \"" + url("/x.tar") + "\"\n    sha256 = \"" +
                                          hexOf("x") + "\"\n  }\n}\n");
    write("up/jolt.build", "task up {\n  use rule.upload\n}\n");
    auto r = run({"up"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_TRUE(received.empty());
    std::string e = errors(r);
    for (const char* s : {"\"PUT\"", "\"GET\"", "\"POST\"", "build/rules/upload.rules:3:"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

// S19: each compressed tar archive is unpacked into tree/.
TEST_F(DownloadTest, DOWNLOAD001_S19_ACompressedTarArchiveIsUnpacked) {
    const std::string tar = tarGz({{"lib/a.c", "int a;\n", 0644}, {"lib/b.c", "int b;\n", 0644}}, false);
    for (std::string file : {"lib.tar.xz", "lib.txz", "lib.tar.bz2", "lib.tbz2", "lib.tar.zst", "lib.tar.lz4"}) {
        SCOPED_TRACE(file);
        const std::string data = jolt::testing::Compressed(tar, jolt::testing::CompressionOf(file));
        ASSERT_NE(data, tar);
        answers["/" + file] = {Answer{200, data, ""}};
        downloadTask("src", url("/" + file), data);
        auto r = run({"src"});
        ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
        EXPECT_EQ(readFile(out("src/download/tree/lib/a.c")), "int a;\n");
        EXPECT_EQ(readFile(out("src/download/tree/lib/b.c")), "int b;\n");
        for (const auto& rel : WalkTree(out("src"))) EXPECT_NE(Base(rel), file);
    }
}

// S20: a single compressed file is decompressed to tree/<name without the
// extension>.
TEST_F(DownloadTest, DOWNLOAD001_S20_ASingleCompressedFileIsDecompressed) {
    const std::string words = "alpha\nbeta\ngamma\n";
    const std::string data = jolt::testing::Compressed(words, "xz");
    answers["/words.txt.xz"] = {Answer{200, data, ""}};
    downloadTask("data", url("/words.txt.xz"), data);
    auto r = run({"data"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(out("data/download/tree/words.txt")), words);
    EXPECT_FALSE(Exists(out("data/download/tree/words.txt.xz")));
}

// S23: strip applies to the entries of an archive only: a single compressed
// file is decompressed to tree/<name without the extension>, not
// executable, whatever strip is.
TEST_F(DownloadTest, DOWNLOAD001_S23_StripDoesntApplyToASingleCompressedFile) {
    const std::string words = "alpha\nbeta\ngamma\n";
    const std::string data = jolt::testing::Compressed(words, "xz");
    answers["/words.txt.xz"] = {Answer{200, data, ""}};
    write("third_party/data/jolt.build", "task data {\n  use rule.http.get\n  http.url     = \"" + url("/words.txt.xz") + "\"\n  http.sha256  = \"" +
                                             hexOf(data) + "\"\n  http.extract = true\n  http.strip   = 1\n}\n");
    auto r = run({"data"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(out("data/download/tree/words.txt")), words);
    EXPECT_EQ(Perm(out("data/download/tree/words.txt")) & 0100, 0u);
    EXPECT_FALSE(Exists(out("data/download/tree/words.txt.xz")));
}

// S21: a gzip-compressed tar named .tar.xz fails the job, naming the job,
// the url and the format xz; nothing is published (CACHE-INV-002).
TEST_F(DownloadTest, DOWNLOAD001_S21_AFileThatIsntInTheFormatOfItsExtensionFailsTheJob) {
    const std::string data = tarGz({{"lib/a.c", "int a;\n", 0644}});
    answers["/lib.tar.xz"] = {Answer{200, data, ""}};
    downloadTask("src", url("/lib.tar.xz"), data);
    auto r = run({"src"});
    EXPECT_NE(r.exit_code, 0);
    const std::string text = errors(r) + printed;
    EXPECT_NE(text.find("src"), std::string::npos) << text;
    EXPECT_NE(text.find(url("/lib.tar.xz")), std::string::npos) << text;
    EXPECT_NE(text.find("xz-compressed"), std::string::npos) << text;
    EXPECT_FALSE(Exists(out("src/download/tree/lib/a.c")));
}

// ---- transfer lines (ENGINE-006 rule 26): builds through the command line
// in a terminal of a fixed width, downloading from a plain HTTP server
// that serves slowly, as the default transport reaches it.

namespace {

// n bytes that don't compress.
std::string noise(std::size_t n) {
    std::string s(n, '\0');
    std::uint32_t x = 2463534242u;
    for (auto& c : s) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        c = static_cast<char>(x);
    }
    return s;
}

// Serves body, with its Content-Length, at any path, in pieces pieces gap
// apart.
gopp::ptr<gopp::httptest::Server> slowServer(std::string body, std::size_t pieces, gopp::time::Duration gap) {
    return gopp::httptest::NewServer(gopp::make_ptr<gopp::http::HandlerFunc>([body, pieces, gap](gopp::http::ResponseWriter& w, gopp::http::Request&) {
        w.Header().Set("Content-Length", gopp::string(std::to_string(body.size())));
        w.WriteHeader(200);
        std::size_t step = (body.size() + pieces - 1) / pieces;
        for (std::size_t k = 0; k < body.size(); k += step) {
            gopp::io::WriteString(w, body.substr(k, step));
            (void)gopp::http::NewResponseController(w).Flush();
            gopp::time::Sleep(gap);
        }
    }));
}

// jolt build of requests, its stdout a terminal columns wide, or not a
// terminal with 0: what it wrote to stdout. A salt of its own makes the
// jobs run, as the command line uses the default local cache.
std::string commandLineBuild(const std::string& ws, const std::vector<std::string>& requests, std::size_t columns) {
    gopp::bytes::Buffer out, err;
    std::string salt = std::format("transfer-{}-{}-{}", gopp::os::Getpid(), ::testing::UnitTest::GetInstance()->current_test_info()->name(),
                                   gopp::time::Now().UnixNano());
    std::vector<std::string> args = {"build", "--salt", salt};
    args.insert(args.end(), requests.begin(), requests.end());
    int code = jolt::cli::Main(args, ws, out, err, columns);
    EXPECT_EQ(code, 0) << err.String().str() << out.String().str();
    return out.String().str();
}

// The frames a terminal build wrote: each starts synchronized output.
std::vector<std::string> framesOf(const std::string& out) {
    std::vector<std::string> frames;
    const std::string begin = "\x1b[?2026h";
    for (std::size_t at = out.find(begin); at != std::string::npos;) {
        std::size_t next = out.find(begin, at + begin.size());
        frames.push_back(out.substr(at, next == std::string::npos ? std::string::npos : next - at));
        at = next;
    }
    return frames;
}

std::size_t count(const std::string& s, const std::string& what) {
    std::size_t n = 0;
    for (std::size_t at = s.find(what); at != std::string::npos; at = s.find(what, at + what.size())) ++n;
    return n;
}

}  // namespace

TEST_F(DownloadTest, ENGINE006_S29_ADownloadShowsATransferLineWhileItRuns) {
    archive = tarGz({{"protobuf-3.21.12/big.bin", noise(600'000), 0644}});
    auto slow = slowServer(archive, 30, 50 * gopp::time::Millisecond);  // 1.5 s
    protobufSrc(slow->URL.str() + "/protobuf-cpp-3.21.12.tar.gz", {});
    std::string out = commandLineBuild(ws, {"protobuf_src"}, 200);
    slow->Close();
    const std::string name = "protobuf_src@linux-amd64-gcc http protobuf-cpp-3.21.12.tar.gz";
    const std::string jobLine = "succeeded " + name + " (";
    auto frames = framesOf(out);
    std::size_t withLine = 0, printed = frames.size();
    for (std::size_t k = 0; k < frames.size(); ++k) {
        if (frames[k].find(jobLine) != std::string::npos) printed = std::min(printed, k);
    }
    for (std::size_t k = 0; k < frames.size(); ++k) {
        const std::string& f = frames[k];
        auto at = f.find("↓ " + name + " ");
        if (at == std::string::npos) continue;
        ++withLine;
        // Never once its job's line is printed.
        EXPECT_LT(k, printed) << f;
        std::string line = f.substr(at, f.find("\x1b[K\n", at) - at);
        EXPECT_NE(line.find("%"), std::string::npos) << line;
        EXPECT_NE(line.find("/" + SizeText(static_cast<std::int64_t>(archive.size()))), std::string::npos) << line;
        EXPECT_NE(line.find("B/s"), std::string::npos) << line;
        // Directly above the status line.
        std::string below = f.substr(f.find("\x1b[K\n", at) + 4);
        EXPECT_NE(below.find(" succeeded, "), std::string::npos) << f;
        EXPECT_EQ(below.find("\n"), std::string::npos) << f;
    }
    EXPECT_GE(withLine, 2u) << out;
    // A bar partly done, at some point.
    EXPECT_NE(out.find("╸"), std::string::npos) << out;
    // The job's line goes above the status line, in a frame without the
    // transfer line.
    ASSERT_LT(printed, frames.size()) << out;
    EXPECT_EQ(frames[printed].find("↓"), std::string::npos) << frames[printed];
    EXPECT_LT(frames[printed].find(jobLine), frames[printed].find(" succeeded, ")) << frames[printed];
}

TEST_F(DownloadTest, ENGINE006_S30_AtMost4TransferLinesAreShown) {
    archive = tarGz({{"src/big.bin", noise(300'000), 0644}});
    auto slow = slowServer(archive, 30, 60 * gopp::time::Millisecond);  // 1.8 s
    std::vector<std::string> tasks;
    for (int k = 0; k < 6; ++k) {
        tasks.push_back(std::format("d{}", k));
        downloadTask(tasks.back(), slow->URL.str() + std::format("/d{}.tar.gz", k), archive);
    }
    std::string out = commandLineBuild(ws, tasks, 200);
    slow->Close();
    bool seen = false;
    for (const auto& f : framesOf(out)) {
        if (f.find("and 2 more transfers") == std::string::npos) continue;
        seen = true;
        EXPECT_EQ(count(f, "↓ d"), 4u) << f;
        // The 4 lines, then the line of the others, then the status line.
        auto more = f.find("and 2 more transfers\x1b[K\n");
        ASSERT_NE(more, std::string::npos) << f;
        EXPECT_GT(more, f.rfind("↓ d")) << f;
        EXPECT_NE(f.substr(more).find(" succeeded, "), std::string::npos) << f;
    }
    EXPECT_TRUE(seen) << out;
}

TEST_F(DownloadTest, ENGINE006_S31_NoTransferLineIsPrintedWhenStdoutIsntATerminal) {
    archive = tarGz({{"protobuf-3.21.12/big.bin", noise(200'000), 0644}});
    auto slow = slowServer(archive, 10, 50 * gopp::time::Millisecond);
    protobufSrc(slow->URL.str() + "/protobuf-cpp-3.21.12.tar.gz", {});
    std::string out = commandLineBuild(ws, {"protobuf_src"}, 0);
    slow->Close();
    EXPECT_EQ(out.find("↓"), std::string::npos) << out;
    EXPECT_EQ(out.find("↑"), std::string::npos) << out;
    EXPECT_EQ(out.find('\x1b'), std::string::npos) << out;
    EXPECT_NE(out.find("succeeded protobuf_src@linux-amd64-gcc http protobuf-cpp-3.21.12.tar.gz ("), std::string::npos) << out;
}

TEST_F(DownloadTest, ENGINE006_S33_OneMoreTransferIsNamedInTheSingular) {
    archive = tarGz({{"src/big.bin", noise(300'000), 0644}});
    auto slow = slowServer(archive, 30, 60 * gopp::time::Millisecond);  // 1.8 s
    std::vector<std::string> tasks;
    for (int k = 0; k < 5; ++k) {
        tasks.push_back(std::format("d{}", k));
        downloadTask(tasks.back(), slow->URL.str() + std::format("/d{}.tar.gz", k), archive);
    }
    std::string out = commandLineBuild(ws, tasks, 200);
    slow->Close();
    bool seen = false;
    for (const auto& f : framesOf(out)) {
        auto more = f.find("and 1 more transfer\x1b[K\n");
        if (more == std::string::npos) continue;
        seen = true;
        // The 4 lines, then the line of the other, then the status line.
        EXPECT_EQ(count(f, "↓ d"), 4u) << f;
        EXPECT_GT(more, f.rfind("↓ d")) << f;
        EXPECT_NE(f.substr(more).find(" succeeded, "), std::string::npos) << f;
    }
    EXPECT_TRUE(seen) << out;
    EXPECT_EQ(out.find("more transfers"), std::string::npos) << out;
}

// ---- interrupting a download (ENGINE-003 rule 10)

namespace {

// Serves body, with its Content-Length, at any path, in pieces pieces gap
// apart, until its client is gone or stop is set.
gopp::ptr<gopp::httptest::Server> stoppableServer(std::string body, std::size_t pieces, gopp::time::Duration gap,
                                                  std::shared_ptr<std::atomic<bool>> stop) {
    return gopp::httptest::NewServer(
        gopp::make_ptr<gopp::http::HandlerFunc>([body, pieces, gap, stop](gopp::http::ResponseWriter& w, gopp::http::Request&) {
            w.Header().Set("Content-Length", gopp::string(std::to_string(body.size())));
            w.WriteHeader(200);
            std::size_t step = (body.size() + pieces - 1) / pieces;
            for (std::size_t k = 0; k < body.size() && !stop->load(); k += step) {
                if (gopp::io::WriteString(w, body.substr(k, step)).second) return;
                if (gopp::http::NewResponseController(w).Flush()) return;
                gopp::time::Sleep(gap);
            }
        }));
}

}  // namespace

TEST_F(DownloadTest, ENGINE003_S14_ASecondInterruptStopsADownloadInProgress) {
    // 2 minutes left: 1200 pieces 100 ms apart.
    archive = tarGz({{"protobuf-3.21.12/big.bin", noise(1'200'000), 0644}});
    auto stop = std::make_shared<std::atomic<bool>>(false);
    auto slow = stoppableServer(archive, 1200, 100 * gopp::time::Millisecond, stop);
    protobufSrc(slow->URL.str() + "/protobuf-cpp-3.21.12.tar.gz", {});
    const std::string name = "protobuf_src@linux-amd64-gcc http protobuf-cpp-3.21.12.tar.gz";

    gopp::sync::Mutex printedMu;
    std::optional<jolt::util::SteadyClock::time_point> second, cancelledAt;
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"protobuf_src"};
    o.cache_dir = cache;
    o.print = [&](const std::string& s) {
        std::lock_guard g(printedMu);
        printed += s;
        if (s.find("cancelled " + name + " (") != std::string::npos) cancelledAt = jolt::util::SteadyClock::now();
    };
    auto c = gopp::make_chan<int>(16);
    o.interrupts = c;
    // The first interrupt once the download runs, the second 3 statuses
    // later, while it still has nearly 2 minutes left.
    int seen = -1;
    o.status = [&](const BuildStatus& s) {
        if (seen < 0) {
            if (s.longest != name) return;
            seen = 0;
            c.trySend(1);
            return;
        }
        if (++seen != 3) return;
        {
            std::lock_guard g(printedMu);
            second = jolt::util::SteadyClock::now();
        }
        c.trySend(1);
    };
    auto r = RunSession(o);
    auto returned = jolt::util::SteadyClock::now();
    stop->store(true);
    slow->Close();
    std::lock_guard g(printedMu);
    EXPECT_EQ(r.exit_code, 130) << errors(r) << printed;
    EXPECT_NE(printed.find("interrupted: waiting for 1 running job; interrupt again to cancel them\n"), std::string::npos) << printed;
    ASSERT_TRUE(second) << printed;
    // The build ends after the second interrupt, not after the download's
    // 2 minutes; measured from that interrupt, not the build's start.
    EXPECT_LT(returned - *second, std::chrono::seconds(30)) << printed;
    ASSERT_TRUE(cancelledAt) << printed;
    EXPECT_LT(*cancelledAt - *second, std::chrono::seconds(1)) << "the download stops within a second\n" << printed;
    EXPECT_EQ(printed.find("failed " + name), std::string::npos) << printed;
    bool found = false;
    for (const auto& j : r.jobs) {
        if (j.kind != "job" || j.name != name) continue;
        found = true;
        EXPECT_EQ(j.state, State::cancelled) << printed;
    }
    EXPECT_TRUE(found) << printed;
    EXPECT_TRUE(r.errors.empty()) << errors(r);
    // Nothing of it is published or left staged (CACHE-INV-002).
    SessionOptions io;
    io.cwd = ws;
    io.cache_dir = cache;
    InspectResult in = InspectTask(io, "protobuf_src", InspectLevel::debug);
    ASSERT_TRUE(in.inspection && !in.inspection->jobs.empty());
    EXPECT_FALSE(in.inspection->jobs.front().cached);
    EXPECT_TRUE(ReadDirNames(Join(cache, "jobs")).empty());
    EXPECT_FALSE(Exists(out("protobuf_src")));
}

TEST_F(DownloadTest, ENGINE003_S18_AFirstInterruptLetsADownloadFinish) {
    // 2 s left: 20 pieces 100 ms apart. Jolt's own work without a command
    // finishes at a first interrupt (rule 14) and publishes its artifact.
    archive = tarGz({{"protobuf-3.21.12/big.bin", noise(200'000), 0644}});
    auto stop = std::make_shared<std::atomic<bool>>(false);
    auto slow = stoppableServer(archive, 20, 100 * gopp::time::Millisecond, stop);
    protobufSrc(slow->URL.str() + "/protobuf-cpp-3.21.12.tar.gz", {});
    const std::string name = "protobuf_src@linux-amd64-gcc http protobuf-cpp-3.21.12.tar.gz";

    gopp::sync::Mutex printedMu;
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"protobuf_src"};
    o.cache_dir = cache;
    o.print = [&](const std::string& s) {
        std::lock_guard g(printedMu);
        printed += s;
    };
    auto c = gopp::make_chan<int>(16);
    o.interrupts = c;
    bool sent = false;
    o.status = [&](const BuildStatus& s) {
        if (sent || s.longest != name) return;
        sent = true;
        c.trySend(1);
    };
    auto r = RunSession(o);
    stop->store(true);
    slow->Close();
    std::lock_guard g(printedMu);
    EXPECT_TRUE(sent) << printed;
    EXPECT_EQ(r.exit_code, 130) << errors(r) << printed;
    const std::string line = "interrupted: waiting for 1 running job; interrupt again to cancel them\n";
    EXPECT_NE(printed.find(line), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded " + name + " ("), std::string::npos) << printed;
    EXPECT_LT(printed.find(line), printed.find("succeeded " + name + " (")) << printed;
    // Its artifact is published (CACHE-002).
    SessionOptions io;
    io.cwd = ws;
    io.cache_dir = cache;
    InspectResult in = InspectTask(io, "protobuf_src", InspectLevel::debug);
    ASSERT_TRUE(in.inspection && !in.inspection->jobs.empty());
    EXPECT_TRUE(in.inspection->jobs.front().cached);
}
