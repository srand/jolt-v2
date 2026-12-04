// End-to-end tests of rule.patch (PATCH-001): builds that download zlib's
// sources with rule.http.get from a local HTTPS server and patch a copy of
// them with patch files of the workspace.
#include "acceptance/compose.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <optional>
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

// A gzip-compressed tar of files, with their modes.
std::string tarGz(const std::vector<std::tuple<std::string, std::string, int>>& files) {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = gopp::gzip::NewWriter(buf);
    auto tw = tar::NewWriter(zw);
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
    EXPECT_FALSE(zw->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

std::string readFile(const std::string& p) {
    return ReadFile(p);
}

bool executable(const std::string& p) { return (Perm(p) & 0100) != 0; }

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

const std::string zutil = "/* zutil.c */\n#include \"zutil.h\"\nint z_verbose = 0;\nconst char *zlibVersion(void) {\n    return \"1.3\";\n}\n"
                          "int zlibCompileFlags(void) {\n    return 0;\n}\n";
const std::string zlibH = "#define ZLIB_VERSION \"1.3\"\n";

// A git format-patch mail whose hunk is at line 12.
const std::string fixPatch =
    "From 1111111111111111111111111111111111111111 Mon Sep 17 00:00:00 2001\n"
    "From: A Developer <dev@example.com>\n"
    "Subject: [PATCH] Fix the compile flags\n"
    "\n"
    "---\n"
    " zutil.c | 2 +-\n"
    "\n"
    "diff --git a/zutil.c b/zutil.c\n"
    "index 1111111..2222222 100644\n"
    "--- a/zutil.c\n"
    "+++ b/zutil.c\n"
    "@@ -6,4 +6,4 @@ const char *zlibVersion(void) {\n"
    " }\n"
    " int zlibCompileFlags(void) {\n"
    "-    return 0;\n"
    "+    return 1;\n"
    " }\n";

const std::string addPatch =
    "diff --git a/extra.c b/extra.c\n"
    "new file mode 100644\n"
    "index 0000000..3333333\n"
    "--- /dev/null\n"
    "+++ b/extra.c\n"
    "@@ -0,0 +1,2 @@\n"
    "+/* extra.c */\n"
    "+int extra(void) { return 42; }\n";

const std::string movePatch =
    "diff --git a/zlib.h b/include/zlib.h\n"
    "similarity index 100%\n"
    "rename from zlib.h\n"
    "rename to include/zlib.h\n"
    "diff --git a/configure b/configure\n"
    "old mode 100644\n"
    "new mode 100755\n";

class PatchTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    gopp::ptr<gopp::httptest::Server> server;
    std::string archive;

    void SetUp() override {
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            gopp::io::ReadAll(*r.Body);
            if (r.URL.Path.str() != "/zlib-1.3.tar.gz") {
                w.WriteHeader(404);
                return;
            }
            gopp::io::WriteString(w, archive);
        }));
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "patch-acc-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", workspaceText);
        source(zutil);
        write("zlib/patches/0001-fix.patch", fixPatch);
        write("zlib/patches/0002-add.patch", addPatch);
        write("zlib/patches/0003-move.patch", movePatch);
        patched({"patches/0001-fix.patch", "patches/0002-add.patch"});
    }
    void TearDown() override {
        server->Close();
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    // The archive zlib_src downloads, with zutil.c as given, and its task.
    void source(const std::string& zutilText) {
        archive = tarGz({{"zlib-1.3/zutil.c", zutilText, 0644}, {"zlib-1.3/zlib.h", zlibH, 0644}, {"zlib-1.3/configure", "#!/bin/sh\n", 0644}});
        write("third_party/zlib/jolt.build", "task zlib_src {\n  use rule.http.get\n  http.url    = \"" + server->URL.str() +
                                                 "/zlib-1.3.tar.gz\"\n  http.sha256 = \"" + hexOf(archive) + "\"\n  http.strip  = 1\n}\n");
    }
    // zlib/jolt.build: line 4 lists the patches.
    void patched(const std::vector<std::string>& patches) {
        std::string list;
        for (const auto& p : patches) list += (list.empty() ? "" : ", ") + std::string("\"") + p + "\"";
        write("zlib/jolt.build", "task zlib.patched {\n  requires = [zlib_src]\n  use rule.patch {\n    patches = [" + list +
                                     "]\n    dir     = zlib_src.download.dir\n  }\n}\n");
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = server->Client().Transport;
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::size_t executed(const SessionResult& r) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) n += j.kind == "job";
        return n;
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64-gcc", rel); }
    // Every file below base named name, outside the job stages of the cache.
    std::vector<std::string> found(const std::string& name) const {
        std::vector<std::string> out;
        for (const auto& rel : WalkTree(base)) {
            if (Base(rel) == name) out.push_back(Join(base, rel));
        }
        return out;
    }
};

}  // namespace

TEST_F(PatchTest, PATCH001_S01_PatchesAreAppliedInOrderToACopyOfTheDirectory) {
    auto r = run({"zlib.patched", "zlib_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string tree = out("zlib.patched/patched/tree");
    EXPECT_EQ(readFile(Join(tree, "zutil.c")), "/* zutil.c */\n#include \"zutil.h\"\nint z_verbose = 0;\nconst char *zlibVersion(void) {\n    return \"1.3\";\n}\n"
                                          "int zlibCompileFlags(void) {\n    return 1;\n}\n");
    EXPECT_EQ(readFile(Join(tree, "zlib.h")), zlibH);
    EXPECT_EQ(readFile(Join(tree, "extra.c")), "/* extra.c */\nint extra(void) { return 42; }\n");
    // download.dir is unchanged.
    EXPECT_EQ(readFile(out("zlib_src/download/tree/zutil.c")), zutil);
    EXPECT_FALSE(Exists(out("zlib_src/download/tree/extra.c")));
    // Shown like any job, with no note: every hunk applied where it says.
    EXPECT_NE(printed.find("succeeded zlib.patched@linux-amd64-gcc patch tree/"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("note:"), std::string::npos) << printed;
}

TEST_F(PatchTest, PATCH001_S02_AHunkAppliesAtAnOffsetWithANote) {
    source("/* 1 */\n/* 2 */\n/* 3 */\n" + zutil);
    auto r = run({"zlib.patched"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("note: zlib/patches/0001-fix.patch:12: hunk #1 of zutil.c applied at an offset of 3 lines"), std::string::npos) << printed;
    EXPECT_NE(readFile(out("zlib.patched/patched/tree/zutil.c")).find("return 1;"), std::string::npos);
}

TEST_F(PatchTest, PATCH001_S03_AHunkThatMatchesNowhereFailsTheJob) {
    std::string bad = fixPatch;
    bad.replace(bad.find(" int zlibCompileFlags(void) {"), std::string(" int zlibCompileFlags(void) {").size(), " int zlibCompileFlags(int level) {");
    write("zlib/patches/0001-fix.patch", bad);
    auto r = run({"zlib.patched"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {std::string("zlib.patched@linux-amd64-gcc patch tree/"), std::string("zlib/patches/0001-fix.patch:12:"), std::string("zutil.c")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(Exists(out("zlib.patched/patched")));
    // Nothing published: fixing the patch runs the job again.
    write("zlib/patches/0001-fix.patch", fixPatch);
    r = run({"zlib.patched"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(Exists(out("zlib.patched/patched/tree/extra.c")));
}

TEST_F(PatchTest, PATCH001_S04_AGitRenameAndAModeChangeAreApplied) {
    patched({"patches/0001-fix.patch", "patches/0002-add.patch", "patches/0003-move.patch"});
    auto r = run({"zlib.patched"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string tree = out("zlib.patched/patched/tree");
    EXPECT_EQ(readFile(Join(tree, "include/zlib.h")), zlibH);
    EXPECT_FALSE(Exists(Join(tree, "zlib.h")));
    EXPECT_TRUE(executable(Join(tree, "configure")));
    EXPECT_FALSE(executable(Join(tree, "zutil.c")));
}

TEST_F(PatchTest, PATCH001_S05_AFileNameLeadingOutsideTheTreeFailsTheJob) {
    write("zlib/patches/0002-add.patch",
          "diff --git a/../../etc/evil b/../../etc/evil\nnew file mode 100644\n--- /dev/null\n+++ b/../../etc/evil\n@@ -0,0 +1 @@\n+evil\n");
    auto r = run({"zlib.patched"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {std::string("zlib.patched@linux-amd64-gcc patch tree/"), std::string("zlib/patches/0002-add.patch"), std::string("../../etc/evil")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(Exists(out("zlib.patched/patched")));
    EXPECT_TRUE(found("evil").empty());
    EXPECT_FALSE(Exists("/etc/evil"));
}

TEST_F(PatchTest, PATCH001_S06_ABinaryPatchFailsTheJob) {
    write("zlib/patches/0002-add.patch",
          "Subject: [PATCH] Add a logo\n\n---\ndiff --git a/logo.png b/logo.png\nnew file mode 100644\nindex 0000000..4444444\n"
          "GIT binary patch\nliteral 4\nLcmZ?wbYK7g0PO%3\n\nliteral 0\nHcmV?d00001\n\n");
    auto r = run({"zlib.patched"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {std::string("zlib.patched@linux-amd64-gcc patch tree/"), std::string("zlib/patches/0002-add.patch:7:")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(Exists(out("zlib.patched/patched")));
}

TEST_F(PatchTest, PATCH001_S07_ChangingAPatchPatchesAgainNothingElseDoes) {
    ASSERT_EQ(run({"zlib.patched"}).exit_code, 0) << printed;
    std::string changed = fixPatch;
    changed.replace(changed.find("+    return 1;"), 14, "+    return 2;");
    write("zlib/patches/0001-fix.patch", changed);
    auto r = run({"zlib.patched"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(executed(r), 1u);
    EXPECT_NE(printed.find("succeeded zlib.patched@linux-amd64-gcc patch tree/"), std::string::npos) << printed;
    EXPECT_NE(readFile(out("zlib.patched/patched/tree/zutil.c")).find("return 2;"), std::string::npos);
    r = run({"zlib.patched"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(executed(r), 0u);
}

TEST_F(PatchTest, PATCH001_ReorderingPatchesOrChangingStripPatchesAgain) {
    write("zlib/patches/0004-more.patch", "--- a/zutil.c\n+++ b/zutil.c\n@@ -8 +8 @@\n-    return 1;\n+    return 3;\n");
    write("zlib/patches/0005-more.patch", "--- a/zutil.c\n+++ b/zutil.c\n@@ -8 +8 @@\n-    return 3;\n+    return 5;\n");
    patched({"patches/0001-fix.patch", "patches/0004-more.patch", "patches/0005-more.patch"});
    ASSERT_EQ(run({"zlib.patched"}).exit_code, 0) << printed;
    EXPECT_NE(readFile(out("zlib.patched/patched/tree/zutil.c")).find("return 5;"), std::string::npos);
    // In another order, the patches don't apply: the job ran again.
    patched({"patches/0001-fix.patch", "patches/0005-more.patch", "patches/0004-more.patch"});
    auto r = run({"zlib.patched"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("zlib/patches/0005-more.patch:3:"), std::string::npos) << errors(r);
    // strip changes the fingerprint too.
    write("zlib/jolt.build", "task zlib.patched {\n  requires = [zlib_src]\n  use rule.patch {\n    patches = [\"patches/0002-add.patch\"]\n"
                             "    dir     = zlib_src.download.dir\n    strip   = 0\n  }\n}\n");
    r = run({"zlib.patched"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(executed(r), 1u);
    EXPECT_TRUE(Exists(out("zlib.patched/patched/tree/b/extra.c")));
}

TEST_F(PatchTest, PATCH001_S08_AMissingPatchFileIsAnEvaluationError) {
    patched({"patches/0001-fix.patch", "patches/0009-missing.patch"});
    auto r = run({"zlib.patched"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_EQ(executed(r), 0u);
    std::string e = errors(r);
    for (const std::string& s : {std::string("\"zlib.patched\""), std::string("patches/0009-missing.patch"), std::string("zlib/jolt.build:4:")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(PatchTest, PATCH001_EmptyPatchesAndAMissingDirAreEvaluationErrors) {
    patched({});
    auto r = run({"zlib.patched"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_EQ(executed(r), 0u);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"zlib.patched\""), std::string::npos) << e;
    EXPECT_NE(e.find("patches"), std::string::npos) << e;
    EXPECT_NE(e.find("zlib/jolt.build:4:"), std::string::npos) << e;

    // A negative strip: the recipe language has no negative literal, so it
    // is tested on the fields (PATCH001.EmptyPatchesAndANegativeStripAreErrors).

    write("zlib/jolt.build", "task zlib.patched {\n  use rule.patch\n  patch.patches = [\"patches/0001-fix.patch\"]\n}\n");
    r = run({"zlib.patched"});
    EXPECT_NE(r.exit_code, 0);
    e = errors(r);
    EXPECT_NE(e.find("\"zlib.patched\""), std::string::npos) << e;
    EXPECT_NE(e.find("patch.dir"), std::string::npos) << e;
}

// A workspace directory: its files, symbolic links, empty directories and
// executable flags are copied, and the directory itself is unchanged.
TEST_F(PatchTest, PATCH001_AWorkspaceDirectoryIsCopiedWithLinksEmptyDirectoriesAndModes) {
    write("vendor/lib/zutil.c", zutil);
    write("vendor/lib/configure", "#!/bin/sh\n");
    Chmod(Join(ws, "vendor/lib/configure"), Perm(Join(ws, "vendor/lib/configure")) | 0100);
    MkdirAll(Join(ws, "vendor/lib/empty"));
    Symlink("zutil.c", Join(ws, "vendor/lib/zutil_link.c"));
    write("vendor/jolt.build", "task vendor.patched {\n  use rule.patch {\n    dir     = \"lib\"\n    patches = [\"../zlib/patches/0001-fix.patch\"]\n  }\n}\n");
    auto r = run({"vendor.patched"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string tree = out("vendor.patched/patched/tree");
    EXPECT_NE(readFile(Join(tree, "zutil.c")).find("return 1;"), std::string::npos);
    EXPECT_TRUE(executable(Join(tree, "configure")));
    EXPECT_TRUE(IsDir(Join(tree, "empty")));
    EXPECT_TRUE(IsSymlink(Join(tree, "zutil_link.c")));
    EXPECT_EQ(Readlink(Join(tree, "zutil_link.c")), "zutil.c");
    EXPECT_EQ(readFile(Join(ws, "vendor/lib/zutil.c")), zutil);
    // A change to a file of the directory patches again.
    ASSERT_EQ(run({"vendor.patched"}).exit_code, 0);
    write("vendor/lib/zlib.h", zlibH);
    r = run({"vendor.patched"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(executed(r), 1u);
    EXPECT_EQ(readFile(Join(tree, "zlib.h")), zlibH);
}

// Security: a symbolic link of the directory that leads outside it is
// copied as a link, and never followed by a patch.
TEST_F(PatchTest, PATCH001_Security_ALinkLeadingOutsideIsNeverFollowed) {
    write("vendor/lib/zutil.c", zutil);
    MkdirAll(Join(base, "victim"));
    WriteFile(Join(base, "victim", "file"), "keep\n");
    Symlink(Join(base, "victim"), Join(ws, "vendor/lib/out"));
    write("vendor/patches/evil.patch", "--- a/out/file\n+++ b/out/file\n@@ -1 +1 @@\n-keep\n+evil\n"
                                       "diff --git a/out/new b/out/new\nnew file mode 100644\n--- /dev/null\n+++ b/out/new\n@@ -0,0 +1 @@\n+evil\n");
    write("vendor/jolt.build", "task vendor.patched {\n  use rule.patch {\n    dir     = \"lib\"\n    patches = [\"patches/evil.patch\"]\n  }\n}\n");
    auto r = run({"vendor.patched"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("vendor/patches/evil.patch:1:"), std::string::npos) << e;
    EXPECT_NE(e.find("symbolic link"), std::string::npos) << e;
    EXPECT_EQ(readFile(Join(base, "victim", "file")), "keep\n");
    EXPECT_FALSE(Exists(Join(base, "victim", "new")));
}

// S09 without cmake: a later rule.patch reads p.dir, the tree an earlier
// rule.patch of the same task produces, which reads src.dir, the tree of
// rule.http.get of the same task.
TEST_F(PatchTest, PATCH001_S09_OneTaskDownloadsAndPatchesTwice) {
    write("zlib/jolt.build", "task zlib {\n"
                             "  src = use rule.http.get {\n"
                             "    url    = \"" + server->URL.str() + "/zlib-1.3.tar.gz\"\n"
                             "    sha256 = \"" + hexOf(archive) + "\"\n"
                             "    strip  = 1\n"
                             "  }\n"
                             "  p = use rule.patch {\n"
                             "    dir     = src.dir\n"
                             "    patches = [\"patches/0001-fix.patch\"]\n"
                             "  }\n"
                             "  q = use rule.patch {\n"
                             "    dir     = p.dir\n"
                             "    patches = [\"patches/0002-add.patch\"]\n"
                             "  }\n"
                             "}\n");
    auto r = run({"zlib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The http job, then the first patch job, then the second.
    auto http = printed.find("succeeded zlib@linux-amd64-gcc http zlib-1.3.tar.gz");
    auto first = printed.find("succeeded zlib@linux-amd64-gcc patch tree/");
    ASSERT_NE(http, std::string::npos) << printed;
    ASSERT_NE(first, std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded zlib@linux-amd64-gcc patch tree/", first + 1), std::string::npos) << printed;
    EXPECT_LT(http, first);
    // The last tree holds both patches.
    const std::string tree = out("zlib/patched/tree");
    EXPECT_NE(readFile(Join(tree, "zutil.c")).find("return 1;"), std::string::npos);
    EXPECT_TRUE(Exists(Join(tree, "extra.c")));
    EXPECT_EQ(readFile(Join(tree, "zlib.h")), zlibH);
    // A rebuild with nothing changed runs no job.
    r = run({"zlib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(executed(r), 0u);
    // Changing the first patch runs both patch jobs again, and not the
    // download: the second patch job's input is the first's output.
    std::string changed = fixPatch;
    changed.replace(changed.find("+    return 1;"), 14, "+    return 2;");
    write("zlib/patches/0001-fix.patch", changed);
    r = run({"zlib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(executed(r), 2u);
    EXPECT_NE(readFile(Join(tree, "zutil.c")).find("return 2;"), std::string::npos);
}

// S09: one task downloads, patches and builds with rule.cmake.
TEST_F(PatchTest, PATCH001_S09_OneTaskDownloadsPatchesAndBuilds) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    for (const char* p : {"cmake", "ninja", "make"}) {
        if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
    }
    if (!Exists("/bin/sh")) GTEST_SKIP() << "there is no /bin/sh";
    const std::string lists = "cmake_minimum_required(VERSION 3.20)\nproject(z C)\nadd_library(z STATIC zutil.c)\n"
                              "install(TARGETS z ARCHIVE DESTINATION lib)\ninstall(FILES zutil.c DESTINATION share)\n";
    archive = tarGz({{"zlib-1.3/CMakeLists.txt", lists, 0644}, {"zlib-1.3/zutil.c", "int zlibCompileFlags(void) {\n    return 0;\n}\n", 0644}});
    write("zlib/patches/0001-fix.patch", "--- a/zutil.c\n+++ b/zutil.c\n@@ -1,3 +1,3 @@\n int zlibCompileFlags(void) {\n-    return 0;\n+    return 1;\n }\n");
    write("zlib/jolt.build", "task zlib {\n"
                             "  src = use rule.http.get {\n"
                             "    url    = \"" + server->URL.str() + "/zlib-1.3.tar.gz\"\n"
                             "    sha256 = \"" + hexOf(archive) + "\"\n"
                             "    strip  = 1\n"
                             "  }\n"
                             "  p = use rule.patch {\n"
                             "    dir     = src.dir\n"
                             "    patches = [\"patches/0001-fix.patch\"]\n"
                             "  }\n"
                             "  use rule.cmake {\n"
                             "    opaque = true\n"
                             "    srcdir = p.dir\n"
                             "    libs   = [\"z\"]\n"
                             "  }\n"
                             "}\n");
    auto r = run({"zlib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto http = printed.find("succeeded zlib@linux-amd64-gcc http zlib-1.3.tar.gz");
    auto patch = printed.find("succeeded zlib@linux-amd64-gcc patch tree/");
    auto cmake = printed.find("succeeded zlib@linux-amd64-gcc cmake");
    ASSERT_NE(http, std::string::npos) << printed;
    ASSERT_NE(patch, std::string::npos) << printed;
    ASSERT_NE(cmake, std::string::npos) << printed;
    EXPECT_LT(http, patch);
    EXPECT_LT(patch, cmake);
    // The project was built from the patched tree.
    std::optional<std::string> installed;
    for (const auto& rel : WalkTree(out("zlib"))) {
        if (Base(rel) == "zutil.c" && Base(Dir(rel)) == "share") installed = Join(out("zlib"), rel);
    }
    ASSERT_TRUE(installed) << printed;
    EXPECT_NE(readFile(*installed).find("return 1;"), std::string::npos);
}

// DSL-008-S51, http.get: rule.patch, a later use line of the same task,
// reads src.dir, the tree of rule.http.get, as its input: its job waits
// for the http job, and runs again when the download changes.
TEST_F(PatchTest, DSL008_S51_HttpGetDirFeedsALaterRuleOfTheSameTask) {
    auto task = [this] {
        write("zlib/jolt.build", "task zlib {\n"
                                 "  src = use rule.http.get {\n"
                                 "    url    = \"" + server->URL.str() + "/zlib-1.3.tar.gz\"\n"
                                 "    sha256 = \"" + hexOf(archive) + "\"\n"
                                 "    strip  = 1\n"
                                 "  }\n"
                                 "  use rule.patch {\n"
                                 "    dir     = src.dir\n"
                                 "    patches = [\"patches/0001-fix.patch\"]\n"
                                 "  }\n"
                                 "}\n");
    };
    task();
    auto r = run({"zlib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string inst = "zlib@linux-amd64-gcc";
    auto http = DeclaredJobs(r, inst, "http"), patch = DeclaredJobs(r, inst, "patch");
    ASSERT_EQ(http.size(), 1u);
    ASSERT_EQ(patch.size(), 1u);
    EXPECT_TRUE(ReadsOutputOf(*patch[0], *http[0]));
    EXPECT_TRUE(RanBefore(r, inst + " http", inst + " patch")) << printed;
    const std::string tree = out("zlib/patched/tree");
    EXPECT_NE(readFile(Join(tree, "zutil.c")).find("return 1;"), std::string::npos);
    EXPECT_EQ(readFile(Join(tree, "zlib.h")), zlibH);
    r = run({"zlib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(executed(r), 0u);
    // Another download: both jobs run again, and the patch reads the new tree.
    source(zutil + "/* 1.3.1 */\n");
    task();
    r = run({"zlib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r), 2u);
    EXPECT_NE(readFile(Join(tree, "zutil.c")).find("/* 1.3.1 */"), std::string::npos);
    EXPECT_NE(readFile(Join(tree, "zutil.c")).find("return 1;"), std::string::npos);
}

// DSL-008-S51, patch: a later rule.patch of the same task reads p.dir, the
// tree of an earlier one, which patches a workspace directory: it waits for
// the first, and only it runs again when only its own patch changes.
TEST_F(PatchTest, DSL008_S51_PatchDirFeedsALaterRuleOfTheSameTask) {
    write("vendor/lib/zutil.c", zutil);
    write("vendor/lib/zlib.h", zlibH);
    write("vendor/patches/0001-fix.patch", fixPatch);
    write("vendor/patches/0002-add.patch", addPatch);
    write("vendor/jolt.build", "task vendor {\n"
                               "  p = use rule.patch {\n"
                               "    dir     = \"lib\"\n"
                               "    patches = [\"patches/0001-fix.patch\"]\n"
                               "  }\n"
                               "  use rule.patch {\n"
                               "    dir     = p.dir\n"
                               "    patches = [\"patches/0002-add.patch\"]\n"
                               "  }\n"
                               "}\n");
    auto r = run({"vendor"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string inst = "vendor@linux-amd64-gcc";
    auto patch = DeclaredJobs(r, inst, "patch");
    ASSERT_EQ(patch.size(), 2u);
    EXPECT_TRUE(ReadsOutputOf(*patch[1], *patch[0]));
    EXPECT_FALSE(ReadsOutputOf(*patch[0], *patch[1]));
    // The two jobs have the same name: the one that started first finished
    // before the other started.
    auto ran = RanJobs(r, inst + " patch");
    ASSERT_EQ(ran.size(), 2u) << printed;
    const auto* first = ran[0]->started < ran[1]->started ? ran[0] : ran[1];
    const auto* then = first == ran[0] ? ran[1] : ran[0];
    EXPECT_LT(first->finished, then->started);
    const std::string tree = out("vendor/patched/tree");
    EXPECT_NE(readFile(Join(tree, "zutil.c")).find("return 1;"), std::string::npos);
    EXPECT_TRUE(Exists(Join(tree, "extra.c")));
    r = run({"vendor"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(executed(r), 0u);
    // A change to the second patch runs only the second job.
    write("vendor/patches/0002-add.patch",
          "diff --git a/extra.c b/extra.c\nnew file mode 100644\n--- /dev/null\n+++ b/extra.c\n@@ -0,0 +1 @@\n+int extra2;\n");
    r = run({"vendor"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r), 1u);
    EXPECT_EQ(readFile(Join(tree, "extra.c")), "int extra2;\n");
    // A change to the first runs both: the second reads the first's output.
    std::string changed = fixPatch;
    changed.replace(changed.find("+    return 1;"), 14, "+    return 2;");
    write("vendor/patches/0001-fix.patch", changed);
    r = run({"vendor"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r), 2u);
    EXPECT_NE(readFile(Join(tree, "zutil.c")).find("return 2;"), std::string::npos);
}
