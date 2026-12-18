// The primitives of the .NET rules rule.dotnet.library and
// rule.dotnet.executable (DOTNET-003): dotnet.compile, which compiles C#
// sources into an assembly with the SDK's csc, and dotnet.bin, which lays
// out a framework-dependent program.
//
// Both run in the job's sandbox through Jolt's .NET helper: this
// executable, at HelperPath, which answers under that name (ProgramMain).
// For dotnet.compile the helper finds, in the dotnet root and the
// packages of the toolchain's dotnet.packages job, the reference
// assemblies and analyzers that only the machine that runs the job knows,
// and runs csc.dll with the toolchain's dotnet; for dotnet.bin it copies
// the assemblies into lib/ and writes the runtime configuration and the
// launcher.
#pragma once

#include "cxx/primitives.hpp"
#include "dsl/rules.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dotnet {

// dotnet.compile or dotnet.bin.
bool IsPrimitive(const std::string& kind);

// The fields of a kind of IsPrimitive.
const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);

// The command of a job of the kind (DOTNET-003 rules 2 and 6); an error
// names the task and what is wrong (rule 9): empty sources, a nullable
// that isn't one of its values, a resource outside resource_root.
std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// The assembly name of a task without a name of its own: its name with
// each / replaced by . (DOTNET-003 rule 1).
std::string AssemblyName(const std::string& task_name);

// Where the helper is in a job's sandbox, and the placeholders the
// executor fills in for a job that uses the dotnet toolchain: the helper,
// the dotnet program, its root, the SDK's version, the target framework
// and the directory of the toolchain's packages ("" without packages).
inline constexpr const char* HelperPath = "/jolt/dotnet/bin/jolt-dotnet";
inline constexpr const char* HelperPlaceholder = "dotnet.helper";
inline constexpr const char* DotnetPlaceholder = "dotnet.exe";
inline constexpr const char* RootPlaceholder = "dotnet.root";
inline constexpr const char* SdkPlaceholder = "dotnet.sdk";
inline constexpr const char* FrameworkPlaceholder = "dotnet.tfm";
inline constexpr const char* PackagesPlaceholder = "dotnet.packages";

// The files Jolt writes into a job's ${tmp}: csc's arguments, one per
// line, and the packages whose assets a job uses, one <id>/<version> per
// line in lower case, as the dotnet.packages job lays them out, followed
// by a space and the package's sha512 from the lock.
inline constexpr const char* ArgsFile = "jolt-dotnet-csc.args";
inline constexpr const char* PackagesFile = "jolt-dotnet-packages";

// The fields of a job that uses a toolchain with packages: the packages
// directory of its dotnet.packages job (DOTNET-001 rule 8), and the IDs of
// the packages it names (the task's and its dependencies', each <id> or
// <id>/<version>), which the session resolves against the lock.
inline constexpr const char* PackagesField = "dotnet.packages";
inline constexpr const char* NugetField = "nuget";
// The fields of a dotnet.packages job, and of the jobs that use a
// toolchain with packages: the lock file's text, which is in the
// toolchain's identity (DOTNET-001 rule 11); its workspace path; and the
// source the client chose (rule 9).
inline constexpr const char* LockTextField = "dotnet.lock";
inline constexpr const char* LockPathField = "dotnet.lock_path";
inline constexpr const char* SourceField = "dotnet.source";
inline constexpr const char* SourceFileField = "dotnet.source_file";
// The fields of a job whose toolchain's SDK a task provides (DOTNET-001
// rule 4): the dotnet root in that task's outputs (absent from a dotnet.bin
// job of a definition that sets target_framework, which needs nothing of
// the SDK, DOTNET-003 rule 8); the definition's target_framework, empty if
// it sets none; and the task's and the definition's names, for errors.
inline constexpr const char* TaskRootField = "dotnet.task_root";
inline constexpr const char* TaskFrameworkField = "dotnet.task_tfm";
inline constexpr const char* TaskField = "dotnet.task";
inline constexpr const char* ToolchainField = "dotnet.toolchain";

// Whether a job uses a dotnet toolchain: one of IsPrimitive's kinds.
bool UsesToolchain(const dsl::DeclaredJob& job);

// Why a dotnet.compile or dotnet.bin job whose helper exited with
// exit_code failed: csc's output, or the helper's error.
std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::string& output);

// The helper's main, when this executable is started as jolt-dotnet;
// nothing otherwise.
std::optional<int> ProgramMain(int argc, char** argv);

// ---- the helper's parts, for tests

// A response file for csc: each argument quoted, one per line.
std::string ResponseFile(const std::vector<std::string>& args);

// The runtime configuration of a framework-dependent program for the
// target framework net<major>.<minor> (DOTNET-003 rule 6).
std::string RuntimeConfig(const std::string& target_framework);

// The launcher of a program whose assembly is lib/<name>.dll beside the
// launcher's bin/: a shell script, or a .cmd file for windows.
std::string Launcher(const std::string& name, bool windows);

}  // namespace jolt::dotnet
