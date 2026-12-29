// The shared libraries a macOS program loads, from its Mach-O load
// commands (SANDBOX-001 rules 3 and 19). Portable, so that it is tested on
// every OS.
#pragma once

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

}  // namespace jolt::ident
