// The rules that ship with Jolt, written in the recipe language (ADR-0007):
// rule.cxx.library and rule.cxx.executable (CXX-002, CXX-003), and
// rule.cmake with the host programs cmake, ninja and make (CMAKE-001,
// CMAKE-002), and
// rule.http.get and rule.http.post (DOWNLOAD-001), and
// rule.googletest.run (CXX-007, CXX-008).
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace jolt::builtin {

// Each builtin *.rules file: the name it is reported under, and its text.
const std::vector<std::pair<std::string, std::string>>& RuleFiles();

}  // namespace jolt::builtin
