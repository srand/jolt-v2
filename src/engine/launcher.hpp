// Jolt's launcher: this executable as link or cmd in a job on Windows, which
// starts the toolchain's link.exe or Windows's cmd.exe as the job needs it.
// Nothing elsewhere.
//
// cmd.exe starts no program that a command names by an absolute path without
// quotes, as CMake writes them (sandbox::win::CmdLine): the launcher puts
// them in quotes. COMSPEC names it in the job.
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
