// C++20 named modules (CXX-006): the result of a cxx.scan job, which a
// compiler's dependency scanner writes in the P1689 format; which source
// provides each module a task's sources import; and the errors of that
// resolution: an unknown module, two providers, an import cycle and a
// module built with another C++ standard.
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::cxx::modules {

// An import of a scanned source.
struct Import {
    std::string name;  // the logical name: net, net:addr, std, <vector>, "x.h"
    // A header unit, as import <vector>; or import "x.h"; (CXX-006: not
    // supported yet).
    bool header_unit = false;
};

// What a scan found in one source.
struct ScanResult {
    std::optional<std::string> provides;  // the module it provides, if any
    bool interface = false;               // an interface unit or interface partition
    std::vector<Import> imports;
};

// The scan result in a P1689 file (gcc's -fdeps-format=p1689r5, clang-scan-deps
// -format=p1689), or why it can't be read.
std::variant<ScanResult, std::string> ParseP1689(std::string_view json);

// The import of a scan result that isn't supported yet: a header unit, as
// written (<vector>, "x.h"), or the std or std.compat module.
std::optional<std::string> UnsupportedImport(const ScanResult& r);

// A header-unit import in a source's text, as written: <vector> for
// import <vector>; (or export import). gcc's scanner fails on a header unit
// it has no BMI for, so that the scan job can still name the import.
std::optional<std::string> HeaderUnitImport(std::string_view source_text);

// The file a module's BMI is written to: its name with ':' as '-', and .gcm
// for gcc or .pcm for clang.
std::string BmiName(const std::string& module, const std::string& toolchain);

// A scanned source that resolution sees: one of the task's own, or one in
// the modules artifact of a dependency the task sees.
struct Unit {
    std::string source;  // its workspace path, for errors
    std::string task;    // its task, for errors
    std::string std;     // its cxx.std
    bool own = false;    // a source of the task being resolved
    ScanResult scan;
};

// What a compile of one of the task's own sources gets.
struct Compile {
    // The units providing the modules it imports, directly or through the
    // modules those import, in the order found, as indexes of units.
    std::vector<std::size_t> imports;
    // An error that fails the compile job before its command runs: an
    // unknown module, or a module of a dependency built with another cxx.std.
    std::optional<std::string> error;
};

// The compiles of the task's own units (by their indexes in units; those of
// dependencies' units are left empty), or an error that fails the build: two
// units providing the same module, or an import cycle (ENGINE-INV-001).
std::variant<std::vector<Compile>, std::string> Resolve(const std::vector<Unit>& units);

}  // namespace jolt::cxx::modules
