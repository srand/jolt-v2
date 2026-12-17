#pragma once

#include <span>

namespace stats {

// The arithmetic mean of values, 0 for none.
double Mean(std::span<const int> values);

}  // namespace stats
