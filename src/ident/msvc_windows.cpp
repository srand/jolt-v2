// What the msvc search reads of a Windows machine (CXX-009): the directory
// of vswhere.exe, the Windows Kits root of the registry, %ProgramData% and
// the machine's architecture.
#if defined(_WIN32)

#include "ident/msvc.hpp"
#include "files/paths.hpp"

#include <gopp/os.hpp>

namespace jolt::ident {

std::optional<std::string> KitsRootOf(gopp::registry::Key root, std::string_view path) {
    namespace registry = gopp::registry;
    // The 64-bit view, then the 32-bit one (rule 3).
    for (gopp::uint32 view : {registry::WOW64_64KEY_, registry::WOW64_32KEY_}) {
        auto [k, err] = registry::OpenKey(root, path, registry::QUERY_VALUE_ | view);
        if (err) continue;
        auto [value, type, verr] = k.GetStringValue("KitsRoot10");
        (void)type;
        (void)k.Close();
        if (verr || value.view().empty()) continue;
        std::string p = jolt::paths::FromOS(value.view()).str();
        while (p.size() > 3 && p.back() == '/') p.pop_back();
        return p;
    }
    return std::nullopt;
}

MsvcMachine ThisMachineMsvc() {
    MsvcMachine m;
    m.program_files_x86 = jolt::paths::FromOS(gopp::os::Getenv("ProgramFiles(x86)").view()).str();
    m.kits_root = KitsRootOf(gopp::registry::LOCAL_MACHINE_, KitsRootsKey);
    // Where the Visual Studio Installer keeps its instances (rule 8).
    m.program_data = jolt::paths::FromOS(gopp::os::Getenv("ProgramData").view()).str();
#if defined(_M_ARM64) || defined(__aarch64__)
    m.host_arch = "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
    m.host_arch = "amd64";
#else
    m.host_arch = "386";
#endif
    return m;
}

}  // namespace jolt::ident

#endif
