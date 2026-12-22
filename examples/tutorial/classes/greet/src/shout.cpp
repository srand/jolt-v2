#include "greet/greet.h"
#include "text/text.h"

// How many exclamation marks a shout ends with.
#ifndef GREET_SHOUT_MARKS
#define GREET_SHOUT_MARKS 1
#endif

namespace greet {

std::string Shout(const std::string& name) {
    return text::Upper(Hello(name)) + std::string(GREET_SHOUT_MARKS - 1, '!');
}

}  // namespace greet
