// Files that only their owner may read or write, on Windows (SANDBOX-007
// rule 2, SEC-001 rule 11, CACHE-001 rule 3): a file's ACL grants access to
// no user or group other than its owner, SYSTEM and the Administrators
// group. On Linux and macOS the same is the mode's group and other bits,
// which the callers check themselves.
//
// The decision (Exposing) is portable, over the ACL's entries as Windows
// gives them, so that it is tested on every OS; reading a file's ACL
// (ExposedTo) and restricting one (RestrictToOwner) are Windows's.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::files {

// An entry of a DACL: an allowed or denied ACE, its SID's string form, the
// account it names (DOMAIN\name, or the SID where it has no name), its
// access mask, and whether it applies only to what a directory holds
// (INHERIT_ONLY_ACE), not to the object itself.
struct Ace {
    bool allow = true;
    std::string sid;
    std::string account;
    std::uint32_t mask = 0;
    bool inherit_only = false;
};

// A file's owner and DACL.
struct Dacl {
    bool present = false;   // false: no DACL, or a null one, which grants everyone everything
    std::string owner_sid;  // its owner's SID
    std::vector<Ace> entries;
};

// The file rights a mask grants, its generic rights (GENERIC_READ, ...)
// mapped to the file rights they stand for.
std::uint32_t FileRights(std::uint32_t mask);

// Whether a DACL lets ALL APPLICATION PACKAGES (S-1-15-2-1), and so every
// AppContainer, read and execute the object (SANDBOX-001 rule 15).
bool AllPackagesRead(const Dacl& dacl);

// Whether a device's DACL lets every AppContainer read and write it.
bool AllPackagesReadWrite(const Dacl& dacl);

// The well-known SIDs that may hold access to an owner-only file besides
// its owner: SYSTEM (S-1-5-18), the Administrators group (S-1-5-32-544),
// and OWNER RIGHTS (S-1-3-4), which is the owner.
bool OwnerSideSid(const std::string& sid);

// The first entry of a file's DACL that grants access to a user or group
// other than its owner (owner_sid), SYSTEM and the Administrators group;
// nothing if none does. A file without a DACL (a null DACL) grants
// everyone everything: that is the entry {allow, "S-1-1-0", "Everyone"}.
std::optional<Ace> Exposing(const std::vector<Ace>& dacl, bool has_dacl, const std::string& owner_sid);

// On Windows, path's owner and DACL, the entries' accounts not looked up;
// on Linux and macOS an error.
std::variant<Dacl, std::string> ReadDacl(const std::string& path);

// On Windows, whether every AppContainer may read and write the device
// path, such as "\\\\.\\NUL"; false if its ACL can't be read, or elsewhere.
bool AllPackagesUseDevice(const std::string& path);

// On Windows, the account a SID's string form names, DOMAIN\name
// (BUILTIN\Users), or the SID where it names none.
std::string AccountOf(const std::string& sid);

// Who besides its owner, SYSTEM and the Administrators group may access a
// file on Windows.
struct Exposure {
    std::string account;  // the user or group, DOMAIN\name (BUILTIN\Users)
    std::string owner;    // the file's owner, DOMAIN\name
};

// How to restrict a file to its owner, as SANDBOX-007 rule 2 says:
// "icacls <path> /inheritance:r /grant:r <owner>:F".
std::string IcaclsHint(const std::string& path, const std::string& owner);

// On Windows, who path's ACL grants access besides its owner, SYSTEM and
// the Administrators group (the first such entry), or why its ACL can't be
// read. Neither if no one else has access, or on Linux and macOS.
struct ExposedResult {
    std::optional<Exposure> exposed;
    std::optional<std::string> error;
};
ExposedResult ExposedTo(const std::string& path);

// On Windows, gives path a protected DACL that grants full access to this
// process's user, SYSTEM and the Administrators group, inherited by what a
// directory holds, unless its ACL already grants no one else access
// (CACHE-001 rule 3). Nothing on Linux and macOS.
std::optional<std::string> RestrictToOwner(const std::string& path);

}  // namespace jolt::files
