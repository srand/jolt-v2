// The shared libraries a macOS program loads, from its Mach-O load
// commands (SANDBOX-001 rules 3 and 19). Portable, so that it is tested on
// every OS.
#pragma once

#include <optional>
#include <string>
#include <vector>

namespace jolt::ident {

// The dynamic libraries the Mach-O file exe loads, directly or through
// those libraries, resolved as dyld resolves them: @executable_path,
// @loader_path and @rpath, in the order found, each once, at the path it is
// found at. A library that isn't a file is left out: macOS' own are in the
// dyld shared cache only. Of a universal file, the slice for arm64 is read,
// or else the one for x86-64. Nothing for a file that isn't Mach-O.
std::vector<std::string> MachOLibraries(const std::string& exe);

// The programs that Apple's assembler runs, if as is it: a zsh script that
// runs the clang beside it, which it finds with dirname and realpath. The
// shell, those two and that clang; nothing for another as.
std::vector<std::string> AppleAssemblerPrograms(const std::string& as);

// A directory below a macOS SDK, <...>/SDKs/MacOSX15.5.sdk/usr/include, by
// each link beside the SDK that leads to it, as MacOSX15.sdk: a compiler
// names its SDK by one. Nothing for another directory.
std::vector<std::string> SdkLinks(const std::string& dir);

// Whether exe, an existing file by whatever path, is one of Apple's
// stand-ins in dir (/usr/bin), which run the tool of their name in the
// selected Xcode or Command Line Tools: it loads libxcselect and isn't
// xcrun or xcode-select, which are no tool's (DSL-015 rule 9).
bool IsAppleStandIn(const std::string& exe, const std::string& dir = "/usr/bin");

// The directory of a macOS SDK that dir lies in, <...>/SDKs/MacOSX15.5.sdk;
// empty for another directory.
std::string SdkOf(const std::string& dir);

// The program that a framework's launcher runs in its place, as
// Python.framework/Versions/3.14/bin/python3.14 runs
// Resources/Python.app/Contents/MacOS/Python of that version, if exe is one.
std::optional<std::string> FrameworkProgram(const std::string& exe);

}  // namespace jolt::ident
