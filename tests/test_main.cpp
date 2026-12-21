#include <gtest/gtest.h>

// Single-binary integration: nyxo.exe dispatches here (see src/app/main.cpp).
// The standalone test executable keeps GoogleTest's own main() instead.
#ifndef NYXO_MONOLITH
namespace nyxo::app {
int runTests(int argc, char** argv);
}  // namespace nyxo::app
#endif

TEST(Smoke, ToolchainBuilds) {
    EXPECT_EQ(2 + 2, 4);
}

#include "nyxo/version.h"

TEST(Version, VirtualCapacityIsClamped) {
    EXPECT_EQ(nyxo::clampVirtualCapacity(4ull << 50), nyxo::kMaxVirtualCapacity);
    EXPECT_EQ(nyxo::clampVirtualCapacity(1ull << 40), 1ull << 40);
}

TEST(Version, ProductIdentity) {
    EXPECT_EQ(nyxo::kProductName, "NYXO STORAGE");
    EXPECT_FALSE(nyxo::versionString().empty());
}

// GoogleTest's gtest_main provides ::main in the standalone test build; under
// the single-binary build the shared dispatcher calls this instead.
namespace nyxo::app {
int runTests(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
}  // namespace nyxo::app
