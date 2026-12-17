// Unit tests of a perl toolchain's modules file, its mirror and the core
// library directories of an interpreter (PERL-001 rules 2, 4 and 5).
#include "ident/perl.hpp"
#include "perl/modules.hpp"

#include <gtest/gtest.h>

using namespace jolt::perl;

namespace {

const std::string hash = "3300d31d8a4075b26d8f46ce864a1d913e0e8467ceeba6655d5d2b2e206c11be";

std::vector<Module> ok(std::string_view text) {
    auto r = ParseModules(text);
    if (auto* e = std::get_if<ModulesError>(&r)) {
        ADD_FAILURE() << e->line << ": " << e->entry << ": " << e->message;
        return {};
    }
    return std::get<std::vector<Module>>(r);
}

ModulesError err(std::string_view text) {
    auto r = ParseModules(text);
    if (!std::holds_alternative<ModulesError>(r)) {
        ADD_FAILURE() << "no error for " << text;
        return {};
    }
    return std::get<ModulesError>(r);
}

}  // namespace

TEST(PERL001, TheEntriesOfAModulesFile) {
    auto m = ok("# pinned by their hashes\n\nE/ET/ETHER/Try-Tiny-0.31.tar.gz --hash=sha256:" + hash + "\n"
                "  H/HA/HAARG/Moo-2.005005.tar.gz   --hash=sha256:" + hash + "  # Moo\n");
    ASSERT_EQ(m.size(), 2u);
    EXPECT_EQ(m[0].line, 3);
    EXPECT_EQ(m[0].path, "E/ET/ETHER/Try-Tiny-0.31.tar.gz");
    EXPECT_EQ(m[0].archive, "Try-Tiny-0.31.tar.gz");
    EXPECT_EQ(m[0].dist, "Try-Tiny");
    EXPECT_EQ(m[0].sha256, hash);
    EXPECT_EQ(m[1].line, 4);
    EXPECT_EQ(m[1].dist, "Moo");
    EXPECT_TRUE(ok("").empty());
}

TEST(PERL001, S06_AnEntryWithoutAHashIsAnError) {
    auto e = err("E/ET/ETHER/Try-Tiny-0.30.tar.gz --hash=sha256:" + hash + "\nE/ET/ETHER/Try-Tiny-0.31.tar.gz\n");
    EXPECT_EQ(e.line, 2);
    EXPECT_EQ(e.entry, "E/ET/ETHER/Try-Tiny-0.31.tar.gz");
    EXPECT_NE(e.message.find("no hash"), std::string::npos) << e.message;
}

TEST(PERL001, AMalformedHashPathOrLineIsAnError) {
    for (const std::string& h : {std::string("--hash=sha256:") + hash.substr(1), std::string("--hash=sha256:") + std::string(64, 'A'),
                                 std::string("--hash=md5:") + hash}) {
        auto e = err("E/ET/ETHER/Try-Tiny-0.31.tar.gz " + h + "\n");
        EXPECT_EQ(e.line, 1) << h;
    }
    for (const std::string& p : {std::string("Try-Tiny-0.31.tar.gz"), std::string("E/ETHER/Try-Tiny-0.31.tar.gz"), std::string("e/et/ether/Try-Tiny-0.31.tar.gz"),
                                 std::string("E/ET/ETHER/Try-Tiny-0.31.zip"), std::string("E/ET/ETHER/x/Try-Tiny-0.31.tar.gz")}) {
        auto e = err(p + " --hash=sha256:" + hash + "\n");
        EXPECT_NE(e.message.find("<letter>/<two letters>/<author>/<archive>.tar.gz"), std::string::npos) << p << ": " << e.message;
    }
    auto e = err("E/ET/ETHER/Try-Tiny-0.31.tar.gz --hash=sha256:" + hash + " extra\n");
    EXPECT_EQ(e.line, 1);
    e = err("requests==2.0\n");
    EXPECT_EQ(e.entry, "requests==2.0");
}

TEST(PERL001, TwoEntriesOfOneDistributionAreAnError) {
    auto e = err("E/ET/ETHER/Try-Tiny-0.30.tar.gz --hash=sha256:" + hash + "\nE/ET/ETHER/Try-Tiny-0.31.tar.gz --hash=sha256:" + hash + "\n");
    EXPECT_EQ(e.line, 2);
    EXPECT_NE(e.message.find("Try-Tiny is also pinned on line 1"), std::string::npos) << e.message;
}

TEST(PERL001, TheDistributionOfAnArchive) {
    EXPECT_EQ(DistributionOf("Try-Tiny-0.31.tar.gz"), "Try-Tiny");
    EXPECT_EQ(DistributionOf("Moo-2.005005.tar.gz"), "Moo");
    EXPECT_EQ(DistributionOf("libwww-perl-v6.1.tar.gz"), "libwww-perl");
    EXPECT_EQ(DistributionOf("Nothing.tar.gz"), "Nothing");
}

TEST(PERL001, S10_TheMirrorIsCpanMirrorOrMetacpanAndMustBeHttps) {
    EXPECT_EQ(MirrorOf(""), "https://cpan.metacpan.org");
    EXPECT_EQ(MirrorOf("  "), "https://cpan.metacpan.org");
    EXPECT_EQ(MirrorOf("https://mirror.example/cpan/"), "https://mirror.example/cpan");
    EXPECT_FALSE(CheckMirror("https://mirror.example/cpan"));
    auto e = CheckMirror(MirrorOf("http://cpan.example.com"));
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("CPAN_MIRROR"), std::string::npos) << *e;
    EXPECT_NE(e->find("\"http://cpan.example.com\""), std::string::npos) << *e;
}

// PERL-001 rule 2: the core library directories are privlib and archlib
// (and Config.pm's, as on Debian), never a vendor or site directory.
TEST(PERL001, TheCoreLibraryDirectories) {
    jolt::ident::PerlInfo info{"5.40.1", "/usr/share/perl/5.40", "/usr/lib/x86_64-linux-gnu/perl/5.40",
                               {"/usr/share/perl5", "/usr/lib/x86_64-linux-gnu/perl5/5.40", "/usr/local/share/perl/5.40.1"},
                               "/usr/lib/x86_64-linux-gnu/perl-base"};
    EXPECT_EQ(jolt::ident::PerlCoreDirs(info),
              (std::vector<std::string>{"/usr/share/perl/5.40", "/usr/lib/x86_64-linux-gnu/perl/5.40", "/usr/lib/x86_64-linux-gnu/perl-base"}));
    info.configdir = info.archlib;
    EXPECT_EQ(jolt::ident::PerlCoreDirs(info), (std::vector<std::string>{"/usr/share/perl/5.40", "/usr/lib/x86_64-linux-gnu/perl/5.40"}));
    info.configdir = "/usr/share/perl5";  // a vendor directory never is
    EXPECT_EQ(jolt::ident::PerlCoreDirs(info).size(), 2u);
}

TEST(PERL001, TheModulesIdentityCoversTheFilesContent) {
    jolt::ident::Digest a{};
    EXPECT_NE(jolt::ident::PerlModulesIdentity(a, "x\n"), jolt::ident::PerlModulesIdentity(a, "y\n"));
    EXPECT_NE(jolt::ident::PerlModulesIdentity(a, "x\n"), a);
    EXPECT_NE(jolt::ident::PerlNixIdentity("5.42.3", {"/nix/store/a-perl"}), jolt::ident::PerlNixIdentity("5.42.2", {"/nix/store/a-perl"}));
    EXPECT_EQ(jolt::ident::PerlNixIdentity("5.42.3", {"/nix/store/b", "/nix/store/a"}), jolt::ident::PerlNixIdentity("5.42.3", {"/x/a", "/y/b"}));
}
