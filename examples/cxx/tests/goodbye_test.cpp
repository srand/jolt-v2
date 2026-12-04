#include <gtest/gtest.h>

#include "greet/greet.h"

TEST(Goodbye, Capitalizes) { EXPECT_EQ(greet::Goodbye("jolt"), "Goodbye, Jolt."); }
