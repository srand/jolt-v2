// Jolt's launcher: this executable as link in a job on Windows, which
// starts the toolchain's link.exe as the job needs it. Nothing elsewhere.
//
// rustc sets LIB for link.exe to what it finds of Visual Studio itself,
// which isn't all in a sandbox: the launcher sets the toolchain's.
#pragma once

#include <optional>
#include <string>

namespace jolt::engine {

// The variables that name the program a launcher starts, by its name in
// capitals, and link's LIB.
inline constexpr const char* LaunchVariable = "JOLT_LAUNCH_";
inline constexpr const char* LaunchLibVariable = "JOLT_LAUNCH_LIB";

// The launcher's exit code if this process was started as one.
std::optional<int> LauncherMain(int argc, char** argv);

}  // namespace jolt::engine
