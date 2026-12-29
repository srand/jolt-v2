// Owner-only files on Windows (files/acl.hpp): the decisions over a DACL's
// entries, portable; reading and setting a file's DACL through go++'s
// x/sys/windows, on Windows only.
#include "files/acl.hpp"

#include <format>

#if defined(_WIN32)
#include <gopp/errors.hpp>
#include <gopp/sys/windows.hpp>
#endif

namespace jolt::files {

namespace {

constexpr std::uint32_t genericRead = 0x80000000, genericWrite = 0x40000000, genericExecute = 0x20000000, genericAll = 0x10000000;
constexpr std::uint32_t fileGenericRead = 0x00120089, fileGenericWrite = 0x00120116, fileGenericExecute = 0x001200A0,
                        fileAllAccess = 0x001F01FF;

}  // namespace

std::uint32_t FileRights(std::uint32_t mask) {
    std::uint32_t out = mask & ~(genericRead | genericWrite | genericExecute | genericAll);
    if (mask & genericRead) out |= fileGenericRead;
    if (mask & genericWrite) out |= fileGenericWrite;
    if (mask & genericExecute) out |= fileGenericExecute;
    if (mask & genericAll) out |= fileAllAccess;
    return out;
}

namespace {

bool allPackagesMay(const Dacl& dacl, std::uint32_t want) {
    if (!dacl.present) return true;
    std::uint32_t allowed = 0, denied = 0;
    for (const auto& a : dacl.entries) {
        if (a.inherit_only || a.sid != "S-1-15-2-1") continue;
        (a.allow ? allowed : denied) |= FileRights(a.mask);
    }
    return (allowed & want) == want && (denied & want) == 0;
}

}  // namespace

bool AllPackagesRead(const Dacl& dacl) { return allPackagesMay(dacl, fileGenericRead | fileGenericExecute); }

bool AllPackagesReadWrite(const Dacl& dacl) { return allPackagesMay(dacl, fileGenericRead | fileGenericWrite); }

bool OwnerSideSid(const std::string& sid) { return sid == "S-1-5-18" || sid == "S-1-5-32-544" || sid == "S-1-3-4"; }

std::optional<Ace> Exposing(const std::vector<Ace>& dacl, bool has_dacl, const std::string& owner_sid) {
    if (!has_dacl) return Ace{true, "S-1-1-0", "Everyone", fileAllAccess, false};
    for (const auto& a : dacl) {
        // Denials and entries for what a directory holds grant the object
        // itself nothing; an entry of no rights grants nothing either.
        if (!a.allow || a.inherit_only || a.mask == 0) continue;
        if (a.sid == owner_sid || OwnerSideSid(a.sid)) continue;
        return a;
    }
    return std::nullopt;
}

std::string IcaclsHint(const std::string& path, const std::string& owner) {
    return std::format("icacls {} /inheritance:r /grant:r {}:F", path, owner);
}

#if defined(_WIN32)

namespace windows = gopp::windows;

namespace {

std::string errText(const gopp::error& err) { return err ? err->Error().str() : std::string(); }

}  // namespace

std::string AccountOf(const std::string& sid) {
    auto [s, err] = windows::StringToSid(sid);
    if (err || !s) return sid;
    auto [name, domain, use, lerr] = s->LookupAccount("");
    (void)use;
    if (lerr || name.empty()) return sid;
    return domain.empty() ? name.str() : domain.str() + "\\" + name.str();
}

namespace {

std::variant<Dacl, std::string> daclOf(const std::string& path, const gopp::ptr<windows::SECURITY_DESCRIPTOR>& sd) {
    Dacl out;
    auto [owner, odef, oerr] = sd->Owner();
    (void)odef;
    if (!oerr && owner) out.owner_sid = owner->String().str();
    auto [dacl, ddef, derr] = sd->DACL();
    (void)ddef;
    if (derr && derr != windows::ERROR_OBJECT_NOT_FOUND_) return std::format("{}: can't read its ACL: {}", path, errText(derr));
    // No DACL, or a null one: everyone has every access.
    out.present = !derr && dacl;
    if (!out.present) return out;
    for (gopp::uint32 i = 0; i < dacl->AceCount(); ++i) {
        auto [ace, aerr] = windows::GetAce(dacl, i);
        if (aerr || !ace) continue;
        // The allowed and denied ACEs, plain and callback (the same
        // layout); object ACEs are a directory service's, not a file's.
        const gopp::uint8 type = ace->Header.AceType;
        const bool allow = type == windows::ACCESS_ALLOWED_ACE_TYPE_ || type == 9;
        const bool deny = type == windows::ACCESS_DENIED_ACE_TYPE_ || type == 10;
        if (!allow && !deny) continue;
        auto sid = ace->Sid();
        Ace a;
        a.allow = allow;
        a.sid = sid ? sid->String().str() : std::string();
        a.mask = ace->Mask;
        a.inherit_only = (ace->Header.AceFlags & windows::INHERIT_ONLY_ACE_) != 0;
        out.entries.push_back(std::move(a));
    }
    return out;
}

}  // namespace

std::variant<Dacl, std::string> ReadDacl(const std::string& path) {
    auto [sd, err] = windows::GetNamedSecurityInfo(path, windows::SE_FILE_OBJECT_,
                                                   windows::OWNER_SECURITY_INFORMATION_ | windows::DACL_SECURITY_INFORMATION_);
    if (err) return std::format("{}: can't read its ACL: {}", path, errText(err));
    return daclOf(path, sd);
}

bool AllPackagesUseDevice(const std::string& path) {
    auto [h, oerr] = windows::CreateFile(path, windows::READ_CONTROL_, windows::FILE_SHARE_READ_ | windows::FILE_SHARE_WRITE_, nullptr, windows::OPEN_EXISTING_, 0, 0);
    if (oerr) return false;
    auto [sd, err] = windows::GetSecurityInfo(h, windows::SE_KERNEL_OBJECT_, windows::OWNER_SECURITY_INFORMATION_ | windows::DACL_SECURITY_INFORMATION_);
    (void)windows::CloseHandle(h);
    if (err) return false;
    auto dacl = daclOf(path, sd);
    return std::holds_alternative<Dacl>(dacl) && AllPackagesReadWrite(std::get<Dacl>(dacl));
}

ExposedResult ExposedTo(const std::string& path) {
    ExposedResult out;
    auto read = ReadDacl(path);
    if (auto* e = std::get_if<std::string>(&read)) {
        out.error = *e;
        return out;
    }
    const Dacl& d = std::get<Dacl>(read);
    if (auto e = Exposing(d.entries, d.present, d.owner_sid)) {
        out.exposed = Exposure{e->account.empty() ? AccountOf(e->sid) : e->account, d.owner_sid.empty() ? std::string("?") : AccountOf(d.owner_sid)};
    }
    return out;
}

std::optional<std::string> RestrictToOwner(const std::string& path) {
    auto seen = ExposedTo(path);
    if (!seen.error && !seen.exposed) return std::nullopt;
    auto [tu, terr] = windows::GetCurrentProcessToken().GetTokenUser();
    if (terr) return std::format("{}: can't restrict it to its owner: {}", path, errText(terr));
    auto [system, serr] = windows::CreateWellKnownSid(windows::WinLocalSystemSid);
    auto [admins, aerr] = windows::CreateWellKnownSid(windows::WinBuiltinAdministratorsSid);
    if (serr || aerr) return std::format("{}: can't restrict it to its owner: {}", path, errText(serr ? serr : aerr));
    std::vector<windows::EXPLICIT_ACCESS_> entries;
    for (const auto* sid : {&tu.User.Sid, &system, &admins}) {
        windows::EXPLICIT_ACCESS_ ea;
        ea.AccessPermissions = windows::FILE_ALL_ACCESS_;
        ea.AccessMode = windows::SET_ACCESS_;
        ea.Inheritance = windows::SUB_CONTAINERS_AND_OBJECTS_INHERIT_;
        ea.Trustee.TrusteeForm = windows::TRUSTEE_IS_SID_;
        ea.Trustee.TrusteeType = windows::TRUSTEE_IS_UNKNOWN_;
        ea.Trustee.TrusteeValue = windows::TrusteeValueFromSID(*sid);
        entries.push_back(ea);
    }
    auto [acl, lerr] = windows::ACLFromEntries(entries, nullptr);
    if (lerr) return std::format("{}: can't restrict it to its owner: {}", path, errText(lerr));
    if (auto err = windows::SetNamedSecurityInfo(path, windows::SE_FILE_OBJECT_,
                                                 windows::DACL_SECURITY_INFORMATION_ | windows::PROTECTED_DACL_SECURITY_INFORMATION_, nullptr,
                                                 nullptr, acl, nullptr)) {
        return std::format("{}: can't restrict it to its owner: {}", path, errText(err));
    }
    return std::nullopt;
}

#else

std::variant<Dacl, std::string> ReadDacl(const std::string& path) { return std::format("{}: files have no ACL to read here", path); }

std::string AccountOf(const std::string& sid) { return sid; }

ExposedResult ExposedTo(const std::string&) { return {}; }

std::optional<std::string> RestrictToOwner(const std::string&) { return std::nullopt; }

#endif

}  // namespace jolt::files
