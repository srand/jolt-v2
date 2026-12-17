// Tests of the filter that masks secrets and drops msvc /showIncludes lines
// from a command's output as it is written (ENGINE-006 rule 29, SANDBOX-007,
// CXX-004 rule 12).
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
