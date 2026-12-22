#include "greet/greet.h"
#include "text/text.h"

namespace greet {

std::string Shout(const std::string& name) { return text::Upper(Hello(name)); }

}  // namespace greet
