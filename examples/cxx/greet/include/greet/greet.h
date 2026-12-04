#pragma once

#include <string>

// greet's own compiles define GREET_BUILD (cxx.defines), which exports the
// functions marked GREET_API from libgreet.so, built with hidden
// visibility. The tasks that require greet get GREET_SHARED from greet's
// headers export.
#if defined(GREET_BUILD)
#define GREET_API __attribute__((visibility("default")))
#else
#define GREET_API
#endif

namespace greet {

// A greeting for name, capitalized.
GREET_API std::string Hello(const std::string& name);

// A farewell for name, capitalized.
GREET_API std::string Goodbye(const std::string& name);

}  // namespace greet
