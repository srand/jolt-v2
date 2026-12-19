// The rules that ship with Jolt, written in the recipe language (ADR-0007):
// rule.cxx.library and rule.cxx.executable (CXX-002, CXX-003), and
// rule.cmake with the host programs cmake, ninja and make (CMAKE-001,
// CMAKE-002), rule.meson with the host program meson (MESON-001,
// MESON-002), rule.ninja (NINJA-001), rule.autotools with the host programs autoreconf, autoconf,
// autoheader, autom4te, aclocal, automake, libtoolize, m4 and perl
// (AUTOTOOLS-001), rule.http.get and rule.http.post (DOWNLOAD-001),
// rule.http.put and rule.github.release (PUBLISH-001), rule.sbom and rule.sbom.license (SBOM-001), rule.patch
// (PATCH-001),
// rule.googletest.run (CXX-007, CXX-008), rule.oci.pull and
// rule.oci.push (DOCKER-002, DOCKER-003), rule.rust.executable and
// rule.rust.test (RUST-001, RUST-002), rule.pytest (PYTHON-002), and
// rule.zig.executable, rule.zig.library and rule.zig.test (ZIG-001,
// ZIG-002), rule.java.library, rule.java.executable and rule.java.test
// (JAVA-003, JAVA-004), rule.mkdocs and rule.doxygen (DOCS-001, DOCS-002),
// the Kubernetes rules rule.k8s.*, rule.helm.* and rule.kustomize.build with
// the host programs helm and kustomize (K8S-001 to K8S-006), and the
// builtin presets, such as preset.release and
// preset.cxx.asan (DSL-032, CXX-011).
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace jolt::builtin {

// Each builtin *.rules file: the name it is reported under, and its text.
// A builtin rules file may hold preset blocks, the builtin presets
// (DSL-032), which a workspace's rules files can't.
const std::vector<std::pair<std::string, std::string>>& RuleFiles();

// Whether the host program defined in file is run through the interpreter
// its executable's #! line names, which its jobs may then read and run with
// that interpreter's library directories: the builtin meson, which may be a
// Python script (MESON-001), and the builtin autoreconf, autoconf,
// autoheader, autom4te, aclocal and automake, which are Perl scripts
// (AUTOTOOLS-001).
bool RunsThroughInterpreter(const std::string& name, const std::string& file);

// Whether a file named as RuleFiles names them is a builtin one.
bool IsBuiltinFile(const std::string& file);

}  // namespace jolt::builtin
