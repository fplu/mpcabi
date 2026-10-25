// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "test_main.hpp"

#include <gtest/gtest.h>

int main(int argc, char** argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    const int code = mpcabi::test::prepare(argc, argv);
    return (code == mpcabi::test::RunTests) ? RUN_ALL_TESTS() : code;
}
