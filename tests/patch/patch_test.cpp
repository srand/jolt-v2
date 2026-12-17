// Unit tests of the primitive patch (PATCH-001): its field checks, the
// unified-diff parser, hunk matching (offsets, no fuzz, missing newlines,
// CRLF lines) and applying the files of a patch to a tree, with every way
// a file name could lead outside it.
#include "patch/patch.hpp"
#include "files/paths.hpp"
#include "sandbox/helper.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

using namespace jolt;
using dsl::Value;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

std::vector<patch::FilePatch> parse(const std::string& text) {
    auto r = patch::Parse(text);
    if (auto* e = std::get_if<patch::ParseError>(&r)) {
        ADD_FAILURE() << "line " << e->line << ": " << e->message;
        return {};
    }
    return std::get<std::vector<patch::FilePatch>>(r);
}

patch::ParseError parseError(const std::string& text) {
    auto r = patch::Parse(text);
    if (auto* e = std::get_if<patch::ParseError>(&r)) return *e;
    ADD_FAILURE() << "parsed";
    return {};
}

// The hunks of a one-file patch applied to content.
std::variant<std::string, patch::NoMatch> applyTo(const std::string& content, const std::string& diff, std::vector<patch::Offset>* offsets = nullptr) {
    auto files = parse(diff);
    if (files.size() != 1) {
        ADD_FAILURE() << files.size() << " files";
        return patch::NoMatch{};
    }
    return patch::ApplyHunks(content, files[0].hunks, offsets);
}

// s with its one occurrence of from replaced by to.
std::string replaced(std::string s, const std::string& from, const std::string& to) {
    auto at = s.find(from);
    EXPECT_NE(at, std::string::npos) << from;
    if (at != std::string::npos) s.replace(at, from.size(), to);
    return s;
}

std::string applied(const std::string& content, const std::string& diff, std::vector<patch::Offset>* offsets = nullptr) {
    auto r = applyTo(content, diff, offsets);
    if (auto* m = std::get_if<patch::NoMatch>(&r)) {
        ADD_FAILURE() << "hunk " << m->hunk << " matches nowhere";
        return {};
    }
    return std::get<std::string>(r);
}

const std::string zutil = "/* zutil.c */\n#include \"zutil.h\"\nint z_verbose = 0;\nconst char *zlibVersion(void) {\n    return \"1.3\";\n}\n"
                          "int zlibCompileFlags(void) {\n    return 0;\n}\n";

const std::string fix =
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

const std::string fixed = "/* zutil.c */\n#include \"zutil.h\"\nint z_verbose = 0;\nconst char *zlibVersion(void) {\n    return \"1.3\";\n}\n"
                          "int zlibCompileFlags(void) {\n    return 1;\n}\n";

}  // namespace

// ---- fields

TEST(PATCH001, StripDefaultsToOne) {
    cxx::FieldValues f{{"dir", Value::Path("src")}, {"patches", Value::List({Value::Path("p/1.patch")})}};
    auto r = patch::Check(f, "zlib.patched");
    ASSERT_TRUE(std::holds_alternative<patch::Job>(r));
    EXPECT_EQ(std::get<patch::Job>(r).strip, 1);
    EXPECT_EQ(patch::Outputs(), std::vector<std::string>{"tree/"});
}

TEST(PATCH001, EmptyPatchesAndANegativeStripAreErrors) {
    auto names = [](const std::string& f) { return "patch." + f; };
    cxx::FieldValues f{{"dir", Value::Path("src")}, {"patches", Value::List(std::vector<Value>{})}};
    auto r = patch::Check(f, "zlib.patched", names);
    ASSERT_TRUE(std::holds_alternative<patch::FieldError>(r));
    EXPECT_EQ(std::get<patch::FieldError>(r).field, "patches");
    EXPECT_NE(std::get<patch::FieldError>(r).message.find("\"zlib.patched\""), std::string::npos);
    EXPECT_NE(std::get<patch::FieldError>(r).message.find("patch.patches"), std::string::npos);
    f["patches"] = Value::List({Value::Path("p/1.patch")});
    f["strip"] = Value::Int(-1);
    r = patch::Check(f, "zlib.patched", names);
    ASSERT_TRUE(std::holds_alternative<patch::FieldError>(r));
    EXPECT_EQ(std::get<patch::FieldError>(r).field, "strip");
    EXPECT_NE(std::get<patch::FieldError>(r).message.find("patch.strip"), std::string::npos);
}

// ---- parsing

TEST(PATCH001, ParsesAHunkOfAGitDiff) {
    auto files = parse(fix);
    ASSERT_EQ(files.size(), 1u);
    const auto& f = files[0];
    EXPECT_TRUE(f.git);
    EXPECT_EQ(f.line, 1u);
    EXPECT_EQ(f.old_name, "a/zutil.c");
    EXPECT_EQ(f.new_name, "b/zutil.c");
    EXPECT_FALSE(f.created || f.deleted || f.renamed);
    ASSERT_EQ(f.hunks.size(), 1u);
    const auto& h = f.hunks[0];
    EXPECT_EQ(h.line, 5u);
    EXPECT_EQ(h.old_start, 6);
    EXPECT_EQ(h.old_count, 4);
    EXPECT_EQ(h.new_start, 6);
    EXPECT_EQ(h.new_count, 4);
    ASSERT_EQ(h.lines.size(), 5u);
    EXPECT_EQ(h.lines[2].op, '-');
    EXPECT_EQ(h.lines[2].text, "    return 0;");
    EXPECT_EQ(h.lines[3].op, '+');
}

TEST(PATCH001, ParsesDiffUHeadersWithTimestampsAndOmittedCounts) {
    auto files = parse("--- zutil.c.orig\t2024-01-02 10:00:00.000000000 +0100\n"
                       "+++ zutil.c\t2024-01-02 10:05:00.000000000 +0100\n"
                       "@@ -8 +8 @@\n"
                       "-    return 0;\n"
                       "+    return 1;\n");
    ASSERT_EQ(files.size(), 1u);
    EXPECT_FALSE(files[0].git);
    EXPECT_EQ(files[0].old_name, "zutil.c.orig");
    EXPECT_EQ(files[0].new_name, "zutil.c");
    ASSERT_EQ(files[0].hunks.size(), 1u);
    EXPECT_EQ(files[0].hunks[0].old_count, 1);
    EXPECT_EQ(files[0].hunks[0].new_count, 1);
}

TEST(PATCH001, ParsesSeveralFilesAndSkipsTheTextAroundThem) {
    auto files = parse("From 1111 Mon Sep 17 00:00:00 2001\nSubject: [PATCH] two files\n\n---\n a | 1 +\n\n"
                       "diff --git a/a.c b/a.c\n--- a/a.c\n+++ b/a.c\n@@ -1 +1,2 @@\n a\n+b\n"
                       "diff --git a/b.c b/b.c\n--- a/b.c\n+++ b/b.c\n@@ -1,2 +1 @@\n x\n-y\n@@ -10 +9 @@\n-z\n+w\n"
                       "-- \n2.40.0\n");
    ASSERT_EQ(files.size(), 2u);
    EXPECT_EQ(files[0].new_name, "b/a.c");
    EXPECT_EQ(files[1].new_name, "b/b.c");
    EXPECT_EQ(files[1].hunks.size(), 2u);
    EXPECT_EQ(files[1].line, 13u);
}

TEST(PATCH001, ParsesGitNewDeletedRenamedAndModeHeaders) {
    auto files = parse("diff --git a/extra.c b/extra.c\nnew file mode 100755\nindex 0000000..3333333\n--- /dev/null\n+++ b/extra.c\n@@ -0,0 +1 @@\n+x\n"
                       "diff --git a/old.c b/old.c\ndeleted file mode 100644\nindex 3333333..0000000\n--- a/old.c\n+++ /dev/null\n@@ -1 +0,0 @@\n-x\n"
                       "diff --git a/zlib.h b/include/zlib.h\nsimilarity index 100%\nrename from zlib.h\nrename to include/zlib.h\n"
                       "diff --git a/configure b/configure\nold mode 100644\nnew mode 100755\n"
                       "diff --git a/empty b/empty\nnew file mode 100644\nindex 0000000..e69de29\n");
    ASSERT_EQ(files.size(), 5u);
    EXPECT_TRUE(files[0].created);
    EXPECT_EQ(files[0].old_name, "");
    EXPECT_EQ(files[0].new_name, "b/extra.c");
    EXPECT_EQ(files[0].executable, std::optional<bool>(true));
    EXPECT_TRUE(files[1].deleted);
    EXPECT_EQ(files[1].new_name, "");
    EXPECT_TRUE(files[2].renamed);
    EXPECT_TRUE(files[2].unprefixed);
    EXPECT_EQ(files[2].old_name, "zlib.h");
    EXPECT_EQ(files[2].new_name, "include/zlib.h");
    EXPECT_TRUE(files[2].hunks.empty());
    EXPECT_EQ(files[3].executable, std::optional<bool>(true));
    EXPECT_EQ(files[3].old_name, "a/configure");
    EXPECT_TRUE(files[4].created);
    EXPECT_EQ(files[4].new_name, "b/empty");
    EXPECT_TRUE(files[4].hunks.empty());
}

TEST(PATCH001, ARenameWithChangesTakesItsNamesFromTheDashLines) {
    auto files = parse("diff --git a/zlib.h b/include/zlib.h\nsimilarity index 90%\nrename from zlib.h\nrename to include/zlib.h\nindex 1..2 100644\n"
                       "--- a/zlib.h\n+++ b/include/zlib.h\n@@ -1 +1 @@\n-a\n+b\n");
    ASSERT_EQ(files.size(), 1u);
    EXPECT_TRUE(files[0].renamed);
    EXPECT_FALSE(files[0].unprefixed);
    EXPECT_EQ(files[0].old_name, "a/zlib.h");
    EXPECT_EQ(files[0].new_name, "b/include/zlib.h");
    EXPECT_EQ(files[0].hunks.size(), 1u);
}

TEST(PATCH001, ParsesQuotedGitNames) {
    auto files = parse("diff --git \"a/caf\\303\\251 x.c\" \"b/caf\\303\\251 x.c\"\n--- \"a/caf\\303\\251 x.c\"\n+++ \"b/caf\\303\\251 x.c\"\n@@ -1 +1 @@\n-a\n+b\n");
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files[0].new_name, "b/caf\xc3\xa9 x.c");
}

TEST(PATCH001, NoNewlineAtEndOfFileMarksTheLineBeforeIt) {
    auto files = parse("--- a/f\n+++ b/f\n@@ -1,2 +1,2 @@\n a\n-b\n\\ No newline at end of file\n+c\n\\ No newline at end of file\n");
    ASSERT_EQ(files.size(), 1u);
    const auto& l = files[0].hunks[0].lines;
    ASSERT_EQ(l.size(), 3u);
    EXPECT_TRUE(l[0].eol);
    EXPECT_FALSE(l[1].eol);
    EXPECT_FALSE(l[2].eol);
}

TEST(PATCH001, AnEmptyLineInAHunkIsAnEmptyContextLine) {
    EXPECT_EQ(applied("a\n\nb\n", "--- a/f\n+++ b/f\n@@ -1,3 +1,3 @@\n a\n\n-b\n+c\n"), "a\n\nc\n");
}

TEST(PATCH001, AGitBinaryPatchIsAnErrorAtItsLine) {
    auto e = parseError("Subject: [PATCH] Add a logo\n\n---\ndiff --git a/logo.png b/logo.png\nnew file mode 100644\nindex 0000000..4444444\n"
                        "GIT binary patch\nliteral 4\nLcmZ?wbYK7g0PO%3\n\nliteral 0\nHcmV?d00001\n");
    EXPECT_EQ(e.line, 7u);
    EXPECT_NE(e.message.find("binary"), std::string::npos) << e.message;
    e = parseError("diff --git a/logo.png b/logo.png\nindex 1..2 100644\nBinary files a/logo.png and b/logo.png differ\n");
    EXPECT_EQ(e.line, 3u);
    e = parseError("Binary files a/logo.png and b/logo.png differ\n");
    EXPECT_EQ(e.line, 1u);
}

TEST(PATCH001, AnythingButAUnifiedDiffIsAnError) {
    EXPECT_EQ(parseError("").line, 1u);
    EXPECT_EQ(parseError("just some text\n").line, 1u);
    auto e = parseError("*** a/f\t2024\n--- b/f\t2024\n***************\n*** 1 ****\n! a\n--- 1 ----\n! b\n");
    EXPECT_EQ(e.line, 1u);
    EXPECT_NE(e.message.find("context diff"), std::string::npos);
    e = parseError("--- a/f\n+++ b/f\n@@ -1,2 +1,2 @@\n a\n?b\n");
    EXPECT_EQ(e.line, 5u);
    e = parseError("--- a/f\n+++ b/f\n@@ -1,2 +1,2 @@\n a\n");
    EXPECT_EQ(e.line, 3u);  // the hunk ends early
    e = parseError("--- a/f\n+++ b/f\n@@ -1 +1 @@\n-a\n-b\n+c\n");
    EXPECT_EQ(e.line, 5u);  // more old lines than the header says
    e = parseError("--- a/f\n+++ b/f\n@@ -x +1 @@\n");
    EXPECT_EQ(e.line, 3u);
    e = parseError("@@ -1 +1 @@\n-a\n+b\n");
    EXPECT_EQ(e.line, 1u);
    e = parseError("diff --git a/f b/f\ncopy from f\ncopy to g\n");
    EXPECT_EQ(e.line, 2u);
    e = parseError("diff --git a/l b/l\nnew file mode 120000\n--- /dev/null\n+++ b/l\n@@ -0,0 +1 @@\n+target\n");
    EXPECT_EQ(e.line, 2u);
    EXPECT_NE(e.message.find("symbolic link"), std::string::npos);
}

// ---- names

TEST(PATCH001, StripDropsLeadingPartsAsPatchPDoes) {
    auto ok = [](const std::string& n, std::int64_t s) {
        auto r = patch::StripName(n, s);
        EXPECT_EQ(r.index(), 0u) << n << ": " << std::get<1>(r);
        return r.index() == 0 ? std::get<0>(r) : std::string();
    };
    EXPECT_EQ(ok("a/zutil.c", 1), "zutil.c");
    EXPECT_EQ(ok("zutil.c", 0), "zutil.c");
    EXPECT_EQ(ok("x/y/src/zutil.c", 2), "src/zutil.c");
    EXPECT_EQ(ok("a//src/./zutil.c", 1), "src/zutil.c");
    EXPECT_EQ(ok("/abs/zutil.c", 1), "abs/zutil.c");  // its leading slash is the first part
    auto r = patch::StripName("zutil.c", 1);
    ASSERT_EQ(r.index(), 1u);
    EXPECT_NE(std::get<1>(r).find("fewer than 1"), std::string::npos);
}

// Security: absolute names and .. parts, after strip, in every form.
TEST(PATCH001, Security_AbsoluteNamesAndDotDotPartsAreRefused) {
    struct Case {
        std::string name;
        std::int64_t strip;
        std::string why;
    };
    for (const auto& c : std::vector<Case>{{"/etc/passwd", 0, "absolute"},
                                           {"a//etc/passwd", 0, ""},  // not absolute, but checked below
                                           {"b/../../etc/evil", 1, "\"..\""},
                                           {"b/x/../../../etc/evil", 1, "\"..\""},
                                           {"..", 0, "\"..\""},
                                           {"b/..", 1, "\"..\""},
                                           {"b/x/..\\..\\evil", 1, "\"..\""},
                                           {"b/\\etc\\evil", 1, "absolute"},
                                           {"b/C:/evil", 1, "absolute"},
                                           {"b/", 1, "names no file"},
                                           {"b/.", 1, "names no file"}}) {
        auto r = patch::StripName(c.name, c.strip);
        if (c.why.empty()) {
            EXPECT_EQ(r.index(), 0u) << c.name;
            continue;
        }
        ASSERT_EQ(r.index(), 1u) << c.name << " -> " << std::get<0>(r);
        EXPECT_NE(std::get<1>(r).find(c.why), std::string::npos) << std::get<1>(r);
    }
}

// ---- hunks

TEST(PATCH001, AHunkAppliesAtItsStatedLine) {
    std::vector<patch::Offset> offsets;
    EXPECT_EQ(applied(zutil, fix, &offsets), fixed);
    EXPECT_TRUE(offsets.empty());
}

TEST(PATCH001, AHunkAppliesAtAnOffsetBelowOrAbove) {
    std::vector<patch::Offset> offsets;
    EXPECT_EQ(applied("// 1\n// 2\n// 3\n" + zutil, fix, &offsets), "// 1\n// 2\n// 3\n" + fixed);
    ASSERT_EQ(offsets.size(), 1u);
    EXPECT_EQ(offsets[0].hunk, 0u);
    EXPECT_EQ(offsets[0].offset, 3);
    offsets.clear();
    std::string shorter = zutil.substr(zutil.find('\n') + 1);  // one line less above the hunk
    EXPECT_EQ(applied(shorter, fix, &offsets), fixed.substr(fixed.find('\n') + 1));
    ASSERT_EQ(offsets.size(), 1u);
    EXPECT_EQ(offsets[0].offset, -1);
}

TEST(PATCH001, TheNearestMatchWins) {
    // "x" matches at lines 2 and 9; the hunk says line 7.
    std::string content = "a\nx\nb\nc\nd\ne\nf\ng\nx\nh\n";
    std::vector<patch::Offset> offsets;
    EXPECT_EQ(applied(content, "--- a/f\n+++ b/f\n@@ -7 +7 @@\n-x\n+y\n", &offsets), "a\nx\nb\nc\nd\ne\nf\ng\ny\nh\n");
    ASSERT_EQ(offsets.size(), 1u);
    EXPECT_EQ(offsets[0].offset, 2);
}

TEST(PATCH001, NoFuzzAContextLineThatDiffersMatchesNowhere) {
    std::string diff = replaced(fix, " int zlibCompileFlags(void) {", " int zlibCompileFlags(int x) {");
    auto r = applyTo(zutil, diff);
    ASSERT_TRUE(std::holds_alternative<patch::NoMatch>(r));
    EXPECT_EQ(std::get<patch::NoMatch>(r).hunk, 0u);
    // Nor does whitespace differ.
    diff = replaced(fix, "-    return 0;", "-  return 0;");
    EXPECT_TRUE(std::holds_alternative<patch::NoMatch>(applyTo(zutil, diff)));
}

TEST(PATCH001, LaterHunksMoveByTheLinesEarlierOnesAddedAndNeverMatchBeforeThem) {
    std::string content = "1\n2\n3\n4\n5\n6\n7\n8\n";
    // The first adds two lines; the second states its line in the old file.
    std::vector<patch::Offset> offsets;
    EXPECT_EQ(applied(content, "--- a/f\n+++ b/f\n@@ -1,2 +1,4 @@\n 1\n+1a\n+1b\n 2\n@@ -7,2 +9,2 @@\n 7\n-8\n+8x\n", &offsets), "1\n1a\n1b\n2\n3\n4\n5\n6\n7\n8x\n");
    EXPECT_TRUE(offsets.empty());
    // A hunk whose lines appear only before the previous one fails.
    auto r = applyTo("a\nb\nc\n", "--- a/f\n+++ b/f\n@@ -3 +3 @@\n-c\n+C\n@@ -4 +4 @@\n-a\n+A\n");
    ASSERT_TRUE(std::holds_alternative<patch::NoMatch>(r));
    EXPECT_EQ(std::get<patch::NoMatch>(r).hunk, 1u);
}

TEST(PATCH001, NoNewlineAtEndOfFileIsAddedRemovedAndMatchedExactly) {
    // Adds the newline.
    EXPECT_EQ(applied("a\nb", "--- a/f\n+++ b/f\n@@ -1,2 +1,2 @@\n a\n-b\n\\ No newline at end of file\n+b\n"), "a\nb\n");
    // Removes it.
    EXPECT_EQ(applied("a\nb\n", "--- a/f\n+++ b/f\n@@ -1,2 +1,2 @@\n a\n-b\n+b\n\\ No newline at end of file\n"), "a\nb");
    // A context line without one.
    EXPECT_EQ(applied("a\nb", "--- a/f\n+++ b/f\n@@ -1,2 +1,2 @@\n-a\n+A\n b\n\\ No newline at end of file\n"), "A\nb");
    // The file's last line has a newline that the hunk says it hasn't: no match.
    EXPECT_TRUE(std::holds_alternative<patch::NoMatch>(applyTo("a\nb\n", "--- a/f\n+++ b/f\n@@ -1,2 +1,2 @@\n-a\n+A\n b\n\\ No newline at end of file\n")));
}

TEST(PATCH001, CrlfLinesMatchAndStayCrlf) {
    std::string content = "one\r\ntwo\r\nthree\r\n";
    EXPECT_EQ(applied(content, "--- a/f\r\n+++ b/f\r\n@@ -1,3 +1,3 @@\r\n one\r\n-two\r\n+TWO\r\n three\r\n"), "one\r\nTWO\r\nthree\r\n");
    // A hunk with LF lines doesn't match CRLF lines: no fuzz.
    EXPECT_TRUE(std::holds_alternative<patch::NoMatch>(applyTo(content, "--- a/f\n+++ b/f\n@@ -1,3 +1,3 @@\n one\n-two\n+TWO\n three\n")));
}

TEST(PATCH001, ANewFilesHunkAppliesToNothing) {
    EXPECT_EQ(applied("", "--- /dev/null\n+++ b/f\n@@ -0,0 +1,2 @@\n+a\n+b\n"), "a\nb\n");
}

// ---- applying to a tree

namespace {

class PatchTreeTest : public ::testing::Test {
protected:
    std::string base, tree, outside;
    void SetUp() override {
        auto [home, set] = gos::LookupEnv("HOME");
        base = filepath::Join(set ? home.str() : std::string("."), ".cache", "jolt-tests",
                              "patch-" + std::to_string(gos::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name())
                   .str();
        (void)gos::RemoveAll(base);
        tree = filepath::Join(base, "job", "out", "tree").str();
        outside = filepath::Join(base, "outside").str();
        ASSERT_FALSE(gos::MkdirAll(tree, 0777));
        ASSERT_FALSE(gos::MkdirAll(outside, 0777));
        write("zutil.c", zutil);
        write("zlib.h", "#define ZLIB_VERSION \"1.3\"\n");
        write("configure", "#!/bin/sh\n");
        write(filepath::Join(outside, "victim").str(), "keep\n");
    }
    void TearDown() override { (void)gos::RemoveAll(base); }
    void write(const std::string& rel, const std::string& text) {
        std::string p = filepath::IsAbs(rel) ? rel : filepath::Join(tree, rel).str();
        (void)gos::MkdirAll(filepath::Dir(p), 0777);
        (void)gos::WriteFile(p, text, 0666);
    }
    static std::string read(const std::string& p) {
        auto [data, err] = gos::ReadFile(p);
        return std::string(gopp::asStringView(data));
    }
    static bool executable(const std::string& p) {
        auto [fi, err] = gos::Stat(p);
        return !err && (fi->Mode() & gos::FileMode(0100));
    }
    // Whether p exists, following a symbolic link there.
    static bool exists(const std::string& p) { return !gos::Stat(p).second; }
    static bool isSymlink(const std::string& p) {
        auto [fi, err] = gos::Lstat(p);
        return !err && (fi->Mode() & gos::ModeSymlink);
    }
    static std::vector<std::string> names(const std::string& dir) {
        std::vector<std::string> out;
        for (const auto& e : gos::ReadDir(dir).first) out.push_back(e->Name().str());
        return out;
    }
    std::variant<patch::Applied, std::string> apply(const std::string& diff, std::int64_t strip = 1) {
        auto files = parse(diff);
        return patch::Apply(files, "patches/p.patch", strip, tree);
    }
    std::string error(const std::string& diff, std::int64_t strip = 1) {
        auto r = apply(diff, strip);
        if (auto* e = std::get_if<std::string>(&r)) return *e;
        ADD_FAILURE() << "applied";
        return {};
    }
    // Nothing below base but the tree and outside/victim changed.
    void nothingWrittenOutside() {
        EXPECT_EQ(read(filepath::Join(outside, "victim").str()), "keep\n");
        std::size_t n = 0;
        ASSERT_FALSE(filepath::WalkDir(outside, [&](std::string_view path, const gopp::ptr<gopp::fs::DirEntry>&, gopp::error err) -> gopp::error {
            if (err) return err;
            if (path != outside) ++n;
            return nullptr;
        }));
        EXPECT_EQ(n, 1u);
        for (const auto& e : names(base)) EXPECT_TRUE(e == "job" || e == "outside") << filepath::Join(base, e);
        for (const auto& e : names(filepath::Join(base, "job").str())) EXPECT_EQ(e, "out") << filepath::Join(base, "job", e);
        for (const auto& e : names(filepath::Join(base, "job", "out").str())) EXPECT_EQ(e, "tree") << filepath::Join(base, "job", "out", e);
    }
};

}  // namespace

TEST_F(PatchTreeTest, ChangesAFileAndKeepsItsExecutableFlag) {
    {
        auto [fi, err] = gos::Stat(filepath::Join(tree, "zutil.c"));
        ASSERT_FALSE(err);
        ASSERT_FALSE(gos::Chmod(filepath::Join(tree, "zutil.c"), fi->Mode().Perm() | gos::FileMode(0100)));
    }
    auto r = apply(fix);
    ASSERT_TRUE(std::holds_alternative<patch::Applied>(r)) << std::get<std::string>(r);
    EXPECT_EQ(read(filepath::Join(tree, "zutil.c").str()), fixed);
    EXPECT_EQ(executable(filepath::Join(tree, "zutil.c").str()), jolt::testing::FilesCanBeExecutable);  // IDENT-001: none on Windows
    EXPECT_TRUE(std::get<patch::Applied>(r).notes.empty());
}

TEST_F(PatchTreeTest, AnOffsetIsANoteNamingThePatchTheFileTheHunkAndTheOffset) {
    write("zutil.c", "// 1\n// 2\n// 3\n" + zutil);
    auto r = apply(fix);
    ASSERT_TRUE(std::holds_alternative<patch::Applied>(r)) << std::get<std::string>(r);
    const auto& notes = std::get<patch::Applied>(r).notes;
    ASSERT_EQ(notes.size(), 1u);
    EXPECT_EQ(notes[0], "note: patches/p.patch:5: hunk #1 of zutil.c applied at an offset of 3 lines");
}

TEST_F(PatchTreeTest, AHunkThatMatchesNowhereNamesThePatchItsLineAndTheFile) {
    std::string diff = replaced(fix, " int zlibCompileFlags(void) {", " int zlibCompileFlags(int x) {");
    EXPECT_EQ(error(diff), "patches/p.patch:5: hunk #1 of zutil.c matches no line of the file");
}

TEST_F(PatchTreeTest, CreatesDeletesRenamesAndChangesModes) {
    write("lib/old.c", "x\n");
    auto r = apply("diff --git a/extra.c b/extra.c\nnew file mode 100755\n--- /dev/null\n+++ b/extra.c\n@@ -0,0 +1 @@\n+int extra;\n"
                   "diff --git a/lib/old.c b/lib/old.c\ndeleted file mode 100644\n--- a/lib/old.c\n+++ /dev/null\n@@ -1 +0,0 @@\n-x\n"
                   "diff --git a/zlib.h b/include/zlib.h\nsimilarity index 100%\nrename from zlib.h\nrename to include/zlib.h\n"
                   "diff --git a/configure b/configure\nold mode 100644\nnew mode 100755\n"
                   "diff --git a/zutil.c b/src/zutil.c\nsimilarity index 80%\nrename from zutil.c\nrename to src/zutil.c\n--- a/zutil.c\n+++ b/src/zutil.c\n"
                   "@@ -8 +8 @@\n-    return 0;\n+    return 1;\n");
    ASSERT_TRUE(std::holds_alternative<patch::Applied>(r)) << std::get<std::string>(r);
    EXPECT_EQ(read(filepath::Join(tree, "extra.c").str()), "int extra;\n");
    EXPECT_EQ(executable(filepath::Join(tree, "extra.c").str()), jolt::testing::FilesCanBeExecutable);  // IDENT-001: none on Windows
    EXPECT_FALSE(exists(filepath::Join(tree, "lib/old.c").str()));
    EXPECT_FALSE(exists(filepath::Join(tree, "lib").str()));  // left empty by the deletion
    EXPECT_FALSE(exists(filepath::Join(tree, "zlib.h").str()));
    EXPECT_EQ(read(filepath::Join(tree, "include/zlib.h").str()), "#define ZLIB_VERSION \"1.3\"\n");
    EXPECT_TRUE(executable(filepath::Join(tree, "configure").str()));
    EXPECT_FALSE(exists(filepath::Join(tree, "zutil.c").str()));
    EXPECT_EQ(read(filepath::Join(tree, "src/zutil.c").str()), fixed);
}

TEST_F(PatchTreeTest, ADiffUPatchCreatesWithDevNullOrTheEpoch) {
    auto r = apply("--- /dev/null\n+++ b/a.c\n@@ -0,0 +1 @@\n+a\n"
              "--- x/b.c\t1970-01-01 00:00:00.000000000 +0000\n+++ y/b.c\t2024-01-01 00:00:00.000000000 +0000\n@@ -0,0 +1 @@\n+b\n");
    ASSERT_TRUE(std::holds_alternative<patch::Applied>(r)) << std::get<std::string>(r);
    EXPECT_EQ(read(filepath::Join(tree, "a.c").str()), "a\n");
    EXPECT_EQ(read(filepath::Join(tree, "b.c").str()), "b\n");
}

TEST_F(PatchTreeTest, SeveralChangesToOneFileApplyInOrder) {
    auto r = apply(fix + "diff --git a/zutil.c b/zutil.c\n--- a/zutil.c\n+++ b/zutil.c\n@@ -8 +8 @@\n-    return 1;\n+    return 2;\n");
    ASSERT_TRUE(std::holds_alternative<patch::Applied>(r)) << std::get<std::string>(r);
    EXPECT_NE(read(filepath::Join(tree, "zutil.c").str()).find("return 2;"), std::string::npos);
}

TEST_F(PatchTreeTest, AChangeToAFileThatDoesntExistFails) {
    std::string diff = fix;
    for (auto at = diff.find("zutil.c"); at != std::string::npos; at = diff.find("zutil.c", at + 1)) diff.replace(at, 7, "nofile.c");
    EXPECT_EQ(error(diff), "patches/p.patch:1: nofile.c doesn't exist");
}

TEST_F(PatchTreeTest, ANewFileThatExistsFails) {
    EXPECT_EQ(error("diff --git a/zlib.h b/zlib.h\nnew file mode 100644\n--- /dev/null\n+++ b/zlib.h\n@@ -0,0 +1 @@\n+x\n"),
              "patches/p.patch:1: the new file zlib.h already exists");
    EXPECT_EQ(read(filepath::Join(tree, "zlib.h").str()), "#define ZLIB_VERSION \"1.3\"\n");
}

TEST_F(PatchTreeTest, ARenameOntoAFileThatExistsFails) {
    EXPECT_EQ(error("diff --git a/zlib.h b/configure\nsimilarity index 100%\nrename from zlib.h\nrename to configure\n"),
              "patches/p.patch:1: zlib.h can't be renamed to configure, which exists");
    EXPECT_TRUE(exists(filepath::Join(tree, "zlib.h").str()));
    EXPECT_EQ(read(filepath::Join(tree, "configure").str()), "#!/bin/sh\n");
}

TEST_F(PatchTreeTest, ADeletionThatLeavesLinesFails) {
    EXPECT_NE(error("--- a/zlib.h\n+++ /dev/null\n@@ -1,0 +0,0 @@\n").find("zlib.h"), std::string::npos);
}

// Security: every way a name could lead outside the tree.

TEST_F(PatchTreeTest, Security_ANewFileWithDotDotIsRefused) {
    std::string e = error("diff --git a/../../etc/evil b/../../etc/evil\nnew file mode 100644\n--- /dev/null\n+++ b/../../etc/evil\n@@ -0,0 +1 @@\n+evil\n");
    EXPECT_NE(e.find("patches/p.patch:1:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"../../etc/evil\""), std::string::npos) << e;
    nothingWrittenOutside();
}

TEST_F(PatchTreeTest, Security_AnAbsoluteNameIsRefused) {
    std::string target = filepath::Join(outside, "victim").str();
    std::string e = error("--- " + target + "\n+++ " + target + "\n@@ -1 +1 @@\n-keep\n+evil\n", 0);
    EXPECT_NE(e.find("is absolute"), std::string::npos) << e;
    nothingWrittenOutside();
}

TEST_F(PatchTreeTest, Security_ARenameOutOfOrIntoDotDotIsRefused) {
    EXPECT_NE(error("diff --git a/zlib.h b/../outside/zlib.h\nrename from zlib.h\nrename to ../outside/zlib.h\n").find("\"..\""), std::string::npos);
    EXPECT_NE(error("diff --git a/../outside/victim b/stolen\nrename from ../outside/victim\nrename to stolen\n").find("\"..\""), std::string::npos);
    EXPECT_TRUE(exists(filepath::Join(tree, "zlib.h").str()));
    EXPECT_FALSE(exists(filepath::Join(tree, "stolen").str()));
    nothingWrittenOutside();
}

TEST_F(PatchTreeTest, Security_ADirectoryLinkLeadingOutsideIsNotFollowed) {
    // A relative link that climbs out, and an absolute one.
    ASSERT_FALSE(gos::Symlink("../../../outside", filepath::Join(tree, "up").str()));
    ASSERT_FALSE(gos::Symlink(outside, filepath::Join(tree, "abs").str()));
    for (std::string dir : {"up", "abs"}) {
        std::string e = error("diff --git a/" + dir + "/evil b/" + dir + "/evil\nnew file mode 100644\n--- /dev/null\n+++ b/" + dir + "/evil\n@@ -0,0 +1 @@\n+evil\n");
        EXPECT_NE(e.find("symbolic link"), std::string::npos) << e;
        EXPECT_NE(e.find(dir + "/evil"), std::string::npos) << e;
        e = error("--- a/" + dir + "/victim\n+++ b/" + dir + "/victim\n@@ -1 +1 @@\n-keep\n+evil\n");
        EXPECT_NE(e.find("symbolic link"), std::string::npos) << e;
        e = error("diff --git a/" + dir + "/victim b/victim\nrename from " + dir + "/victim\nrename to victim\n");
        EXPECT_NE(e.find("symbolic link"), std::string::npos) << e;
        e = error("diff --git a/zlib.h b/" + dir + "/zlib.h\nrename from zlib.h\nrename to " + dir + "/zlib.h\n");
        EXPECT_NE(e.find("symbolic link"), std::string::npos) << e;
        e = error("--- a/" + dir + "/victim\n+++ /dev/null\n@@ -1 +0,0 @@\n-keep\n");
        EXPECT_NE(e.find("symbolic link"), std::string::npos) << e;
    }
    // A chain of links inside the tree that ends outside.
    ASSERT_FALSE(gos::Symlink("up", filepath::Join(tree, "chain").str()));
    EXPECT_NE(error("--- a/chain/victim\n+++ b/chain/victim\n@@ -1 +1 @@\n-keep\n+evil\n").find("symbolic link"), std::string::npos);
    // A link inside a subdirectory that climbs above the tree.
    ASSERT_FALSE(gos::MkdirAll(filepath::Join(tree, "sub").str(), 0777));
    ASSERT_FALSE(gos::Symlink("../..", filepath::Join(tree, "sub", "parent").str()));
    EXPECT_NE(error("--- a/sub/parent/outside/victim\n+++ b/sub/parent/outside/victim\n@@ -1 +1 @@\n-keep\n+evil\n").find("symbolic link"), std::string::npos);
    nothingWrittenOutside();
}

TEST_F(PatchTreeTest, Security_AFileLinkIsNeverWrittenThrough) {
    ASSERT_FALSE(gos::Symlink(filepath::Join(outside, "victim").str(), filepath::Join(tree, "victim").str()));
    ASSERT_FALSE(gos::Symlink("zlib.h", filepath::Join(tree, "inside").str()));
    EXPECT_NE(error("--- a/victim\n+++ b/victim\n@@ -1 +1 @@\n-keep\n+evil\n").find("is a symbolic link"), std::string::npos);
    EXPECT_NE(error("--- a/inside\n+++ b/inside\n@@ -1 +1 @@\n-#define ZLIB_VERSION \"1.3\"\n+x\n").find("is a symbolic link"), std::string::npos);
    // A new file where a link is: it exists.
    EXPECT_NE(error("diff --git a/victim b/victim\nnew file mode 100644\n--- /dev/null\n+++ b/victim\n@@ -0,0 +1 @@\n+evil\n").find("already exists"),
              std::string::npos);
    EXPECT_NE(error("diff --git a/zlib.h b/victim\nrename from zlib.h\nrename to victim\n").find("exists"), std::string::npos);
    // A dangling link that points outside counts as existing too.
    ASSERT_FALSE(gos::Symlink(filepath::Join(outside, "new").str(), filepath::Join(tree, "dangling").str()));
    EXPECT_NE(error("diff --git a/dangling b/dangling\nnew file mode 100644\n--- /dev/null\n+++ b/dangling\n@@ -0,0 +1 @@\n+evil\n").find("already exists"),
              std::string::npos);
    EXPECT_FALSE(exists(filepath::Join(outside, "new").str()));
    nothingWrittenOutside();
}

TEST_F(PatchTreeTest, ADirectoryLinkInsideTheTreeIsFollowed) {
    ASSERT_FALSE(gos::MkdirAll(filepath::Join(tree, "include").str(), 0777));
    write("include/zconf.h", "a\n");
    ASSERT_FALSE(gos::Symlink("include", filepath::Join(tree, "inc").str()));
    auto r = apply("--- a/inc/zconf.h\n+++ b/inc/zconf.h\n@@ -1 +1 @@\n-a\n+b\n");
    ASSERT_TRUE(std::holds_alternative<patch::Applied>(r)) << std::get<std::string>(r);
    EXPECT_EQ(read(filepath::Join(tree, "include/zconf.h").str()), "b\n");
    EXPECT_TRUE(isSymlink(filepath::Join(tree, "inc").str()));
}
