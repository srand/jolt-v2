#include <cstdio>
#include <vector>

#include "stats/stats.h"

int main() {
  const std::vector<int> scores = {3, 4, 4, 5};
  const char* label = nullptr;
  label = "mean";
  std::printf("%s: %.2f\n", label, stats::Mean(scores));
  return 0;
}
