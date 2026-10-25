#pragma once

#include <cstdlib>
#include <exception>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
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

    /// The tests RUN_ALL_TESTS() runs, as GoogleTest's --gtest_filter: Suite.Name patterns where '*' matches any
    /// text, then optionally '-' and the pattern of the tests to leave out.
    inline std::string FLAGS_gtest_filter{"*"};

    /// The text streamed after GTEST_SKIP().
    class Message final
    {
      public:
        template <typename T>
        Message& operator<<(const T& value)
        {
            stream_ << value;
            return *this;
        }

        std::string str() const
        {
            return stream_.str();
        }

      private:
        std::ostringstream stream_;
    };

    /// Takes --gtest_filter=<filter> out of the arguments into FLAGS_gtest_filter, the only flag the shim knows.
    inline void InitGoogleTest(int* const argc, char** const argv)
    {
        constexpr std::string_view prefix{"--gtest_filter="};
        int kept = 1;
        for (int index = 1; index < *argc; ++index)
        {
            const std::string_view argument{argv[index]};
            if (argument.substr(0U, prefix.size()) == prefix)
            {
                FLAGS_gtest_filter = std::string{argument.substr(prefix.size())};
            }
            else
            {
                argv[kept++] = argv[index];
            }
        }
        if (kept < *argc)
        {
            *argc = kept;
            argv[kept] = nullptr;
        }
    }

    namespace internal
    {
        /// Whether the running test called GTEST_SKIP(), and why.
        struct SkipState final
        {
            bool skipped;
            std::string reason;
        };

        inline SkipState& skipState()
        {
            static SkipState state{false, std::string{}};
            return state;
        }

        /// Left side of the assignment GTEST_SKIP() expands to: marks the running test skipped.
        struct Skip final
        {
            void operator=(const Message& reason) const
            {
                skipState() = SkipState{true, reason.str()};
            }
        };

        /// Whether `name` matches `pattern`, in which '*' matches any text.
        inline bool matches(const char* const pattern, const char* const name) noexcept
        {
            if (*pattern == '*')
            {
                return matches(pattern + 1, name) || ((*name != '\0') && matches(pattern, name + 1));
            }
            if (*pattern == '\0')
            {
                return *name == '\0';
            }
            return (*pattern == *name) && matches(pattern + 1, name + 1);
        }
    } // namespace internal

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

/// Runs the registered tests that FLAGS_gtest_filter selects: EXIT_SUCCESS unless one failed. A failed check throws,
/// so it ends its test.
inline int RUN_ALL_TESTS()
{
    using testing::internal::matches;
    using testing::internal::skipState;
    const std::string& filter = testing::FLAGS_gtest_filter;
    const std::size_t dash = filter.find('-');
    const std::string positive = (dash == 0U) ? std::string{"*"} : filter.substr(0U, dash);
    const std::string negative = (dash == std::string::npos) ? std::string{} : filter.substr(dash + 1U);
    int failures = 0;
    for (const testing::TestCase& test : testing::registry())
    {
        const std::string name = std::string{test.suite} + "." + test.name;
        if ((!matches(positive.c_str(), name.c_str())) || matches(negative.c_str(), name.c_str()))
        {
            continue;
        }
        skipState() = testing::internal::SkipState{false, std::string{}};
        std::cerr << "[ RUN      ] " << name << "\n";
        try
        {
            test.function();
            if (skipState().skipped)
            {
                std::cout << "[  SKIPPED ] " << name << ": " << skipState().reason << "\n";
            }
            else
            {
                std::cout << "[  PASSED  ] " << name << "\n";
            }
        }
        catch (const std::exception& exception)
        {
            ++failures;
            std::cerr << "[  FAILED  ] " << name << ": " << exception.what() << "\n";
        }
        catch (...)
        {
            ++failures;
            std::cerr << "[  FAILED  ] " << name << ": unknown exception\n";
        }
    }
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

#define TEST(SuiteName, TestName)                                                                                      \
    static void SuiteName##_##TestName##_impl();                                                                       \
    static ::testing::Registrar SuiteName##_##TestName##_registrar{#SuiteName, #TestName,                              \
                                                                   &SuiteName##_##TestName##_impl};                    \
    static void SuiteName##_##TestName##_impl()

/// Ends the test, which then counts as skipped; a reason may follow: GTEST_SKIP() << "why";
#define GTEST_SKIP() return ::testing::internal::Skip{} = ::testing::Message{}

#define GTEST_FLAG_GET(Name) ::testing::FLAGS_gtest_##Name
#define GTEST_FLAG_SET(Name, Value) static_cast<void>(::testing::FLAGS_gtest_##Name = (Value))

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
