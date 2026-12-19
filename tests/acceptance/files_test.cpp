// End-to-end tests of rule.tree (FILES-001) and rule.archive (FILES-002):
// builds that lay out a release from a dependency's program and workspace
// files, and pack it into deterministic archives. The program of the task
// "app" is copied by the test program (host jolttest) in a sandbox, as
// rule.cxx.executable's link would make it.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/archive/zip.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/zstd.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <format>
#include <map>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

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

// The program of app, copied from the workspace as a link would write it;
// an SDK's download with include/app.h; a root file system with a program,
// a link to it and an empty directory.
const char* rulesText = R"(host jolttest

rule mk.app {
  param program: path
  use host.jolttest
  job {
    inputs  = [program]
    outputs = ["app"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", program, "${out}/app"]
  }
  export bin {
    program = outputs("app")
  }
}

rule mk.sdk {
  use host.jolttest
  job {
    outputs = ["tree/"]
    run     = ["${host.jolttest}", "__jolt-test", "tree", "${out}/tree", "include/app.h=sdk"]
  }
  export download {
    dir: path = outputs("tree/")[0]
  }
}

rule mk.rootfs {
  use host.jolttest
  job {
    outputs = ["tree/"]
    run     = ["${host.jolttest}", "__jolt-test", "tree", "${out}/tree", "bin/busybox=busybox", "bin/sh->busybox", "tmp/"]
  }
  export download {
    dir: path = outputs("tree/")[0]
  }
}
)";

const std::string appProgram = "#!/bin/sh\necho app 1\n";

std::string sha256(const std::string& data) {
    auto sum = gopp::sha256::Sum256(data);
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (auto c : sum) {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

struct TarEntry {
    std::string name;
    char type = 0;
    std::int64_t mode = 0, uid = -1, gid = -1, mtime = -1;
    std::string uname, gname, link, content;
};

std::vector<TarEntry> readTar(const std::string& data) {
    namespace tar = gopp::tar;
    std::vector<TarEntry> out;
    auto tr = tar::NewReader(gopp::bytes::NewBufferString(data));
    for (;;) {
        auto [h, err] = tr->Next();
        if (err == gopp::io::EOF_) break;
        if (err) {
            ADD_FAILURE() << err.Error().view();
            break;
        }
        TarEntry e{std::string(h.Name.view()), static_cast<char>(h.Typeflag), h.Mode, h.Uid, h.Gid, h.ModTime.Unix(),
                   std::string(h.Uname.view()), std::string(h.Gname.view()), std::string(h.Linkname.view()), {}};
        auto [content, rerr] = gopp::io::ReadAll(*tr);
        EXPECT_FALSE(rerr);
        e.content = std::string(gopp::asStringView(content));
        out.push_back(std::move(e));
    }
    return out;
}

std::string gunzip(const std::string& data) {
    auto [zr, err] = gopp::gzip::NewReader(gopp::bytes::NewBufferString(data));
    if (err) {
        ADD_FAILURE() << err.Error().view();
        return {};
    }
    auto [plain, rerr] = gopp::io::ReadAll(*zr);
    EXPECT_FALSE(rerr);
    return std::string(gopp::asStringView(plain));
}

class FilesTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    void SetUp() override {
        HelperOnPath();  // host jolttest
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "files-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        workspace(ws);
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    // The workspace of the Backgrounds at dir: app, whose program is
    // app/app.sh, and release/ with app.conf and docs/; files are written
    // with perm, the program with exe.
    void workspace(const std::string& dir, unsigned perm = 0644, unsigned exe = 0755) {
        auto put = [&](const std::string& rel, const std::string& text, unsigned p) {
            WriteFile(Join(dir, rel), text, p);
            Chmod(Join(dir, rel), p);
        };
        put("jolt.workspace", workspaceText, perm);
        put("build/rules/test.rules", rulesText, perm);
        put("app/jolt.build", "task app {\n  use rule.mk.app { program = \"app.sh\" }\n}\n", perm);
        put("app/app.sh", appProgram, exe);
        put("release/app.conf", "level = 2\n", perm);
        put("release/docs/README.md", "# App\n", perm);
        put("release/docs/LICENSE", "MIT\n", perm);
        if (dir == ws) background1();
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    // A recipe's map entries, one per line, as jolt fmt writes them: each
    // ends with a comma (DSL-001, DSL-017).
    static std::string entries(const std::vector<std::pair<std::string, std::string>>& files, const std::string& indent) {
        std::string out;
        for (const auto& [k, v] : files) out += indent + "\"" + k + "\" = " + v + ",\n";
        return out;
    }
    // release/jolt.build of FILES-001's Background, line 6 being the third
    // entry of files; more is added after the use block.
    void background1(std::vector<std::pair<std::string, std::string>> files = {{"bin/app", "app.bin.program"},
                                                                               {"etc/app.conf", "\"app.conf\""},
                                                                               {"share/doc", "\"docs\""}},
                     const std::string& reqs = "[app]", const std::string& use = "  use rule.tree {", const std::string& more = "") {
        WriteFile(Join(ws, "release/jolt.build"), "task app.release {\n  requires = " + reqs + "\n" + use + "\n    files = {\n" + entries(files, "      ") +
                                                      "    }\n  }\n" + more + "}\n");
    }
    // release/jolt.build of FILES-002's Background: line 9 is archive.
    void background2(const std::string& archive = "  use rule.archive { dir = t.dir }", const std::string& dir = "") {
        WriteFile(Join(dir.empty() ? ws : dir, "release/jolt.build"),
                  "task app.release {\n  requires = [app]\n  t = use rule.tree {\n    files = {\n" +
                      entries({{"bin/app", "app.bin.program"}, {"etc/app.conf", "\"app.conf\""}}, "      ") + "    }\n  }\n" + archive + "\n}\n");
    }
    void needSandbox() {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    }

    SessionResult run(std::vector<std::string> requests, const std::string& in = "", const std::string& cacheDir = "") {
        printed.clear();
        SessionOptions o;
        o.cwd = in.empty() ? ws : in;
        o.requests = std::move(requests);
        o.cache_dir = cacheDir.empty() ? cache : cacheDir;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    std::string out(const std::string& rel, const std::string& in = "") const { return Join(in.empty() ? ws : in, ".jolt/out/linux-amd64-gcc", rel); }
    // The files and links below dir, by their paths relative to it, sorted.
    static std::vector<std::string> filesBelow(const std::string& dir) {
        std::vector<std::string> out;
        for (const auto& rel : WalkTree(dir)) {
            if (!LstatIsDir(Join(dir, rel))) out.push_back(rel);
        }
        std::sort(out.begin(), out.end());
        return out;
    }
    // Whether the job named name ran in the last build.
    bool ran(const std::string& name) const { return printed.find("succeeded " + name + " (") != std::string::npos || printed.find("succeeded " + name + "\n") != std::string::npos; }
    static const JobInfo* job(const SessionResult& r, const std::string& name) {
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name == name) return &j;
        }
        return nullptr;
    }
    static void contains(const std::string& text, const std::vector<std::string>& parts) {
        for (const auto& p : parts) EXPECT_NE(text.find(p), std::string::npos) << p << "\n" << text;
    }
    static bool noJobRan(const SessionResult& r) {
        for (const auto& i : r.instances) {
            if (!i.fingerprints.empty()) return false;
        }
        return true;
    }
};

}  // namespace

// ---- FILES-001

TEST_F(FilesTest, FILES001_S01_ATreeIsAssembledFromAProgramAFileAndADirectory) {
    JOLT_SKIP_LINUX_WORKSPACE();
    needSandbox();
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const JobInfo* tree = job(r, "app.release@linux-amd64-gcc tree");
    const JobInfo* link = job(r, "app@linux-amd64-gcc job app");
    ASSERT_TRUE(tree) << printed;
    ASSERT_TRUE(link) << printed;
    EXPECT_GT(tree->started, link->finished);
    EXPECT_TRUE(ran("app.release@linux-amd64-gcc tree")) << printed;
    const std::string dir = out("app.release/tree");
    EXPECT_EQ(filesBelow(dir), (std::vector<std::string>{"bin/app", "etc/app.conf", "share/doc/LICENSE", "share/doc/README.md"}));
    EXPECT_EQ(ReadFile(Join(dir, "bin/app")), appProgram);
    EXPECT_NE(Perm(Join(dir, "bin/app")) & 0100, 0u);
    EXPECT_EQ(ReadFile(Join(dir, "etc/app.conf")), "level = 2\n");
    // It runs no command.
    for (const auto& i : r.instances) {
        for (const auto& j : i.jobs) {
            if (j.kind == "tree") {
                EXPECT_TRUE(j.run.empty());
            }
        }
    }
}

TEST_F(FilesTest, FILES001_S02_AnAssignedTreeIsReadAsAResultAndPublishesNoTreeArtifact) {
    JOLT_SKIP_LINUX_WORKSPACE();
    needSandbox();
    background1({{"bin/app", "app.bin.program"}, {"etc/app.conf", "\"app.conf\""}, {"share/doc", "\"docs\""}}, "[app]", "  t = use rule.tree {",
                "  use rule.archive { dir = t.dir }\n");
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const JobInfo* tree = job(r, "app.release@linux-amd64-gcc tree");
    const JobInfo* archive = job(r, "app.release@linux-amd64-gcc archive app.release.tar.gz");
    ASSERT_TRUE(tree && archive) << printed;
    EXPECT_GT(archive->started, tree->finished);
    EXPECT_TRUE(IsRegular(out("app.release/dist/app.release.tar.gz")));
    EXPECT_FALSE(Exists(out("app.release/tree")));
    std::vector<std::string> names;
    for (const auto& e : readTar(gunzip(ReadFile(out("app.release/dist/app.release.tar.gz"))))) names.push_back(e.name);
    EXPECT_EQ(names, (std::vector<std::string>{"bin/", "bin/app", "etc/", "etc/app.conf", "share/", "share/doc/", "share/doc/LICENSE", "share/doc/README.md"}));
}

TEST_F(FilesTest, FILES001_S03_OnlyAChangeToASourceBuildsTheTreeAgain) {
    needSandbox();
    ASSERT_EQ(run({"app.release"}).exit_code, 0) << printed;
    write("release/docs/README.md", "# App, changed\n");
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(ran("app.release@linux-amd64-gcc tree")) << printed;
    EXPECT_EQ(ReadFile(out("app.release/tree/share/doc/README.md")), "# App, changed\n");
    write("release/notes.txt", "not in the tree\n");
    r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_FALSE(ran("app.release@linux-amd64-gcc tree")) << printed;
    EXPECT_FALSE(Exists(out("app.release/tree/notes.txt")));
}

TEST_F(FilesTest, FILES001_S04_TwoWorkspaceSourcesAtOnePathAreAnEvaluationError) {
    background1({{"bin/app", "app.bin.program"}, {"share/doc/README.md", "\"app.conf\""}, {"share/doc", "\"docs\""}});
    auto r = run({"app.release"});
    EXPECT_NE(r.exit_code, 0);
    contains(errors(r), {"app.release", "\"share/doc/README.md\"", "\"share/doc\"", "release/jolt.build:"});
    EXPECT_TRUE(noJobRan(r));
}

TEST_F(FilesTest, FILES001_S05_AConflictWithADependencysDirectoryFailsTheTreeJob) {
    JOLT_SKIP_LINUX_WORKSPACE();
    needSandbox();
    write("sdk/jolt.build", "task sdk {\n  use rule.mk.sdk\n}\n");
    background1({{"bin/app", "app.bin.program"},
                 {"etc/app.conf", "\"app.conf\""},
                 {"share/doc", "\"docs\""},
                 {"include", "sdk.download.dir / \"include\""},
                 {"include/app.h", "\"app.conf\""}},
                "[app, sdk]");
    auto r = run({"app.release"});
    EXPECT_EQ(r.exit_code, 1);
    contains(errors(r), {"app.release@linux-amd64-gcc tree", "\"include/app.h\"", "\"include\""});
    EXPECT_FALSE(Exists(out("app.release/tree")));
}

TEST_F(FilesTest, FILES001_S06_ASourceOutsideTheWorkspaceIsAnEvaluationError) {
    background1({{"bin/app", "app.bin.program"}, {"etc/passwd", "\"/etc/passwd\""}, {"share/doc", "\"docs\""}});
    auto r = run({"app.release"});
    EXPECT_NE(r.exit_code, 0);
    contains(errors(r), {"release/jolt.build:6:", "app.release", "\"etc/passwd\"", "\"/etc/passwd\""});
    EXPECT_TRUE(noJobRan(r));
    // Above the workspace root with .. too.
    background1({{"bin/app", "app.bin.program"}, {"etc/x", "\"../../x\""}, {"share/doc", "\"docs\""}});
    r = run({"app.release"});
    EXPECT_NE(r.exit_code, 0);
    contains(errors(r), {"release/jolt.build:6:", "\"etc/x\"", "\"../../x\""});
}

TEST_F(FilesTest, FILES001_S07_ADestinationThatIsntARelativePathIsAnEvaluationError) {
    for (const std::string key : {"/etc/app", "../app.conf", "etc//app", ""}) {
        background1({{"bin/app", "app.bin.program"}, {key, "\"app.conf\""}, {"share/doc", "\"docs\""}});
        auto r = run({"app.release"});
        EXPECT_NE(r.exit_code, 0) << key;
        contains(errors(r), {"release/jolt.build:6:", "app.release", "\"" + key + "\""});
        EXPECT_TRUE(noJobRan(r)) << key;
    }
}

TEST_F(FilesTest, FILES001_S08_LinksAreKeptAndOneLeadingOutsideTheTreeFails) {
    JOLT_SKIP_LINUX_WORKSPACE();
    needSandbox();
    ASSERT_TRUE(Symlink("LICENSE", Join(ws, "release/docs/COPYING")));
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string copying = out("app.release/tree/share/doc/COPYING");
    ASSERT_TRUE(IsSymlink(copying));
    EXPECT_EQ(Readlink(copying), "LICENSE");
    Remove(Join(ws, "release/docs/COPYING"));
    ASSERT_TRUE(Symlink("../app.conf", Join(ws, "release/docs/COPYING")));
    r = run({"app.release"});
    EXPECT_EQ(r.exit_code, 1);
    contains(errors(r), {"app.release@linux-amd64-gcc tree", "\"share/doc/COPYING\"", "\"../app.conf\""});
}

TEST_F(FilesTest, FILES001_S09_ATreeOfWorkspaceFilesHasOneFingerprintInEveryConfiguration) {
    write("manual/jolt.build", "task docs.tree {\n  use rule.tree {\n    files = { \"doc\" = \"docs\" }\n  }\n}\n");
    write("manual/docs/guide.md", "# Guide\n");
    auto r = run({"docs.tree@linux-amd64-gcc", "docs.tree@linux-arm64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // Its tree job and the artifact.layout job that places tree/'s
    // contents at the artifact's root (DSL-037 rule 9), each with one
    // fingerprint in both configurations.
    std::vector<std::vector<std::string>> fps;
    for (const auto& i : r.instances) {
        if (i.task != "docs.tree") continue;
        ASSERT_EQ(i.fingerprints.size(), 2u) << i.name;
        fps.push_back(i.fingerprints);
    }
    ASSERT_EQ(fps.size(), 2u);
    EXPECT_EQ(fps[0], fps[1]);
    std::size_t built = 0;
    for (std::size_t at = 0; (at = printed.find("succeeded docs.tree@", at)) != std::string::npos; ++at) {
        const std::string line = printed.substr(at, printed.find('\n', at) - at);
        if (line.find("artifact.layout") == std::string::npos) ++built;
    }
    EXPECT_EQ(built, 1u) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-arm64-gcc/docs.tree/tree/doc/guide.md")), "# Guide\n");
}

TEST_F(FilesTest, FILES001_S10_AWorkspaceSourceThatDoesntExistIsAnEvaluationError) {
    background1({{"bin/app", "app.bin.program"}, {"etc/extra.conf", "\"extra.conf\""}, {"share/doc", "\"docs\""}});
    auto r = run({"app.release"});
    EXPECT_NE(r.exit_code, 0);
    contains(errors(r), {"release/jolt.build:6:", "app.release", "\"etc/extra.conf\"", "extra.conf\"", "doesn't exist"});
    EXPECT_TRUE(noJobRan(r));
}

TEST_F(FilesTest, FILES001_S11_TwoUnassignedUsesOfRuleTreeAreAnEvaluationError) {
    background1({{"bin/app", "app.bin.program"}, {"etc/app.conf", "\"app.conf\""}, {"share/doc", "\"docs\""}}, "[app]", "  use rule.tree {",
                "  use rule.tree { files = { \"doc\" = \"docs\" } }\n");
    auto r = run({"app.release"});
    EXPECT_NE(r.exit_code, 0);
    contains(errors(r), {"app.release", "release/jolt.build:3", "release/jolt.build:10"});
    EXPECT_TRUE(noJobRan(r));
}

TEST_F(FilesTest, FILES001_S12_EmptyDirectoriesOfAWorkspaceDirectoryArentPlaced) {
    JOLT_SKIP_LINUX_WORKSPACE();
    needSandbox();
    MkdirAll(Join(ws, "release/docs/drafts"));
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(Exists(out("app.release/tree/share/doc/README.md")));
    EXPECT_FALSE(Exists(out("app.release/tree/share/doc/drafts")));
}

TEST_F(FilesTest, FILES001_AnEmptyTreeAndATreeArtifactReadByAnotherTask) {
    write("empty/jolt.build", "task empty.tree {\n  use rule.tree\n}\n\ntask docs.tree {\n  use rule.tree {\n    files = { \"doc\" = \"docs\" }\n  }\n}\n\n"
                              "task docs.zip {\n  requires = [docs.tree]\n  use rule.archive {\n    dir    = docs.tree.tree.dir\n    format = \"zip\"\n  }\n}\n");
    write("empty/docs/a.md", "a\n");
    auto r = run({"empty.tree", "docs.zip"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsDir(out("empty.tree/tree")));
    EXPECT_TRUE(IsEmptyDir(out("empty.tree/tree")));
    EXPECT_TRUE(IsRegular(out("docs.zip/dist/docs.zip.zip")));
}

// The root of a laid-out tree artifact (DSL-037 rule 9), its dir field, as
// the directory input of another task's command job: the job sees the
// tree's files below it.
TEST_F(FilesTest, DSL037_TheRootOfATreeArtifactIsADirectoryInputOfAnotherTasksJob) {
    needSandbox();
    write("build/rules/ls.rules", "rule ls.dir {\n  param dir: path\n  use host.jolttest\n  job {\n    inputs  = [dir]\n    outputs = [\"ls.txt\"]\n"
                                  "    run     = [\"${host.jolttest}\", \"__jolt-test\", \"lsdirs\", \"${out}/ls.txt\", dir]\n  }\n"
                                  "  export ls {\n    files = outputs(\"ls.txt\")\n  }\n}\n");
    write("docs/jolt.build", "task docs.tree {\n  use rule.tree {\n    files = { \"doc\" = \"docs\" }\n  }\n}\n\n"
                             "task docs.ls {\n  requires = [docs.tree]\n  use rule.ls.dir {\n    dir = docs.tree.tree.dir\n  }\n}\n");
    write("docs/docs/a.md", "a\n");
    auto r = run({"docs.ls"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string ls = ReadFile(out("docs.ls/ls/ls.txt"));
    EXPECT_NE(ls.find("/doc/a.md"), std::string::npos) << ls << printed;
}

// ---- FILES-002

TEST_F(FilesTest, FILES002_S01_ATreeResultIsPackedAsATarGzWithFixedMetadataInPathOrder) {
    JOLT_SKIP_LINUX_WORKSPACE();
    needSandbox();
    background2();
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const JobInfo* tree = job(r, "app.release@linux-amd64-gcc tree");
    const JobInfo* archive = job(r, "app.release@linux-amd64-gcc archive app.release.tar.gz");
    ASSERT_TRUE(tree && archive) << printed;
    EXPECT_GT(archive->started, tree->finished);
    EXPECT_TRUE(ran("app.release@linux-amd64-gcc archive app.release.tar.gz")) << printed;
    auto entries = readTar(gunzip(ReadFile(out("app.release/dist/app.release.tar.gz"))));
    ASSERT_EQ(entries.size(), 4u);
    std::vector<std::string> names;
    for (const auto& e : entries) {
        names.push_back(e.name);
        EXPECT_EQ(e.mtime, 0) << e.name;
        EXPECT_EQ(e.uid, 0) << e.name;
        EXPECT_EQ(e.gid, 0) << e.name;
        EXPECT_EQ(e.uname, "") << e.name;
        EXPECT_EQ(e.gname, "") << e.name;
    }
    EXPECT_EQ(names, (std::vector<std::string>{"bin/", "bin/app", "etc/", "etc/app.conf"}));
    EXPECT_EQ(entries[0].mode, 0755);
    EXPECT_EQ(entries[1].mode, 0755);
    EXPECT_EQ(entries[3].mode, 0644);
}

TEST_F(FilesTest, FILES002_S02_TheSameTreeGivesAByteIdenticalArchiveInAnotherWorkspace) {
    needSandbox();
    const std::string other = Join(base, "elsewhere", "second");
    workspace(other, 0600, 0700);  // as made with umask 0077
    background2();
    background2("  use rule.archive { dir = t.dir }", other);
    SetModTime(Join(other, "release/app.conf"), 1'600'000'000'000'000'000LL);
    SetModTime(Join(other, "app/app.sh"), 1'500'000'000'000'000'000LL);
    ASSERT_EQ(run({"app.release"}).exit_code, 0) << printed;
    auto r = run({"app.release"}, other, Join(base, "cache2"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string a = ReadFile(out("app.release/dist/app.release.tar.gz")), b = ReadFile(out("app.release/dist/app.release.tar.gz", other));
    ASSERT_FALSE(a.empty());
    EXPECT_EQ(sha256(a), sha256(b));
}

TEST_F(FilesTest, FILES002_S03_AZipKeepsSymbolicLinksAndEmptyDirectories) {
    JOLT_SKIP_LINUX_WORKSPACE();
    needSandbox();
    write("rootfs/jolt.build", "task rootfs.src {\n  use rule.mk.rootfs\n}\n\ntask rootfs {\n  requires = [rootfs.src]\n  use rule.tree {\n"
                               "    files = { \".\" = rootfs.src.download.dir }\n  }\n}\n\ntask rootfs.zip {\n  requires = [rootfs]\n  use rule.archive {\n"
                               "    dir    = rootfs.tree.dir\n    format = \"zip\"\n  }\n}\n");
    auto r = run({"rootfs", "rootfs.zip"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsSymlink(out("rootfs/tree/bin/sh")));
    EXPECT_TRUE(IsEmptyDir(out("rootfs/tree/tmp")));
    auto [zr, err] = gopp::zip::OpenReader(out("rootfs.zip/dist/rootfs.zip.zip"));
    ASSERT_FALSE(err) << err.Error().view();
    std::vector<std::string> names;
    for (const auto& f : zr->File) {
        names.push_back(std::string(f->Name.view()));
        EXPECT_EQ(f->ModifiedDate, (0 << 9) | (1 << 5) | 1) << f->Name.view();
        EXPECT_EQ(f->ModifiedTime, 0) << f->Name.view();
    }
    EXPECT_EQ(names, (std::vector<std::string>{"bin/", "bin/busybox", "bin/sh", "tmp/"}));
    ASSERT_EQ(zr->File.size(), 4u);
    const auto& sh = zr->File[2];
    EXPECT_EQ((sh->ExternalAttrs >> 16) & 0177777, 0120777u);
    auto [rc, oerr] = sh->Open();
    ASSERT_FALSE(oerr);
    auto [target, rerr] = gopp::io::ReadAll(*rc);
    EXPECT_EQ(std::string(gopp::asStringView(target)), "busybox");
    zr->Close();
}

TEST_F(FilesTest, FILES002_S04_ATarZstArchiveIsCompressedWithZstd) {
    JOLT_SKIP_LINUX_WORKSPACE();
    needSandbox();
    background2("  use rule.archive {\n    dir    = t.dir\n    format = \"tar.zst\"\n  }");
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string data = ReadFile(out("app.release/dist/app.release.tar.zst"));
    ASSERT_GT(data.size(), 4u);
    EXPECT_EQ(data.substr(0, 4), std::string("\x28\xb5\x2f\xfd", 4));
    auto [dec, err] = gopp::zstd::NewReader(gopp::bytes::NewBufferString(data));
    ASSERT_FALSE(err);
    auto [plain, rerr] = gopp::io::ReadAll(*dec);
    ASSERT_FALSE(rerr);
    std::vector<std::string> names;
    for (const auto& e : readTar(std::string(gopp::asStringView(plain)))) names.push_back(e.name);
    EXPECT_EQ(names, (std::vector<std::string>{"bin/", "bin/app", "etc/", "etc/app.conf"}));
}

TEST_F(FilesTest, FILES002_S05_UnpackingTheArchiveGivesBackTheTree) {
    JOLT_SKIP_LINUX_WORKSPACE();
    needSandbox();
    background2();
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // Unpacked as tar does, with go++'s archive/tar.
    const std::string unpacked = Join(base, "unpacked");
    std::map<std::string, std::pair<std::string, bool>> files;  // path -> content, executable
    for (const auto& e : readTar(gunzip(ReadFile(out("app.release/dist/app.release.tar.gz"))))) {
        if (e.type == '0') files[e.name] = {e.content, (e.mode & 0100) != 0};
    }
    std::map<std::string, std::pair<std::string, bool>> expected = {{"bin/app", {appProgram, true}}, {"etc/app.conf", {"level = 2\n", false}}};
    EXPECT_EQ(files, expected);
}

TEST_F(FilesTest, FILES002_S06_OnlyAChangeToTheTreePacksTheArchiveAgain) {
    needSandbox();
    background2();
    ASSERT_EQ(run({"app.release"}).exit_code, 0) << printed;
    SetModTime(Join(ws, "release/app.conf"), 1'600'000'000'000'000'000LL);
    auto r = run({"app.release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_FALSE(ran("app.release@linux-amd64-gcc tree")) << printed;
    EXPECT_FALSE(ran("app.release@linux-amd64-gcc archive app.release.tar.gz")) << printed;
}

TEST_F(FilesTest, FILES002_S07_AFormatThatIsntOneOfTheFourIsAnEvaluationError) {
    // Line 9 opens the block; one line can't hold two statements (DSL-001),
    // so format is set on line 11.
    background2("  use rule.archive {\n    dir    = t.dir\n    format = \"rar\"\n  }");
    auto r = run({"app.release"});
    EXPECT_NE(r.exit_code, 0);
    contains(errors(r), {"release/jolt.build:11:", "app.release", "format", "\"rar\""});
    EXPECT_TRUE(noJobRan(r));
}

TEST_F(FilesTest, FILES002_S08_AnInvalidArchiveNameIsAnEvaluationError) {
    for (const std::string name : {"", "..", "out/app"}) {
        background2("  use rule.archive {\n    dir  = t.dir\n    name = \"" + name + "\"\n  }");
        auto r = run({"app.release"});
        EXPECT_NE(r.exit_code, 0) << name;
        contains(errors(r), {"release/jolt.build:11:", "app.release", "name"});
        EXPECT_TRUE(noJobRan(r)) << name;
    }
}

TEST_F(FilesTest, FILES002_S09_AWorkspaceDirectoryThatDoesntExistIsAnEvaluationError) {
    write("docs/jolt.build", "task docs.zip {\n  use rule.archive {\n    dir = \"missing\"\n  }\n}\n");
    auto r = run({"docs.zip"});
    EXPECT_NE(r.exit_code, 0);
    contains(errors(r), {"docs/jolt.build:3:", "docs.zip", "dir", "\"docs/missing\"", "doesn't exist"});
    EXPECT_TRUE(noJobRan(r));
}

TEST_F(FilesTest, FILES002_AWorkspaceDirectoryIsPackedWithoutItsEmptyDirectories) {
    write("docs/jolt.build", "task docs.tar {\n  use rule.archive {\n    dir    = \"pages\"\n    format = \"tar\"\n  }\n}\n");
    write("docs/pages/index.md", "# Index\n");
    write("docs/pages/sub/a.md", "a\n");
    MkdirAll(Join(ws, "docs/pages/drafts"));
    auto r = run({"docs.tar"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::vector<std::string> names;
    for (const auto& e : readTar(ReadFile(out("docs.tar/dist/docs.tar.tar")))) names.push_back(e.name);
    EXPECT_EQ(names, (std::vector<std::string>{"index.md", "sub/", "sub/a.md"}));
}
