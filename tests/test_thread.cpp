#include <atomic>
#include <chrono>
#include <gtest/gtest.h>
#include <mpcabi/thread.hpp>
#include <mpcabi/thread/detail/shared_sync_initialization.hpp>
#include <mpcabi/thread/shared_sync.hpp>
#include <thread>

TEST(Thread, ProvidesStableDefaultThreadContext)
{
    mpcabi::thread::ThreadContext& first = mpcabi::thread::currentThreadContext();
    mpcabi::thread::ThreadContext& second = mpcabi::thread::currentThreadContext();
    EXPECT_EQ(first.logicalThreadId(), second.logicalThreadId());
}

TEST(Thread, AllowsExplicitThreadContextOverride)
{
    mpcabi::thread::ThreadContext explicitContext{901U};
    mpcabi::thread::setCurrentThreadContext(&explicitContext);
    EXPECT_EQ(mpcabi::thread::currentThreadContext().logicalThreadId(), 901U);
    mpcabi::thread::setCurrentThreadContext(nullptr);
}

TEST(Thread, SharedPriorityMutexWorksWithStdLockGuard)
{
    mpcabi::thread::SharedPriorityMutexWord word{};
    mpcabi::thread::initializeSharedPriorityMutex(word, "mpcabi.thread.mutex");
    mpcabi::thread::SharedPriorityMutexRef mutex{word};
    int value = 0;
    {
        mpcabi::thread::SharedPriorityMutexGuard guard{mutex};
        value = 42;
    }
    EXPECT_EQ(value, 42);
}

TEST(Thread, SharedEventRefUnblocksWaiter)
{
    mpcabi::thread::SharedEventWord word{};
    mpcabi::thread::initializeSharedEvent(word, "mpcabi.thread.event", false);
    mpcabi::thread::SharedEventRef event{word};
    bool completed = false;
    std::thread waiter{[&event, &completed]()
                       {
                           event.wait();
                           completed = true;
                       }};
    event.set();
    waiter.join();
    EXPECT_TRUE(completed);
}

TEST(Thread, SharedConditionVariableRefUnblocksWaiter)
{
    mpcabi::thread::SharedPriorityMutexWord mutexWord{};
    mpcabi::thread::SharedConditionVariableWord conditionWord{};
    mpcabi::thread::initializeSharedPriorityMutex(mutexWord, "mpcabi.thread.condition.mutex");
    mpcabi::thread::initializeSharedConditionVariable(conditionWord, "mpcabi.thread.condition");
    mpcabi::thread::SharedPriorityMutexRef mutex{mutexWord};
    mpcabi::thread::SharedConditionVariableRef condition{conditionWord};
    bool ready = false;
    std::thread waiter{[&mutex, &condition, &ready]()
                       {
                           mutex.lock();
                           while (!ready)
                           {
                               condition.wait(mutex);
                           }
                           mutex.unlock();
                       }};
    mutex.lock();
    ready = true;
    condition.notifyOne();
    mutex.unlock();
    waiter.join();
    EXPECT_TRUE(ready);
}

TEST(Thread, SharedConditionVariableRefNotifyAllUnblocksAllWaiters)
{
    mpcabi::thread::SharedPriorityMutexWord mutexWord{};
    mpcabi::thread::SharedConditionVariableWord conditionWord{};
    mpcabi::thread::initializeSharedPriorityMutex(mutexWord, "mpcabi.thread.notify_all.mutex");
    mpcabi::thread::initializeSharedConditionVariable(conditionWord, "mpcabi.thread.notify_all.condition");
    mpcabi::thread::SharedPriorityMutexRef mutex{mutexWord};
    mpcabi::thread::SharedConditionVariableRef condition{conditionWord};
    bool ready = false;
    std::atomic<int> completed{0};
    auto waiterFunction = [&mutex, &condition, &ready, &completed]()
    {
        mutex.lock();
        while (!ready)
        {
            condition.wait(mutex);
        }
        mutex.unlock();
        completed.fetch_add(1, std::memory_order_acq_rel);
    };
    std::thread waiter0{waiterFunction};
    std::thread waiter1{waiterFunction};
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    mutex.lock();
    ready = true;
    condition.notifyAll();
    mutex.unlock();
    waiter0.join();
    waiter1.join();
    EXPECT_EQ(completed.load(std::memory_order_acquire), 2);
}

TEST(Thread, SharedEventResetRequiresSecondSet)
{
    mpcabi::thread::SharedEventWord word{};
    mpcabi::thread::initializeSharedEvent(word, "mpcabi.thread.event.reset", true);
    mpcabi::thread::SharedEventRef event{word};
    event.reset();
    std::atomic<int> completed{0};
    std::thread waiter{[&event, &completed]()
                       {
                           event.wait();
                           completed.store(1, std::memory_order_release);
                       }};
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    EXPECT_EQ(completed.load(std::memory_order_acquire), 0);
    event.set();
    waiter.join();
    EXPECT_EQ(completed.load(std::memory_order_acquire), 1);
}

TEST(Thread, SharedPriorityMutexReportsPriorityInheritanceProtocol)
{
    mpcabi::thread::SharedPriorityMutexWord word{};
    mpcabi::thread::initializeSharedPriorityMutex(word, "mpcabi.thread.priority.protocol");
    mpcabi::thread::SharedPriorityMutexRef mutex{word};
    EXPECT_TRUE(mutex.protocol() == mpcabi::thread::SharedPriorityProtocol::PriorityInheritance);
}

TEST(Thread, SharedConditionVariableNotifyOneWakesOneWaiter)
{
    mpcabi::thread::SharedPriorityMutexWord mutexWord{};
    mpcabi::thread::SharedConditionVariableWord conditionWord{};
    mpcabi::thread::initializeSharedPriorityMutex(mutexWord, "mpcabi.thread.notify_one.mutex");
    mpcabi::thread::initializeSharedConditionVariable(conditionWord, "mpcabi.thread.notify_one.condition");
    mpcabi::thread::SharedPriorityMutexRef mutex{mutexWord};
    mpcabi::thread::SharedConditionVariableRef condition{conditionWord};
    bool ready = false;
    std::atomic<int> completed{0};
    auto waiterFunction = [&mutex, &condition, &ready, &completed]()
    {
        mutex.lock();
        while (!ready)
        {
            condition.wait(mutex);
        }
        mutex.unlock();
        completed.fetch_add(1, std::memory_order_acq_rel);
    };
    std::thread waiter0{waiterFunction};
    std::thread waiter1{waiterFunction};
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    mutex.lock();
    ready = true;
    condition.notifyOne();
    mutex.unlock();
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    EXPECT_EQ(completed.load(std::memory_order_acquire), 1);
    mutex.lock();
    condition.notifyAll();
    mutex.unlock();
    waiter0.join();
    waiter1.join();
    EXPECT_EQ(completed.load(std::memory_order_acquire), 2);
}

TEST(Thread, SharedEventWaitForIgnoresNotificationsUntilPredicateOrTimeout)
{
    mpcabi::thread::SharedEventWord word{};
    mpcabi::thread::initializeSharedEvent(word, "mpcabi.thread.event.predicate_timeout", false);
    mpcabi::thread::SharedEventRef event{word};
    mpcabi::thread::SharedConditionVariableRef condition{word.condition};
    std::atomic<bool> stop{false};
    std::thread notifier{[&condition, &stop]()
                         {
                             while (!stop.load(std::memory_order_acquire))
                             {
                                 std::this_thread::sleep_for(std::chrono::milliseconds{10});
                                 condition.notifyAll();
                             }
                         }};

    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    const bool signaled = event.waitFor(80U);
    const std::chrono::milliseconds elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    stop.store(true, std::memory_order_release);
    notifier.join();

    EXPECT_FALSE(signaled);
    EXPECT_TRUE(elapsed >= std::chrono::milliseconds{50});
}


TEST(Thread, FailedSharedSyncInitializerCanBeRetriedByWaitingContender)
{
    using State = mpcabi::thread::detail::SharedSyncInitializationState;
    std::atomic<std::uint32_t> initialized{
        mpcabi::thread::detail::sharedSyncInitializationStateValue(State::Initializing)};
    std::atomic<bool> acquired{false};

    std::thread contender{[&initialized, &acquired]()
                          {
                              acquired.store(mpcabi::thread::detail::beginSharedSyncInitialization(initialized),
                                             std::memory_order_release);
                          }};
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    mpcabi::thread::detail::publishSharedSyncUninitialized(initialized);
    contender.join();

    EXPECT_TRUE(acquired.load(std::memory_order_acquire));
    mpcabi::thread::detail::publishSharedSyncInitialized(initialized);
}
