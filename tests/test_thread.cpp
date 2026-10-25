#include "support/process.hpp"
#include "support/sync_test_block.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/liveness.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/thread.hpp>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <ctime>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <poll.h>
#include <sched.h>
#include <stdexcept>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace
{
    constexpr mpcabi::thread::WaitWordSide Creator = mpcabi::thread::WaitWordSide::Creator;
    constexpr mpcabi::thread::WaitWordSide Opener = mpcabi::thread::WaitWordSide::Opener;
    constexpr mpcabi::thread::WakeMode Broadcast = mpcabi::thread::WakeMode::Broadcast;
    constexpr mpcabi::thread::WakeMode SingleSleeper = mpcabi::thread::WakeMode::SingleSleeper;

    std::string uniqueSyncName(const char* const prefix)
    {
        static std::atomic<unsigned int> counter{0U};
        return std::string{prefix} + "_" +
               std::to_string(
                   static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
                   1000000000ULL) +
               "_" + std::to_string(counter.fetch_add(1U));
    }

    mpcabi::os::SharedMemoryOptions keepDescriptor(const mpcabi::os::ObjectAccess& access = {}) noexcept
    {
        mpcabi::os::SharedMemoryOptions options{};
        options.access = access;
        options.keepDescriptor = true;
        return options;
    }

    /// A SyncTestBlock in a new shared object, with one creator handle per word.
    struct OwnedSyncBlock final
    {
        explicit OwnedSyncBlock(const std::string& objectName,
                                const mpcabi::thread::WakeMode mode = mpcabi::test::SyncTestWakeMode,
                                const mpcabi::os::ObjectAccess& access = {})
            : name{objectName}, memory{mpcabi::os::SharedMemory::createNew(objectName, mpcabi::test::SyncTestBlockBytes,
                                                                           keepDescriptor(access))},
              block{prepare(memory)}, ready{block->ready, name.c_str(), mpcabi::test::ReadyRole, Creator, mode, access},
              go{block->go, name.c_str(), mpcabi::test::GoRole, Creator, mode, access},
              done{block->done, name.c_str(), mpcabi::test::DoneRole, Creator, mode, access}
        {
        }

        static mpcabi::test::SyncTestBlock* prepare(mpcabi::os::SharedMemory& memory) noexcept
        {
            auto* const block = static_cast<mpcabi::test::SyncTestBlock*>(memory.data());
            mpcabi::thread::initializeSharedWaitWord(block->ready, 0U);
            mpcabi::thread::initializeSharedWaitWord(block->go, 0U);
            mpcabi::thread::initializeSharedWaitWord(block->done, 0U);
            mpcabi::thread::initializeSharedMutexWord(block->mutex);
            return block;
        }

        std::string name;
        mpcabi::os::SharedMemory memory;
        mpcabi::test::SyncTestBlock* block;
        mpcabi::thread::SharedWaitWordRef ready;
        mpcabi::thread::SharedWaitWordRef go;
        mpcabi::thread::SharedWaitWordRef done;
    };

    /// Waits up to ten seconds for `count` registered sleepers and returns whether they registered (Windows
    /// bookkeeping; Linux has none, so it waits briefly and returns true).
    bool waitForSleepers(const mpcabi::thread::SharedWaitWord& word, const std::uint32_t count)
    {
#if defined(_WIN32)
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (word.sleepers.load(std::memory_order_acquire) < count)
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        return true;
#else
        static_cast<void>(word);
        static_cast<void>(count);
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        return true;
#endif
    }
} // namespace

TEST(WaitWord, WakesASleepingThread)
{
    mpcabi::thread::SharedWaitWord word{};
    mpcabi::thread::initializeSharedWaitWord(word, 0U);
    const std::string name = uniqueSyncName("mpcabi_ww_wake");
    mpcabi::thread::SharedWaitWordRef ref{word, name.c_str(), 0U, Creator};
    mpcabi::test::ChangeWait observed{0U, true, false};
    std::thread sleeper{[&]()
                        {
                            mpcabi::thread::SharedWaitWordRef own{word, name.c_str(), 0U, Opener};
                            observed = mpcabi::test::waitForChange(own, 0U, std::chrono::seconds{10});
                        }};
    static_cast<void>(waitForSleepers(word, 1U));
    const auto start = std::chrono::steady_clock::now();
    const bool woken = mpcabi::test::publish(ref, 7U);
    sleeper.join();
    EXPECT_TRUE(woken);
    EXPECT_EQ(observed.value, 7U);
    EXPECT_FALSE(observed.timedOut);
    EXPECT_FALSE(observed.failed);
    EXPECT_TRUE((std::chrono::steady_clock::now() - start) < std::chrono::seconds{5});
}

TEST(WaitWord, ReturnsAtOnceWhenTheWordAlreadyChanged)
{
    mpcabi::thread::SharedWaitWord word{};
    mpcabi::thread::initializeSharedWaitWord(word, 5U);
    mpcabi::thread::SharedWaitWordRef ref{word, nullptr, 0U, Creator};
    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(ref.wait(4U) == mpcabi::thread::WaitResult::Woken);
    EXPECT_TRUE(ref.wait(4U, start + std::chrono::seconds{10}) == mpcabi::thread::WaitResult::Woken);
    EXPECT_TRUE((std::chrono::steady_clock::now() - start) < std::chrono::seconds{5});
}

TEST(WaitWord, TimesOutAtTheDeadline)
{
    mpcabi::thread::SharedWaitWord word{};
    mpcabi::thread::initializeSharedWaitWord(word, 0U);
    mpcabi::thread::SharedWaitWordRef ref{word, nullptr, 0U, Creator};
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::milliseconds{60};
    mpcabi::thread::WaitResult result = mpcabi::thread::WaitResult::Woken;
    while (result == mpcabi::thread::WaitResult::Woken)
    {
        result = ref.wait(0U, deadline);
    }
    EXPECT_TRUE(result == mpcabi::thread::WaitResult::TimedOut);
    EXPECT_TRUE(std::chrono::steady_clock::now() >= deadline);
    EXPECT_TRUE(ref.wait(0U, start) == mpcabi::thread::WaitResult::TimedOut);
}

TEST(WaitWord, WakeAllWakesEverySleeper)
{
    constexpr std::uint32_t SleeperCount = 8U;
    mpcabi::thread::SharedWaitWord word{};
    mpcabi::thread::initializeSharedWaitWord(word, 0U);
    const std::string name = uniqueSyncName("mpcabi_ww_all");
    mpcabi::thread::SharedWaitWordRef ref{word, name.c_str(), 1U, Creator, Broadcast};
    std::atomic<std::uint32_t> woken{0U};
    std::vector<std::thread> sleepers{};
    sleepers.reserve(SleeperCount);
    for (std::uint32_t index = 0U; index < SleeperCount; ++index)
    {
        sleepers.emplace_back(
            [&]()
            {
                const mpcabi::test::ChangeWait observed =
                    mpcabi::test::waitForChange(ref, 0U, std::chrono::seconds{10});
                if ((observed.value == 1U) && !observed.timedOut && !observed.failed)
                {
                    woken.fetch_add(1U, std::memory_order_acq_rel);
                }
            });
    }
    static_cast<void>(waitForSleepers(word, SleeperCount));
    const auto start = std::chrono::steady_clock::now();
    const bool published = mpcabi::test::publish(ref, 1U);
    for (std::thread& sleeper : sleepers)
    {
        sleeper.join();
    }
    EXPECT_TRUE(published);
    EXPECT_EQ(woken.load(std::memory_order_acquire), SleeperCount);
    EXPECT_TRUE((std::chrono::steady_clock::now() - start) < std::chrono::seconds{5});
}

TEST(WaitWord, EventcountUseLosesNoWakeups)
{
    constexpr std::uint32_t ConsumerCount = 4U;
    constexpr std::uint32_t EventCount = 32U;
    mpcabi::thread::SharedWaitWord word{};
    mpcabi::thread::initializeSharedWaitWord(word, 0U);
    const std::string name = uniqueSyncName("mpcabi_ww_eventcount");
    mpcabi::thread::SharedWaitWordRef producer{word, name.c_str(), 2U, Creator, Broadcast};
    std::atomic<std::uint32_t> timeouts{0U};
    std::atomic<std::uint32_t> finished{0U};
    std::vector<std::thread> consumers{};
    consumers.reserve(ConsumerCount);
    for (std::uint32_t index = 0U; index < ConsumerCount; ++index)
    {
        consumers.emplace_back(
            [&]()
            {
                // A handle per thread behaves like a handle per process.
                mpcabi::thread::SharedWaitWordRef own{word, name.c_str(), 2U, Opener, Broadcast};
                for (;;)
                {
                    const std::uint32_t seen = own.value().load(std::memory_order_acquire);
                    if (seen >= EventCount)
                    {
                        break;
                    }
                    if (own.wait(seen, std::chrono::steady_clock::now() + std::chrono::seconds{10}) !=
                        mpcabi::thread::WaitResult::Woken)
                    {
                        timeouts.fetch_add(1U, std::memory_order_acq_rel);
                        break;
                    }
                }
                finished.fetch_add(1U, std::memory_order_acq_rel);
            });
    }
    const auto start = std::chrono::steady_clock::now();
    for (std::uint32_t index = 0U; index < EventCount; ++index)
    {
        producer.value().fetch_add(1U, std::memory_order_acq_rel);
        // A failed wake shows up as a consumer timeout.
        static_cast<void>(producer.wakeAll());
        std::this_thread::yield();
    }
    for (std::thread& consumer : consumers)
    {
        consumer.join();
    }
    EXPECT_EQ(timeouts.load(std::memory_order_acquire), 0U);
    EXPECT_EQ(finished.load(std::memory_order_acquire), ConsumerCount);
    // A consumer whose wake was lost still sees the final count, but only when its sleep times out.
    EXPECT_TRUE((std::chrono::steady_clock::now() - start) < std::chrono::seconds{5});
}

TEST(WaitWord, WakesAcrossProcesses)
{
    for (const mpcabi::thread::WakeMode mode : {SingleSleeper, Broadcast})
    {
        OwnedSyncBlock shared{uniqueSyncName("mpcabi_ww_process"), mode};
        mpcabi::test::ChildProcess child{MPCABI_TEST_SYNC_CHILD,
                                         {"wake", shared.name, mpcabi::test::wakeModeArgument(mode)}};
        const mpcabi::test::ChangeWait ready = mpcabi::test::waitForChange(shared.ready, 0U, std::chrono::seconds{20});
        EXPECT_EQ(ready.value, 1U);
        EXPECT_FALSE(ready.timedOut);
        EXPECT_FALSE(ready.failed);
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        // The child publishes done only when this wake on go ended its sleep (exit code 3 otherwise).
        const auto start = std::chrono::steady_clock::now();
        EXPECT_TRUE(mpcabi::test::publish(shared.go, 1U));
        const mpcabi::test::ChangeWait done = mpcabi::test::waitForChange(shared.done, 0U, std::chrono::seconds{20});
        EXPECT_EQ(done.value, 1U);
        EXPECT_FALSE(done.timedOut);
        EXPECT_FALSE(done.failed);
        EXPECT_TRUE((std::chrono::steady_clock::now() - start) < std::chrono::seconds{5});
        const mpcabi::test::ProcessResult result = child.waitForExit(std::chrono::seconds{20});
        EXPECT_TRUE(result.exited);
        EXPECT_EQ(result.exitCode, 0);
    }
}

namespace
{
    /// A SharedMutexWord on the heap, standing in for shared memory.
    struct MutexFixture final
    {
        explicit MutexFixture(const char* const prefix)
            : name{uniqueSyncName(prefix)}, word{std::make_unique<mpcabi::thread::SharedMutexWord>()}
        {
            mpcabi::thread::initializeSharedMutexWord(*word);
        }

        std::string name;
        std::unique_ptr<mpcabi::thread::SharedMutexWord> word;
    };
} // namespace

TEST(SharedMutex, ExcludesOtherThreads)
{
    constexpr int ThreadCount = 4;
    MutexFixture fixture{"mpcabi_mx_exclusion"};
    std::atomic<int> ready{0};
    std::atomic<int> inside{0};
    std::atomic<int> overlaps{0};
    std::vector<std::thread> threads{};
    threads.reserve(static_cast<std::size_t>(ThreadCount));
    for (int index = 0; index < ThreadCount; ++index)
    {
        threads.emplace_back(
            [&]()
            {
                mpcabi::thread::SharedMutexRef mutex{*fixture.word, fixture.name.c_str(), 0U};
                // Start together, so the threads contend instead of running one after the other.
                ready.fetch_add(1, std::memory_order_acq_rel);
                while (ready.load(std::memory_order_acquire) < ThreadCount)
                {
                    std::this_thread::yield();
                }
                for (int iteration = 0; iteration < 30; ++iteration)
                {
                    mpcabi::thread::SharedMutexGuard guard{mutex};
                    if (guard.result() != mpcabi::thread::LockResult::Acquired)
                    {
                        overlaps.fetch_add(1000, std::memory_order_acq_rel);
                        continue;
                    }
                    if (inside.fetch_add(1, std::memory_order_acq_rel) != 0)
                    {
                        overlaps.fetch_add(1, std::memory_order_acq_rel);
                    }
                    // Holds the mutex across a reschedule, so a thread it fails to keep out gets in.
                    std::this_thread::yield();
                    inside.fetch_sub(1, std::memory_order_acq_rel);
                }
            });
    }
    for (std::thread& thread : threads)
    {
        thread.join();
    }
    EXPECT_EQ(overlaps.load(std::memory_order_acquire), 0);
}

TEST(SharedMutex, RejectsReinitializationAndUninitializedWords)
{
    MutexFixture fixture{"mpcabi_mx_init"};
    EXPECT_THROW(mpcabi::thread::initializeSharedMutexWord(*fixture.word), mpcabi::thread::SharedSyncError);
    auto blank = std::make_unique<mpcabi::thread::SharedMutexWord>();
    EXPECT_THROW((mpcabi::thread::SharedMutexRef{*blank, "mpcabi_mx_blank", 0U}), mpcabi::thread::SharedSyncError);
}

#if !defined(_WIN32)
TEST(SharedMutex, PriorityInheritanceRefusesOtherPidNamespaces)
{
    MutexFixture fixture{"mpcabi_mx_pid_namespace"};
    mpcabi::thread::SharedMutexWord& word = *fixture.word;
    const std::uint64_t own = mpcabi::os::currentProcessIdentity().pidNamespace;
    if (own == 0U)
    {
        // No /proc: neither namespace is known, so nothing can be refused.
        return;
    }
    EXPECT_EQ(word.creatorPidNamespace, own);
#if !MPCABI_POSIX_PRIORITY_INHERITANCE
    EXPECT_EQ(word.priorityInheritance, 0U);
#endif
    const auto opens = [&]()
    {
        try
        {
            const mpcabi::thread::SharedMutexRef mutex{word, fixture.name.c_str(), 0U};
            return true;
        }
        catch (const mpcabi::thread::SharedSyncError&)
        {
            return false;
        }
    };
    // A creator in another pid namespace is simulated through the recorded fields; nothing locks the mutex.
    word.creatorPidNamespace = own + 1U;
    word.priorityInheritance = 0U;
    EXPECT_TRUE(opens());
    word.priorityInheritance = 1U;
    EXPECT_FALSE(opens());
    word.creatorPidNamespace = 0U;
    EXPECT_TRUE(opens());
    word.creatorPidNamespace = own;
    EXPECT_TRUE(opens());
}
#endif

TEST(SharedMutex, ReportsTheDeathOfAnOwnerThreadAndRecovers)
{
    MutexFixture fixture{"mpcabi_mx_thread_death"};
    mpcabi::thread::SharedMutexRef mutex{*fixture.word, fixture.name.c_str(), 0U};
    std::thread owner{[&]()
                      {
                          mpcabi::thread::SharedMutexRef own{*fixture.word, fixture.name.c_str(), 0U};
                          static_cast<void>(own.lock());
                      }};
    owner.join();
    {
        mpcabi::thread::SharedMutexGuard guard{mutex};
        EXPECT_TRUE(guard.result() == mpcabi::thread::LockResult::OwnerDied);
        EXPECT_TRUE(guard.ownsLock());
        guard.markConsistent();
    }
    {
        mpcabi::thread::SharedMutexGuard guard{mutex};
        EXPECT_TRUE(guard.result() == mpcabi::thread::LockResult::Acquired);
    }
    EXPECT_FALSE(mutex.poisoned());
}

TEST(SharedMutex, UnlockWithoutRecoveryRetiresTheMutex)
{
    MutexFixture fixture{"mpcabi_mx_unrecovered"};
    mpcabi::thread::SharedMutexRef mutex{*fixture.word, fixture.name.c_str(), 0U};
    std::thread owner{[&]()
                      {
                          mpcabi::thread::SharedMutexRef own{*fixture.word, fixture.name.c_str(), 0U};
                          static_cast<void>(own.lock());
                      }};
    owner.join();
    EXPECT_TRUE(mutex.lock() == mpcabi::thread::LockResult::OwnerDied);
    mutex.unlock();
    EXPECT_TRUE(mutex.poisoned());
    EXPECT_TRUE(mutex.lock() == mpcabi::thread::LockResult::Poisoned);
    mpcabi::thread::SharedMutexGuard guard{mutex};
    EXPECT_TRUE(guard.result() == mpcabi::thread::LockResult::Poisoned);
    EXPECT_FALSE(guard.ownsLock());
}

TEST(SharedMutex, ForgetsAnOwnerDeathThatAnotherHandleRecovered)
{
    for (const bool markAfterAcquire : {false, true})
    {
        MutexFixture fixture{"mpcabi_mx_stale_death"};
        mpcabi::thread::SharedMutexRef shared{*fixture.word, fixture.name.c_str(), 0U};
        mpcabi::thread::SharedMutexRef other{*fixture.word, fixture.name.c_str(), 0U};
        // Two threads die holding the mutex; the second one got OwnerDied through `shared` and never decided.
        std::thread firstOwner{[&]() { static_cast<void>(shared.lock()); }};
        firstOwner.join();
        mpcabi::thread::LockResult seen = mpcabi::thread::LockResult::Acquired;
        std::thread secondOwner{[&]() { seen = shared.lock(); }};
        secondOwner.join();
        EXPECT_TRUE(seen == mpcabi::thread::LockResult::OwnerDied);
        {
            mpcabi::thread::SharedMutexGuard guard{other};
            EXPECT_TRUE(guard.result() == mpcabi::thread::LockResult::OwnerDied);
            guard.markConsistent();
        }
        {
            mpcabi::thread::SharedMutexGuard guard{shared};
            EXPECT_TRUE(guard.result() == mpcabi::thread::LockResult::Acquired);
            if (markAfterAcquire)
            {
                // Nothing to recover after Acquired, so this does nothing.
                guard.markConsistent();
            }
        }
        EXPECT_FALSE(shared.poisoned());
    }
}

TEST(SharedMutex, PoisonRetiresTheMutexForEveryHandle)
{
    MutexFixture fixture{"mpcabi_mx_poison"};
    mpcabi::thread::SharedMutexRef first{*fixture.word, fixture.name.c_str(), 0U};
    mpcabi::thread::SharedMutexRef second{*fixture.word, fixture.name.c_str(), 0U};
    {
        mpcabi::thread::SharedMutexGuard guard{first};
        EXPECT_TRUE(guard.result() == mpcabi::thread::LockResult::Acquired);
        guard.poison();
        EXPECT_FALSE(guard.ownsLock());
    }
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        EXPECT_TRUE(first.lock() == mpcabi::thread::LockResult::Poisoned);
        EXPECT_TRUE(second.lock() == mpcabi::thread::LockResult::Poisoned);
    }
}

TEST(SharedMutex, ReportsTheDeathOfAKilledOwnerProcess)
{
    for (const bool recover : {true, false})
    {
        OwnedSyncBlock shared{uniqueSyncName("mpcabi_mx_process")};
        mpcabi::thread::SharedMutexRef mutex{shared.block->mutex, shared.name.c_str(), mpcabi::test::MutexRole};
        mpcabi::test::ChildProcess child{MPCABI_TEST_SYNC_CHILD, {"hold-mutex", shared.name}};
        const mpcabi::test::ChangeWait ready = mpcabi::test::waitForChange(shared.ready, 0U, std::chrono::seconds{20});
        EXPECT_EQ(ready.value, 1U);
        EXPECT_FALSE(ready.timedOut);
        EXPECT_FALSE(ready.failed);
        child.kill();
        EXPECT_TRUE(child.waitForExit(std::chrono::seconds{20}).exited);

        mpcabi::thread::SharedMutexGuard guard{mutex};
        EXPECT_TRUE(guard.result() == mpcabi::thread::LockResult::OwnerDied);
        if (recover)
        {
            guard.markConsistent();
            guard.unlock();
            EXPECT_TRUE(mutex.lock() == mpcabi::thread::LockResult::Acquired);
            mutex.unlock();
        }
        else
        {
            guard.poison();
            EXPECT_TRUE(mutex.lock() == mpcabi::thread::LockResult::Poisoned);
            EXPECT_TRUE(mutex.lock() == mpcabi::thread::LockResult::Poisoned);
        }
    }
}

namespace
{
    /// Holds a liveness token on its own thread until told to release it, as a connection watcher would.
    class TokenOwnerThread final
    {
      public:
        TokenOwnerThread(const mpcabi::os::SharedMemory& object, const std::uint32_t role,
                         const mpcabi::os::ObjectAccess& access = {})
            : taken_{false}, release_{false}, failed_{false},
              thread_{[this, &object, role, access]() { run(object, role, access); }}
        {
            while (!taken_.load(std::memory_order_acquire) && !failed_.load(std::memory_order_acquire))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
        }

        ~TokenOwnerThread()
        {
            releaseToken();
        }

        TokenOwnerThread(const TokenOwnerThread&) = delete;
        TokenOwnerThread& operator=(const TokenOwnerThread&) = delete;

        bool failed() const noexcept
        {
            return failed_.load(std::memory_order_acquire);
        }

        void releaseToken()
        {
            release_.store(true, std::memory_order_release);
            if (thread_.joinable())
            {
                thread_.join();
            }
        }

      private:
        void run(const mpcabi::os::SharedMemory& object, const std::uint32_t role,
                 const mpcabi::os::ObjectAccess& access)
        {
            try
            {
                mpcabi::os::LivenessToken token{object, role, access};
                taken_.store(true, std::memory_order_release);
                while (!release_.load(std::memory_order_acquire))
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds{1});
                }
            }
            catch (...)
            {
                failed_.store(true, std::memory_order_release);
            }
        }

        std::atomic<bool> taken_;
        std::atomic<bool> release_;
        std::atomic<bool> failed_;
        std::thread thread_;
    };

    /// Probes `watch` until it reports the peer gone or `timeout` passes.
    bool waitUntilPeerGone(mpcabi::os::PeerWatch& watch, const std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (watch.isAlive())
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        return true;
    }

#if !defined(_WIN32)
    /// True when PeerWatch can open pidfds here: pidfd_open exists (Linux 5.3+, not refused by seccomp) and the pid
    /// namespace is readable. Otherwise watches rely on the lock probe alone.
    bool pidDescriptorsAvailable() noexcept
    {
#if defined(SYS_pidfd_open)
        if (mpcabi::os::currentProcessIdentity().pidNamespace == 0U)
        {
            return false;
        }
        const long descriptor = ::syscall(SYS_pidfd_open, ::getpid(), 0);
        if (descriptor < 0)
        {
            return false;
        }
        static_cast<void>(::close(static_cast<int>(descriptor)));
        return true;
#else
        return false;
#endif
    }

    /// A child forked without exec. It runs `body` and leaves through _exit with the result (4 on an exception), so
    /// it never runs the destructors of the objects it inherited. The destructor kills and reaps a running child.
    class ForkedChild final
    {
      public:
        template <typename Body>
        explicit ForkedChild(Body body) : processId_{::fork()}
        {
            if (processId_ == 0)
            {
                int code = 4;
                try
                {
                    code = body();
                }
                catch (...) // NOLINT(bugprone-empty-catch): the child then exits with failure code 4
                {
                }
                ::_exit(code);
            }
            if (processId_ < 0)
            {
                throw std::runtime_error{"fork failed"};
            }
        }

        ~ForkedChild()
        {
            kill();
            static_cast<void>(waitForExit());
        }

        ForkedChild(const ForkedChild&) = delete;
        ForkedChild& operator=(const ForkedChild&) = delete;

        void kill() noexcept
        {
            // Never with -1 or 0: those would signal every process of the user or the whole process group.
            if (processId_ > 0)
            {
                static_cast<void>(::kill(processId_, SIGKILL));
            }
        }

        /// Reaps the child; returns its exit code, or -1 when a signal ended it or it was already reaped.
        int waitForExit() noexcept
        {
            if (processId_ <= 0)
            {
                return -1;
            }
            int status = 0;
            pid_t result = -1;
            do
            {
                result = ::waitpid(processId_, &status, 0);
            } while ((result < 0) && (errno == EINTR));
            processId_ = -1;
            return ((result > 0) && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;
        }

      private:
        pid_t processId_;
    };
#endif
} // namespace

TEST(Liveness, WatchSeesAHeldTokenUntilItIsReleased)
{
    OwnedSyncBlock shared{uniqueSyncName("mpcabi_lv_held")};
    mpcabi::os::SharedMemory watcherView =
        mpcabi::os::SharedMemory::openExisting(shared.name, mpcabi::test::SyncTestBlockBytes, keepDescriptor());
    TokenOwnerThread owner{shared.memory, mpcabi::test::ChildTokenRole};
    EXPECT_FALSE(owner.failed());
    mpcabi::os::PeerWatch watch{watcherView, mpcabi::test::ChildTokenRole};
    EXPECT_TRUE(watch.isAlive());
    EXPECT_TRUE(watch.isAlive());
    owner.releaseToken();
    EXPECT_FALSE(watch.isAlive());
}

TEST(Liveness, SecondOwnerOfATokenIsRefused)
{
    OwnedSyncBlock shared{uniqueSyncName("mpcabi_lv_second")};
    TokenOwnerThread first{shared.memory, mpcabi::test::ChildTokenRole};
    EXPECT_FALSE(first.failed());
    mpcabi::os::SharedMemory otherView =
        mpcabi::os::SharedMemory::openExisting(shared.name, mpcabi::test::SyncTestBlockBytes, keepDescriptor());
    TokenOwnerThread second{otherView, mpcabi::test::ChildTokenRole};
    EXPECT_TRUE(second.failed());
    TokenOwnerThread otherRole{otherView, mpcabi::test::ParentTokenRole};
    EXPECT_FALSE(otherRole.failed());
}

TEST(Liveness, ReportsAKilledOwnerProcessBeforeItIsReaped)
{
    OwnedSyncBlock shared{uniqueSyncName("mpcabi_lv_killed")};
    mpcabi::test::ChildProcess child{MPCABI_TEST_SYNC_CHILD, {"hold-token", shared.name}};
    const mpcabi::test::ChangeWait ready = mpcabi::test::waitForChange(shared.ready, 0U, std::chrono::seconds{20});
    EXPECT_EQ(ready.value, 1U);
    EXPECT_FALSE(ready.timedOut);
    EXPECT_FALSE(ready.failed);
    const mpcabi::os::ProcessIdentity childIdentity{shared.block->childProcessId, shared.block->childPidNamespace,
                                                    shared.block->childStartToken};
    EXPECT_TRUE(childIdentity.processId != 0U);
    EXPECT_TRUE(childIdentity.startToken != 0U);
    mpcabi::os::PeerWatch watch{shared.memory, mpcabi::test::ChildTokenRole, childIdentity};
    EXPECT_TRUE(watch.isAlive());
#if !defined(_WIN32)
    const bool pidDescriptors = pidDescriptorsAvailable();
    if (pidDescriptors)
    {
        EXPECT_TRUE(watch.pidDescriptor() >= 0);
    }
    else
    {
        std::cout << "pidfd_open is unavailable: only the lock probe is checked\n";
    }
#endif

    child.kill();
    // The child stays a zombie until waitForExit() reaps it; every check below must already see it gone.
#if defined(_WIN32)
    const DWORD status = ::WaitForSingleObject(static_cast<HANDLE>(watch.waitHandle()), 20000U);
    EXPECT_TRUE(status == WAIT_ABANDONED);
    if ((status == WAIT_ABANDONED) || (status == WAIT_OBJECT_0))
    {
        static_cast<void>(::ReleaseMutex(static_cast<HANDLE>(watch.waitHandle())));
    }
#else
    if (pidDescriptors)
    {
        struct pollfd exitEvent
        {
        };
        exitEvent.fd = watch.pidDescriptor();
        exitEvent.events = POLLIN;
        EXPECT_EQ(::poll(&exitEvent, 1U, 20000), 1);
    }
#endif
    EXPECT_TRUE(waitUntilPeerGone(watch, std::chrono::seconds{20}));
    mpcabi::os::PeerWatch plainWatch{shared.memory, mpcabi::test::ChildTokenRole};
    EXPECT_FALSE(plainWatch.isAlive());
    EXPECT_TRUE(child.waitForExit(std::chrono::seconds{20}).exited);
}

TEST(Liveness, DoorbellWaitReportsSignalPeriodAndPeerDeath)
{
    constexpr std::chrono::milliseconds Period{50};
    OwnedSyncBlock shared{uniqueSyncName("mpcabi_lv_doorbell")};
    mpcabi::test::ChildProcess child{MPCABI_TEST_SYNC_CHILD, {"hold-token", shared.name}};
    const mpcabi::test::ChangeWait ready = mpcabi::test::waitForChange(shared.ready, 0U, std::chrono::seconds{20});
    EXPECT_EQ(ready.value, 1U);
    EXPECT_FALSE(ready.timedOut);
    EXPECT_FALSE(ready.failed);
    mpcabi::os::PeerWatch watch{shared.memory, mpcabi::test::ChildTokenRole};

    std::thread ringer{[&shared]()
                       {
                           std::this_thread::sleep_for(std::chrono::milliseconds{20});
                           mpcabi::test::publish(shared.go, 1U);
                       }};
    mpcabi::thread::PeerWaitResult result = mpcabi::thread::PeerWaitResult::PeriodElapsed;
    while (result == mpcabi::thread::PeerWaitResult::PeriodElapsed)
    {
        result = mpcabi::thread::waitForDoorbellOrPeer(shared.go, 0U, watch, std::chrono::seconds{5});
    }
    ringer.join();
    EXPECT_TRUE(result == mpcabi::thread::PeerWaitResult::Signaled);
    EXPECT_EQ(shared.go.value().load(std::memory_order_acquire), 1U);

#if !defined(_WIN32)
    EXPECT_TRUE(mpcabi::thread::waitForDoorbellOrPeer(shared.go, 1U, watch, Period) ==
                mpcabi::thread::PeerWaitResult::PeriodElapsed);
#endif

    child.kill();
    const auto start = std::chrono::steady_clock::now();
    result = mpcabi::thread::PeerWaitResult::Signaled;
    while ((result != mpcabi::thread::PeerWaitResult::PeerDied) && (result != mpcabi::thread::PeerWaitResult::Failed) &&
           ((std::chrono::steady_clock::now() - start) < std::chrono::seconds{20}))
    {
        result = mpcabi::thread::waitForDoorbellOrPeer(shared.go, 1U, watch, Period);
    }
    EXPECT_TRUE(result == mpcabi::thread::PeerWaitResult::PeerDied);
    EXPECT_TRUE(child.waitForExit(std::chrono::seconds{20}).exited);
}

TEST(Liveness, TokenOwnershipFollowsThePlatformRules)
{
    OwnedSyncBlock shared{uniqueSyncName("mpcabi_lv_thread_exit")};
    mpcabi::os::SharedMemory watcherView =
        mpcabi::os::SharedMemory::openExisting(shared.name, mpcabi::test::SyncTestBlockBytes, keepDescriptor());
    mpcabi::os::LivenessToken token{};
    std::thread creator{[&]() { token = mpcabi::os::LivenessToken{shared.memory, mpcabi::test::ChildTokenRole}; }};
    creator.join();
    EXPECT_TRUE(token.valid());
    mpcabi::os::PeerWatch watch{watcherView, mpcabi::test::ChildTokenRole};
#if defined(_WIN32)
    // The creating thread owned the mutex and exited, so Windows abandoned it and the token no longer proves
    // liveness. Owner threads must outlive their tokens and destroy them.
    EXPECT_FALSE(watch.isAlive());
#else
    // The lock belongs to the open file description, not to the thread that took it.
    EXPECT_TRUE(watch.isAlive());
    token = mpcabi::os::LivenessToken{};
    EXPECT_FALSE(watch.isAlive());
#endif
}

#if !defined(_WIN32)
namespace
{
    /// Exit code of a forked child waiting for go: 0 when the parent's wake ended the wait, 3 when it timed out, 6
    /// when it failed. The wait outlasts the parent's 20 s checks, so a check that fails reports before the child
    /// gives up and exits.
    int awaitGo(OwnedSyncBlock& shared)
    {
        const mpcabi::test::ChangeWait go = mpcabi::test::waitForChange(shared.go, 0U, std::chrono::seconds{30});
        if (go.failed)
        {
            return 6;
        }
        return go.timedOut ? 3 : 0;
    }

    /// Child of a token owner: drops its copy of the token, reports ready, then keeps its mappings and every other
    /// descriptor until go and answers with done.
    int dropTokenUntilGo(OwnedSyncBlock& shared, mpcabi::os::LivenessToken& token, const bool throughHandler)
    {
        if (throughHandler)
        {
            token.closeInheritedCopy();
        }
        else
        {
            token = mpcabi::os::LivenessToken{};
        }
        mpcabi::test::publish(shared.ready, 1U);
        const int code = awaitGo(shared);
        if (code == 0)
        {
            mpcabi::test::publish(shared.done, 1U);
        }
        return code;
    }

    /// Token owner: maps the object itself, takes the token and forks a child running dropTokenUntilGo().
    int holdTokenAndFork(OwnedSyncBlock& shared, const bool throughHandler)
    {
        mpcabi::os::SharedMemory own =
            mpcabi::os::SharedMemory::openExisting(shared.name, mpcabi::test::SyncTestBlockBytes, keepDescriptor());
        mpcabi::os::LivenessToken token{own, mpcabi::test::ChildTokenRole};
        ForkedChild child{[&]() { return dropTokenUntilGo(shared, token, throughHandler); }};
        return awaitGo(shared);
    }

    /// Values of `ready` in the nested pid namespace test.
    constexpr std::uint32_t DescendantDroppedItsCopy = 1U;
    constexpr std::uint32_t PidNamespacesUnavailable = 2U;
    constexpr std::uint32_t NestedNamespaceCheckFailed = 3U;

    /// Exit code of a process that could not create the namespaces a test needs.
    constexpr int NoNamespace = 5;

    /// Puts the later children of the calling process into a new pid namespace: as root, or inside a new user
    /// namespace where unprivileged ones are allowed. False when neither works.
    bool unsharePidNamespace() noexcept
    {
        return (::unshare(CLONE_NEWPID) == 0) || (::unshare(CLONE_NEWUSER | CLONE_NEWPID) == 0);
    }

    /// First process of a new pid namespace, so process id 1: takes the token, then has the first process of a nested
    /// pid namespace, process id 1 as well, destroy its inherited copy. Reports through ready, then holds the token
    /// until go.
    int holdTokenWhileANestedDescendantDropsIt(OwnedSyncBlock& shared)
    {
        if (::getpid() != 1)
        {
            mpcabi::test::publish(shared.ready, NestedNamespaceCheckFailed);
            return 7;
        }
        mpcabi::os::LivenessToken token{shared.memory, mpcabi::test::ChildTokenRole};
        ForkedChild child{[&token]()
                          {
                              if (::unshare(CLONE_NEWPID) != 0)
                              {
                                  return NoNamespace;
                              }
                              ForkedChild grandchild{[&token]()
                                                     {
                                                         if (::getpid() != 1)
                                                         {
                                                             return 7;
                                                         }
                                                         token = mpcabi::os::LivenessToken{};
                                                         return 0;
                                                     }};
                              return grandchild.waitForExit();
                          }};
        const int code = child.waitForExit();
        if (code != 0)
        {
            mpcabi::test::publish(shared.ready,
                                  (code == NoNamespace) ? PidNamespacesUnavailable : NestedNamespaceCheckFailed);
            return code;
        }
        mpcabi::test::publish(shared.ready, DescendantDroppedItsCopy);
        return awaitGo(shared);
    }

    /// Values of `ready` in the test without /proc.
    constexpr std::uint32_t OwnerDroppedItsToken = 1U;
    constexpr std::uint32_t ProcCannotBeHidden = 2U;
    constexpr std::uint32_t ProcStillVisible = 3U;

    /// Hides /proc from the calling process: an empty tmpfs over /proc in a new mount namespace, owned by a new user
    /// namespace so that no mount there reaches the parent namespace. False when that is not allowed.
    bool hideProc() noexcept
    {
        return (::unshare(CLONE_NEWUSER | CLONE_NEWNS) == 0) &&
               (::mount(nullptr, "/", nullptr, static_cast<unsigned long>(MS_REC | MS_PRIVATE), nullptr) == 0) &&
               (::mount("none", "/proc", "tmpfs", 0UL, nullptr) == 0);
    }

    /// Token owner that /proc cannot identify: takes the token (through the object's name), forks a child that keeps
    /// a copy until go, destroys the token and reports through ready, then waits for the child.
    int dropTokenWithoutProcWhileAChildKeepsACopy(OwnedSyncBlock& shared)
    {
        if (!hideProc())
        {
            mpcabi::test::publish(shared.ready, ProcCannotBeHidden);
            return NoNamespace;
        }
        if (mpcabi::os::currentProcessIdentity().pidNamespace != 0U)
        {
            mpcabi::test::publish(shared.ready, ProcStillVisible);
            return 7;
        }
        mpcabi::os::LivenessToken token{shared.memory, mpcabi::test::ChildTokenRole};
        ForkedChild keeper{[&shared]() { return awaitGo(shared); }};
        token = mpcabi::os::LivenessToken{};
        mpcabi::test::publish(shared.ready, OwnerDroppedItsToken);
        return keeper.waitForExit();
    }
} // namespace

TEST(Liveness, ForkedChildCannotReleaseTheParentsToken)
{
    OwnedSyncBlock shared{uniqueSyncName("mpcabi_lv_fork_child")};
    mpcabi::os::SharedMemory watcherView =
        mpcabi::os::SharedMemory::openExisting(shared.name, mpcabi::test::SyncTestBlockBytes, keepDescriptor());
    mpcabi::os::PeerWatch watch{watcherView, mpcabi::test::ChildTokenRole};
    mpcabi::os::LivenessToken token{shared.memory, mpcabi::test::ChildTokenRole};
    EXPECT_TRUE(watch.isAlive());

    // A child destroys its copy (return from main, exit()) or drops it the way a pthread_atfork handler does.
    ForkedChild destroyer{[&token]()
                          {
                              token = mpcabi::os::LivenessToken{};
                              return 0;
                          }};
    EXPECT_EQ(destroyer.waitForExit(), 0);
    EXPECT_TRUE(watch.isAlive());
    ForkedChild dropper{[&token]()
                        {
                            token.closeInheritedCopy();
                            return token.valid() ? 1 : 0;
                        }};
    EXPECT_EQ(dropper.waitForExit(), 0);
    EXPECT_TRUE(watch.isAlive());

    // The owner still releases the token while a child keeps a copy of its descriptor, once /proc identifies it;
    // otherwise the lock lasts until the child closes its copy.
    const mpcabi::os::ProcessIdentity self = mpcabi::os::currentProcessIdentity();
    const bool identified = (self.pidNamespace != 0U) && (self.startToken != 0U);
    ForkedChild keeper{[&shared]() { return awaitGo(shared); }};
    token = mpcabi::os::LivenessToken{};
    EXPECT_TRUE(watch.isAlive() != identified);
    EXPECT_TRUE(mpcabi::test::publish(shared.go, 1U));
    EXPECT_EQ(keeper.waitForExit(), 0);
}

// A descendant in a nested pid namespace can get the owner's process id. Destroying its copy of the token must leave
// the owner's lock alone all the same. Creating pid namespaces needs root or unprivileged user namespaces.
TEST(Liveness, DescendantWithTheOwnersProcessIdCannotReleaseTheToken)
{
    OwnedSyncBlock shared{uniqueSyncName("mpcabi_lv_pid_namespace")};
    mpcabi::os::PeerWatch watch{shared.memory, mpcabi::test::ChildTokenRole};
    ForkedChild starter{[&shared]()
                        {
                            if (!unsharePidNamespace())
                            {
                                mpcabi::test::publish(shared.ready, PidNamespacesUnavailable);
                                return NoNamespace;
                            }
                            ForkedChild owner{[&shared]() { return holdTokenWhileANestedDescendantDropsIt(shared); }};
                            return owner.waitForExit();
                        }};
    const mpcabi::test::ChangeWait ready = mpcabi::test::waitForChange(shared.ready, 0U, std::chrono::seconds{20});
    if (ready.value == PidNamespacesUnavailable)
    {
        std::cout << "pid namespaces are unavailable: no descendant got the owner's process id\n";
        EXPECT_EQ(starter.waitForExit(), NoNamespace);
        return;
    }
    EXPECT_EQ(ready.value, DescendantDroppedItsCopy);
    EXPECT_FALSE(ready.timedOut);
    EXPECT_FALSE(ready.failed);
    EXPECT_TRUE(watch.isAlive());
    EXPECT_TRUE(mpcabi::test::publish(shared.go, 1U));
    EXPECT_EQ(starter.waitForExit(), 0);
    EXPECT_FALSE(watch.isAlive());
}

// Without /proc the token cannot tell its owner from a forked child by more than the process id, so even the owner
// only closes its copy, and the lock lasts until the last copy is closed. Hiding /proc needs root or unprivileged
// user namespaces.
TEST(Liveness, OwnerThatProcCannotIdentifyOnlyClosesItsCopy)
{
    OwnedSyncBlock shared{uniqueSyncName("mpcabi_lv_no_proc")};
    mpcabi::os::PeerWatch watch{shared.memory, mpcabi::test::ChildTokenRole};
    ForkedChild owner{[&shared]() { return dropTokenWithoutProcWhileAChildKeepsACopy(shared); }};
    const mpcabi::test::ChangeWait ready = mpcabi::test::waitForChange(shared.ready, 0U, std::chrono::seconds{20});
    if (ready.value == ProcCannotBeHidden)
    {
        std::cout << "mount namespaces are unavailable: /proc was not hidden from the owner\n";
        EXPECT_EQ(owner.waitForExit(), NoNamespace);
        return;
    }
    EXPECT_EQ(ready.value, OwnerDroppedItsToken);
    EXPECT_FALSE(ready.timedOut);
    EXPECT_FALSE(ready.failed);
    // The owner destroyed its token, and its child still holds a copy.
    EXPECT_TRUE(watch.isAlive());
    EXPECT_TRUE(mpcabi::test::publish(shared.go, 1U));
    EXPECT_EQ(owner.waitForExit(), 0);
    EXPECT_FALSE(watch.isAlive());
}

TEST(Liveness, OwnerDeathReleasesTheTokenThoughAForkedChildKeepsTheObject)
{
    for (const bool throughHandler : {false, true})
    {
        OwnedSyncBlock shared{uniqueSyncName("mpcabi_lv_fork_owner")};
        ForkedChild owner{[&shared, throughHandler]() { return holdTokenAndFork(shared, throughHandler); }};
        const mpcabi::test::ChangeWait ready = mpcabi::test::waitForChange(shared.ready, 0U, std::chrono::seconds{20});
        EXPECT_EQ(ready.value, 1U);
        EXPECT_FALSE(ready.timedOut);
        EXPECT_FALSE(ready.failed);
        mpcabi::os::PeerWatch watch{shared.memory, mpcabi::test::ChildTokenRole};
        EXPECT_TRUE(watch.isAlive());

        owner.kill();
        EXPECT_EQ(owner.waitForExit(), -1);
        EXPECT_TRUE(waitUntilPeerGone(watch, std::chrono::seconds{20}));
        // The owner's child answers go, so it still held its mappings and descriptors when the lock went away.
        EXPECT_TRUE(mpcabi::test::publish(shared.go, 1U));
        const mpcabi::test::ChangeWait done = mpcabi::test::waitForChange(shared.done, 0U, std::chrono::seconds{20});
        EXPECT_EQ(done.value, 1U);
        EXPECT_FALSE(done.timedOut);
        EXPECT_FALSE(done.failed);
    }
}
#endif

#if !defined(_WIN32)
namespace
{
#if defined(SYS_futex) && defined(SYS_futex_time64)
    /// SYS_futex_time64 when this ABI calls it (a 32-bit ABI built with a 64-bit time_t), -1 otherwise.
    constexpr long FutexTime64Syscall = (sizeof(time_t) > sizeof(long)) ? static_cast<long>(SYS_futex_time64) : -1L;
#else
    constexpr long FutexTime64Syscall = -1L;
#endif

    /// Makes `syscallNumber` fail with ENOSYS in the calling process from now on, as on a kernel without it. False
    /// when seccomp filters are unavailable.
    bool refuseSyscall(const long syscallNumber) noexcept
    {
        std::array<sock_filter, 4U> program{{
            {static_cast<std::uint16_t>(BPF_LD | BPF_W | BPF_ABS), 0U, 0U,
             static_cast<std::uint32_t>(offsetof(seccomp_data, nr))},
            {static_cast<std::uint16_t>(BPF_JMP | BPF_JEQ | BPF_K), 0U, 1U, static_cast<std::uint32_t>(syscallNumber)},
            {static_cast<std::uint16_t>(BPF_RET | BPF_K), 0U, 0U,
             SECCOMP_RET_ERRNO | static_cast<std::uint32_t>(ENOSYS)},
            {static_cast<std::uint16_t>(BPF_RET | BPF_K), 0U, 0U, SECCOMP_RET_ALLOW},
        }};
        sock_fprog filter{static_cast<unsigned short>(program.size()), program.data()};
        return (::prctl(PR_SET_NO_NEW_PRIVS, 1UL, 0UL, 0UL, 0UL) == 0) &&
               (::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &filter) == 0);
    }

    /// Body of a forked child: with futex_time64 refused where this ABI calls it, a timed wait reaches its deadline
    /// and an untimed sleeper is woken. Exit code 0, 3 when the sleeper missed its wake, 5 without seccomp, 6 when a
    /// wait or the wake failed.
    int sleepAndWakeWithoutFutexTime64()
    {
        if ((FutexTime64Syscall >= 0) && !refuseSyscall(FutexTime64Syscall))
        {
            return 5;
        }
        mpcabi::thread::SharedWaitWord word{};
        mpcabi::thread::initializeSharedWaitWord(word, 0U);
        mpcabi::thread::SharedWaitWordRef ref{word, nullptr, 0U, Creator};
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{20};
        mpcabi::thread::WaitResult timed = mpcabi::thread::WaitResult::Woken;
        while (timed == mpcabi::thread::WaitResult::Woken)
        {
            timed = ref.wait(0U, deadline);
        }
        if (timed == mpcabi::thread::WaitResult::Failed)
        {
            return 6;
        }
        // The sleeper sets `finished` once its loop ends, with `slept` Woken when it saw the change.
        std::atomic<bool> finished{false};
        mpcabi::thread::WaitResult slept = mpcabi::thread::WaitResult::Woken;
        std::thread sleeper{[&]()
                            {
                                while ((ref.value().load(std::memory_order_acquire) == 0U) &&
                                       (slept == mpcabi::thread::WaitResult::Woken))
                                {
                                    slept = ref.wait(0U);
                                }
                                finished.store(true, std::memory_order_release);
                            }};
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        const bool published = mpcabi::test::publish(ref, 1U);
        const auto wakeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (!finished.load(std::memory_order_acquire) && (std::chrono::steady_clock::now() < wakeDeadline))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        if (!finished.load(std::memory_order_acquire))
        {
            // The sleeper still sleeps; _exit ends it with the process.
            ::_exit(published ? 3 : 6);
        }
        sleeper.join();
        return (published && (slept == mpcabi::thread::WaitResult::Woken)) ? 0 : 6;
    }
} // namespace

// Kernels before 5.1 answer futex_time64 with ENOSYS; a seccomp filter in a forked child stands in for one. Only
// 32-bit ABIs built with a 64-bit time_t call futex_time64; elsewhere the child refuses nothing.
TEST(WaitWord, SleepsAndWakesWhenTheKernelLacksFutexTime64)
{
    ForkedChild child{[]() { return sleepAndWakeWithoutFutexTime64(); }};
    const int code = child.waitForExit();
    if (code == 5)
    {
        std::cout << "seccomp is unavailable: futex_time64 was not refused\n";
        return;
    }
    EXPECT_EQ(code, 0);
}
#endif

#if defined(_WIN32)
namespace
{
    // Descriptors of the least-privilege tests. The OWNER RIGHTS entry gives the owner (this account) exactly these
    // rights and replaces the READ_CONTROL and WRITE_DAC an owner gets implicitly. 0x00100006 is SYNCHRONIZE plus the
    // bits that mean map write and map read on sections and EVENT_MODIFY_STATE on events; mutexes define neither bit.

    /// What a SingleSleeper word, its section, its mutex and its liveness token need.
    constexpr const char* MinimalSddl = "D:P(A;;0x00100006;;;OW)";

    /// MinimalSddl plus READ_CONTROL, which a Broadcast opener needs to copy the anchor's DACL.
    constexpr const char* MinimalBroadcastSddl = "D:P(A;;0x00120006;;;OW)";

    /// Name of a wait word kernel object, as wait_word.hpp documents it.
    std::string wordObjectName(const std::string& objectName, const char* const kind, const std::uint32_t role)
    {
        return "Local\\" + objectName + "." + kind + std::to_string(role);
    }

    /// Whether this account may open the event `name` with full access.
    bool opensWithFullAccess(const std::string& name)
    {
        HANDLE const event = ::OpenEventA(EVENT_ALL_ACCESS, FALSE, name.c_str());
        if (event == nullptr)
        {
            return false;
        }
        static_cast<void>(::CloseHandle(event));
        return true;
    }

    /// Closes a handle when the test ends, also when a check fails.
    struct ScopedHandle final
    {
        explicit ScopedHandle(HANDLE const value) noexcept : handle{value} {}

        ~ScopedHandle()
        {
            close();
        }

        ScopedHandle(const ScopedHandle&) = delete;
        ScopedHandle& operator=(const ScopedHandle&) = delete;

        /// Closes the handle early; a named object goes away with its last handle.
        void close() noexcept
        {
            if (handle != nullptr)
            {
                static_cast<void>(::CloseHandle(handle));
                handle = nullptr;
            }
        }

        HANDLE handle;
    };
} // namespace

TEST(WaitWord, WindowsOpenersNeedOnlyTheRightsTheyUse)
{
    for (const mpcabi::thread::WakeMode mode : {SingleSleeper, Broadcast})
    {
        const bool single = mode == SingleSleeper;
        mpcabi::os::ObjectAccess access{};
        access.windowsSecurityDescriptor = single ? MinimalSddl : MinimalBroadcastSddl;
        OwnedSyncBlock shared{uniqueSyncName("mpcabi_ww_least"), mode, access};
        // Another process opens the section and the words, then sleeps and wakes through them.
        mpcabi::test::ChildProcess child{MPCABI_TEST_SYNC_CHILD,
                                         {"wake", shared.name, mpcabi::test::wakeModeArgument(mode)}};
        const mpcabi::test::ChangeWait ready = mpcabi::test::waitForChange(shared.ready, 0U, std::chrono::seconds{20});
        EXPECT_EQ(ready.value, 1U);
        EXPECT_FALSE(ready.timedOut);
        EXPECT_FALSE(ready.failed);
        EXPECT_TRUE(waitForSleepers(shared.block->go, 1U));
        const auto start = std::chrono::steady_clock::now();
        EXPECT_TRUE(mpcabi::test::publish(shared.go, 1U));
        const mpcabi::test::ChangeWait done = mpcabi::test::waitForChange(shared.done, 0U, std::chrono::seconds{20});
        EXPECT_EQ(done.value, 1U);
        EXPECT_FALSE(done.timedOut);
        EXPECT_FALSE(done.failed);
        EXPECT_TRUE((std::chrono::steady_clock::now() - start) < std::chrono::seconds{5});
        const mpcabi::test::ProcessResult result = child.waitForExit(std::chrono::seconds{20});
        EXPECT_TRUE(result.exited);
        EXPECT_EQ(result.exitCode, 0);
        // The descriptor was applied.
        EXPECT_FALSE(opensWithFullAccess(wordObjectName(shared.name, single ? "ws" : "wb", mpcabi::test::GoRole)));
    }
}

TEST(WaitWord, WindowsBroadcastEventsGetTheCreatorsDacl)
{
    mpcabi::os::ObjectAccess access{};
    access.windowsSecurityDescriptor = MinimalBroadcastSddl;
    mpcabi::thread::SharedWaitWord word{};
    mpcabi::thread::initializeSharedWaitWord(word, 0U);
    const std::string name = uniqueSyncName("mpcabi_ww_dacl");
    mpcabi::thread::SharedWaitWordRef creator{word, name.c_str(), 0U, Creator, Broadcast, access};
    mpcabi::thread::SharedWaitWordRef opener{word, name.c_str(), 0U, Opener, Broadcast};
    mpcabi::test::ChangeWait observed{0U, true, false};
    std::thread sleeper{[&]() { observed = mpcabi::test::waitForChange(opener, 0U, std::chrono::seconds{10}); }};
    // The opener's sleep creates the event of generation 0 with the creator's DACL, not its own default DACL.
    const std::string generation = wordObjectName(name, "wb", 0U) + ".0";
    HANDLE created = nullptr;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while ((created == nullptr) && (std::chrono::steady_clock::now() < deadline))
    {
        created = ::OpenEventA(SYNCHRONIZE, FALSE, generation.c_str());
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    const ScopedHandle event{created};
    const bool fullAccess = opensWithFullAccess(generation);
    const bool woken = mpcabi::test::publish(creator, 1U);
    sleeper.join();
    EXPECT_TRUE(event.handle != nullptr);
    EXPECT_FALSE(fullAccess);
    EXPECT_TRUE(woken);
    EXPECT_EQ(observed.value, 1U);
    EXPECT_FALSE(observed.timedOut);
    EXPECT_FALSE(observed.failed);
}

TEST(WaitWord, WindowsCreatorRefusesATakenName)
{
    mpcabi::thread::SharedWaitWord word{};
    mpcabi::thread::initializeSharedWaitWord(word, 0U);
    const std::string name = uniqueSyncName("mpcabi_ww_squat");
    // Another kind of object under a SingleSleeper event name, and a leftover event under a Broadcast anchor name.
    const ScopedHandle mutex{::CreateMutexA(nullptr, FALSE, wordObjectName(name, "ws", 0U).c_str())};
    const ScopedHandle event{::CreateEventA(nullptr, TRUE, FALSE, wordObjectName(name, "wb", 1U).c_str())};
    EXPECT_TRUE((mutex.handle != nullptr) && (event.handle != nullptr));
    EXPECT_THROW((mpcabi::thread::SharedWaitWordRef{word, name.c_str(), 0U, Creator, SingleSleeper}),
                 mpcabi::os::Error);
    EXPECT_THROW((mpcabi::thread::SharedWaitWordRef{word, name.c_str(), 1U, Creator, Broadcast}), mpcabi::os::Error);

    // Openers refuse missing objects, and the objects of the other mode.
    EXPECT_THROW((mpcabi::thread::SharedWaitWordRef{word, name.c_str(), 2U, Opener, SingleSleeper}), mpcabi::os::Error);
    const mpcabi::thread::SharedWaitWordRef single{word, name.c_str(), 2U, Creator, SingleSleeper};
    EXPECT_THROW((mpcabi::thread::SharedWaitWordRef{word, name.c_str(), 2U, Opener, Broadcast}), mpcabi::os::Error);

    // A taken name of a later Broadcast generation fails the sleep on it instead of ending the process.
    mpcabi::thread::SharedWaitWord other{};
    mpcabi::thread::initializeSharedWaitWord(other, 0U);
    mpcabi::thread::SharedWaitWordRef broadcast{other, name.c_str(), 3U, Creator, Broadcast};
    ScopedHandle generation{::CreateMutexA(nullptr, FALSE, (wordObjectName(name, "wb", 3U) + ".0").c_str())};
    EXPECT_TRUE(generation.handle != nullptr);
    const auto start = std::chrono::steady_clock::now();
    const mpcabi::thread::WaitResult refused = broadcast.wait(0U, start + std::chrono::seconds{10});
    const bool broken = broadcast.broken();
    // The handle stays broken once the name is free again: a wait on the unchanged word fails at once instead of
    // sleeping until its deadline, and one on a changed word fails instead of returning Woken.
    generation.close();
    const mpcabi::thread::WaitResult timed = broadcast.wait(0U, start + std::chrono::seconds{10});
    const mpcabi::thread::WaitResult untimed = broadcast.wait(1U);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_TRUE(refused == mpcabi::thread::WaitResult::Failed);
    EXPECT_TRUE(broken);
    EXPECT_TRUE(timed == mpcabi::thread::WaitResult::Failed);
    EXPECT_TRUE(untimed == mpcabi::thread::WaitResult::Failed);
    EXPECT_TRUE(elapsed < std::chrono::seconds{5});
}

TEST(WaitWord, WindowsFailedWakeReturnsFalseAndBreaksTheHandle)
{
    mpcabi::thread::SharedWaitWord word{};
    mpcabi::thread::initializeSharedWaitWord(word, 0U);
    const std::string name = uniqueSyncName("mpcabi_ww_wake_failure");
    mpcabi::thread::SharedWaitWordRef ref{word, name.c_str(), 0U, Creator, Broadcast};
    // A sleeper has counted itself and not yet opened the event of generation 0, whose name another kind of object
    // took. The wake cannot open that event.
    const ScopedHandle generation{::CreateMutexA(nullptr, FALSE, (wordObjectName(name, "wb", 0U) + ".0").c_str())};
    EXPECT_TRUE(generation.handle != nullptr);
    word.sleepers.store(1U, std::memory_order_seq_cst);
    const bool woken = mpcabi::test::publish(ref, 1U);
    const bool broken = ref.broken();
    word.sleepers.store(0U, std::memory_order_seq_cst);
    EXPECT_FALSE(woken);
    EXPECT_TRUE(broken);
}

TEST(WaitWord, WindowsSingleSleeperRefusesASecondSleeper)
{
    mpcabi::thread::SharedWaitWord word{};
    mpcabi::thread::initializeSharedWaitWord(word, 0U);
    const std::string name = uniqueSyncName("mpcabi_ww_second");
    mpcabi::thread::SharedWaitWordRef first{word, name.c_str(), 0U, Creator, SingleSleeper};
    mpcabi::thread::SharedWaitWordRef second{word, name.c_str(), 0U, Opener, SingleSleeper};
    mpcabi::test::ChangeWait observed{0U, true, false};
    std::thread sleeper{[&]() { observed = mpcabi::test::waitForChange(first, 0U, std::chrono::seconds{10}); }};
    const bool registered = waitForSleepers(word, 1U);
    const auto start = std::chrono::steady_clock::now();
    const mpcabi::thread::WaitResult refused = second.wait(0U, start + std::chrono::seconds{10});
    // The handle stays broken: the next wait fails at once instead of sleeping.
    const mpcabi::thread::WaitResult again = second.wait(0U, start + std::chrono::seconds{10});
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const bool broken = second.broken();
    // A broken handle still wakes, so a closing side can wake its peer.
    const bool woken = mpcabi::test::publish(second, 1U);
    sleeper.join();
    // The first sleeper is gone, so nothing refuses a sleep any more; the broken handle still fails at once instead of
    // sleeping until its deadline.
    const std::uint32_t sleepersLeft = word.sleepers.load(std::memory_order_acquire);
    const auto laterStart = std::chrono::steady_clock::now();
    const mpcabi::thread::WaitResult later = second.wait(1U, laterStart + std::chrono::seconds{10});
    const auto laterElapsed = std::chrono::steady_clock::now() - laterStart;
    EXPECT_TRUE(registered);
    EXPECT_TRUE(refused == mpcabi::thread::WaitResult::Failed);
    EXPECT_TRUE(again == mpcabi::thread::WaitResult::Failed);
    EXPECT_TRUE(elapsed < std::chrono::seconds{5});
    EXPECT_TRUE(broken);
    EXPECT_TRUE(woken);
    EXPECT_EQ(observed.value, 1U);
    EXPECT_FALSE(observed.timedOut);
    EXPECT_FALSE(observed.failed);
    EXPECT_FALSE(first.broken());
    EXPECT_EQ(sleepersLeft, 0U);
    EXPECT_TRUE(later == mpcabi::thread::WaitResult::Failed);
    EXPECT_TRUE(laterElapsed < std::chrono::seconds{5});
}

TEST(SharedMutex, WindowsOpenersNeedOnlySynchronize)
{
    mpcabi::os::ObjectAccess access{};
    access.windowsSecurityDescriptor = MinimalSddl;
    OwnedSyncBlock shared{uniqueSyncName("mpcabi_mx_least"), SingleSleeper, access};
    mpcabi::thread::SharedMutexRef creator{shared.block->mutex, shared.name.c_str(), mpcabi::test::MutexRole, access};
    // This handle opens the existing mutex with SYNCHRONIZE only. Its unlock ends the process if ReleaseMutex
    // refuses the handle.
    mpcabi::thread::SharedMutexRef opener{shared.block->mutex, shared.name.c_str(), mpcabi::test::MutexRole};
    for (mpcabi::thread::SharedMutexRef* const mutex : {&opener, &creator})
    {
        mpcabi::thread::SharedMutexGuard guard{*mutex};
        EXPECT_TRUE(guard.result() == mpcabi::thread::LockResult::Acquired);
    }
}

TEST(Liveness, WindowsWatchersAndOwnersNeedOnlySynchronize)
{
    mpcabi::os::ObjectAccess access{};
    access.windowsSecurityDescriptor = MinimalSddl;
    OwnedSyncBlock shared{uniqueSyncName("mpcabi_lv_least"), SingleSleeper, access};
    mpcabi::os::PeerWatch watch{};
    {
        TokenOwnerThread owner{shared.memory, mpcabi::test::ParentTokenRole, access};
        EXPECT_FALSE(owner.failed());
        // Opens the token mutex with SYNCHRONIZE only.
        watch = mpcabi::os::PeerWatch{shared.memory, mpcabi::test::ParentTokenRole};
        EXPECT_TRUE(watch.isAlive());
    }
    // Takes the released mutex and releases it again through the SYNCHRONIZE-only handle.
    EXPECT_FALSE(watch.isAlive());
    // A new owner opens the existing mutex with SYNCHRONIZE only, and gets it only if the watch released it.
    TokenOwnerThread next{shared.memory, mpcabi::test::ParentTokenRole};
    EXPECT_FALSE(next.failed());
    EXPECT_TRUE(watch.isAlive());
}
#endif
