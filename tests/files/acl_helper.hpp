// Owner-only directories for tests of what refuses files others may read
// (SANDBOX-007 rule 2, SEC-001 rule 11): on Windows a test restricts its
// directory to its owner, as %APPDATA% and %LOCALAPPDATA% are, so that
// what it creates there inherits that ACL. Wine keeps no such ACL (it
// reports a file's Unix mode bits, Everyone reading most): a test that
// needs one skips there, saying so. Nothing to do on Linux and macOS,
// where the tests set mode bits.
#pragma once

#include "files/acl.hpp"

#include <gtest/gtest.h>

#include <optional>
#include <string>

#if defined(_WIN32)
#include <gopp/sys/windows.hpp>

#include <span>
#endif

namespace jolt::testing {

// Why dir can't be made its owner's alone here, if it can't.
inline std::optional<std::string> OwnerOnlyUnsupported(const std::string& dir) {
#if defined(_WIN32)
    if (auto e = jolt::files::RestrictToOwner(dir)) return *e;
    auto seen = jolt::files::ExposedTo(dir);
    if (seen.error) return *seen.error;
    if (seen.exposed) {
        return "this system keeps no owner-only ACL on a directory (its ACL still grants " + seen.exposed->account +
               " access after it was restricted: wine reports a file's Unix mode bits)";
    }
#else
    (void)dir;
#endif
    return std::nullopt;
}

#if defined(_WIN32)
// Adds an entry granting BUILTIN\Users read access to path's ACL; whether
// the ACL then holds it.
inline bool GrantUsersRead(const std::string& path) {
    namespace windows = gopp::windows;
    auto [users, uerr] = windows::StringToSid("S-1-5-32-545");
    if (uerr) return false;
    auto [sd, gerr] = windows::GetNamedSecurityInfo(path, windows::SE_FILE_OBJECT_, windows::DACL_SECURITY_INFORMATION_);
    if (gerr) return false;
    auto [dacl, def, derr] = sd->DACL();
    (void)def;
    windows::EXPLICIT_ACCESS_ ea;
    ea.AccessPermissions = windows::FILE_GENERIC_READ_;
    ea.AccessMode = windows::GRANT_ACCESS_;
    ea.Trustee.TrusteeForm = windows::TRUSTEE_IS_SID_;
    ea.Trustee.TrusteeValue = windows::TrusteeValueFromSID(users);
    auto [acl, aerr] = windows::ACLFromEntries(std::span<const windows::EXPLICIT_ACCESS_>(&ea, 1), derr ? nullptr : dacl);
    if (aerr) return false;
    if (windows::SetNamedSecurityInfo(path, windows::SE_FILE_OBJECT_, windows::DACL_SECURITY_INFORMATION_, nullptr, nullptr, acl, nullptr)) {
        return false;
    }
    auto back = jolt::files::ReadDacl(path);
    auto* d = std::get_if<jolt::files::Dacl>(&back);
    if (!d) return false;
    for (const auto& e : d->entries) {
        if (e.sid == "S-1-5-32-545" && e.allow) return true;
    }
    return false;
}
#endif

}  // namespace jolt::testing

// Restricts dir to its owner on Windows, or skips the test where the
// system can't keep that ACL.
#define JOLT_OWNER_ONLY_OR_SKIP(dir)                                  \
    do {                                                              \
        if (auto why_ = ::jolt::testing::OwnerOnlyUnsupported(dir)) { \
            GTEST_SKIP() << *why_;                                    \
        }                                                             \
    } while (0)
