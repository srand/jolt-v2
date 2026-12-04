#include <gtest/gtest.h>

#include "greet/greet.h"

TEST(Hello, Capitalizes) { EXPECT_EQ(greet::Hello("jolt"), "Hello, Jolt!"); }

TEST(Hello, KeepsCapitals) { EXPECT_EQ(greet::Hello("Jolt"), "Hello, Jolt!"); }
