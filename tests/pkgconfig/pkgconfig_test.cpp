// Unit tests of Jolt's own pkg-config (PKGCONFIG-001, PKGCONFIG-002): .pc
// files with pkg-config's semantics for variables, Requires, version
// comparison and --static, and its command line.
#include "pkgconfig/pkgconfig.hpp"
#include "files/paths.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <optional>
#include <string>
#include <vector>

using namespace jolt::pkgconfig;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

class PcFileTest : public ::testing::Test {
protected:
    std::string base;
    void SetUp() override {
        base = filepath::Join(gos::TempDir(), "jolt-pkgconfig-" + std::to_string(gos::Getpid()) + "-" +
                                                  ::testing::UnitTest::GetInstance()->current_test_info()->name())
                   .str();
        (void)gos::RemoveAll(base);
        (void)gos::MkdirAll(base, 0777);
    }
    void TearDown() override { (void)gos::RemoveAll(base); }
    void write(const std::string& rel, const std::string& text) {
        (void)gos::MkdirAll(filepath::Dir(filepath::Join(base, rel)), 0777);
        (void)gos::WriteFile(filepath::Join(base, rel), text, 0666);
    }
    // Runs the command line against the directories (relocated: a
    // dependency's install tree), as a job does.
    struct Run {
        int code;
        std::string out, err;
    };
    Run run(const std::vector<std::string>& args, const std::vector<std::string>& dirs, bool relocate = true) {
        std::vector<SearchDir> d;
        for (const auto& x : dirs) d.push_back(SearchDir{filepath::Join(base, x).str(), relocate});
        Run r{};
        r.code = Main(args, d, r.out, r.err);
        return r;
    }
    // A dependency zlib installed with the prefix /install, as rule.cmake installs it.
    void zlib(const std::string& version = "1.2.13") {
        write("zlib/install/lib/pkgconfig/zlib.pc", "prefix=/install\nexec_prefix=${prefix}\nlibdir=${exec_prefix}/lib\nincludedir=${prefix}/include\n\n"
                                                    "Name: zlib\nDescription: zlib compression library\nVersion: " +
                                                        version + "\n\nRequires:\nLibs: -L${libdir} -lz\nCflags: -I${includedir}\n");
    }
    void png() {
        write("png/install/lib/pkgconfig/libpng.pc", "prefix=/install\nlibdir=${prefix}/lib\nincludedir=${prefix}/include/libpng16\n\n"
                                                     "Name: libpng\nDescription: PNG\nVersion: 1.6.43\nRequires: zlib\n"
                                                     "Requires.private: m-private\nLibs: -L${libdir} -lpng16\nLibs.private: -lm\nCflags: -I${includedir}\n");
    }
    std::string inc(const std::string& dep) const { return filepath::Join(base, dep, "install").str(); }
};

}  // namespace

// ---- versions (pkg-config's rpmvercmp)

TEST(PKGCONFIG001, VersionsCompareAsPkgConfigComparesThem) {
    EXPECT_EQ(CompareVersions("1.2.13", "1.2.13"), 0);
    EXPECT_LT(CompareVersions("1.2.13", "1.3"), 0);
    EXPECT_GT(CompareVersions("1.10", "1.9"), 0);         // numerically
    EXPECT_EQ(CompareVersions("1.02", "1.2"), 0);         // leading zeros
    EXPECT_GT(CompareVersions("1.2.1", "1.2"), 0);        // more segments
    EXPECT_LT(CompareVersions("1.2a", "1.2.1"), 0);       // a letter segment against a number
    EXPECT_GT(CompareVersions("2.84.0", "2.70"), 0);
    EXPECT_LT(CompareVersions("1.0alpha", "1.0beta"), 0); // letters alphabetically
    EXPECT_EQ(CompareVersions("1_0", "1.0"), 0);          // separators don't count
}

TEST(PKGCONFIG001, ConstraintsAreParsedAsRequiresListsThem) {
    auto r = ParseConstraints("glib-2.0 >= 2.70, zlib gio-2.0>=2.1");
    ASSERT_TRUE(std::holds_alternative<std::vector<Constraint>>(r)) << std::get<std::string>(r);
    const auto& cs = std::get<std::vector<Constraint>>(r);
    ASSERT_EQ(cs.size(), 3u);
    EXPECT_EQ(cs[0].String(), "glib-2.0 >= 2.70");
    EXPECT_EQ(cs[1].String(), "zlib");
    EXPECT_EQ(cs[2].String(), "gio-2.0 >= 2.1");
    EXPECT_TRUE(Satisfies("2.84.0", cs[0]));
    EXPECT_FALSE(Satisfies("2.68", cs[0]));
    EXPECT_TRUE(Satisfies("1.0", Constraint{"x", "!=", "1.1"}));
    EXPECT_TRUE(Satisfies("1.0", Constraint{"x", "<", "1.1"}));
    EXPECT_TRUE(Satisfies("1.0", Constraint{"x", "=", "1.0"}));
    EXPECT_TRUE(Satisfies("1.0", Constraint{"x", "<=", "1.0"}));
    EXPECT_FALSE(Satisfies("1.0", Constraint{"x", ">", "1.0"}));
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseConstraints("zlib >=")));
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseConstraints(">= 1.0")));
}

TEST(PKGCONFIG001, FlagsAreSplitAndQuotedAsAShellWould) {
    EXPECT_EQ(SplitFlags("-I/a  -DX=\"a b\" '-Dy=c d' -Dz=e\\ f"), (std::vector<std::string>{"-I/a", "-DX=a b", "-Dy=c d", "-Dz=e f"}));
    EXPECT_EQ(QuoteFlag("-DX=a b"), "-DX=a\\ b");
    EXPECT_EQ(SplitFlags(QuoteFlag("-DX=\"$y\"")), (std::vector<std::string>{"-DX=\"$y\""}));
}

// ---- .pc files

TEST_F(PcFileTest, VariablesAreExpandedInOrderAndUndefinedOnesAreErrors) {
    auto m = Parse("a=x\nb=${a}/y # a comment\nc=$${a}\nd=1\\\n2\n\nName: t\nVersion: ${d}\nCflags: -I${b}\n", "t", filepath::Join(base, "t.pc").str(), false);
    ASSERT_TRUE(std::holds_alternative<Module>(m)) << std::get<std::string>(m);
    const Module& t = std::get<Module>(m);
    EXPECT_EQ(t.Variable("b"), "x/y");
    EXPECT_EQ(t.Variable("c"), "${a}");
    EXPECT_EQ(t.Field("Version"), "12");
    EXPECT_EQ(t.Field("Cflags"), "-Ix/y");
    EXPECT_EQ(t.Variable("pcfiledir"), base);
    auto bad = Parse("Version: ${nope}\n", "t", filepath::Join(base, "t.pc").str(), false);
    ASSERT_TRUE(std::holds_alternative<std::string>(bad));
    EXPECT_NE(std::get<std::string>(bad).find("Variable 'nope' not defined"), std::string::npos);
    auto twice = Parse("a=1\na=2\nVersion: 1\n", "t", filepath::Join(base, "t.pc").str(), false);
    ASSERT_TRUE(std::holds_alternative<std::string>(twice));
    EXPECT_NE(std::get<std::string>(twice).find("Duplicate definition of variable 'a'"), std::string::npos);
}

TEST_F(PcFileTest, PKGCONFIG001_S01_ThePrefixIsTheStagedInstallDirectory) {
    zlib();
    // Also a variable that names the prefix the file gave, not ${prefix}.
    write("other/install/lib/pkgconfig/other.pc", "prefix=/install\nincludedir=/install/include/other\nlibdir=/installed/lib\nVersion: 1\nCflags: -I${includedir}\nLibs: -L${libdir}\n");
    auto r = run({"--cflags", "--libs", "zlib"}, {"zlib/install/lib/pkgconfig"});
    EXPECT_EQ(r.code, 0) << r.err;
    EXPECT_EQ(r.out, "-I" + inc("zlib") + "/include -L" + inc("zlib") + "/lib -lz\n");
    EXPECT_EQ(run({"--variable=prefix", "zlib"}, {"zlib/install/lib/pkgconfig"}).out, inc("zlib") + "\n");
    auto o = run({"--cflags", "--libs", "other"}, {"other/install/lib/pkgconfig"});
    EXPECT_EQ(o.out, "-I" + inc("other") + "/include/other -L/installed/lib\n");
    // A file outside a pkgconfig directory, or of a system library, keeps its prefix.
    EXPECT_EQ(run({"--cflags", "zlib"}, {"zlib/install/lib/pkgconfig"}, false).out, "-I/install/include\n");
}

TEST_F(PcFileTest, PKGCONFIG001_S09_PathsThatAFileWritesOutAreInTheStagedInstallDirectory) {
    // exec_prefix is the prefix itself; the flags name directories too.
    write("a/install/lib/pkgconfig/a.pc", "prefix=/install\nexec_prefix=/install\nlibdir=${exec_prefix}/lib\nVersion: 1\nCflags: -I/install/include/a -DDIR=/install/x\n"
                                          "Libs: -L${libdir} -L/installed -la\n");
    EXPECT_EQ(run({"--cflags", "--libs", "a"}, {"a/install/lib/pkgconfig"}).out,
              "-I" + inc("a") + "/include/a -DDIR=/install/x -L" + inc("a") + "/lib -L/installed -la\n");
    // A file that defines no prefix.
    write("b/install/lib/pkgconfig/b.pc", "libdir=/install/lib\nincludedir=/install/include\nVersion: 1\nCflags: -I${includedir}\nLibs: -L${libdir} -lb\n");
    EXPECT_EQ(run({"--cflags", "--libs", "b"}, {"b/install/lib/pkgconfig"}).out, "-I" + inc("b") + "/include -L" + inc("b") + "/lib -lb\n");
    // rule.autotools installs to /.
    write("c/install/lib/pkgconfig/c.pc", "prefix=/\nexec_prefix=/\nlibdir=${exec_prefix}/lib\nVersion: 1\nCflags: -I//include -I/opt/c\nLibs: -L${libdir} -lc1\n");
    EXPECT_EQ(run({"--cflags", "--libs", "c"}, {"c/install/lib/pkgconfig"}).out, "-I" + inc("c") + "/include -I/opt/c -L" + inc("c") + "/lib -lc1\n");
    // A system library's file is read as it is.
    EXPECT_EQ(run({"--cflags", "b"}, {"b/install/lib/pkgconfig"}, false).out, "-I/install/include\n");
}

TEST_F(PcFileTest, PKGCONFIG001_S10_TheHeadersOfPrivateRequirementsAreFound) {
    write("v/install/lib/pkgconfig/v.pc", "prefix=/install\nVersion: 1\nRequires.private: o, gone\nCflags: -I${prefix}/include\nLibs: -lv\n");
    write("o/install/lib/pkgconfig/o.pc", "prefix=/install\nVersion: 1\nCflags: -I${prefix}/include\nLibs: -lo\n");
    const std::vector<std::string> dirs = {"v/install/lib/pkgconfig", "o/install/lib/pkgconfig"};
    EXPECT_EQ(run({"--cflags", "v"}, dirs).out, "-I" + inc("v") + "/include -I" + inc("o") + "/include\n");
    EXPECT_EQ(run({"--libs", "v"}, dirs).out, "-lv\n");
    EXPECT_EQ(run({"--static", "--cflags", "v"}, dirs).code, 1);  // gone
}

TEST_F(PcFileTest, PKGCONFIG001_S03_AModuleThatIsntInTheSearchPathIsntFound) {
    zlib();
    write("machine/png.pc", "Version: 1.6\nCflags: -I/usr/include/libpng16\n");
    auto r = run({"--cflags", "png"}, {"zlib/install/lib/pkgconfig"});
    EXPECT_EQ(r.code, 1);
    EXPECT_EQ(r.out, "");
    EXPECT_NE(r.err.find("Package png was not found in the pkg-config search path"), std::string::npos) << r.err;
    // --exists is quiet unless --print-errors.
    auto e = run({"--exists", "png"}, {"zlib/install/lib/pkgconfig"});
    EXPECT_EQ(e.code, 1);
    EXPECT_EQ(e.err, "");
    auto p = run({"--print-errors", "--short-errors", "--exists", "png"}, {"zlib/install/lib/pkgconfig"});
    EXPECT_EQ(p.code, 1);
    EXPECT_NE(p.err.find("Package png was not found in the pkg-config search path"), std::string::npos) << p.err;
    EXPECT_EQ(run({"--exists", "zlib"}, {"zlib/install/lib/pkgconfig"}).code, 0);
}

TEST_F(PcFileTest, PKGCONFIG001_S05_RequiredModulesAreResolvedThroughTheSamePath) {
    zlib();
    png();
    std::vector<std::string> dirs = {"png/install/lib/pkgconfig", "zlib/install/lib/pkgconfig"};
    auto r = run({"--cflags", "libpng"}, dirs);
    EXPECT_EQ(r.code, 0) << r.err;
    EXPECT_EQ(r.out, "-I" + inc("png") + "/include/libpng16 -I" + inc("zlib") + "/include\n");
    // Each module before those it requires.
    EXPECT_EQ(run({"--libs", "libpng"}, dirs).out, "-L" + inc("png") + "/lib -lpng16 -L" + inc("zlib") + "/lib -lz\n");
    // A required module that isn't found names both.
    auto missing = run({"--cflags", "libpng"}, {"png/install/lib/pkgconfig"});
    EXPECT_EQ(missing.code, 1);
    EXPECT_NE(missing.err.find("Package 'zlib', required by 'libpng', not found"), std::string::npos) << missing.err;
}

TEST_F(PcFileTest, PKGCONFIG001_TheModulesOfARequiresLineComeInItsOrder) {
    write("o/install/lib/pkgconfig/openssl.pc", "prefix=/install\nVersion: 3\nRequires: libssl libcrypto\n");
    write("o/install/lib/pkgconfig/libssl.pc", "prefix=/install\nVersion: 3\nRequires.private: libcrypto\nLibs: -lssl\n");
    write("o/install/lib/pkgconfig/libcrypto.pc", "prefix=/install\nVersion: 3\nLibs: -lcrypto\n");
    // libssl needs libcrypto after it in a static link.
    EXPECT_EQ(run({"--libs", "openssl"}, {"o/install/lib/pkgconfig"}).out, "-lssl -lcrypto\n");
}

TEST_F(PcFileTest, PKGCONFIG001_StaticAddsRequiresPrivateAndLibsPrivate) {
    zlib();
    png();
    write("m/install/lib/pkgconfig/m-private.pc", "prefix=/install\nVersion: 1\nLibs: -lmprivate\nCflags: -DM_PRIVATE\n");
    std::vector<std::string> dirs = {"png/install/lib/pkgconfig", "zlib/install/lib/pkgconfig", "m/install/lib/pkgconfig"};
    // Without --static, Requires.private isn't resolved: a missing one doesn't fail.
    auto shared = run({"--libs", "libpng"}, {"png/install/lib/pkgconfig", "zlib/install/lib/pkgconfig"});
    EXPECT_EQ(shared.code, 0) << shared.err;
    EXPECT_EQ(shared.out.find("-lm"), std::string::npos) << shared.out;
    auto st = run({"--static", "--libs", "libpng"}, dirs);
    EXPECT_EQ(st.code, 0) << st.err;
    // Requires before Requires.private, each in its order, as pkg-config gives them.
    EXPECT_EQ(st.out, "-L" + inc("png") + "/lib -lpng16 -lm -L" + inc("zlib") + "/lib -lz -lmprivate\n");
    auto missing = run({"--static", "--libs", "libpng"}, {"png/install/lib/pkgconfig", "zlib/install/lib/pkgconfig"});
    EXPECT_EQ(missing.code, 1);
    EXPECT_NE(missing.err.find("Package 'm-private', required by 'libpng', not found"), std::string::npos) << missing.err;
}

TEST_F(PcFileTest, PKGCONFIG001_S06_AVersionConstraintTheModuleDoesntMeetFails) {
    zlib("1.2.13");
    std::vector<std::string> dirs = {"zlib/install/lib/pkgconfig"};
    EXPECT_EQ(run({"--modversion", "zlib"}, dirs).out, "1.2.13\n");
    auto r = run({"--cflags", "zlib >= 1.3"}, dirs);
    EXPECT_EQ(r.code, 1);
    EXPECT_NE(r.err.find("Requested 'zlib >= 1.3' but version of zlib is 1.2.13"), std::string::npos) << r.err;
    // The constraint in separate arguments, as pkg-config takes it.
    EXPECT_EQ(run({"--exists", "zlib", ">=", "1.2"}, dirs).code, 0);
    EXPECT_EQ(run({"--atleast-version=1.2", "zlib"}, dirs).code, 0);
    EXPECT_EQ(run({"--atleast-version", "1.3", "zlib"}, dirs).code, 1);
    EXPECT_EQ(run({"--exact-version=1.2.13", "zlib"}, dirs).code, 0);
    EXPECT_EQ(run({"--max-version=1.2", "zlib"}, dirs).code, 1);
    EXPECT_EQ(run({"--atleast-pkgconfig-version=0.29"}, dirs).code, 0);
    EXPECT_EQ(run({"--atleast-pkgconfig-version=1.0"}, dirs).code, 1);
}

TEST_F(PcFileTest, PKGCONFIG001_S07_AnUnsupportedOptionIsNamedInTheError) {
    zlib();
    for (const char* opt : {"--list-all", "--define-variable=prefix=/x", "--uninstalled", "-h"}) {
        auto r = run({opt, "zlib"}, {"zlib/install/lib/pkgconfig"});
        EXPECT_EQ(r.code, 1) << opt;
        std::string name = std::string(opt).substr(0, std::string(opt).find('=', 2));
        EXPECT_NE(r.err.find("the option " + name + " isn't supported"), std::string::npos) << r.err;
    }
}

TEST_F(PcFileTest, PKGCONFIG001_TheOnlyOptionsSplitCflagsAndLibs) {
    write("x/install/lib/pkgconfig/x.pc", "prefix=/install\nVersion: 2\nCflags: -I${prefix}/include -DX=1 -pthread -I/usr/include\n"
                                          "Libs: -L${prefix}/lib -lx -pthread -L/usr/lib -Wl,--as-needed\n");
    std::vector<std::string> dirs = {"x/install/lib/pkgconfig"};
    std::string p = inc("x");
    // pkg-config's system directories are left out.
    EXPECT_EQ(run({"--cflags", "x"}, dirs).out, "-I" + p + "/include -DX=1 -pthread\n");
    EXPECT_EQ(run({"--cflags-only-I", "x"}, dirs).out, "-I" + p + "/include\n");
    EXPECT_EQ(run({"--cflags-only-other", "x"}, dirs).out, "-DX=1 -pthread\n");
    EXPECT_EQ(run({"--libs-only-L", "x"}, dirs).out, "-L" + p + "/lib\n");
    EXPECT_EQ(run({"--libs-only-l", "x"}, dirs).out, "-lx\n");
    EXPECT_EQ(run({"--libs-only-other", "x"}, dirs).out, "-pthread -Wl,--as-needed\n");
    EXPECT_EQ(run({"--cflags", "--libs", "x"}, dirs).out, "-I" + p + "/include -DX=1 -pthread -L" + p + "/lib -lx -pthread -Wl,--as-needed\n");
    EXPECT_EQ(run({"--variable=nope", "x"}, dirs).out, "\n");
    EXPECT_EQ(run({"--version"}, dirs).out, std::string(Version) + "\n");
    auto none = run({"--cflags"}, dirs);
    EXPECT_EQ(none.code, 1);
    EXPECT_NE(none.err.find("Must specify package names"), std::string::npos);
}

TEST_F(PcFileTest, PKGCONFIG001_DirectoriesAreSearchedInOrder) {
    write("a/install/lib/pkgconfig/z.pc", "prefix=/install\nVersion: 1\n");
    write("b/install/share/pkgconfig/z.pc", "prefix=/install\nVersion: 2\n");
    EXPECT_EQ(run({"--modversion", "z"}, {"a/install/lib/pkgconfig", "b/install/share/pkgconfig"}).out, "1\n");
    EXPECT_EQ(run({"--modversion", "z"}, {"b/install/share/pkgconfig", "a/install/lib/pkgconfig"}).out, "2\n");
}

// ---- system libraries (PKGCONFIG-002)

TEST_F(PcFileTest, PKGCONFIG002_AModuleIsResolvedAndFlattenedForAJobsPkgConfig) {
    write("machine/glib-2.0.pc", "prefix=/usr\nlibdir=${prefix}/lib\nincludedir=${prefix}/include\nglib_genmarshal=${prefix}/bin/glib-genmarshal\n"
                                 "Name: GLib\nVersion: 2.84.0\nRequires.private: pcre2\nLibs: -L${libdir} -lglib-2.0\nLibs.private: -pthread\n"
                                 "Cflags: -I${includedir}/glib-2.0 -I${libdir}/glib-2.0/include\n");
    write("machine/pcre2.pc", "Version: 10\nLibs: -lpcre2-8\n");
    Resolver r({SearchDir{filepath::Join(base, "machine").str(), false}});
    auto m = Resolve(r, "glib-2.0");
    ASSERT_TRUE(std::holds_alternative<Resolved>(m)) << std::get<std::string>(m);
    const Resolved& g = std::get<Resolved>(m);
    EXPECT_EQ(g.version, "2.84.0");
    EXPECT_EQ(g.cflags, (std::vector<std::string>{"-I/usr/include/glib-2.0", "-I/usr/lib/glib-2.0/include"}));
    EXPECT_EQ(g.libs, (std::vector<std::string>{"-lglib-2.0"}));  // -L/usr/lib is a system directory
    EXPECT_EQ(g.static_libs, (std::vector<std::string>{"-lglib-2.0", "-pthread", "-lpcre2-8"}));
    // The flattened file answers the same, and requires nothing.
    write("job/syslib/glib-2.0.pc", Flattened(g));
    std::vector<std::string> dirs = {"job/syslib"};
    EXPECT_EQ(run({"--cflags", "glib-2.0"}, dirs, false).out, "-I/usr/include/glib-2.0 -I/usr/lib/glib-2.0/include\n");
    EXPECT_EQ(run({"--libs", "glib-2.0"}, dirs, false).out, "-lglib-2.0\n");
    EXPECT_EQ(run({"--static", "--libs", "glib-2.0"}, dirs, false).out, "-lglib-2.0 -pthread -lpcre2-8\n");
    EXPECT_EQ(run({"--modversion", "glib-2.0"}, dirs, false).out, "2.84.0\n");
    EXPECT_EQ(run({"--variable=glib_genmarshal", "glib-2.0"}, dirs, false).out, "/usr/bin/glib-genmarshal\n");
    // Its required modules aren't answered.
    EXPECT_EQ(run({"--exists", "pcre2"}, dirs, false).code, 1);
    // A module that isn't installed.
    auto none = Resolve(r, "gtk4");
    ASSERT_TRUE(std::holds_alternative<std::string>(none));
    EXPECT_EQ(std::get<std::string>(none), NotFound("gtk4"));
}

// The directories a system library's module is searched in: those of
// PKG_CONFIG_PATH, then each of the toolchain's library directories'
// pkgconfig/, then <prefix>/share/pkgconfig for their prefixes, each once.
TEST(SyslibSearchDirs, PKGCONFIG002_PkgConfigPathThenTheToolchainsLibraryDirectories) {
    EXPECT_EQ(SyslibSearchDirs("/opt/a/lib/pkgconfig::/opt/b/", {"/usr/lib/gcc/x86_64-linux-gnu/13/", "/usr/lib/x86_64-linux-gnu/", "/usr/lib/", "/lib/"}),
              (std::vector<std::string>{"/opt/a/lib/pkgconfig", "/opt/b", "/usr/lib/gcc/x86_64-linux-gnu/13/pkgconfig", "/usr/lib/x86_64-linux-gnu/pkgconfig",
                                        "/usr/lib/pkgconfig", "/lib/pkgconfig", "/usr/share/pkgconfig", "/share/pkgconfig"}));
    // Outside an image, nothing else.
    EXPECT_EQ(SyslibSearchDirs("", {}), std::vector<std::string>{});
}

// Inside an image (SANDBOX-008): the image's PKG_CONFIG_PATH, the
// toolchain's directories, then pkg-config's default directories for the
// toolchain's target that aren't listed yet.
TEST(SyslibSearchDirs, SANDBOX008_InsideAnImageAlsoPkgConfigsDefaultDirectories) {
    EXPECT_EQ(SyslibSearchDirs("/opt/img/lib/pkgconfig", {"/usr/lib/x86_64-linux-gnu/", "/usr/lib/"}, true, "x86_64-linux-gnu"),
              (std::vector<std::string>{"/opt/img/lib/pkgconfig", "/usr/lib/x86_64-linux-gnu/pkgconfig", "/usr/lib/pkgconfig", "/usr/share/pkgconfig",
                                        "/usr/local/lib/x86_64-linux-gnu/pkgconfig", "/usr/local/lib/pkgconfig", "/usr/local/share/pkgconfig",
                                        "/usr/lib64/pkgconfig"}));
    // Without a toolchain: the defaults without a target.
    EXPECT_EQ(SyslibSearchDirs("", {}, true),
              (std::vector<std::string>{"/usr/local/lib/pkgconfig", "/usr/local/share/pkgconfig", "/usr/lib64/pkgconfig", "/usr/lib/pkgconfig",
                                        "/usr/share/pkgconfig"}));
}

// A resolver with a root reads the .pc files below it, and names them, and
// ${pcfiledir}, by their paths inside it: flags are paths inside the root,
// as a job that runs with the image as / sees them (SANDBOX-008).
TEST_F(PcFileTest, SANDBOX008_AModuleIsResolvedInsideAnImagesRoot) {
    const std::string root = filepath::Join(base, "rootfs").str();
    write("rootfs/usr/lib/x86_64-linux-gnu/pkgconfig/zlib.pc", "prefix=/usr\nincludedir=${prefix}/include\nName: zlib\nVersion: 1.3\n"
                                                               "Requires: zdep\nLibs: -L/usr/lib/x86_64-linux-gnu -lz\nCflags: -I${includedir}/zlib\n");
    write("rootfs/usr/share/pkgconfig/zdep.pc", "prefix=${pcfiledir}/../..\nName: zdep\nVersion: 2\nCflags: -I${prefix}/include/zdep\n");
    // On the machine, the same paths without the root have no module.
    std::vector<SearchDir> dirs;
    for (const auto& d : SyslibSearchDirs("", {"/usr/lib/x86_64-linux-gnu/"}, true, "x86_64-linux-gnu")) dirs.push_back(SearchDir{d, false});
    Resolver r(dirs, root);
    auto m = Resolve(r, "zlib");
    ASSERT_TRUE(std::holds_alternative<Resolved>(m)) << std::get<std::string>(m);
    const Resolved& z = std::get<Resolved>(m);
    EXPECT_EQ(z.version, "1.3");
    EXPECT_EQ(z.cflags, (std::vector<std::string>{"-I/usr/include/zlib", "-I/usr/share/pkgconfig/../../include/zdep"}));
    EXPECT_EQ(z.libs, (std::vector<std::string>{"-L/usr/lib/x86_64-linux-gnu", "-lz"}));
    auto f = r.Find("zdep");
    ASSERT_TRUE(std::holds_alternative<const Module*>(f));
    EXPECT_EQ(std::get<const Module*>(f)->file, "/usr/share/pkgconfig/zdep.pc");
    // A module the image doesn't have.
    auto none = Resolve(r, "gtk4");
    ASSERT_TRUE(std::holds_alternative<std::string>(none));
    EXPECT_EQ(std::get<std::string>(none), NotFound("gtk4"));
}

// ---- a rule.cmake or rule.meson task's libraries (CMAKE-001, MESON-001)

namespace {

// A task's install tree in its ${out}, out/, and a dependency's, dep/: absl
// modules in out that require each other and one in dep, which requires a
// system library's module.
class TaskLibrariesTest : public PcFileTest {
protected:
    void SetUp() override {
        PcFileTest::SetUp();
        auto pc = [&](const std::string& at, const std::string& name, const std::string& fields) {
            write(at + "/install/lib/pkgconfig/" + name + ".pc", "prefix=/install\nlibdir=${prefix}/lib\n\nName: " + name + "\nVersion: 1\n" + fields);
        };
        pc("out", "absl_log", "Requires: absl_strings\nLibs: -L${libdir} -labsl_log -pthread\n");
        pc("out", "absl_strings", "Requires: absl_base\nLibs: -L${libdir} -labsl_strings\n");
        pc("out", "absl_base", "Requires.private: dep_base\nLibs: -L${libdir} -labsl_base\nLibs.private: -lpthread\n");
        for (const char* a : {"absl_log", "absl_strings", "absl_base"}) write(std::string("out/install/lib/lib") + a + ".a", "!<arch>\n");
        pc("dep", "dep_base", "Requires: zz\nLibs: -L${libdir} -ldep_base -ldep_extra\n");
        write("dep/install/lib/libdep_base.a", "!<arch>\n");
        write("dep/install/lib/libdep_extra.a", "!<arch>\n");
        write("machine/zz.pc", "Name: zz\nVersion: 1\nLibs: -L/opt/zz/lib -lzz -Wl,--as-needed\n");
    }
    std::variant<Libraries, std::string> libraries(const std::vector<std::string>& modules) {
        std::vector<SearchDir> dirs = {SearchDir{filepath::Join(base, "dep/install/lib/pkgconfig").str(), true},
                                       SearchDir{filepath::Join(base, "machine").str(), false}};
        return TaskLibraries(modules, filepath::Join(base, "out").str(), dirs, {filepath::Join(base, "dep/install").str()}, ".a");
    }
};

}  // namespace

TEST_F(TaskLibrariesTest, CMAKE001_S23_ItsLibrariesComeInPkgConfigsOrderFollowedByTheOthers) {
    auto l = libraries({"absl_log", "absl_strings"});
    ASSERT_TRUE(std::holds_alternative<Libraries>(l)) << std::get<std::string>(l);
    const Libraries& x = std::get<Libraries>(l);
    EXPECT_EQ(x.files, (std::vector<std::string>{"install/lib/libabsl_log.a", "install/lib/libabsl_strings.a", "install/lib/libabsl_base.a"}));
    EXPECT_EQ(x.libdirs, (std::vector<std::string>{"install/lib"}));
    EXPECT_EQ(x.libs, (std::vector<std::string>{"pthread", "zz"}));
    EXPECT_EQ(x.flags, (std::vector<std::string>{"-pthread", "-L/opt/zz/lib", "-Wl,--as-needed"}));
}

TEST_F(TaskLibrariesTest, CMAKE001_S24_ADependencysLibrariesAreLeftToItsArtifact) {
    auto l = libraries({"absl_base"});
    ASSERT_TRUE(std::holds_alternative<Libraries>(l)) << std::get<std::string>(l);
    const Libraries& x = std::get<Libraries>(l);
    EXPECT_EQ(x.files, (std::vector<std::string>{"install/lib/libabsl_base.a"}));
    // dep_base and dep_extra are in dep's install, and its -L isn't kept.
    EXPECT_EQ(x.libs, (std::vector<std::string>{"pthread", "zz"}));
    for (const auto& f : x.flags) EXPECT_EQ(f.find(base), std::string::npos) << f;
}

TEST_F(TaskLibrariesTest, CMAKE001_S25_AModuleThatIsntInstalledIsNamed) {
    auto l = libraries({"absl_nonesuch"});
    ASSERT_TRUE(std::holds_alternative<std::string>(l));
    EXPECT_NE(std::get<std::string>(l).find("the pkg-config module \"absl_nonesuch\""), std::string::npos) << std::get<std::string>(l);
    EXPECT_NE(std::get<std::string>(l).find(NotFound("absl_nonesuch")), std::string::npos) << std::get<std::string>(l);
    // One a module requires is named with the module that requires it.
    write("out/install/lib/pkgconfig/absl_bad.pc", "Name: absl_bad\nVersion: 1\nRequires: absl_gone\nLibs: -labsl_bad\n");
    auto bad = libraries({"absl_bad"});
    ASSERT_TRUE(std::holds_alternative<std::string>(bad));
    EXPECT_NE(std::get<std::string>(bad).find("Package 'absl_gone', required by 'absl_bad', not found"), std::string::npos) << std::get<std::string>(bad);
}

TEST_F(TaskLibrariesTest, CMAKE001_TheLastOfALibraryGivenTwiceIsKept) {
    write("out/install/lib/pkgconfig/absl_two.pc", "prefix=/install\nlibdir=${prefix}/lib\nName: absl_two\nVersion: 1\nRequires: absl_strings\n"
                                                   "Libs: -L${libdir} -labsl_base -labsl_log\n");
    auto l = libraries({"absl_two"});
    ASSERT_TRUE(std::holds_alternative<Libraries>(l)) << std::get<std::string>(l);
    EXPECT_EQ(std::get<Libraries>(l).files,
              (std::vector<std::string>{"install/lib/libabsl_log.a", "install/lib/libabsl_strings.a", "install/lib/libabsl_base.a"}));
}

TEST(TaskLibraries, CMAKE001_TheListOfLibrariesIsReadBack) {
    Libraries l{{"install/lib/liba.a", "install/lib/libb.a"}, {"install/lib"}, {"pthread"}, {"-pthread", "-Wl,--as-needed"}};
    auto back = DecodeLibraries(EncodeLibraries(l));
    ASSERT_TRUE(std::holds_alternative<Libraries>(back)) << std::get<std::string>(back);
    const Libraries& b = std::get<Libraries>(back);
    EXPECT_EQ(b.files, l.files);
    EXPECT_EQ(b.libdirs, l.libdirs);
    EXPECT_EQ(b.libs, l.libs);
    EXPECT_EQ(b.flags, l.flags);
    EXPECT_TRUE(std::holds_alternative<Libraries>(DecodeLibraries(EncodeLibraries(Libraries{}))));
    EXPECT_TRUE(std::holds_alternative<std::string>(DecodeLibraries("")));
    EXPECT_TRUE(std::holds_alternative<std::string>(DecodeLibraries("something else\n")));
    EXPECT_TRUE(std::holds_alternative<std::string>(DecodeLibraries(EncodeLibraries(l) + "what install/lib/libc.a\n")));
}

// A module of a toolchain's sysroot names its directories as the target
// sees them: an absolute one is below the sysroot (DSL-040 rule 6).
TEST(DSL040, AnAbsoluteDirectoryIsBelowTheSysroot) {
    EXPECT_EQ(InSysroot("/usr/include/glib-2.0", "/jolt/deps/ab/sdk/sysroot"), "/jolt/deps/ab/sdk/sysroot/usr/include/glib-2.0");
    EXPECT_EQ(InSysroot("/usr/lib/../lib", "/s/"), "/s/usr/lib");
    EXPECT_EQ(InSysroot("include", "/s"), "include");
    EXPECT_EQ(InSysroot("/usr/include", ""), "/usr/include");
}

// Each -I and -L directory, attached or apart, goes through the function;
// other flags stay; the first one it refuses is returned and stays as it is
// (DSL-040 rules 6 and 7).
TEST(DSL040, TheDirectoriesOfMinusIAndMinusLAreRelocated) {
    std::vector<std::string> flags{"-I/usr/include/a", "-DX=1", "-I", "/usr/include/b", "-L/usr/lib", "-lgreet", "-pthread", "-L", "/opt/c", "-I/opt/d"};
    std::vector<std::string> seen;
    auto refused = RelocateDirs(flags, [&](const std::string& d) -> std::optional<std::string> {
        seen.push_back(d);
        if (d.starts_with("/opt/")) return std::nullopt;
        return "/s" + d;
    });
    EXPECT_EQ(seen, (std::vector<std::string>{"/usr/include/a", "/usr/include/b", "/usr/lib", "/opt/c", "/opt/d"}));
    ASSERT_TRUE(refused);
    EXPECT_EQ(*refused, "/opt/c");
    EXPECT_EQ(flags, (std::vector<std::string>{"-I/s/usr/include/a", "-DX=1", "-I", "/s/usr/include/b", "-L/s/usr/lib", "-lgreet", "-pthread", "-L",
                                               "/opt/c", "-I/opt/d"}));
    // A trailing -I without its directory is left alone; none refused.
    std::vector<std::string> trailing{"-lm", "-I"};
    EXPECT_FALSE(RelocateDirs(trailing, [](const std::string&) -> std::optional<std::string> { return std::nullopt; }));
    EXPECT_EQ(trailing, (std::vector<std::string>{"-lm", "-I"}));
}
