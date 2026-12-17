// An installed msvc and its Windows SDK, found with vswhere (CXX-009): the
// installations vswhere.exe lists, the MSVC tools of the version each
// names as its default, the cl.exe, link.exe and lib.exe for a target
// architecture, the newest Windows SDK under the Windows Kits root the
// registry names, and what the toolchain's identity covers (IDENT-001
// rule 9).
//
// Paths are Jolt's, /-separated (DSL-002 rule 10). The search itself is
// portable, so that the tests run it on every OS against fake trees; what
// it reads of the machine (%ProgramFiles(x86)%, the registry, the machine's
// architecture) comes in an MsvcMachine, which ThisMachineMsvc fills in on
// Windows.
#pragma once

#include "ident/fingerprint.hpp"

#include <gopp/context.hpp>
#if defined(_WIN32)
#include <gopp/sys/windows/registry.hpp>
#endif

#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::ident {

// What the search reads of the machine.
struct MsvcMachine {
    // %ProgramFiles(x86)%, where vswhere.exe is installed; empty if unset.
    std::string program_files_x86;
    // The Windows 10/11 Kits root: KitsRoot10 of the key KitsRootsKey of
    // HKLM; none if the registry names none.
    std::optional<std::string> kits_root;
    // The machine's architecture, as DSL-013 names it: amd64, 386 or arm64.
    std::string host_arch;
    // When done, the programs the search runs are killed.
    gopp::ptr<gopp::context::Context> ctx = nullptr;
};

// This machine's, on Windows; elsewhere with no %ProgramFiles(x86)% and no
// Kits root, so that the search finds no vswhere.exe.
MsvcMachine ThisMachineMsvc();

#if defined(_WIN32)
// KitsRoot10 of the key path below root, in the registry's 64-bit view,
// then its 32-bit one, /-separated; none if neither has it. ThisMachineMsvc
// reads HKLM's KitsRootsKey.
std::optional<std::string> KitsRootOf(gopp::registry::Key root, std::string_view path);
#endif

// The registry key that names the Windows Kits root (rule 3).
inline constexpr const char* KitsRootsKey = R"(SOFTWARE\Microsoft\Windows Kits\Installed Roots)";

// vswhere.exe below %ProgramFiles(x86)%.
std::string VswherePath(const std::string& program_files_x86);
// What vswhere.exe is run with (rule 1), after its path.
const std::vector<std::string>& VswhereArgs();

// The MSVC tools' name of a DSL-013 architecture: x64 for amd64, x86 for
// 386, arm64 for arm64; empty for another.
std::string MsvcArchName(std::string_view arch);

// The installationPath of each installation vswhere's JSON (-format json)
// lists, in its order, /-separated; an error if it isn't such JSON.
std::variant<std::vector<std::string>, std::string> ParseVswhere(std::string_view json);

// The version cl.exe's banner reports: its first word of the form
// <n>.<n>[.<n>...], such as 19.42.34436 of "Microsoft (R) C/C++ Optimizing
// Compiler Version 19.42.34436 for x64"; none if there is none.
std::optional<std::string> ClVersionOf(std::string_view banner);

// Whether version a is older than b, comparing their dotted numbers in
// order, a missing number counting as 0 (19.29 < 19.42.34436).
bool MsvcVersionLess(std::string_view a, std::string_view b);

// The newest version under kits_root/Include whose um/windows.h exists
// (rule 3); none if there is none.
std::optional<std::string> NewestWindowsSdk(const std::string& kits_root);

// An installation vswhere lists, as far as the search could read it.
struct MsvcInstallation {
    std::string path;           // installationPath
    std::string tools_version;  // what VC/Auxiliary/Build/Microsoft.VCToolsVersion.default.txt names
    std::string cl_version;     // what its cl.exe reports
    std::string cl;             // the cl.exe that reported it
};

// The installations vswhere.exe lists whose default MSVC tools have a
// cl.exe for this machine's architecture or for target_arch, each with
// that cl.exe's version, in vswhere's order; or an error that names what is
// missing (vswhere.exe or any installation). Installations without the
// version file or such a cl.exe are left out.
std::variant<std::vector<MsvcInstallation>, std::string> FindMsvcInstallations(const MsvcMachine& m, const std::string& target_arch = {});

// What a build asks of an msvc toolchain: the toolchain's name, the
// configuration's architecture, and the version and cl of its definition
// (DSL-023), empty if unset.
struct MsvcRequest {
    std::string toolchain = "msvc";
    std::string arch;
    std::string version;
    std::string cl;
};

// The msvc toolchain of the request (rules 2 to 6): the newest
// installation that matches its version, or the one whose cl.exe its cl
// names; its tools for the request's architecture and the newest Windows
// SDK. The spec's cc and cxx are cl.exe, ar lib.exe and link link.exe;
// programs those and the DLLs beside them (and, when the target isn't the
// machine's architecture, those of the machine's own tools, which a cross
// cl.exe loads); include_dirs the MSVC tools' include directory and the
// SDK's, library_dirs the MSVC tools' and the SDK's, in that order. An
// error names the toolchain and what is missing, and says what provides it.
std::variant<ToolchainSpec, std::string> DiscoverMsvc(const MsvcMachine& m, const MsvcRequest& r);

// The cl.exe of each installation for the machine's own architecture, as a
// worker detects them (DIST-002 rule 5): an installation's cl for
// DiscoverMsvc with the machine's architecture. Nothing if there are none.
std::vector<std::string> MsvcInstallationCls(const MsvcMachine& m);

}  // namespace jolt::ident
