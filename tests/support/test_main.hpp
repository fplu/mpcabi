// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The main() of every test executable (test_main.cpp), with GoogleTest or the shim in tests/gtest_shim/: it calls
// InitGoogleTest(), then the executable's prepare(), then RUN_ALL_TESTS().

#pragma once

namespace mpcabi::test
{

    /// What prepare() returns to run the tests.
    constexpr int RunTests = -1;

    /// Runs before the tests with the arguments InitGoogleTest() left. Returns RunTests, or the exit code that ends
    /// the executable instead (SkipExitCode, EXIT_FAILURE). Each executable defines it once; test_prepare.cpp holds
    /// the one of executables without arguments.
    int prepare(int argc, char** argv);

} // namespace mpcabi::test
