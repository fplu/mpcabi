// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The scenario of both vector_math clients: the same code, linked with the local or the remote implementation. The
// remote client takes [<endpoint> <heap>].

#include "vector_math.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <exception>

#if defined(VECTOR_MATH_LOCAL_CLIENT) == defined(VECTOR_MATH_REMOTE_CLIENT)
#error Define exactly one of VECTOR_MATH_LOCAL_CLIENT or VECTOR_MATH_REMOTE_CLIENT.
#endif

namespace
{
    std::uint64_t gVisitedSum = 0U;
    std::size_t gVisitedCount = 0U;

    extern "C" int accumulate_range(const std::uint32_t* const values, const std::size_t count) noexcept
    {
        if ((values == nullptr) && (count != 0U))
        {
            return 0;
        }
        for (std::size_t index = 0U; index < count; ++index)
        {
            gVisitedSum += values[index];
        }
        gVisitedCount += count;
        return 1;
    }

    extern "C" int is_value_203(const std::uint32_t value) noexcept
    {
        return (value == 203U) ? 1 : 0;
    }

    bool check(const bool condition, const char* const message) noexcept
    {
        if (!condition)
        {
            std::fprintf(stderr, "vector math check failed: %s\n", message);
            return false;
        }
        return true;
    }

    void print_usage(const char* const executable) noexcept
    {
#if defined(VECTOR_MATH_REMOTE_CLIENT)
        std::fprintf(stderr, "usage: %s [<endpoint> <heap>]\n", executable);
#else
        std::fprintf(stderr, "usage: %s\n", executable);
#endif
    }

    bool configure_client(const int argc, char** const argv, vector_math::ClientConfig& config) noexcept
    {
#if defined(VECTOR_MATH_REMOTE_CLIENT)
        if ((argc != 1) && (argc != 3))
        {
            print_usage(argv[0]);
            return false;
        }
        config.endpoint = (argc == 3) ? argv[1] : "mpcabi.vector_math";
        config.heapName = (argc == 3) ? argv[2] : "mpcabi.vector_math.heap";
#else
        if (argc != 1)
        {
            print_usage(argv[0]);
            return false;
        }
        config.endpoint = nullptr;
        config.heapName = nullptr;
#endif
        config.onRange = &accumulate_range;
        config.predicate = &is_value_203;
        return true;
    }

    void request_demo_server_shutdown() noexcept
    {
#if defined(VECTOR_MATH_REMOTE_CLIENT)
        vector_math::request_server_shutdown();
#endif
    }

    int run_scenario()
    {
        vector_math::VectorFile alpha = vector_math::open_vector("alpha.vec2d");
        vector_math::VectorFile beta = vector_math::open_vector("beta.vec2d");
        if (!check(alpha != nullptr, "alpha opened") || !check(beta != nullptr, "beta opened"))
        {
            return EXIT_FAILURE;
        }

        const auto closeFiles = [&]() noexcept
        {
            vector_math::close_vector(beta);
            vector_math::close_vector(alpha);
        };

        if (!check(vector_math::length(alpha) == 16U, "length") ||
            !check(vector_math::get_at(alpha, 5U) == 101U, "get_at"))
        {
            closeFiles();
            return EXIT_FAILURE;
        }

        const std::uint32_t* const loaded = vector_math::load_range(alpha, 4U, 4U);
        const bool loadedOk = check(loaded != nullptr, "load_range returned data") &&
                              check(loaded[0] == 100U, "load_range first") &&
                              check(loaded[3] == 103U, "load_range last");
        vector_math::free_range(loaded);
        if (!loadedOk)
        {
            closeFiles();
            return EXIT_FAILURE;
        }

        const std::array<std::uint32_t, 3U> input{{7U, 8U, 9U}};
        if (!check(vector_math::sum_buffer(input.data(), input.size()) == 24U, "sum_buffer"))
        {
            closeFiles();
            return EXIT_FAILURE;
        }

        vector_math::write_at(alpha, 8U, input.data(), input.size());
        if (!check(vector_math::get_at(alpha, 8U) == 7U, "write_at"))
        {
            closeFiles();
            return EXIT_FAILURE;
        }

        std::array<std::uint32_t, 3U> output{{0U, 0U, 0U}};
        if (!check(vector_math::copy_range_to_buffer(alpha, 8U, output.data(), output.size()) == output.size(),
                   "copy_range_to_buffer count") ||
            !check((output[0] == 7U) && (output[1] == 8U) && (output[2] == 9U), "copy_range_to_buffer values"))
        {
            closeFiles();
            return EXIT_FAILURE;
        }

        gVisitedSum = 0U;
        gVisitedCount = 0U;
        if (!check(vector_math::visit_ranges_until(alpha, 5U, &accumulate_range) == 16U, "visit_ranges_until count") ||
            !check(gVisitedCount == 16U, "callback visited count") ||
            !check(gVisitedSum == 1845U, "callback visited sum"))
        {
            closeFiles();
            return EXIT_FAILURE;
        }

        if (!check(vector_math::find_first(alpha, &is_value_203) == 11U, "find_first"))
        {
            closeFiles();
            return EXIT_FAILURE;
        }

        const vector_math::VectorMetadata metadata = vector_math::get_metadata(alpha);
        if (!check(metadata.width == 4U, "metadata width") || !check(metadata.height == 4U, "metadata height") ||
            !check(metadata.length == 16U, "metadata length") || !check(metadata.minValue == 0U, "metadata min") ||
            !check(metadata.maxValue == 303U, "metadata max") || !check(metadata.checksum == 1845U, "metadata sum"))
        {
            closeFiles();
            return EXIT_FAILURE;
        }

        if (!check(vector_math::compare_ranges(alpha, 0U, beta, 0U, 4U) == -1, "compare_ranges"))
        {
            closeFiles();
            return EXIT_FAILURE;
        }

        closeFiles();
        return EXIT_SUCCESS;
    }
} // namespace

int main(const int argc, char** const argv)
{
    try
    {
        vector_math::ClientConfig config{};
        if (!configure_client(argc, argv, config))
        {
            return EXIT_FAILURE;
        }

        vector_math::initialize(config);
        const int result = run_scenario();
        request_demo_server_shutdown();
        vector_math::shutdown();
        if (result == EXIT_SUCCESS)
        {
            std::printf("vector math scenario passed\n");
        }
        return result;
    }
    catch (const std::exception& exception)
    {
        std::fprintf(stderr, "vector math client failed: %s\n", exception.what());
        request_demo_server_shutdown();
        vector_math::shutdown();
        return EXIT_FAILURE;
    }
}
