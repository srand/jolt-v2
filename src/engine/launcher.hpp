// Jolt's launcher: this executable as ninja or link in a job on
// Windows, which starts the program of that name as the job's sandbox needs
// it. Nothing elsewhere.
//
// An AppContainer may create named pipes only in a part of them of its own,
// where the sandbox leads the names that a process uses (SysProcAttr's
// DeviceMap). Windows doesn't pass that on to the processes it starts, and
// Jolt sets it on each as Windows reports it, a moment after it started.
// ninja gives up when it can't create a pipe (cmake, node and others try
// again): the launcher starts it suspended and lets it run once that is done.
//
// rustc sets LIB for link.exe to what it finds of Visual Studio itself,
// which isn't all in a sandbox: the launcher sets the toolchain's.
#pragma once

#include <optional>
#include <string>

namespace jolt::engine {

// The variables that name the program a launcher starts, by its name in
// capitals, the directory of sandbox::Spec::started, and link's LIB.
inline constexpr const char* LaunchVariable = "JOLT_LAUNCH_";
inline constexpr const char* LaunchStartedVariable = "JOLT_LAUNCH_STARTED";
inline constexpr const char* LaunchLibVariable = "JOLT_LAUNCH_LIB";

// The launcher's exit code if this process was started as one.
std::optional<int> LauncherMain(int argc, char** argv);

}  // namespace jolt::engine
