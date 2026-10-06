#include "support/process.hpp"

#include "vector_math.hpp"
#include "vector_math_engine.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
#include <mpcabi/heap/fault_mapping.hpp>
#include <stdexcept>
#include <string>
#include <thread>

namespace
{
    std::string gLocalClientExecutable{};
    std::string gRemoteClientExecutable{};
    std::string gRemoteServerExecutable{};

    std::chrono::milliseconds processTimeout() noexcept
    {
        return std::chrono::milliseconds{60000};
    }

    std::string uniqueName(const char* const suffix)
    {
        return std::string{"mpcabi_vector_math_"} + suffix + "_" +
               std::to_string(
                   static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    }

    void requireSuccessfulExit(mpcabi::test::ChildProcess& process, const char* const label)
    {
        const mpcabi::test::ProcessResult result = process.waitForExit(processTimeout());
        if (!result.exited)
        {
            throw std::runtime_error{std::string{label} + " timed out"};
        }
        if (result.exitCode != EXIT_SUCCESS)
        {
            throw std::runtime_error{std::string{label} + " failed with exit code " + std::to_string(result.exitCode)};
        }
    }

    int registeredRangeVisitor(const std::uint32_t* const values, const std::size_t count) noexcept
    {
        static_cast<void>(values);
        static_cast<void>(count);
        return 1;
    }

    int unregisteredRangeVisitor(const std::uint32_t* const values, const std::size_t count) noexcept
    {
        static_cast<void>(values);
        static_cast<void>(count);
        // Deliberately differ from registeredRangeVisitor. MSVC Release links with
        // identical COMDAT folding (/OPT:ICF), so byte-identical test callbacks may
        // legally acquire the same function address and invalidate this identity test.
        return 0;
    }

    int registeredPredicate(const std::uint32_t value) noexcept
    {
        return value == 303U ? 1 : 0;
    }

    int unregisteredPredicate(const std::uint32_t value) noexcept
    {
        // Keep a distinct implementation/address from registeredPredicate even when
        // the Release linker performs identical COMDAT folding (/OPT:ICF).
        return value == 304U ? 1 : 0;
    }

    int throwingRangeVisitor(const std::uint32_t* const values, const std::size_t count)
    {
        static_cast<void>(values);
        static_cast<void>(count);
        throw std::runtime_error{"range visitor failed"};
    }

    class ProcessGuard final
    {
      public:
        ProcessGuard(std::string executable, std::initializer_list<std::string_view> arguments)
            : process_{std::move(executable), arguments}, stopped_{false}
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{1500});
        }

        ~ProcessGuard() noexcept
        {
            if (!stopped_)
            {
                process_.terminate();
            }
        }

        ProcessGuard(const ProcessGuard&) = delete;
        ProcessGuard& operator=(const ProcessGuard&) = delete;

        void waitSuccessful(const char* const label)
        {
            requireSuccessfulExit(process_, label);
            stopped_ = true;
        }

      private:
        mpcabi::test::ChildProcess process_;
        bool stopped_;
    };
} // namespace

TEST(VectorMathExample, RemoteApiReportsUseBeforeInitialize)
{
    vector_math::shutdown();

    EXPECT_THROW(static_cast<void>(vector_math::length(nullptr)), std::runtime_error);
    EXPECT_THROW(static_cast<void>(vector_math::get_at(nullptr, 0U)), std::runtime_error);
    EXPECT_THROW(static_cast<void>(vector_math::load_range(nullptr, 0U, 1U)), std::runtime_error);
    EXPECT_THROW(static_cast<void>(vector_math::get_metadata(nullptr)), std::runtime_error);
}

TEST(VectorMathExample, RemoteApiReportsUseAfterShutdown)
{
    vector_math::shutdown();

    EXPECT_THROW(static_cast<void>(vector_math::sum_buffer(nullptr, 0U)), std::runtime_error);
    EXPECT_THROW(static_cast<void>(vector_math::compare_ranges(nullptr, 0U, nullptr, 0U, 0U)), std::runtime_error);
}

TEST(VectorMathExample, RemoteClientRejectsUnregisteredCallbacks)
{
    if (!mpcabi::heap::faultMappingBackendAvailable())
    {
        return;
    }

    const std::string endpoint = uniqueName("callback_endpoint");
    const std::string heapName = uniqueName("callback_heap");
    ProcessGuard server{gRemoteServerExecutable, {endpoint, heapName}};

    vector_math::ClientConfig config{};
    config.endpoint = endpoint.c_str();
    config.heapName = heapName.c_str();
    config.onRange = &registeredRangeVisitor;
    config.predicate = &registeredPredicate;
    vector_math::initialize(config);

    vector_math::VectorFile file = nullptr;
    try
    {
        file = vector_math::open_vector("alpha.vec2d");
        EXPECT_THROW(static_cast<void>(vector_math::visit_ranges_until(file, 4U, &unregisteredRangeVisitor)),
                     std::invalid_argument);
        EXPECT_THROW(static_cast<void>(vector_math::find_first(file, &unregisteredPredicate)), std::invalid_argument);
    }
    catch (...)
    {
        vector_math::close_vector(file);
        vector_math::request_server_shutdown();
        vector_math::shutdown();
        throw;
    }

    vector_math::close_vector(file);
    vector_math::request_server_shutdown();
    vector_math::shutdown();
    server.waitSuccessful("remote vector server");
}

TEST(VectorMathExample, EngineFreesVisitedRangeWhenVisitorThrows)
{
    vector_math::engine::initialize_local();
    vector_math::VectorFile file = vector_math::engine::open_vector("alpha.vec2d");
    try
    {
        EXPECT_THROW(static_cast<void>(vector_math::engine::visit_ranges_until(file, 4U, &throwingRangeVisitor)),
                     std::runtime_error);
    }
    catch (...)
    {
        vector_math::engine::close_vector(file);
        vector_math::engine::shutdown();
        throw;
    }
    vector_math::engine::close_vector(file);
    vector_math::engine::shutdown();
}

TEST(VectorMathExample, LocalClientScenarioPasses)
{
    mpcabi::test::ChildProcess client{gLocalClientExecutable, {}};
    requireSuccessfulExit(client, "local vector client");
}

TEST(VectorMathExample, RemoteClientMatchesLocalScenario)
{
    if (!mpcabi::heap::faultMappingBackendAvailable())
    {
        return;
    }

    const std::string endpoint = uniqueName("endpoint");
    const std::string heapName = uniqueName("heap");
    ProcessGuard server{gRemoteServerExecutable, {endpoint, heapName}};
    mpcabi::test::ChildProcess client{gRemoteClientExecutable, {endpoint, heapName}};
    requireSuccessfulExit(client, "remote vector client");
    server.waitSuccessful("remote vector server");
}

int main(int argc, char** argv)
{
    if (argc != 4)
    {
        return EXIT_FAILURE;
    }
    gLocalClientExecutable = argv[1];
    gRemoteClientExecutable = argv[2];
    gRemoteServerExecutable = argv[3];
    return testing::RunAllTests();
}
