// System library definitions in *.rules files (DSL-018), and how a library
// name finds the file the toolchain's linker would use.
#include "dsl/parser.hpp"
#include "files/paths.hpp"
#include "dsl/rules.hpp"
#include "ident/fingerprint.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <memory>
#include <string>
#include <variant>

using namespace jolt::dsl;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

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
    const std::string dir = filepath::Join(gos::TempDir(), "jolt-syslib-" + std::to_string(gos::Getpid())).str();
    (void)gos::RemoveAll(dir);
    (void)gos::MkdirAll(filepath::Join(dir, "a"), 0777);
    (void)gos::MkdirAll(filepath::Join(dir, "b"), 0777);
    (void)gos::MkdirAll(filepath::Join(dir, "c", "libz.so"), 0777);  // a directory isn't a library file
    (void)gos::WriteFile(filepath::Join(dir, "a", "libz.a"), "a", 0666);
    (void)gos::WriteFile(filepath::Join(dir, "b", "libz.so"), "so", 0666);
    (void)gos::WriteFile(filepath::Join(dir, "b", "libz.a"), "b", 0666);
    jolt::ident::ToolchainSpec spec;
    spec.library_dirs = {filepath::Join(dir, "c").str(), filepath::Join(dir, "a").str(), filepath::Join(dir, "b").str()};
    EXPECT_EQ(jolt::ident::FindLibraryFile(spec, "libz.so"), std::optional<std::string>(filepath::Join(dir, "b", "libz.so").str()));
    EXPECT_EQ(jolt::ident::FindLibraryFile(spec, "libz.a"), std::optional<std::string>(filepath::Join(dir, "a", "libz.a").str()));
    EXPECT_EQ(jolt::ident::FindLibraryFile(spec, "libnone.so"), std::nullopt);
    (void)gos::RemoveAll(dir);
}

// DSL-018 rule 6: on macOS the first directory that has the library in any
// form, the SDK's last; elsewhere a shared library of any directory first.
TEST(DSL018, S07_OnMacosALibraryIsFoundInTheSdk) {
    const std::string dir = filepath::Join(gos::TempDir(), "jolt-syslib-sdk-" + std::to_string(gos::Getpid())).str();
    (void)gos::RemoveAll(dir);
    auto file = [&](const std::string& rel) {
        const std::string p = filepath::Join(dir, rel).str();
        (void)gos::MkdirAll(filepath::Dir(p), 0777);
        (void)gos::WriteFile(p, rel, 0666);
        return std::optional<std::string>(p);
    };
    const std::string sdk = "SDKs/MacOSX15.5.sdk/";
    const auto z = file(sdk + "usr/lib/libz.tbd"), own = file("lib/libown.a"), dylib = file("lib/libd.dylib");
    (void)file(sdk + "usr/lib/libown.tbd"), (void)file("lib/libd.a"), (void)file("lib/libelf.so");
    jolt::ident::ToolchainSpec spec;
    spec.target = "aarch64-apple-darwin24";
    spec.library_dirs = {filepath::Join(dir, "lib").str()};
    spec.include_dirs = {"/usr/include", filepath::Join(dir, sdk, "usr/include").str()};
    using jolt::ident::FindSystemLibrary;
    EXPECT_EQ(FindSystemLibrary(spec, "z"), z);
    EXPECT_EQ(FindSystemLibrary(spec, "own"), own);
    EXPECT_EQ(FindSystemLibrary(spec, "d"), dylib);
    EXPECT_EQ(FindSystemLibrary(spec, "elf"), std::nullopt);
    spec.target = "x86_64-linux-gnu";
    EXPECT_EQ(FindSystemLibrary(spec, "z"), std::nullopt);
    EXPECT_TRUE(FindSystemLibrary(spec, "elf").value_or("").ends_with("lib/libelf.so"));
    (void)gos::RemoveAll(dir);
}
