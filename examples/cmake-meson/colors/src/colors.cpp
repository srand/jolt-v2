#include "colors/colors.h"

namespace colors {

std::string Green(const std::string& text) { return "\033[32m" + text + "\033[0m"; }

}  // namespace colors
