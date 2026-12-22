#pragma once

#include <string>

namespace greet {

// A greeting for name.
std::string Hello(const std::string& name);

// The version of the library, such as "1.2.0".
std::string Version();

}  // namespace greet
