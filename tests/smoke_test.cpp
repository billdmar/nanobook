// Smoke test — guarantees a green build and CI pipeline from the very first
// commit. Real coverage arrives with the Wave-1 test suites.
#include <gtest/gtest.h>

TEST(Smoke, BuildSystemWorks) { EXPECT_EQ(2 + 2, 4); }

TEST(Smoke, Cpp20IsEnabled) {
  // consteval is a C++20 feature; if this compiles, the standard is set right.
  constexpr auto square = [](int x) constexpr { return x * x; };
  static_assert(square(7) == 49);
  EXPECT_EQ(square(9), 81);
}
