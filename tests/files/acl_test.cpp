// Owner-only files on Windows (src/files/acl.hpp): the decision over a
// file's ACL that SANDBOX-007 rule 2 (secrets), SEC-001 rule 11 (the token
// file) and CACHE-001 rule 3 (the local cache) make, tested on every OS;
// and, on Windows, reading and restricting a real file's ACL.
#include "files/acl.hpp"
#include "files/acl_helper.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gtest/gtest.h>

#include <string>
#include <variant>
#include <vector>

using namespace jolt::files;
namespace os = gopp::os;
namespace filepath = gopp::filepath;

namespace {

const std::string Owner = "S-1-5-21-1-2-3-1001";
constexpr std::uint32_t Read = 0x00120089, Full = 0x001F01FF;

}  // namespace

TEST(SANDBOX007, S06_AnAclEntryForTheUsersGroupExposesASecret) {
    // The ACL of a file below C:\Users\<owner>: the owner, SYSTEM and the
    // Administrators group, plus BUILTIN\Users with read access.
    const std::vector<Ace> dacl = {
        {true, "S-1-5-18", "", Full, false},
        {true, "S-1-5-32-544", "", Full, false},
        {true, Owner, "", Full, false},
        {true, "S-1-5-32-545", "BUILTIN\\Users", Read, false},
    };
    auto e = Exposing(dacl, true, Owner);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->sid, "S-1-5-32-545");
    EXPECT_EQ(e->account, "BUILTIN\\Users");
    // Without it, the file is its owner's alone.
    EXPECT_FALSE(Exposing({dacl.begin(), dacl.end() - 1}, true, Owner));
    // How to fix it, as the rule says.
    EXPECT_EQ(IcaclsHint("C:\\jolt\\secrets\\deploy_key", "HOST\\me"), "icacls C:\\jolt\\secrets\\deploy_key /inheritance:r /grant:r HOST\\me:F");
}

TEST(SEC001, OnWindowsOnlyTheOwnerSystemAndAdministratorsMayHaveAccess) {
    // Any access counts, however little; denials, entries that only a
    // directory's contents inherit, and entries of no rights don't.
    EXPECT_TRUE(Exposing({{true, "S-1-1-0", "Everyone", 0x80, false}}, true, Owner));          // read attributes
    EXPECT_TRUE(Exposing({{true, "S-1-5-11", "", 0x10000000, false}}, true, Owner));           // GENERIC_ALL, Authenticated Users
    EXPECT_TRUE(Exposing({{true, "S-1-5-21-1-2-3-1002", "", 0x2, false}}, true, Owner));       // another user, write
    EXPECT_FALSE(Exposing({{false, "S-1-1-0", "Everyone", Full, false}}, true, Owner));
    EXPECT_FALSE(Exposing({{true, "S-1-5-32-545", "", Read, true}}, true, Owner));
    EXPECT_FALSE(Exposing({{true, "S-1-5-32-545", "", 0, false}}, true, Owner));
    // OWNER RIGHTS is the owner.
    EXPECT_FALSE(Exposing({{true, "S-1-3-4", "", Full, false}}, true, Owner));
    // No DACL at all grants everyone everything.
    auto none = Exposing({}, false, Owner);
    ASSERT_TRUE(none);
    EXPECT_EQ(none->account, "Everyone");
    // An empty DACL grants no one anything.
    EXPECT_FALSE(Exposing({}, true, Owner));
}

TEST(SANDBOX001, Rule15_WhatAllApplicationPackagesMayReadNeedsNoGrant) {
    Dacl d;
    d.present = true;
    d.entries = {{true, "S-1-5-18", "", Full, false}};
    EXPECT_FALSE(AllPackagesRead(d));
    // C:\Program Files: ALL APPLICATION PACKAGES may read and execute.
    d.entries.push_back({true, "S-1-15-2-1", "", 0x001200A9, false});
    EXPECT_TRUE(AllPackagesRead(d));
    // Generic rights count as what they stand for: GENERIC_READ | GENERIC_EXECUTE.
    d.entries.back().mask = 0xA0000000;
    EXPECT_TRUE(AllPackagesRead(d));
    // Read without execute isn't enough to run the toolchain.
    d.entries.back().mask = 0x00120089;
    EXPECT_FALSE(AllPackagesRead(d));
    // A denial wins; an entry for the contents alone doesn't count.
    d.entries.back().mask = 0x001200A9;
    d.entries.push_back({false, "S-1-15-2-1", "", 0x1, false});
    EXPECT_FALSE(AllPackagesRead(d));
    d.entries.pop_back();
    d.entries.back().inherit_only = true;
    EXPECT_FALSE(AllPackagesRead(d));
    EXPECT_EQ(FileRights(0x80000000), 0x00120089u);
    EXPECT_EQ(FileRights(0x10000000 | 0x1), 0x001F01FFu);
}

#if defined(_WIN32)

namespace {

std::string tempDir(const char* name) {
    std::string d = filepath::Join(os::TempDir(), std::string("jolt-acl-") + std::to_string(os::Getpid()) + "-" + name).str();
    (void)os::RemoveAll(d);
    (void)os::MkdirAll(d, 0777);
    return d;
}

}  // namespace

// CACHE-001 rule 3, SEC-001 rule 11: a file restricted to its owner has
// nobody else in its ACL, as the checks read it back.
TEST(CACHE001, OnWindowsTheCacheIsRestrictedToItsOwner) {
    const std::string d = tempDir("restrict");
    JOLT_OWNER_ONLY_OR_SKIP(d);
    auto seen = ExposedTo(d);
    ASSERT_FALSE(seen.error) << *seen.error;
    EXPECT_FALSE(seen.exposed) << seen.exposed->account;
    auto read = ReadDacl(d);
    ASSERT_TRUE(std::holds_alternative<Dacl>(read)) << std::get<std::string>(read);
    EXPECT_TRUE(std::get<Dacl>(read).present);
    // What it holds inherits it.
    const std::string f = filepath::Join(d, "f").str();
    ASSERT_FALSE(os::WriteFile(f, "x", 0666));
    auto fseen = ExposedTo(f);
    ASSERT_FALSE(fseen.error) << *fseen.error;
    EXPECT_FALSE(fseen.exposed) << fseen.exposed->account;
    (void)os::RemoveAll(d);
}

#endif
