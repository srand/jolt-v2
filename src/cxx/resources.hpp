// The primitive cxx.resource (CXX-017): a Windows resource script compiled
// into an object that the link of an executable or DLL links after the
// task's objects. With gcc (MinGW's) windres -O coff writes <script>.o;
// with clang llvm-rc, and with msvc rc.exe or LLVM's llvm-rc, write
// <script>.res. windres and llvm-rc never preprocess the script with a
// program on PATH: windres runs the toolchain's C driver, and before
// llvm-rc a step of the job preprocesses the script with it (clang's
// driver, or an msvc toolchain's cl), with RC_INVOKED defined.
//
// A job without a source compiles the script Jolt generates from the
// task's cxx.version, cxx.version_info and cxx.manifest (rules 6 to 8): a
// VERSIONINFO resource and the manifest as RT_MANIFEST, in the job's
// temporary directory.
#pragma once

#include "cxx/primitives.hpp"

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace jolt::cxx {

// The fields of cxx.resource: source, defines, incpaths and candidates
// (rule 3); and for the generated script, what it is for (type:
// executable, shared or static, the task's library kind), version,
// version_info and manifest (a list of none or one file).
const std::vector<FieldDecl>& ResourceFields();

// The command of a cxx.resource job, or an error message.
std::variant<Command, std::string> ResourceCommand(const FieldValues& fields, const Context& ctx);

// An error of a cxx.resource job's fields, found where the task sets them
// (rules 2 and 7): the field it is about and the message. param names a
// field's param as the task sets it (cxx.version), and a source's param
// for "source" (cxx.resources).
struct ResourceError {
    std::string field;
    std::string message;
};
std::optional<ResourceError> CheckResource(const FieldValues& fields, const std::string& task, const std::string& target_os, const std::string& config,
                                           const std::function<std::string(const std::string&)>& param);

// cxx.version's four parts, missing parts 0 ("1.2" is 1, 2, 0, 0); nothing
// for a value that isn't one to four parts of decimal digits from 0 to
// 65535 separated by "." (rule 7).
std::optional<std::array<unsigned, 4>> ParseVersion(const std::string& version);

// The standard string names of a VERSIONINFO's StringFileInfo, which a key
// of cxx.version_info must be one of (rule 7), sorted.
const std::vector<std::string>& VersionInfoNames();

// The lines of the resource script generated for these fields (rules 6
// and 8): a VERSIONINFO if version is set, and the manifest, by its file
// name, as RT_MANIFEST 1 for an executable and 2 for a DLL. In UTF-8, with
// #pragma code_page(65001).
std::vector<std::string> GeneratedScript(const FieldValues& fields);

// The name of the generated script in the job's temporary directory, and
// of its object (with .o or .res appended).
inline constexpr const char* GeneratedScriptName = "jolt-resources.rc";

// The placeholder of the toolchain's resource compiler: windres for gcc,
// llvm-rc for clang, rc.exe or llvm-rc for msvc (rule 10), which the
// machine that runs the job substitutes; a toolchain from a task names its
// rc in its export, which reaches that machine as the field rc of the
// job's TaskToolchain and is resolved there in the staged toolchain
// artifact, like cc (DSL-016 rule 12).
inline constexpr const char* RcPlaceholder = "toolchain.rc";
// An msvc job's arguments that only one kind of resource compiler gets:
// an argument with MsvcIfLlvmRc is left out unless the toolchain's rc
// reports itself as LLVM's (llvm-rc), and one with MsvcIfRcExe unless it
// doesn't (rc.exe). Each substitutes nothing.
inline constexpr const char* MsvcIfLlvmRc = "toolchain.if_llvm_rc";
inline constexpr const char* MsvcIfRcExe = "toolchain.if_rc_exe";
// The name of the step of a cxx.resource job that runs the resource
// compiler; with llvm-rc the step "preprocess" comes before it.
inline constexpr const char* RcStep = "rc";

// The program a cxx.resource job needs of a toolchain kind, as its errors
// name it: windres, llvm-rc or rc (rule 10).
std::string ResourceCompilerName(const std::string& toolchain);

}  // namespace jolt::cxx
