#include <gtest/gtest.h>

#include "calc/calc.h"

TEST(Calc, Add) {
  EXPECT_EQ(add(2, 3), 5);
}

TEST(Calc, Divide) {
  EXPECT_EQ(divide(6, 3), 2);
}

TEST(Calc, Clamp) {
  EXPECT_EQ(clamp(5, 0, 10), 5);
  EXPECT_EQ(clamp(-1, 0, 10), 0);
}
