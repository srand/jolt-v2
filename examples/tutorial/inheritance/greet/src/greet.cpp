#include "greet/greet.h"

namespace greet {

std::string Hello(const std::string& name) { return std::string(GREET_WORD) + ", " + name + "!"; }

std::string Version() { return GREET_VERSION; }

}  // namespace greet
