// Tests of the filter that masks secrets and drops msvc /showIncludes lines
// from a command's output as it is written (ENGINE-006 rule 29, SANDBOX-007,
// CXX-004 rule 12).
#include "engine/machine.hpp"
#include "engine/output_filter.hpp"

#include <gtest/gtest.h>

using namespace jolt::engine;
namespace sandbox = jolt::sandbox;

TEST(OutputFilter, ENGINE006_CompleteLinesAreEmittedAtOnce) {
    std::string seen;
    OutputFilter f({}, false, [&](std::string_view t, bool) { seen += t; });
    f.Write("a\nb", false);
    EXPECT_EQ(seen, "a\nb");  // "b" can't start a secret: nothing is held back
    f.Write("c\n", false);
    f.Close();
    EXPECT_EQ(seen, "a\nbc\n");
}

TEST(OutputFilter, ENGINE006_ASecretSplitAcrossWritesIsNeverEmitted) {
    std::string seen;
    OutputFilter f({"token123"}, false, [&](std::string_view t, bool) { seen += t; });
    f.Write("x tok", false);
    EXPECT_EQ(seen.find("tok"), std::string::npos);  // held back: could start the secret
    f.Write("en123 y\n", false);
    f.Close();
    EXPECT_EQ(seen, "x **** y\n");
    EXPECT_EQ(sandbox::JoinOutput(f.Emitted()), "x **** y\n");
}

TEST(OutputFilter, ENGINE006_AHeldBackStartThatIsNoSecretIsEmittedAtClose) {
    std::string seen;
    OutputFilter f({"token123"}, false, [&](std::string_view t, bool) { seen += t; });
    f.Write("a tok", false);
    EXPECT_EQ(seen, "a ");
    f.Write("x", false);
    EXPECT_EQ(seen, "a tokx");
    f.Write("tok", false);
    f.Close();
    EXPECT_EQ(seen, "a tokxtok");
}

TEST(OutputFilter, ENGINE006_AnUnfinishedLineThatCantStartASecretIsEmitted) {
    std::string seen;
    OutputFilter f({"zz"}, false, [&](std::string_view t, bool) { seen += t; });
    f.Write("55%", false);
    EXPECT_EQ(seen, "55%");
    f.Close();
    EXPECT_EQ(sandbox::JoinOutput(f.Emitted()), "55%");
}

TEST(OutputFilter, ENGINE006_EachPartKeepsItsStream) {
    std::vector<std::pair<std::string, bool>> seen;
    OutputFilter f({}, false, [&](std::string_view t, bool e) { seen.emplace_back(std::string(t), e); });
    f.Write("o\n", false);
    f.Write("e\n", true);
    f.Close();
    ASSERT_EQ(seen.size(), 2u);
    EXPECT_EQ(seen[0], (std::pair<std::string, bool>{"o\n", false}));
    EXPECT_EQ(seen[1], (std::pair<std::string, bool>{"e\n", true}));
    std::vector<sandbox::OutputPart> want{{"o\n", false}, {"e\n", true}};
    EXPECT_EQ(f.Emitted(), want);
}

TEST(OutputFilter, CXX004_ShowIncludesLinesAreDroppedAndTheirHeadersKept) {
    OutputFilter f({}, true, [](std::string_view, bool) {});
    f.Write("Note: including file: C:\\a.h\nmain.c\n", false);
    f.Close();
    EXPECT_EQ(sandbox::JoinOutput(f.Emitted()), "main.c\n");
    EXPECT_EQ(f.ShownIncludes(), (std::vector<std::string>{"C:\\a.h"}));
}

TEST(OutputFilter, CXX004_ASplitShowIncludesLineIsNeverEmitted) {
    std::string seen;
    OutputFilter f({}, true, [&](std::string_view t, bool) { seen += t; });
    f.Write("Note: incl", false);
    EXPECT_EQ(seen, "");
    f.Write("uding file:  C:\\b.h\r\nok", false);
    EXPECT_EQ(seen, "ok");
    f.Close();
    EXPECT_EQ(seen, "ok");
    EXPECT_EQ(f.ShownIncludes(), (std::vector<std::string>{"C:\\b.h"}));
}

TEST(OutputFilter, ENGINE006_ASecretEndingWhereAnotherStartsIsMasked) {
    OutputFilter f({"abca"}, false, [](std::string_view, bool) {});
    f.Write("token=abca", false);
    f.Write("\n", false);
    f.Close();
    EXPECT_EQ(sandbox::JoinOutput(f.Emitted()), "token=****\n");
}

TEST(OutputFilter, ENGINE006_AnOccurrenceIsNeverCutByAHeldBackPrefix) {
    OutputFilter f({"abcd", "cdz"}, false, [](std::string_view, bool) {});
    f.Write("abcd", false);
    f.Close();
    EXPECT_EQ(sandbox::JoinOutput(f.Emitted()), "****");
}

TEST(OutputFilter, ENGINE006_HeldBackTextKeepsItsPlaceAmongTheStreams) {
    OutputFilter f({"token123"}, false, [](std::string_view, bool) {});
    f.Write("a tok", false);
    f.Write("E\n", true);
    f.Write("x\n", false);
    f.Close();
    EXPECT_EQ(sandbox::JoinOutput(f.Emitted()), "a tokE\nx\n");
    std::vector<sandbox::OutputPart> want{{"a tok", false}, {"E\n", true}, {"x\n", false}};
    EXPECT_EQ(f.Emitted(), want);
}

TEST(OutputFilter, ENGINE006_AnOccurrenceNeedsNoInterleavedText) {
    OutputFilter f({"token123"}, false, [](std::string_view, bool) {});
    f.Write("tok", false);
    f.Write("x", true);
    f.Write("en123\n", false);
    f.Close();
    EXPECT_EQ(sandbox::JoinOutput(f.Emitted()), "tokxen123\n");
    OutputFilter g({"token123"}, false, [](std::string_view, bool) {});
    g.Write("tok", false);
    g.Write("en123\n", false);
    g.Close();
    EXPECT_EQ(sandbox::JoinOutput(g.Emitted()), "****\n");
}

TEST(OutputFilter, ENGINE006_AnyChunkingGivesWhatRedactGives) {
    const std::vector<std::vector<std::string>> sets = {{"abca"}, {"abab"}, {"ab", "abc"}, {"abcd", "cdz"}, {"a\nb"}, {"token", "ken1"}};
    const std::vector<std::string> texts = {"xabcabcay\n", "ababab\nabab", "abc ab abc\n", "abcdz abcd cdz", "a\nb a\nb\na", "token1 ken1 tokentoken1"};
    for (const auto& secrets : sets) {
        for (const auto& text : texts) {
            const std::string want = Redact(text, secrets);
            for (std::size_t split = 0; split <= text.size(); ++split) {
                std::string seen;
                OutputFilter f(secrets, false, [&](std::string_view t, bool) { seen += t; });
                f.Write(text.substr(0, split), false);
                // Nothing emitted so far holds an unmasked secret.
                for (const auto& s : secrets) EXPECT_EQ(seen.find(s), std::string::npos) << text << " split " << split;
                f.Write(text.substr(split), false);
                f.Close();
                EXPECT_EQ(sandbox::JoinOutput(f.Emitted()), want) << text << " split " << split;
                EXPECT_EQ(seen, want);
            }
            std::string seen;
            OutputFilter f(secrets, false, [&](std::string_view t, bool) { seen += t; });
            for (char c : text) f.Write(std::string_view(&c, 1), false);
            f.Close();
            EXPECT_EQ(seen, want) << text << " byte by byte";
        }
    }
}

TEST(OutputFilter, CXX010_ATidyJobsSummaryLinesAreDropped) {
    std::string seen;
    OutputFilter f({}, false, [&](std::string_view t, bool) { seen += t; }, true);
    f.Write("a.cpp:1:2: warning: w [bugprone-x]\n6553 warn", true);
    EXPECT_EQ(seen, "a.cpp:1:2: warning: w [bugprone-x]\n");  // the partial line is held back
    f.Write("ings generated.\nSuppressed 6553 warnings (6553 in non-user code).\nlast", true);
    EXPECT_EQ(seen, "a.cpp:1:2: warning: w [bugprone-x]\n");
    f.Close();
    EXPECT_EQ(seen, "a.cpp:1:2: warning: w [bugprone-x]\nlast");
    EXPECT_EQ(sandbox::JoinOutput(f.Emitted()), seen);
}

TEST(OutputFilter, CXX010_OtherJobsKeepLinesThatLookLikeSummaries) {
    std::string seen;
    OutputFilter f({}, false, [&](std::string_view t, bool) { seen += t; });
    f.Write("2 warnings generated.\n", true);
    f.Close();
    EXPECT_EQ(seen, "2 warnings generated.\n");
}

TEST(OutputFilter, CXX010_S19_ATidyJobsStdoutIsStderr) {
    std::vector<std::pair<std::string, bool>> seen;
    OutputFilter f({}, false, [&](std::string_view t, bool err) { seen.emplace_back(std::string(t), err); }, true);
    f.Write("a.cpp:1:2: warning: w [bugprone-x]\n", false);
    f.Write("1 warning generated.\n", true);
    f.Close();
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0].first, "a.cpp:1:2: warning: w [bugprone-x]\n");
    EXPECT_TRUE(seen[0].second);
    for (const auto& part : f.Emitted()) EXPECT_TRUE(part.to_stderr);
}

// A Ninja edge's msvc_deps_prefix names the lines instead (NINJA-001 rule 9).
TEST(OutputFilter, NINJA001_AnotherIncludeNotePrefix) {
    OutputFilter f({}, true, [](std::string_view, bool) {}, false, "Remarque : inclusion du fichier :");
    f.Write("Remarque : inclusion du fichier :  /jolt/ninja/a.h\nNote: including file: kept\n", false);
    f.Close();
    EXPECT_EQ(sandbox::JoinOutput(f.Emitted()), "Note: including file: kept\n");
    EXPECT_EQ(f.ShownIncludes(), (std::vector<std::string>{"/jolt/ninja/a.h"}));
}
