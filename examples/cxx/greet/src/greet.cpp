#include "greet/greet.h"

#include "text/text.h"

namespace greet {

std::string Hello(const std::string& name) { return "Hello, " + text::Capitalize(name) + "!"; }

std::string Goodbye(const std::string& name) { return "Goodbye, " + text::Capitalize(name) + "."; }

}  // namespace greet
