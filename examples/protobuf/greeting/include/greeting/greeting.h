#pragma once

#include <string>

namespace greeting {

// A Greeting message for name, serialized.
std::string Encode(const std::string& name, int times);

// "Hello, <name>!" repeated as many times as the serialized message says.
std::string Decode(const std::string& bytes);

}  // namespace greeting
