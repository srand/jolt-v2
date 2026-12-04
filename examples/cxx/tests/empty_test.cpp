#include <gtest/gtest.h>

#include "greet/greet.h"

TEST(Empty, KeepsThePunctuation) { EXPECT_EQ(greet::Hello(""), "Hello, !"); }
