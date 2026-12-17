// The generated header and source of rule.cxx.embed's primitive cxx.embed,
// its identifiers and their checks (CXX-014).
#include "cxx/embed.hpp"
#include "cxx/primitives.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt;
using namespace jolt::cxx;

// Rule 4: the identifier of "assets/logo.png" with prefix "res_".
TEST(CXX014, IdentifierIsThePrefixAndThePathWithEveryOtherCharacterReplaced) {
    EXPECT_EQ(embed::Identifier("res_", "assets/logo.png"), "res_assets_logo_png");
    EXPECT_EQ(embed::Identifier("", "a-b.txt"), "a_b_txt");
    EXPECT_EQ(embed::Identifier("", "../x y\xc3\xa9.bin"), "___x_y___bin");
    EXPECT_EQ(embed::Identifier("p.", "Z9"), "p_Z9");
}

// Rule 5: duplicate identifiers, and an <id>_size equal to another <id>.
TEST(CXX014, ClashesAreTheSameIdentifierOrASizeNamedAsAnotherFile) {
    auto c = embed::FindClash({"res_a_b_txt", "res_x", "res_a_b_txt"});
    ASSERT_TRUE(c);
    EXPECT_EQ(c->a, 0u);
    EXPECT_EQ(c->b, 2u);
    EXPECT_EQ(c->id, "res_a_b_txt");
    c = embed::FindClash({"a_size", "a"});
    ASSERT_TRUE(c);
    EXPECT_EQ(c->a, 0u);
    EXPECT_EQ(c->b, 1u);
    EXPECT_EQ(c->id, "a_size");
    EXPECT_FALSE(embed::FindClash({"a", "b", "a_sizes"}));
}

// Rule 5: an identifier that starts with a digit or is a keyword of C or C++.
TEST(CXX014, AnIdentifierStartingWithADigitOrAKeywordIsInvalid) {
    EXPECT_EQ(embed::FindInvalid({"ok", "1x"}), std::optional<std::size_t>(1));
    for (const char* k : {"int", "class", "namespace", "_Bool", "typeof", "xor", "co_await", "char8_t", "nullptr", "constexpr"}) {
        EXPECT_TRUE(embed::IsKeyword(k)) << k;
        EXPECT_EQ(embed::FindInvalid({k}), std::optional<std::size_t>(0)) << k;
    }
    for (const char* k : {"integer", "logo_png", "size_t", "main"}) EXPECT_FALSE(embed::IsKeyword(k)) << k;
    EXPECT_FALSE(embed::FindInvalid({"res_1", "a"}));
}

// Rule 5: a header that isn't a valid file name without a directory.
TEST(CXX014, TheHeaderIsAFileNameWithoutDirectory) {
    EXPECT_FALSE(embed::HeaderError("embed"));
    EXPECT_FALSE(embed::HeaderError("my-assets.v2"));
    for (const char* h : {"", ".", "..", "a/b", "a\\b", "a:b", "a*", "x.", "a\nb"}) EXPECT_TRUE(embed::HeaderError(h)) << h;
}

// Rule 3: #embed with gcc 15 or later and clang 19 or later.
TEST(CXX014, EmbedWithGcc15AndClang19OrLater) {
    EXPECT_TRUE(embed::UsesEmbed("gcc", "16.2.0"));
    EXPECT_TRUE(embed::UsesEmbed("gcc", "15"));
    EXPECT_FALSE(embed::UsesEmbed("gcc", "14.2.0"));
    EXPECT_FALSE(embed::UsesEmbed("gcc", "9.4.0"));
    EXPECT_TRUE(embed::UsesEmbed("clang", "19.1.7"));
    EXPECT_TRUE(embed::UsesEmbed("clang", "21.1.0"));
    EXPECT_FALSE(embed::UsesEmbed("clang", "18.1.8"));
    EXPECT_FALSE(embed::UsesEmbed("msvc", "19.44"));
    EXPECT_FALSE(embed::UsesEmbed("gcc", ""));
}

// Rule 2: the header, for C and C++.
TEST(CXX014, TheHeaderDeclaresEachFileForCAndCxx) {
    const std::string h = embed::HeaderText("embed", {"res_assets_logo_png", "res_certs_ca_pem"});
    EXPECT_NE(h.find("#include <stddef.h>"), std::string::npos) << h;
    EXPECT_NE(h.find("#ifdef __cplusplus\nextern \"C\" {\n#endif"), std::string::npos) << h;
    const auto a = h.find("extern const unsigned char res_assets_logo_png[];\nextern const size_t res_assets_logo_png_size;\n");
    const auto b = h.find("extern const unsigned char res_certs_ca_pem[];\nextern const size_t res_certs_ca_pem_size;\n");
    ASSERT_NE(a, std::string::npos) << h;
    ASSERT_NE(b, std::string::npos) << h;
    EXPECT_LT(a, b);
    EXPECT_NE(h.find("#ifndef JOLT_EMBED_EMBED_H"), std::string::npos) << h;
    // No C++ standard library.
    EXPECT_EQ(h.find("span"), std::string::npos) << h;
}

// S02, S03, rule 3: #embed of the copy, or a literal byte array; an empty
// file is one byte holding 0, with size 0.
TEST(CXX014, S02_S03_TheSourceDefinesTheBytesWithEmbedOrAByteArray) {
    std::vector<embed::File> files = {{"res_a", std::string("\x00\xff\x10", 3)}, {"res_empty", ""}};
    const std::string e = embed::SourceText("embed", files, true);
    EXPECT_NE(e.find("#include \"embed.h\""), std::string::npos) << e;
    EXPECT_NE(e.find("const unsigned char res_a[] = {\n#embed \"embed.data/res_a.bin\"\n};\nconst size_t res_a_size = 3;\n"), std::string::npos) << e;
    EXPECT_NE(e.find("const unsigned char res_empty[] = {\n0\n};\nconst size_t res_empty_size = 0;\n"), std::string::npos) << e;
    const std::string a = embed::SourceText("embed", files, false);
    EXPECT_EQ(a.find("#embed"), std::string::npos) << a;
    EXPECT_EQ(a.find("#pragma"), std::string::npos) << a;
    EXPECT_NE(a.find("const unsigned char res_a[] = {\n0x00, 0xff, 0x10\n};\nconst size_t res_a_size = 3;\n"), std::string::npos) << a;
    EXPECT_NE(a.find("const unsigned char res_empty[] = {\n0\n};\nconst size_t res_empty_size = 0;\n"), std::string::npos) << a;
    // 16 bytes a line.
    const std::string lines = embed::SourceText("embed", {{"x", std::string(17, 'A')}}, false);
    EXPECT_NE(lines.find("0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,\n0x41\n};"), std::string::npos)
        << lines;
}

// Rule 7: the same inputs give the same text, which names no directory of
// the machine.
TEST(CXX014, TheGeneratedTextIsTheSameForTheSameInputs) {
    std::vector<embed::File> files = {{"res_a", "abc"}};
    EXPECT_EQ(embed::SourceText("embed", files, true), embed::SourceText("embed", files, true));
    EXPECT_EQ(embed::HeaderText("embed", {"res_a"}), embed::HeaderText("embed", {"res_a"}));
    for (const auto& t : {embed::SourceText("embed", files, true), embed::SourceText("embed", files, false), embed::HeaderText("embed", {"res_a"})}) {
        EXPECT_EQ(t.find("/home"), std::string::npos) << t;
        EXPECT_EQ(t.find("/jolt"), std::string::npos) << t;
    }
}

// Rules 2 and 6: its outputs, with the copies #embed reads only with gcc
// and clang.
TEST(CXX014, TheJobWritesThePairAndWithGccAndClangTheCopies) {
    FieldValues f;
    f["files"] = dsl::Value::List({dsl::Value::Path("app/assets/logo.png"), dsl::Value::Generated("app/tree#0", "tree/index.html")});
    f["prefix"] = dsl::Value::String("res_");
    f["header"] = dsl::Value::String("embed");
    f["ids"] = dsl::Value::List({dsl::Value::String("res_assets_logo_png"), dsl::Value::String("res_index_html")});
    for (const char* tc : {"gcc", "clang", "msvc"}) {
        Context ctx;
        ctx.toolchain = tc;
        ctx.task_name = "app";
        auto r = Translate("cxx.embed", f, ctx);
        ASSERT_TRUE(std::holds_alternative<Command>(r)) << std::get<std::string>(r);
        const Command& c = std::get<Command>(r);
        EXPECT_TRUE(c.run.empty());
        // It waits for the job that produces a file.
        ASSERT_EQ(c.inputs.size(), 2u);
        EXPECT_EQ(c.inputs[1].producer, "app/tree#0");
        std::vector<std::string> want = {"embed/embed.c"};
        if (std::string(tc) != "msvc") want.insert(want.end(), {"embed/embed.data/res_assets_logo_png.bin", "embed/embed.data/res_index_html.bin"});
        EXPECT_EQ(c.outputs, want) << tc;
    }
    EXPECT_TRUE(IsPrimitive("cxx.embed"));
    EXPECT_FALSE(CreatesJobs("cxx.embed"));
}

// Rule 2: the cxx.embed_header job reads no file and writes only the
// header, in a directory of its own, with every toolchain.
TEST(CXX014, TheHeaderJobReadsNoFileAndWritesTheHeader) {
    FieldValues f;
    f["header"] = dsl::Value::String("res");
    f["ids"] = dsl::Value::List({dsl::Value::String("res_assets_logo_png"), dsl::Value::String("res_index_html")});
    for (const char* tc : {"gcc", "clang", "msvc"}) {
        Context ctx;
        ctx.toolchain = tc;
        ctx.task_name = "app";
        auto r = Translate("cxx.embed_header", f, ctx);
        ASSERT_TRUE(std::holds_alternative<Command>(r)) << std::get<std::string>(r);
        const Command& c = std::get<Command>(r);
        EXPECT_TRUE(c.run.empty());
        EXPECT_TRUE(c.inputs.empty());
        EXPECT_EQ(c.outputs, (std::vector<std::string>{"include/res.h", "include/"})) << tc;
    }
    EXPECT_TRUE(IsPrimitive("cxx.embed_header"));
    EXPECT_TRUE(RunsNoCommand("cxx.embed_header"));
    EXPECT_FALSE(CreatesJobs("cxx.embed_header"));
}
