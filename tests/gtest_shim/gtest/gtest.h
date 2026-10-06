#pragma once

#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace testing
{

    /// Stores one registered test case.
    struct TestCase final
    {
        /// Test suite name.
        const char* suite;

        /// Test name.
        const char* name;

        /// Test function pointer.
        void (*function)();
    };

    /// Returns the process-local test registry.
    inline std::vector<TestCase>& registry()
    {
        static std::vector<TestCase> tests{};
        return tests;
    }

    /// Registers one test case in the process-local registry.
    struct Registrar final
    {
        /// Adds a test case to the registry.
        Registrar(const char* const suite, const char* const name, void (*const function)())
        {
            registry().push_back(TestCase{suite, name, function});
        }
    };

    /// Runs all registered tests.
    inline int RunAllTests()
    {
        int failures = 0;
        for (const TestCase& test : registry())
        {
            std::cerr << "[ RUN      ] " << test.suite << "." << test.name << "\n";
            try
            {
                test.function();
                std::cout << "[  PASSED  ] " << test.suite << "." << test.name << "\n";
            }
            catch (const std::exception& exception)
            {
                ++failures;
                std::cerr << "[  FAILED  ] " << test.suite << "." << test.name << ": " << exception.what() << "\n";
            }
            catch (...)
            {
                ++failures;
                std::cerr << "[  FAILED  ] " << test.suite << "." << test.name << ": unknown exception\n";
            }
        }
        return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    template <typename TLeft, typename TRight>
    void expectEqual(const TLeft& left, const TRight& right)
    {
        if (!(left == right))
        {
            throw std::runtime_error{std::string{"EXPECT_EQ failed: left="} + std::to_string(left) +
                                     " right=" + std::to_string(right)};
        }
    }

} // namespace testing

#define TEST(SuiteName, TestName)                                                                                      \
    static void SuiteName##_##TestName##_impl();                                                                       \
    static ::testing::Registrar SuiteName##_##TestName##_registrar{#SuiteName, #TestName,                              \
                                                                   &SuiteName##_##TestName##_impl};                    \
    static void SuiteName##_##TestName##_impl()

#define EXPECT_EQ(Left, Right)                                                                                         \
    do                                                                                                                 \
    {                                                                                                                  \
        ::testing::expectEqual((Left), (Right));                                                                       \
    } while (false)

#define ASSERT_EQ(Left, Right) EXPECT_EQ(Left, Right)
#define EXPECT_TRUE(Value)                                                                                             \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(Value))                                                                                                  \
        {                                                                                                              \
            throw std::runtime_error{"EXPECT_TRUE failed"};                                                            \
        }                                                                                                              \
    } while (false)
#define EXPECT_FALSE(Value)                                                                                            \
    do                                                                                                                 \
    {                                                                                                                  \
        if (Value)                                                                                                     \
        {                                                                                                              \
            throw std::runtime_error{"EXPECT_FALSE failed"};                                                           \
        }                                                                                                              \
    } while (false)
#define EXPECT_THROW(Statement, ExceptionType)                                                                         \
    do                                                                                                                 \
    {                                                                                                                  \
        bool thrown = false;                                                                                           \
        try                                                                                                            \
        {                                                                                                              \
            Statement;                                                                                                 \
        }                                                                                                              \
        catch (const ExceptionType&)                                                                                   \
        {                                                                                                              \
            thrown = true;                                                                                             \
        }                                                                                                              \
        if (!thrown)                                                                                                   \
        {                                                                                                              \
            throw std::runtime_error{"EXPECT_THROW failed"};                                                           \
        }                                                                                                              \
    } while (false)
