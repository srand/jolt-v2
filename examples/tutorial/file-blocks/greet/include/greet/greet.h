#pragma once

#include <string>

namespace greet {

// A greeting for name, in the language the library was built for.
std::string Hello(const std::string& name);

// The greeting for name in upper case.
std::string Shout(const std::string& name);

// The version of the library, such as "1.2.0".
std::string Version();

}  // namespace greet
