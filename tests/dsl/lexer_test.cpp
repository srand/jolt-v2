#include "dsl/lexer.hpp"

#include <gtest/gtest.h>

using namespace jolt::dsl;

TEST(DSL001Lexer, NamesMayContainHyphensAndPatterns) {
    auto r = Lex("default_config = linux-amd64-gcc\ntask ${name}.valgrind {");
    ASSERT_FALSE(r.error);
    ASSERT_EQ(r.tokens.size(), 9u);
    EXPECT_EQ(r.tokens[2].text, "linux-amd64-gcc");
    EXPECT_EQ(r.tokens[4].text, "${name}");
    EXPECT_TRUE(r.tokens[3].newline_before);
}

TEST(DSL001Lexer, CommentsRunToTheEndOfTheLine) {
    auto r = Lex("# a comment\nx = 1 # another\n");
    ASSERT_FALSE(r.error);
    ASSERT_EQ(r.tokens.size(), 4u);
    EXPECT_EQ(r.tokens[0].pos.line, 2);
}

TEST(DSL001Lexer, StringsKeepInterpolationRaw) {
    auto r = Lex(R"(x = "${f("}")}.pb.cc")");
    ASSERT_FALSE(r.error);
    EXPECT_EQ(r.tokens[2].kind, Tok::string);
    EXPECT_EQ(r.tokens[2].text, R"(${f("}")}.pb.cc)");
}

TEST(DSL001Lexer, UnterminatedStringNamesItsStart) {
    auto r = Lex("x = \"abc\ny = 1");
    ASSERT_TRUE(r.error);
    EXPECT_EQ(r.error->first.line, 1);
    EXPECT_EQ(r.error->first.col, 5);
}

TEST(DSL001Lexer, SemicolonsAreRejected) {
    auto r = Lex("x = 1; y = 2");
    ASSERT_TRUE(r.error);
    EXPECT_EQ(r.error->first.col, 6);
    EXPECT_NE(r.error->second.find("newlines"), std::string::npos);
}

// A name may start with digits, so that a definition's name that does is
// reported against the naming rule (DSL-004, DSL-005).
TEST(DSL004Lexer, NamesMayStartWithDigits) {
    auto r = Lex("task gfx.2d {\nconfig 64bit-gcc {");
    ASSERT_FALSE(r.error) << r.error->second;
    ASSERT_EQ(r.tokens.size(), 9u);
    EXPECT_EQ(r.tokens[3].kind, Tok::ident);
    EXPECT_EQ(r.tokens[3].text, "2d");
    EXPECT_EQ(r.tokens[6].kind, Tok::ident);
    EXPECT_EQ(r.tokens[6].text, "64bit-gcc");
}

TEST(DSL004Lexer, NumbersStayNumbers) {
    auto r = Lex("x = 42\ny = 4 GiB");
    ASSERT_FALSE(r.error);
    EXPECT_EQ(r.tokens[2].kind, Tok::integer);
    EXPECT_EQ(r.tokens[5].kind, Tok::integer);
    EXPECT_EQ(r.tokens[6].kind, Tok::ident);
}

TEST(DSL004, NamingRuleOfTaskPresetRuleClassAndComponentNames) {
    EXPECT_FALSE(BadNamePart("lib"));
    EXPECT_FALSE(BadNamePart("jolt.lib"));
    EXPECT_FALSE(BadNamePart("gopp.protoc_gen_gopp"));
    EXPECT_FALSE(BadNamePart("_x.Y9._"));
    EXPECT_EQ(BadNamePart("net-utils"), "net-utils");
    EXPECT_EQ(BadNamePart("gfx.2d"), "2d");
    EXPECT_EQ(BadNamePart("a.b-c.d"), "b-c");
    EXPECT_EQ(BadNamePart("a..b"), "");
    EXPECT_EQ(BadNamePart("a."), "");
    EXPECT_EQ(BadNamePart(""), "");
    EXPECT_EQ(BadNamePart("caf\xc3\xa9"), "caf\xc3\xa9");  // ASCII only
    EXPECT_EQ(BadNamePart("a.b c"), "b c");
}

TEST(DSL005, NamingRuleOfConfigurationNames) {
    EXPECT_FALSE(BadNamePart("linux-amd64-gcc", true));
    EXPECT_FALSE(BadNamePart("linux.amd64-gcc_14", true));
    EXPECT_EQ(BadNamePart("64bit-gcc", true), "64bit-gcc");
    EXPECT_EQ(BadNamePart("-gcc", true), "-gcc");
    EXPECT_EQ(BadNamePart("linux.-x", true), "-x");
    EXPECT_EQ(BadNamePart("linux+gcc", true), "linux+gcc");
}

TEST(DSL004, BadNameMessageNamesTheNameAndThePart) {
    EXPECT_EQ(BadNameMessage("task", "gfx.2d", "2d"),
              "the task name \"gfx.2d\" breaks the naming rule in its part \"2d\": a name is parts joined by \".\", each starting with a letter "
              "or _ and holding only letters, digits and _");
    EXPECT_NE(BadNameMessage("configuration", "64bit", "64bit", true).find("digits, _ and -"), std::string::npos);
    EXPECT_NE(BadNameMessage("task", "a..b", "").find("has an empty part"), std::string::npos);
}
