#include "calc/calc.h"

#include <stdexcept>

int add(int a, int b) {
  return a + b;
}

// No test divides by zero: the throw doesn't run.
int divide(int a, int b) {
  if (b == 0) throw std::invalid_argument("division by zero");
  return a / b;
}

// No test clamps a value above hi: one branch of the second if isn't taken.
int clamp(int v, int lo, int hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

// No test calls power.
int power(int base, int exp) {
  int r = 1;
  for (int i = 0; i < exp; ++i) r *= base;
  return r;
}
