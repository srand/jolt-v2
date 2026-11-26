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
