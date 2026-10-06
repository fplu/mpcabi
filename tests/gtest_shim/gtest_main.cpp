#include <gtest/gtest.h>

/// Runs all tests registered through the lightweight shim.
int main()
{
    return ::testing::RunAllTests();
}
