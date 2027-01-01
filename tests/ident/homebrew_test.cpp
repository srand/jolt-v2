// Homebrew's links to a program's data (DSL-015 rule 6, S12).

#include "ident/run.hpp"
#include "sandbox/workspace.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt::testing;
using jolt::ident::HomebrewData;

namespace {

class Homebrew : public WorkspaceTest {
protected:
    std::string prefix;
    void SetUp() override {
#if defined(_WIN32)
        GTEST_SKIP() << "Homebrew is for macOS and Linux";
#else
        makeWorkspace("homebrew-");
        prefix = Join(base, "homebrew");
        const std::string automake = Join(prefix, "Cellar/automake/1.20");
        for (const char* d : {"bin", "share/automake-1.20", "share/aclocal", "share/aclocal-1.20", "share/man"}) MkdirAll(Join(automake, d));
        MkdirAll(Join(prefix, "Cellar/libtool/2.6/share/aclocal"));
        MkdirAll(Join(prefix, "bin"));
        MkdirAll(Join(prefix, "share/aclocal"));
        MkdirAll(Join(prefix, "lib/perl5"));
        WriteFile(Join(automake, "bin/aclocal"), "#!/usr/bin/perl\n");
        WriteFile(Join(prefix, "Cellar/libtool/2.6/share/aclocal/libtool.m4"), "m4\n");
        WriteFile(Join(prefix, "share/aclocal/own.m4"), "m4\n");
        Symlink("../Cellar/automake/1.20/bin/aclocal", Join(prefix, "bin/aclocal"));
        for (const char* d : {"automake-1.20", "aclocal-1.20", "man"}) Symlink(std::string("../Cellar/automake/1.20/share/") + d, Join(prefix, std::string("share/") + d));
        Symlink("../../Cellar/libtool/2.6/share/aclocal/libtool.m4", Join(prefix, "share/aclocal/libtool.m4"));
        Symlink("../../Cellar/gone/1/share/aclocal/gone.m4", Join(prefix, "share/aclocal/gone.m4"));
#endif
    }
    std::string share(const std::string& name) const { return Join(prefix, "share/" + name); }
};

}  // namespace

TEST_F(Homebrew, DSL015_S12_TheDirectoriesOfShareThatAnEntryNamesAndTheirLinks) {
    const std::string aclocal = Join(prefix, "bin/aclocal");
    EXPECT_EQ(HomebrewData(aclocal, "../share/automake-*"), std::vector<std::string>{share("automake-1.20")});
    EXPECT_EQ(HomebrewData(aclocal, "../share/aclocal*"), (std::vector<std::string>{share("aclocal"), share("aclocal-1.20"), share("aclocal/libtool.m4")}));
    EXPECT_EQ(HomebrewData(aclocal, "../share/aclocal"), (std::vector<std::string>{share("aclocal"), share("aclocal/libtool.m4")}));
}

TEST_F(Homebrew, DSL015_NothingElseOfThePrefix) {
    const std::string aclocal = Join(prefix, "bin/aclocal");
    for (const char* entry : {"../lib/perl5", "../lib/*", "../share", "../share/none-*", "../share/../lib/*", "./x", "../../x"}) {
        EXPECT_TRUE(HomebrewData(aclocal, entry).empty()) << entry;
    }
}

TEST_F(Homebrew, DSL015_OnlyForAProgramThatHomebrewLinks) {
    // The program itself, a program that is no link, one linked from
    // elsewhere, and none.
    WriteFile(Join(prefix, "bin/own"), "");
    MkdirAll(Join(base, "other/bin"));
    MkdirAll(Join(base, "other/share/aclocal"));
    Symlink(Join(prefix, "Cellar/automake/1.20/bin/aclocal"), Join(base, "other/bin/aclocal"));
    for (const std::string& exe : {Join(prefix, "Cellar/automake/1.20/bin/aclocal"), Join(prefix, "bin/own"), Join(base, "other/bin/aclocal"), Join(prefix, "bin/none")}) {
        EXPECT_TRUE(HomebrewData(exe, "../share/aclocal*").empty()) << exe;
    }
}
