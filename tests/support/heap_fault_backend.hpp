// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Visible skips for tests that need the heap fault backend: a gate for a whole test executable and a guard for one
// test. With MPCABI_REQUIRE_FAULT_BACKEND=1 either skip is a failure, so a run that must exercise the backend cannot
// pass without it.

#pragma once

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mpcabi/heap/detail/fault_registry.hpp>
#include <mpcabi/heap/fault_mapping.hpp>
#include <stdexcept>
#include <string>

#if defined(_WIN32)
#include <array>
#include <windows.h>
#endif

namespace mpcabi::test
{

    /// Exit code of a test executable that skipped its tests; its ctest entry maps it with SKIP_RETURN_CODE.
    constexpr int SkipExitCode = 77;

    /// True when MPCABI_REQUIRE_FAULT_BACKEND is "1": the run must exercise the fault backend, so a skip fails.
    inline bool requireFaultBackend() noexcept
    {
#if defined(_WIN32)
        // std::getenv is deprecated with MSVC (C4996).
        std::array<char, 4U> value{};
        const DWORD length =
            ::GetEnvironmentVariableA("MPCABI_REQUIRE_FAULT_BACKEND", value.data(), static_cast<DWORD>(value.size()));
        return (length == 1U) && (value[0] == '1');
#else
        const char* const value = std::getenv("MPCABI_REQUIRE_FAULT_BACKEND");
        return (value != nullptr) && (std::strcmp(value, "1") == 0);
#endif
    }

    /// Why the fault backend cannot run here, "fault mapping backend <name> unavailable: <reason>", taken from a failed
    /// attempt to start it; empty when it runs.
    inline std::string faultBackendFailure()
    {
        try
        {
            const mpcabi::heap::detail::FaultBackendReference reference =
                mpcabi::heap::detail::FaultBackendReference::acquire();
            static_cast<void>(reference);
        }
        catch (const std::exception& error)
        {
            return error.what();
        }
        return std::string{};
    }

    /// Runs before the tests of an executable whose tests all need the fault backend: 0 when the backend runs here.
    /// Otherwise prints why, then returns EXIT_FAILURE when MPCABI_REQUIRE_FAULT_BACKEND=1 and SkipExitCode when not.
    inline int faultBackendGate()
    {
        if (mpcabi::heap::faultMappingBackendAvailable())
        {
            return 0;
        }
        const std::string failure = faultBackendFailure();
        std::printf("%s\n", failure.empty() ? "fault mapping backend unavailable" : failure.c_str());
        return requireFaultBackend() ? EXIT_FAILURE : SkipExitCode;
    }

    /// First statement of a test that needs the fault backend in an executable that also has tests without it:
    /// `if (mpcabi::test::skipWithoutFaultBackend("Suite.Test")) { return; }`. False when the backend runs here.
    /// Otherwise prints "SKIPPED <test>: fault mapping backend unavailable", throws (the test fails) when
    /// MPCABI_REQUIRE_FAULT_BACKEND=1, and returns true.
    inline bool skipWithoutFaultBackend(const char* const test)
    {
        if (mpcabi::heap::faultMappingBackendAvailable())
        {
            return false;
        }
        std::printf("SKIPPED %s: fault mapping backend unavailable\n", test);
        if (requireFaultBackend())
        {
            throw std::runtime_error{std::string{test} +
                                     ": fault mapping backend unavailable with MPCABI_REQUIRE_FAULT_BACKEND=1"};
        }
        return true;
    }

} // namespace mpcabi::test
