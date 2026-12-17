// Jolt's helper that splits a program's debug information (CXX-015 rules
// 4, 5 and 8): this executable started as jolt-split-debug in the sandbox
// of a cxx.link job with cxx.split_debug, after the link. It runs the
// toolchain's objcopy:
//
//   jolt-split-debug --objcopy=<objcopy> [--compress] [--build-id-dir=<dir>] <file> <debug file>
//
// objcopy --only-keep-debug writes <debug file>, its debug sections
// compressed with zstd with --compress when objcopy supports zstd (as its
// --help reports), and uncompressed otherwise; objcopy --strip-debug
// --add-gnu-debuglink=<debug file> strips <file> in place. With
// --build-id-dir (ELF), a copy of <debug file> is written at
// <dir>/<xx>/<rest>.debug by the build ID of the ELF note
// NT_GNU_BUILD_ID: <xx> its first two hexadecimal digits, <rest> the others.
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace jolt::cxx {

// Where the helper is in a job's sandbox: this executable, which answers
// under that name (SplitDebugMain).
inline constexpr const char* SplitHelperPath = "/jolt/cxx/bin/jolt-split-debug";

// The build ID of an ELF file, 32 or 64 bits of either byte order, in
// lower-case hexadecimal: the description of its note NT_GNU_BUILD_ID
// (owner "GNU"); nothing for a file that isn't ELF or has none.
std::optional<std::string> ElfBuildId(std::string_view file);

// The path of a debug file below the build-id directory for this build
// ID: <xx>/<rest>.debug; nothing for an ID shorter than 3 digits.
std::optional<std::string> BuildIdPath(const std::string& id);

// Whether objcopy's --help reports zstd among the formats of
// --compress-debug-sections (rule 8).
bool ObjcopySupportsZstd(std::string_view help);

// The helper's main, when this executable is started as jolt-split-debug;
// nothing otherwise.
std::optional<int> SplitDebugMain(int argc, char** argv);

}  // namespace jolt::cxx
