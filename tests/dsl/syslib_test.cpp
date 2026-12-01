// System library definitions in *.rules files (DSL-018), and how a library
// name finds the file the toolchain's linker would use.
#include "dsl/parser.hpp"
#include "dsl/rules.hpp"
#include "ident/fingerprint.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <variant>

using namespace jolt::dsl;
namespace fs = std::filesystem;

namespace {

std::variant<RuleFile, Error> collect(const std::string& text) {
    ParseResult r = Parse(SourceFile{"rules/system.rules", text, FileKind::rules});
    if (r.error) return *r.error;
    return CollectRules(std::make_shared<const File>(std::move(*r.file)));
}

Error err(const std::variant<RuleFile, Error>& r) {
    if (!std::holds_alternative<Error>(r)) {
        ADD_FAILURE() << "expected an error";
        return {};
    }
    return std::get<Error>(r);
}

}  // namespace

TEST(DSL018, ASystemLibraryHasItsNameItsLibsAndItsLocation) {
    auto r = collect("syslib openssl {\n  libs = [\"ssl\", \"crypto\"]\n}\n\nsyslib z {\n  libs = [\"z\"]\n}\n");
    ASSERT_TRUE(std::holds_alternative<RuleFile>(r)) << std::get<Error>(r).String();
    const auto& ls = std::get<RuleFile>(r).syslibs;
    ASSERT_EQ(ls.size(), 2u);
    EXPECT_EQ(ls[0].name, "openssl");
    EXPECT_EQ(ls[0].libs, (std::vector<std::string>{"ssl", "crypto"}));
    EXPECT_EQ(ls[0].file, "rules/system.rules");
    EXPECT_EQ(ls[0].pos.line, 1);
    EXPECT_TRUE(ls[0].pkgconfig.empty());
    EXPECT_EQ(ls[1].name, "z");
    EXPECT_EQ(ls[1].pos.line, 5);
}

TEST(DSL018, ADottedNameIsAllowed) {
    auto r = collect("syslib gnu.readline {\n  libs = [\"readline\"]\n}\n");
    ASSERT_TRUE(std::holds_alternative<RuleFile>(r)) << std::get<Error>(r).String();
    EXPECT_EQ(std::get<RuleFile>(r).syslibs.at(0).name, "gnu.readline");
}

TEST(DSL018, EmptyLibsIsAnErrorNamingTheLibrary) {
    auto e = err(collect("syslib z {\n  libs = []\n}\n"));
    EXPECT_EQ(e.path, "rules/system.rules");
    EXPECT_EQ(e.pos.line, 1);
    EXPECT_NE(e.message.find("the system library \"z\" needs libs"), std::string::npos) << e.message;
}

TEST(DSL018, ASystemLibraryWithoutLibsIsAnError) {
    auto e = err(collect("syslib z {\n}\n"));
    EXPECT_NE(e.message.find("the system library \"z\" needs libs"), std::string::npos) << e.message;
}

TEST(DSL018, LibsIsAListOfStrings) {
    auto e = err(collect("syslib z {\n  libs = \"z\"\n}\n"));
    EXPECT_EQ(e.pos.line, 2);
}

TEST(DSL018, AnotherFieldIsAnError) {
    auto e = err(collect("syslib z {\n  libs = [\"z\"]\n  dirs = [\"/opt\"]\n}\n"));
    EXPECT_EQ(e.pos.line, 3);
    EXPECT_NE(e.message.find("a system library sets libs"), std::string::npos) << e.message;
}

TEST(DSL018, ALibraryNameResolvesToTheFirstFileOfThatNameInTheLibraryDirectories) {
    fs::path dir = fs::temp_directory_path() / ("jolt-syslib-" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir / "a");
    fs::create_directories(dir / "b");
    fs::create_directories(dir / "c" / "libz.so");  // a directory isn't a library file
    std::ofstream(dir / "a" / "libz.a") << "a";
    std::ofstream(dir / "b" / "libz.so") << "so";
    std::ofstream(dir / "b" / "libz.a") << "b";
    jolt::ident::ToolchainSpec spec;
    spec.library_dirs = {dir / "c", dir / "a", dir / "b"};
    EXPECT_EQ(jolt::ident::FindLibraryFile(spec, "libz.so"), std::optional<fs::path>((dir / "b" / "libz.so").lexically_normal()));
    EXPECT_EQ(jolt::ident::FindLibraryFile(spec, "libz.a"), std::optional<fs::path>((dir / "a" / "libz.a").lexically_normal()));
    EXPECT_EQ(jolt::ident::FindLibraryFile(spec, "libnone.so"), std::nullopt);
    fs::remove_all(dir);
}
