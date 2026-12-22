#include "greet/greet.h"

namespace greet {

std::string Hello(const std::string& name) { return "Hello, " + name + "!"; }

std::string Version() { return GREET_VERSION; }

}  // namespace greet
