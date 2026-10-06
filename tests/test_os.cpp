#include <atomic>
#include <chrono>
#include <gtest/gtest.h>
#include <mpcabi/os.hpp>
#include <mpcabi/os/virtual_memory.hpp>
#include <string>
#include <thread>

TEST(Os, SharedMemoryMapsBytes)
{
    const std::string name =
        "mpcabi_os_test_" +
        std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    mpcabi::os::SharedMemory memory = mpcabi::os::SharedMemory::createOrOpen(name, 128U);
    EXPECT_TRUE(memory.valid());
    unsigned char* const data = static_cast<unsigned char*>(memory.data());
    data[0] = 17U;
    EXPECT_EQ(static_cast<int>(data[0]), 17);
}

TEST(Os, ManualResetEventUnblocks)
{
    mpcabi::os::ManualResetEvent event{false};
    bool done = false;
    std::thread thread{[&event, &done]()
                       {
                           event.wait();
                           done = true;
                       }};
    event.set();
    thread.join();
    EXPECT_TRUE(done);
}

TEST(Os, SharedMemoryReopensSameObject)
{
    const std::string name =
        "mpcabi_os_reopen_" +
        std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    mpcabi::os::SharedMemory writer = mpcabi::os::SharedMemory::createOrOpen(name, 128U);
    mpcabi::os::SharedMemory reader = mpcabi::os::SharedMemory::createOrOpen(name, 128U);
    auto* const writerData = static_cast<unsigned char*>(writer.data());
    auto* const readerData = static_cast<unsigned char*>(reader.data());
    writerData[7] = 99U;
    EXPECT_EQ(static_cast<int>(readerData[7]), 99);
}

TEST(Os, SharedMemoryMoveTransfersOwnership)
{
    const std::string name =
        "mpcabi_os_move_" +
        std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    mpcabi::os::SharedMemory original = mpcabi::os::SharedMemory::createOrOpen(name, 128U);
    mpcabi::os::SharedMemory moved{std::move(original)};
    EXPECT_FALSE(original.valid()); // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
    EXPECT_TRUE(moved.valid());
}

TEST(Os, VirtualAddressWindowReservesAndMoves)
{
    mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserve(8192U);
    EXPECT_TRUE(window.valid());
    EXPECT_TRUE(window.base() != nullptr);
    EXPECT_EQ(window.size(), 8192U);
    mpcabi::os::VirtualAddressWindow moved{std::move(window)};
    EXPECT_FALSE(window.valid()); // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
    EXPECT_TRUE(moved.valid());
}

TEST(Os, VirtualAddressWindowReserveAtRejectsOccupiedAddress)
{
    mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserve(8192U);
    EXPECT_TRUE(window.valid());
    EXPECT_THROW(static_cast<void>(mpcabi::os::VirtualAddressWindow::reserveAt(window.base(), window.size())),
                 mpcabi::os::Error);
    EXPECT_TRUE(window.valid());
}

TEST(Os, ManualResetEventResetBlocksUntilSetAgain)
{
    mpcabi::os::ManualResetEvent event{true};
    event.reset();
    std::atomic<int> completed{0};
    std::thread thread{[&event, &completed]()
                       {
                           event.wait();
                           completed.store(1, std::memory_order_release);
                       }};
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    EXPECT_EQ(completed.load(std::memory_order_acquire), 0);
    event.set();
    thread.join();
    EXPECT_EQ(completed.load(std::memory_order_acquire), 1);
}

TEST(Os, RejectsInvalidSharedMemoryNames)
{
    EXPECT_THROW(mpcabi::os::SharedMemory::createOrOpen("invalid/name", 128U), mpcabi::os::Error);
    EXPECT_THROW(mpcabi::os::SharedMemory::createOrOpen("", 128U), mpcabi::os::Error);
}

TEST(Os, SharedMemorySeparatesCreateNewFromOpenExisting)
{
    const std::string name =
        "mpcabi_os_create_open_" +
        std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    {
        mpcabi::os::SharedMemory owner = mpcabi::os::SharedMemory::createNew(name, 128U);
        mpcabi::os::SharedMemory reader = mpcabi::os::SharedMemory::openExisting(name, 128U);
        auto* const ownerData = static_cast<unsigned char*>(owner.data());
        auto* const readerData = static_cast<unsigned char*>(reader.data());
        ownerData[3] = 42U;
        EXPECT_EQ(static_cast<int>(readerData[3]), 42);
        EXPECT_THROW(mpcabi::os::SharedMemory::createNew(name, 128U), mpcabi::os::Error);
    }
    EXPECT_THROW(mpcabi::os::SharedMemory::openExisting(name, 128U), mpcabi::os::Error);
}

TEST(Os, SharedMemoryOpenExistingRejectsSizeMismatch)
{
    const std::string name =
        "mpcabi_os_size_mismatch_" +
        std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    mpcabi::os::SharedMemory owner = mpcabi::os::SharedMemory::createNew(name, 128U);
    EXPECT_THROW(mpcabi::os::SharedMemory::openExisting(name, 256U), mpcabi::os::Error);
}
