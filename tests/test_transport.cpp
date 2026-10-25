// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Transport core without connections: error translation, per-thread and per-process state, library threads and
// stacks.

#include "support/transport_harness.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <mpcabi/c_api/status.h>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/liveness.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/library_thread.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/detail/settings.hpp>
#include <mpcabi/rpc/detail/stack.hpp>
#include <mpcabi/rpc/detail/thread_state.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#include <signal.h>
#endif

namespace
{
    using mpcabi::detail::LastErrorCode;

    int codeOf(const LastErrorCode code) noexcept
    {
        return static_cast<int>(code);
    }

    /// What rethrowAsRpcError() made of the exception that `throwIt` raised.
    struct Translation final
    {
        /// 0: nothing reached the caller; 1: an RpcError; 2: a TransportError; 3: an int.
        int kind;
        int code;
        std::string message;
    };

    template <typename TThrow>
    Translation translate(TThrow throwIt)
    {
        Translation result{0, -1, std::string{}};
        try
        {
            try
            {
                throwIt();
            }
            catch (...)
            {
                mpcabi::rpc::detail::rethrowAsRpcError();
            }
        }
        catch (const mpcabi::rpc::TransportError& error)
        {
            result = Translation{2, codeOf(error.code()), error.what()};
        }
        catch (const mpcabi::rpc::RpcError& error)
        {
            result = Translation{1, codeOf(error.code()), error.what()};
        }
        catch (const int value)
        {
            result = Translation{3, value, std::string{}};
        }
        return result;
    }

    /// True when `validate` throws RpcError InvalidArgument whose message names `field`.
    template <typename TValidate>
    bool rejectsField(TValidate validate, const char* const field)
    {
        // No statement may follow a call that always throws (MSVC C4702 in optimized builds), so the result is set
        // in the handler.
        bool rejected = false;
        try
        {
            validate();
        }
        catch (const mpcabi::rpc::RpcError& error)
        {
            rejected = (error.code() == LastErrorCode::InvalidArgument) &&
                       (std::string{error.what()}.find(field) != std::string::npos) &&
                       (mpcabi::detail::lastErrorCode() == LastErrorCode::InvalidArgument);
        }
        return rejected;
    }

    /// Where the ExitProbe constructed next on this thread reports.
    thread_local std::atomic<int>* tProbeOutcome = nullptr;

    /// Calls threadState() from its destructor and reports what happened: 1 for RpcError "thread is exiting" with code
    /// RuntimeError, 2 when a state came back, 3 for anything else.
    class ExitProbe final
    {
      public:
        // Reading tProbeOutcome keeps the initialization dynamic, so the probe is constructed where it is declared.
        ExitProbe() noexcept : outcome_{tProbeOutcome} {}

        ~ExitProbe() noexcept
        {
            int result = 3;
            try
            {
                static_cast<void>(mpcabi::rpc::detail::threadState());
                result = 2;
            }
            catch (const mpcabi::rpc::RpcError& error)
            {
                if ((error.code() == LastErrorCode::RuntimeError) &&
                    (std::strcmp(error.what(), "thread is exiting") == 0))
                {
                    result = 1;
                }
            }
            catch (...) // NOLINT(bugprone-empty-catch): result stays 3, any other failure
            {
            }
            if (outcome_ != nullptr)
            {
                outcome_->store(result);
            }
        }

        ExitProbe(const ExitProbe&) = delete;
        ExitProbe& operator=(const ExitProbe&) = delete;

      private:
        std::atomic<int>* outcome_;
    };

    /// How often the ThreadOptions hooks ran.
    struct HookCounts final
    {
        std::atomic<int> starts{0};
        std::atomic<int> exits{0};
    };

    void countStart(void* const user) noexcept
    {
        static_cast<HookCounts*>(user)->starts.fetch_add(1);
    }

    void countExit(void* const user) noexcept
    {
        static_cast<HookCounts*>(user)->exits.fetch_add(1);
    }

    /// Name of the calling thread as the OS reports it; empty when the call fails, nothing when Windows lacks
    /// GetThreadDescription.
    std::optional<std::string> currentThreadName()
    {
#if defined(_WIN32)
        using GetThreadDescriptionFunction = HRESULT(WINAPI*)(HANDLE, PWSTR*);
        const HMODULE kernelBase = ::GetModuleHandleA("KernelBase.dll");
        if (kernelBase == nullptr)
        {
            return std::nullopt;
        }
        // Through void (*)(), which Clang's -Wcast-function-type-mismatch accepts as a generic function type.
        const auto getDescription = reinterpret_cast<GetThreadDescriptionFunction>(
            reinterpret_cast<void (*)()>(::GetProcAddress(kernelBase, "GetThreadDescription")));
        if (getDescription == nullptr)
        {
            return std::nullopt;
        }
        PWSTR description = nullptr;
        if (FAILED(getDescription(::GetCurrentThread(), &description)))
        {
            return std::string{};
        }
        std::string name;
        for (const wchar_t* character = description; *character != L'\0'; ++character)
        {
            name.push_back(static_cast<char>(*character));
        }
        static_cast<void>(::LocalFree(description));
        return name;
#else
        char buffer[16] = {};
        if (::pthread_getname_np(::pthread_self(), buffer, sizeof(buffer)) != 0)
        {
            return std::string{};
        }
        return std::string{buffer};
#endif
    }
} // namespace

TEST(TransportErrors, FailSetsTheLastErrorAndTheCode)
{
    mpcabi::detail::clearLastError();
    int caught = 0;
    try
    {
        mpcabi::rpc::detail::fail<mpcabi::rpc::TransportError>(LastErrorCode::Timeout, "connect timed out");
    }
    catch (const mpcabi::rpc::TransportError& error)
    {
        caught = 1;
        EXPECT_EQ(codeOf(error.code()), codeOf(LastErrorCode::Timeout));
        EXPECT_TRUE(std::strcmp(error.what(), "connect timed out") == 0);
    }
    EXPECT_EQ(caught, 1);
    EXPECT_EQ(codeOf(mpcabi::detail::lastErrorCode()), codeOf(LastErrorCode::Timeout));
    EXPECT_TRUE(std::strcmp(mpcabi::detail::lastErrorMessage(), "connect timed out") == 0);
    EXPECT_TRUE(mpcabi_last_error_code() == mpcabi_status_timeout);
    EXPECT_TRUE(std::strcmp(mpcabi_last_error_message(), "connect timed out") == 0);

    try
    {
        mpcabi::rpc::detail::fail<mpcabi::rpc::RemoteError>(LastErrorCode::Exhausted,
                                                            std::string{"depth "} + std::to_string(65));
    }
    catch (const mpcabi::rpc::RemoteError& error)
    {
        caught = 2;
        EXPECT_EQ(codeOf(error.code()), codeOf(LastErrorCode::Exhausted));
        EXPECT_TRUE(std::strcmp(error.what(), "depth 65") == 0);
    }
    EXPECT_EQ(caught, 2);
    EXPECT_EQ(codeOf(mpcabi::detail::lastErrorCode()), codeOf(LastErrorCode::Exhausted));

    // The constructor without a code.
    EXPECT_EQ(codeOf(mpcabi::rpc::RemoteError{std::string{"handler threw"}}.code()), codeOf(LastErrorCode::Remote));
    mpcabi::detail::clearLastError();
}

TEST(TransportErrors, TranslatesOsSystemAndAllocationErrors)
{
    mpcabi::detail::clearLastError();
    Translation result = translate([] { throw mpcabi::os::Error{"shm_open failed"}; });
    EXPECT_EQ(result.kind, 1);
    EXPECT_EQ(result.code, codeOf(LastErrorCode::OsError));
    EXPECT_TRUE(result.message == "shm_open failed");
    EXPECT_EQ(codeOf(mpcabi::detail::lastErrorCode()), codeOf(LastErrorCode::OsError));
    EXPECT_TRUE(std::strcmp(mpcabi::detail::lastErrorMessage(), "shm_open failed") == 0);

    result = translate(
        [] { throw std::system_error{std::make_error_code(std::errc::resource_unavailable_try_again), "thread"}; });
    EXPECT_EQ(result.kind, 1);
    EXPECT_EQ(result.code, codeOf(LastErrorCode::Exhausted));
    EXPECT_EQ(codeOf(mpcabi::detail::lastErrorCode()), codeOf(LastErrorCode::Exhausted));

    result = translate([] { throw std::system_error{std::make_error_code(std::errc::permission_denied), "open"}; });
    EXPECT_EQ(result.kind, 1);
    EXPECT_EQ(result.code, codeOf(LastErrorCode::OsError));

    result = translate([] { throw std::bad_alloc{}; });
    EXPECT_EQ(result.kind, 1);
    EXPECT_EQ(result.code, codeOf(LastErrorCode::Exhausted));
    EXPECT_TRUE(result.message == "out of memory");

    result = translate([] { throw std::logic_error{"broken invariant"}; });
    EXPECT_EQ(result.kind, 1);
    EXPECT_EQ(result.code, codeOf(LastErrorCode::RuntimeError));
    EXPECT_TRUE(result.message == "broken invariant");

    // An RpcError keeps its type and code; one thrown without fail() is recorded on the way through.
    mpcabi::detail::clearLastError();
    result = translate([] { throw mpcabi::rpc::TransportError{LastErrorCode::Closed, "peer closed"}; });
    EXPECT_EQ(result.kind, 2);
    EXPECT_EQ(result.code, codeOf(LastErrorCode::Closed));
    EXPECT_EQ(codeOf(mpcabi::detail::lastErrorCode()), codeOf(LastErrorCode::Closed));
    EXPECT_TRUE(std::strcmp(mpcabi::detail::lastErrorMessage(), "peer closed") == 0);

    result = translate([] { throw mpcabi::rpc::StackError{LastErrorCode::Exhausted, "stack overflow"}; });
    EXPECT_EQ(result.kind, 1);
    EXPECT_EQ(result.code, codeOf(LastErrorCode::Exhausted));
    EXPECT_TRUE(std::strcmp(mpcabi::detail::lastErrorMessage(), "stack overflow") == 0);

    // Not a std::exception: passes unchanged.
    result = translate([] { throw 7; });
    EXPECT_EQ(result.kind, 3);
    EXPECT_EQ(result.code, 7);
    mpcabi::detail::clearLastError();
}

TEST(TransportStack, StorageFollowsTheCapacity)
{
    const std::size_t largeBytes = std::min(mpcabi::rpc::MaxStackBytes, std::size_t{1U} << 20U);
    mpcabi::rpc::detail::SharedStack large{largeBytes};
    EXPECT_EQ(large.capacity(), largeBytes);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(large.data()) % mpcabi::rpc::MaxStackAlignment, 0U);
    const mpcabi::rpc::detail::StackBlock head = large.pushObject(7);
    const std::vector<std::uint64_t> tail(500U, 0x0102030405060708ULL);
    const mpcabi::rpc::detail::StackBlock tailBlock = large.pushArray(tail.data(), tail.size());
    // The array sits at the high end, as far from the low extent as the capacity allows.
    EXPECT_TRUE(largeBytes - (tailBlock.offset().value() + tailBlock.size()) < sizeof(std::uint64_t));

    // A copy has its own storage of the same capacity and the same extents and bytes.
    const mpcabi::rpc::detail::SharedStack copy{large};
    EXPECT_TRUE(copy.data() != large.data());
    EXPECT_EQ(copy.capacity(), largeBytes);
    EXPECT_EQ(copy.topBytes(), large.topBytes());
    EXPECT_EQ(copy.bottomOffset(), large.bottomOffset());
    EXPECT_EQ(copy.readObjectAt<int>(head.offset()), 7);
    const mpcabi::rpc::detail::StackOffset lastValue{tailBlock.offset().value() + tailBlock.size() -
                                                     sizeof(std::uint64_t)};
    EXPECT_EQ(copy.readObjectAt<std::uint64_t>(lastValue), 0x0102030405060708ULL);

    // Assignment takes the source capacity; with the same capacity it keeps its storage.
    mpcabi::rpc::detail::SharedStack small{256U};
    small = large;
    EXPECT_EQ(small.capacity(), largeBytes);
    EXPECT_EQ(small.readObjectAt<std::uint64_t>(lastValue), 0x0102030405060708ULL);
    mpcabi::rpc::detail::SharedStack same{largeBytes};
    const unsigned char* const sameStorage = same.data();
    same = large;
    EXPECT_TRUE(same.data() == sameStorage);
    EXPECT_EQ(same.topBytes(), large.topBytes());
    EXPECT_EQ(same.readObjectAt<int>(head.offset()), 7);

    const mpcabi::rpc::detail::SharedStack defaulted{};
    EXPECT_EQ(defaulted.capacity(), mpcabi::rpc::DefaultStackBytes);

    EXPECT_THROW(static_cast<void>(mpcabi::rpc::detail::SharedStack{mpcabi::rpc::MaxStackBytes + 1U}),
                 mpcabi::rpc::StackError);

    mpcabi::rpc::detail::SharedStack empty{0U};
    EXPECT_TRUE(empty.data() == nullptr);
    EXPECT_THROW(static_cast<void>(empty.pushObject(1)), mpcabi::rpc::StackError);
    const mpcabi::rpc::detail::SharedStack emptyCopy{empty};
    EXPECT_EQ(emptyCopy.capacity(), 0U);
}

// GCC 13 at -O3 inlines the read at offset 61 below into this test and reports its copy as out of bounds, although the
// range check before the copy throws.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Warray-bounds"
#endif
TEST(TransportStack, FailuresCarryTheirCode)
{
    const auto codeOfFailure = [](auto action)
    {
        try
        {
            action();
        }
        catch (const mpcabi::rpc::StackError& error)
        {
            return codeOf(error.code());
        }
        return -1;
    };
    const int exhausted = codeOf(LastErrorCode::Exhausted);
    const int invalid = codeOf(LastErrorCode::InvalidArgument);
    mpcabi::rpc::detail::SharedStack stack{64U};

    // No room: more than the free space, or more than any stack holds.
    EXPECT_EQ(codeOfFailure([&stack] { static_cast<void>(stack.pushUninitializedArray<int>(17U)); }), exhausted);
    EXPECT_EQ(
        codeOfFailure([&stack]
                      { static_cast<void>(stack.pushUninitializedArray<std::uint64_t>(mpcabi::rpc::MaxStackBytes)); }),
        exhausted);

    // A capacity, extent, source, offset, alignment or count out of range.
    EXPECT_EQ(
        codeOfFailure([] { static_cast<void>(mpcabi::rpc::detail::SharedStack{mpcabi::rpc::MaxStackBytes + 1U}); }),
        invalid);
    EXPECT_EQ(codeOfFailure([&stack] { stack.setUsed(65U); }), invalid);
    EXPECT_EQ(codeOfFailure([&stack] { static_cast<void>(stack.pushArray<int>(nullptr, 1U)); }), invalid);
    stack.setUsed(16U);
    EXPECT_EQ(
        codeOfFailure([&stack] { static_cast<void>(stack.readObjectAt<int>(mpcabi::rpc::detail::StackOffset{61U})); }),
        invalid);
    EXPECT_EQ(codeOfFailure([&stack] { stack.writeObjectAt(mpcabi::rpc::detail::StackOffset{1U}, 5); }), invalid);
    EXPECT_EQ(codeOfFailure(
                  [&stack]
                  {
                      static_cast<void>(stack.unsafePointer<std::uint64_t>(mpcabi::rpc::detail::StackOffset{0U},
                                                                           mpcabi::rpc::MaxStackBytes));
                  }),
              invalid);
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

TEST(TransportSettings, ValidationNamesTheField)
{
    using mpcabi::rpc::detail::ConnectSettings;
    using mpcabi::rpc::detail::ServerSettings;
    using mpcabi::rpc::detail::validateConnectSettings;
    using mpcabi::rpc::detail::validateServerSettings;

    // Compile-time facts are static_asserts: EXPECT_TRUE on a constant trips MSVC C4127.
    static_assert(mpcabi::rpc::detail::roundStackBytes(1U) == 64U, "stack sizes round up to 64");
    static_assert(mpcabi::rpc::detail::roundStackBytes(64U) == 64U, "multiples of 64 stay");
    static_assert(mpcabi::rpc::detail::roundStackBytes(1000U) == 1024U, "stack sizes round up to 64");
    static_assert((mpcabi::rpc::detail::DefaultLinkStackBytes % 64U) == 0U, "the default is a multiple of 64");
    static_assert(mpcabi::rpc::detail::DefaultLinkStackBytes <= mpcabi::rpc::MaxStackBytes, "the default is valid");

    validateServerSettings(ServerSettings{});
    validateConnectSettings(ConnectSettings{});
    ServerSettings failFast{};
    failFast.handshakeTimeout = std::chrono::milliseconds{-5};
    validateServerSettings(failFast);

    EXPECT_TRUE(rejectsField(
        []
        {
            ServerSettings settings{};
            settings.stackBytes = 0U;
            validateServerSettings(settings);
        },
        "ServerOptions::stackBytes"));
    EXPECT_TRUE(rejectsField(
        []
        {
            ServerSettings settings{};
            settings.stackBytes = mpcabi::rpc::MaxStackBytes + 1U;
            validateServerSettings(settings);
        },
        "ServerOptions::stackBytes"));
    EXPECT_TRUE(rejectsField(
        []
        {
            ServerSettings settings{};
            settings.livenessPeriod = std::chrono::milliseconds{0};
            validateServerSettings(settings);
        },
        "ServerOptions::livenessPeriod"));
    EXPECT_TRUE(rejectsField(
        []
        {
            ServerSettings settings{};
            settings.handshakeTimeout = std::chrono::hours{2};
            validateServerSettings(settings);
        },
        "ServerOptions::handshakeTimeout"));
    EXPECT_TRUE(rejectsField(
        []
        {
            ServerSettings settings{};
            settings.maxLinksPerConnection = 65536U;
            validateServerSettings(settings);
        },
        "ServerOptions::maxLinksPerConnection"));
    EXPECT_TRUE(rejectsField(
        []
        {
            ServerSettings settings{};
            settings.maxResponderThreads = 0U;
            validateServerSettings(settings);
        },
        "ServerOptions::maxResponderThreads"));
    EXPECT_TRUE(rejectsField(
        []
        {
            ConnectSettings settings{};
            settings.livenessPeriod = std::chrono::hours{2};
            validateConnectSettings(settings);
        },
        "ConnectOptions::livenessPeriod"));
    EXPECT_TRUE(rejectsField(
        []
        {
            ConnectSettings settings{};
            settings.handshakeTimeout = std::chrono::hours{2};
            validateConnectSettings(settings);
        },
        "ConnectOptions::handshakeTimeout"));
    mpcabi::detail::clearLastError();
}

TEST(TransportProcess, ConnectionSerialsAreUniqueAndIdentityMatches)
{
    constexpr std::size_t threadCount = 4U;
    constexpr std::size_t serialsPerThread = 16U;
    std::vector<std::vector<std::uint64_t>> serials(threadCount);
    mpcabi::test::ThreadGroup group;
    for (std::vector<std::uint64_t>& mine : serials)
    {
        mine.reserve(serialsPerThread);
        std::vector<std::uint64_t>* const target = &mine;
        group.spawn(
            [target, &group]
            {
                for (std::size_t index = 0U; index < serialsPerThread; ++index)
                {
                    const std::uint64_t serial = mpcabi::rpc::detail::nextConnectionSerial();
                    group.check(target->empty() || (serial > target->back()), "serials grow on each thread");
                    target->push_back(serial);
                }
            });
    }
    group.joinAll();
    mpcabi::test::expectNoWorkerFailure(group);

    std::vector<std::uint64_t> all;
    for (const std::vector<std::uint64_t>& mine : serials)
    {
        all.insert(all.end(), mine.begin(), mine.end());
    }
    std::sort(all.begin(), all.end());
    EXPECT_EQ(all.size(), threadCount * serialsPerThread);
    EXPECT_TRUE(all.front() >= 1U);
    EXPECT_TRUE(std::adjacent_find(all.begin(), all.end()) == all.end());

    const mpcabi::os::ProcessIdentity expected = mpcabi::os::currentProcessIdentity();
    for (int round = 0; round < 2; ++round)
    {
        const mpcabi::os::ProcessIdentity cached = mpcabi::rpc::detail::processIdentity();
        EXPECT_EQ(cached.processId, expected.processId);
        EXPECT_EQ(cached.pidNamespace, expected.pidNamespace);
        EXPECT_EQ(cached.startToken, expected.startToken);
    }
    std::uint64_t otherThreadId = 0U;
    group.spawn([&otherThreadId] { otherThreadId = mpcabi::rpc::detail::processIdentity().processId; });
    group.joinAll();
    mpcabi::test::expectNoWorkerFailure(group);
    EXPECT_EQ(otherThreadId, expected.processId);
    EXPECT_EQ(mpcabi::rpc::detail::currentForkGeneration(), 0U);
}

TEST(TransportProcess, ForkGuardedTokensAreRegisteredWhileTheyHoldTheirToken)
{
    using mpcabi::rpc::detail::ForkGuardedToken;
    using mpcabi::rpc::detail::forkRegistrySize;
#if defined(_WIN32)
    constexpr std::size_t perToken = 0U;
#else
    constexpr std::size_t perToken = 1U;
#endif
    mpcabi::os::SharedMemoryOptions options{};
    options.keepDescriptor = true;
    const std::string name = mpcabi::test::uniqueEndpoint("forktokens");
    mpcabi::os::SharedMemory object = mpcabi::os::SharedMemory::createNew(name.c_str(), 4096U, options);

    const std::size_t before = forkRegistrySize();
    ForkGuardedToken first{object, 1U};
    EXPECT_TRUE(first.valid());
    EXPECT_EQ(forkRegistrySize(), before + perToken);

    // Another thread is refused the held role (on Windows the holder itself would take its mutex again), and the
    // failure leaves the registry as it was.
    std::atomic<int> refused{0};
    std::atomic<int> tookRoleTwo{0};
    mpcabi::test::ThreadGroup group;
    group.spawn(
        [&object, &refused]
        {
            try
            {
                const ForkGuardedToken second{object, 1U};
            }
            catch (const mpcabi::os::Error&)
            {
                refused.store(1);
            }
        });
    group.joinAll();
    mpcabi::test::expectNoWorkerFailure(group);
    EXPECT_EQ(refused.load(), 1);
    EXPECT_EQ(forkRegistrySize(), before + perToken);

    // Moves keep exactly one registration per held token.
    ForkGuardedToken moved{std::move(first)};
    // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move): the moved-from state is tested
    EXPECT_FALSE(first.valid());
    EXPECT_TRUE(moved.valid());
    EXPECT_EQ(forkRegistrySize(), before + perToken);
    ForkGuardedToken assigned{object, 2U};
    EXPECT_EQ(forkRegistrySize(), before + (2U * perToken));
    assigned = std::move(moved);
    // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move): the moved-from state is tested
    EXPECT_FALSE(moved.valid());
    EXPECT_EQ(forkRegistrySize(), before + perToken);

    // The assignment released role 2.
    group.spawn(
        [&object, &tookRoleTwo]
        {
            const ForkGuardedToken again{object, 2U};
            tookRoleTwo.store(again.valid() ? 1 : 0);
        });
    group.joinAll();
    mpcabi::test::expectNoWorkerFailure(group);
    EXPECT_EQ(tookRoleTwo.load(), 1);

    assigned.reset();
    EXPECT_FALSE(assigned.valid());
    EXPECT_EQ(forkRegistrySize(), before);
}

TEST(TransportProcess, LeakedBoxesStayInTheLeakList)
{
    using mpcabi::rpc::detail::LeakBoxOf;
    const std::size_t before = mpcabi::rpc::detail::leakedBoxCount();
    auto leaked = std::make_unique<LeakBoxOf<std::vector<int>>>();
    leaked->value.assign(4U, 7);
    mpcabi::rpc::detail::leakForever(leaked.release());
    mpcabi::rpc::detail::leakForever(nullptr);
    EXPECT_EQ(mpcabi::rpc::detail::leakedBoxCount(), before + 1U);

    // A box that is not leaked is deleted like any other object.
    auto kept = std::make_unique<LeakBoxOf<std::string>>();
    kept->value = "kept";
    EXPECT_TRUE(kept->value == "kept");
}

TEST(TransportState, ThreadExitMarksTheThreadAsExiting)
{
    using mpcabi::rpc::detail::ThreadStateTestAccess;
    std::atomic<int> outcome{0};
    mpcabi::test::ThreadGroup group;
    group.spawn(
        [&outcome, &group]
        {
            // Constructed before the exit hook, so destroyed after it.
            tProbeOutcome = &outcome;
            static thread_local ExitProbe probe{};
            static_cast<void>(probe);
            group.check(!ThreadStateTestAccess::exitHookArmed(), "the hook is armed only with the state");
            mpcabi::rpc::detail::ThreadState& state = mpcabi::rpc::detail::threadState();
            group.check(&state == mpcabi::rpc::detail::threadStateIfAny(), "the state is installed");
            group.check(ThreadStateTestAccess::exitHookArmed(), "creating the state arms the hook");
            group.check(!ThreadStateTestAccess::exiting(), "a running thread is not exiting");
        });
    group.joinAll();
    mpcabi::test::expectNoWorkerFailure(group);
    EXPECT_EQ(outcome.load(), 1);
}

TEST(TransportState, StateIsPerThread)
{
    using mpcabi::rpc::detail::ThreadState;
    using mpcabi::rpc::detail::ThreadStateTestAccess;
    ThreadState* const mainState = &mpcabi::rpc::detail::threadState();
    EXPECT_TRUE(mpcabi::rpc::detail::threadStateIfAny() == mainState);
    EXPECT_TRUE(&mpcabi::rpc::detail::threadState() == mainState);
    EXPECT_EQ(mainState->forkGeneration, mpcabi::rpc::detail::currentForkGeneration());
    EXPECT_TRUE(mainState->dispatchStack.capacity() >= (mpcabi::rpc::MaxFrameDepth + 1U));
    EXPECT_TRUE(mainState->registry.capacity() >= 4U);
    EXPECT_TRUE(mainState->stacks.capacity() >= 4U);
    EXPECT_EQ(mainState->activeCalls, 0U);
    EXPECT_EQ(mainState->libraryOwnerSerial, 0U);
    EXPECT_EQ(static_cast<int>(mainState->libraryRole), static_cast<int>(mpcabi::rpc::detail::LibraryRole::None));
    EXPECT_EQ(ThreadStateTestAccess::registryEntryCount(), 0U);
    EXPECT_EQ(ThreadStateTestAccess::cachedStackCount(), 0U);

    int marker = 0;
    mpcabi::rpc::detail::setContextOverride(&marker);
    EXPECT_TRUE(mpcabi::rpc::detail::contextOverride() == &marker);

    mpcabi::test::ThreadGroup group;
    for (int worker = 0; worker < 2; ++worker)
    {
        group.spawn(
            [mainState, &group]
            {
                group.check(mpcabi::rpc::detail::threadStateIfAny() == nullptr, "a new thread has no state");
                group.check(mpcabi::rpc::detail::contextOverride() == nullptr, "the context override is per thread");
                ThreadState& state = mpcabi::rpc::detail::threadState();
                group.check(&state != mainState, "each thread has its own state");
                group.check(&mpcabi::rpc::detail::threadState() == &state, "a thread keeps its state");
            });
    }
    group.joinAll();
    mpcabi::test::expectNoWorkerFailure(group);

    EXPECT_TRUE(&mpcabi::rpc::detail::threadState() == mainState);
    EXPECT_FALSE(ThreadStateTestAccess::exiting());
    mpcabi::rpc::detail::setContextOverride(nullptr);
    EXPECT_TRUE(mpcabi::rpc::detail::contextOverride() == nullptr);
}

TEST(TransportThreads, LibraryThreadsAreNamedBlockSignalsAndRunHooks)
{
    using mpcabi::rpc::detail::LibraryRole;
    // A request 2 MiB above the default stack shows that the option applies: glibc may serve a request from a cached
    // stack of up to four times its size, but never from a smaller one.
    std::size_t defaultStack = 0U;
    mpcabi::rpc::detail::LibraryThread probe{LibraryRole::None, 0U, mpcabi::rpc::ThreadOptions{}, [&defaultStack]
                                             { defaultStack = mpcabi::test::currentThreadStackBytes(); }};
    probe.join();
    EXPECT_TRUE(defaultStack > 0U);
    const std::size_t requestedStack = defaultStack + (std::size_t{2U} << 20U);

    HookCounts counts{};
    mpcabi::rpc::ThreadOptions options{};
    options.stackBytes = requestedStack;
    options.onStart = &countStart;
    options.onExit = &countExit;
    options.user = &counts;

    // Written by the thread, read here after join().
    struct Seen final
    {
        std::optional<std::string> name;
        std::size_t stackBytes = 0U;
        int role = -1;
        std::uint64_t owner = 0U;
        int starts = -1;
        int exits = -1;
        bool terminationBlocked = false;
        bool synchronousBlocked = true;
    };
    Seen seen{};
    const auto body = [&seen, &counts]
    {
        seen.name = currentThreadName();
        seen.stackBytes = mpcabi::test::currentThreadStackBytes();
        const mpcabi::rpc::detail::ThreadState* const state = mpcabi::rpc::detail::threadStateIfAny();
        if (state != nullptr)
        {
            seen.role = static_cast<int>(state->libraryRole);
            seen.owner = state->libraryOwnerSerial;
        }
        seen.starts = counts.starts.load();
        seen.exits = counts.exits.load();
#if !defined(_WIN32)
        sigset_t mask;
        static_cast<void>(::sigemptyset(&mask));
        static_cast<void>(::pthread_sigmask(SIG_SETMASK, nullptr, &mask));
        seen.terminationBlocked = ::sigismember(&mask, SIGTERM) == 1;
        seen.synchronousBlocked = false;
        for (const int signalNumber : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP, SIGSYS})
        {
            seen.synchronousBlocked = seen.synchronousBlocked || ::sigismember(&mask, signalNumber) == 1;
        }
#endif
    };
    mpcabi::rpc::detail::LibraryThread thread{LibraryRole::ClientResponder, 42U, options, body};
    // Checked after the join: a failed check unwinds this frame, whose locals the thread writes.
    const bool joinable = thread.joinable();
    const bool current = thread.isCurrentThread();
    thread.join();
    EXPECT_TRUE(joinable);
    EXPECT_FALSE(current);
    EXPECT_FALSE(thread.joinable());
    thread.join();

    EXPECT_EQ(counts.starts.load(), 1);
    EXPECT_EQ(counts.exits.load(), 1);
    EXPECT_EQ(seen.starts, 1);
    EXPECT_EQ(seen.exits, 0);
    EXPECT_EQ(seen.role, static_cast<int>(LibraryRole::ClientResponder));
    EXPECT_EQ(seen.owner, 42U);
    EXPECT_TRUE(std::strcmp(mpcabi::rpc::detail::libraryThreadName(LibraryRole::ClientResponder), "mpcabi-cb") == 0);
    EXPECT_TRUE(seen.stackBytes >= requestedStack);
#if defined(_WIN32)
    if (!seen.name.has_value())
    {
        std::cout << "GetThreadDescription is not available; the thread name is not checked\n";
    }
    else
    {
        EXPECT_TRUE(*seen.name == "mpcabi-cb");
    }
#else
    EXPECT_TRUE(seen.name == "mpcabi-cb");
    EXPECT_TRUE(seen.terminationBlocked);
    EXPECT_FALSE(seen.synchronousBlocked);
    // The creating thread got its own mask back.
    sigset_t mine;
    static_cast<void>(::sigemptyset(&mine));
    static_cast<void>(::pthread_sigmask(SIG_SETMASK, nullptr, &mine));
    EXPECT_FALSE(::sigismember(&mine, SIGTERM) == 1);
#endif
}

TEST(TransportThreads, DestroyingAnUnjoinedLibraryThreadDoesNotTerminate)
{
    using mpcabi::rpc::ThreadOptions;
    using mpcabi::rpc::detail::LibraryRole;
    using mpcabi::rpc::detail::LibraryThread;

    // Shared with the thread, which outlives its handle.
    struct Gate final
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool open = false;
        bool finished = false;
    };
    const auto gate = std::make_shared<Gate>();
    const auto waitForTheGate = [gate]
    {
        std::unique_lock<std::mutex> lock{gate->mutex};
        gate->changed.wait(lock, [&gate] { return gate->open; });
        gate->finished = true;
        gate->changed.notify_all();
    };
    {
        LibraryThread waiting{LibraryRole::ServerResponder, 7U, ThreadOptions{}, waitForTheGate};
        EXPECT_TRUE(waiting.joinable());
    }
    {
        const std::lock_guard<std::mutex> lock{gate->mutex};
        gate->open = true;
    }
    gate->changed.notify_all();
    {
        std::unique_lock<std::mutex> lock{gate->mutex};
        EXPECT_TRUE(gate->changed.wait_for(lock, std::chrono::seconds{5}, [&gate] { return gate->finished; }));
    }

    // A thread that already ended is detached the same way, by detach() or by the destructor. The counter is shared,
    // so a failed check here leaves nothing the threads still write.
    const auto ran = std::make_shared<std::atomic<int>>(0);
    const auto count = [ran] { ran->fetch_add(1); };
    LibraryThread first{LibraryRole::ClientWatcher, 8U, ThreadOptions{}, count};
    LibraryThread second{LibraryRole::Accept, 9U, ThreadOptions{}, count};
    EXPECT_TRUE(mpcabi::test::waitUntil([&ran] { return ran->load() == 2; }, std::chrono::seconds{5}));
    first.detach();
    EXPECT_FALSE(first.joinable());
    LibraryThread moved{std::move(second)};
    // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move): the moved-from state is tested
    EXPECT_FALSE(second.joinable());
    EXPECT_TRUE(moved.joinable());
}

TEST(TransportThreads, JoiningFromTheThreadItselfRaisesRpcError)
{
    using mpcabi::rpc::detail::LibraryThread;
    std::atomic<LibraryThread*> self{nullptr};
    // 1: RpcError RuntimeError; 2: join() returned; 3: another exception; 4: no handle; 5: not the current thread.
    std::atomic<int> outcome{0};
    const auto joinItself = [&self, &outcome]
    {
        LibraryThread* handle = nullptr;
        const auto published = [&self, &handle]
        {
            handle = self.load();
            return handle != nullptr;
        };
        if (!mpcabi::test::waitUntil(published, std::chrono::seconds{5}))
        {
            outcome.store(4);
            return;
        }
        if (!handle->isCurrentThread())
        {
            outcome.store(5);
            return;
        }
        int result = 3;
        try
        {
            handle->join();
            result = 2;
        }
        catch (const mpcabi::rpc::RpcError& error)
        {
            if (error.code() == LastErrorCode::RuntimeError)
            {
                result = 1;
            }
        }
        outcome.store(result);
    };
    LibraryThread thread{mpcabi::rpc::detail::LibraryRole::ServerWatcher, 1U, mpcabi::rpc::ThreadOptions{}, joinItself};
    self.store(&thread);
    thread.join();
    EXPECT_EQ(outcome.load(), 1);
}
