#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <mpcabi/detail/address.hpp>
#include <mpcabi/os.hpp>
#include <mpcabi/os/detail/publication.hpp>
#include <mpcabi/os/virtual_memory.hpp>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fstream>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#endif

namespace
{
    /// Larger than one page on every supported platform, so page rounding never hides a size.
    constexpr std::size_t PageBytes = 65536U;

    std::string uniqueObjectName(const char* const prefix)
    {
        return std::string{prefix} + "_" +
               std::to_string(
                   static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
                   1000000000ULL);
    }

    /// What an os::Error carried; `thrown` is false when the action threw nothing.
    struct CaughtError final
    {
        bool thrown;
        mpcabi::os::ErrorKind kind;
        int nativeCode;
        std::string message;
    };

    template <typename TAction>
    CaughtError catchOsError(TAction&& action)
    {
        try
        {
            action();
        }
        catch (const mpcabi::os::Error& error)
        {
            return CaughtError{true, error.kind(), error.nativeCode(), error.what()};
        }
        return CaughtError{false, mpcabi::os::ErrorKind::Other, 0, std::string{}};
    }
} // namespace

TEST(Os, ErrorsCarryAKindAndTheNativeCode)
{
    const mpcabi::os::Error plain{"plain"};
    EXPECT_TRUE(plain.kind() == mpcabi::os::ErrorKind::Other);
    EXPECT_EQ(plain.nativeCode(), 0);

    const std::string name = uniqueObjectName("mpcabi_os_kinds");
    const CaughtError missing =
        catchOsError([&name]() { static_cast<void>(mpcabi::os::SharedMemory::openExisting(name)); });
    EXPECT_TRUE(missing.thrown);
    EXPECT_TRUE(missing.kind == mpcabi::os::ErrorKind::NotFound);
    // The message names the call and the error number.
#if defined(_WIN32)
    EXPECT_EQ(missing.nativeCode, static_cast<int>(ERROR_FILE_NOT_FOUND));
    EXPECT_TRUE(missing.message == "OpenFileMappingA failed with error " + std::to_string(ERROR_FILE_NOT_FOUND));
#else
    EXPECT_EQ(missing.nativeCode, ENOENT);
    EXPECT_TRUE(missing.message == "shm_open open failed: " + std::string{std::strerror(ENOENT)} + " (errno " +
                                       std::to_string(ENOENT) + ")");
#endif

    const mpcabi::os::SharedMemory owner = mpcabi::os::SharedMemory::createNew(name, PageBytes);
    const CaughtError duplicate =
        catchOsError([&name]() { static_cast<void>(mpcabi::os::SharedMemory::createNew(name, PageBytes)); });
    EXPECT_TRUE(duplicate.kind == mpcabi::os::ErrorKind::AlreadyExists);
    EXPECT_TRUE(duplicate.message == "shared memory object already exists");
#if defined(_WIN32)
    EXPECT_EQ(duplicate.nativeCode, static_cast<int>(ERROR_ALREADY_EXISTS));
#else
    EXPECT_EQ(duplicate.nativeCode, EEXIST);
#endif

    const CaughtError badName =
        catchOsError([]() { static_cast<void>(mpcabi::os::SharedMemory::createNew("bad/name", PageBytes)); });
    EXPECT_TRUE(badName.kind == mpcabi::os::ErrorKind::InvalidName);
    const CaughtError noSize =
        catchOsError([&name]() { static_cast<void>(mpcabi::os::SharedMemory::createNew(name + "_empty", 0U)); });
    EXPECT_TRUE(noSize.kind == mpcabi::os::ErrorKind::InvalidArgument);
    const CaughtError tooSmall =
        catchOsError([&name]() { static_cast<void>(mpcabi::os::SharedMemory::openExisting(name, 2U * PageBytes)); });
    EXPECT_TRUE(tooSmall.kind == mpcabi::os::ErrorKind::SizeMismatch);
    // Also over a reserved range, where Windows refuses the view with ERROR_ACCESS_DENIED.
    mpcabi::os::VirtualAddressWindow range = mpcabi::os::VirtualAddressWindow::reserve(2U * PageBytes);
    void* const rangeBase = range.base();
    const CaughtError tooSmallAt =
        catchOsError([&name, rangeBase]()
                     { static_cast<void>(mpcabi::os::SharedMemory::openExistingAt(name, 2U * PageBytes, rangeBase)); });
    EXPECT_TRUE(tooSmallAt.kind == mpcabi::os::ErrorKind::SizeMismatch);

    mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserve(PageBytes);
    void* const taken = window.base();
    const CaughtError conflict =
        catchOsError([taken]() { static_cast<void>(mpcabi::os::VirtualAddressWindow::reserveAt(taken, PageBytes)); });
    EXPECT_TRUE(conflict.kind == mpcabi::os::ErrorKind::AddressUnavailable);
    EXPECT_TRUE(conflict.nativeCode != 0);

#if defined(_WIN32)
    // CreateFileMappingA asks for full access to an existing section, which this DACL refuses even to this account.
    const std::string restricted = uniqueObjectName("mpcabi_os_kinds_restricted");
    mpcabi::os::SharedMemoryOptions options{};
    options.access.windowsSecurityDescriptor = "D:P";
    const mpcabi::os::SharedMemory restrictedOwner =
        mpcabi::os::SharedMemory::createNew(restricted, PageBytes, options);
    const CaughtError refused = catchOsError(
        [&restricted]() { static_cast<void>(mpcabi::os::SharedMemory::createNew(restricted, PageBytes)); });
    EXPECT_TRUE(refused.kind == mpcabi::os::ErrorKind::AlreadyExists);
    EXPECT_EQ(refused.nativeCode, static_cast<int>(ERROR_ALREADY_EXISTS));
#endif
}

TEST(Os, SharedMemoryMapsBytes)
{
    const std::string name =
        "mpcabi_os_test_" +
        std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
                       1000000000ULL);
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
        std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
                       1000000000ULL);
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
        std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
                       1000000000ULL);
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
        std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
                       1000000000ULL);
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

TEST(Os, SharedMemoryOpenExistingMapsTheWholeObjectAndRejectsSmallerOnes)
{
    const std::string name = uniqueObjectName("mpcabi_os_whole");
    mpcabi::os::SharedMemory owner = mpcabi::os::SharedMemory::createNew(name, 2U * PageBytes);
    EXPECT_EQ(owner.size(), 2U * PageBytes);
    static_cast<unsigned char*>(owner.data())[(2U * PageBytes) - 1U] = 61U;

    mpcabi::os::SharedMemory whole = mpcabi::os::SharedMemory::openExisting(name);
    EXPECT_EQ(whole.size(), 2U * PageBytes);
    EXPECT_EQ(static_cast<int>(static_cast<const unsigned char*>(whole.data())[(2U * PageBytes) - 1U]), 61);
    EXPECT_TRUE(std::string{whole.name()} == name);
    EXPECT_FALSE(whole.ownsName());

    mpcabi::os::SharedMemory atLeast = mpcabi::os::SharedMemory::openExisting(name, PageBytes);
    EXPECT_EQ(atLeast.size(), 2U * PageBytes);
    EXPECT_THROW(mpcabi::os::SharedMemory::openExisting(name, 3U * PageBytes), mpcabi::os::Error);
}

TEST(Os, SharedMemoryUnlinkNameKeepsTheMapping)
{
    const std::string name = uniqueObjectName("mpcabi_os_unlink");
    mpcabi::os::SharedMemory owner = mpcabi::os::SharedMemory::createNew(name, PageBytes);
    EXPECT_TRUE(owner.ownsName());
    mpcabi::os::SharedMemory reader = mpcabi::os::SharedMemory::openExisting(name);
    owner.unlinkName();
    EXPECT_FALSE(owner.ownsName());
    static_cast<unsigned char*>(owner.data())[7] = 19U;
    EXPECT_EQ(static_cast<int>(static_cast<const unsigned char*>(reader.data())[7]), 19);
#if defined(_WIN32)
    // A section name lives as long as a handle to the section.
    EXPECT_TRUE(mpcabi::os::SharedMemory::openExisting(name).valid());
#else
    EXPECT_THROW(mpcabi::os::SharedMemory::openExisting(name), mpcabi::os::Error);
    // The name is free again, and destroying the first owner must not remove the new object.
    mpcabi::os::SharedMemory replacement = mpcabi::os::SharedMemory::createNew(name, PageBytes);
    owner = mpcabi::os::SharedMemory{};
    EXPECT_TRUE(mpcabi::os::SharedMemory::openExisting(name).valid());
#endif
}

TEST(Os, SharedMemoryKeepsTheDescriptorOnlyWhenAsked)
{
    const std::string name = uniqueObjectName("mpcabi_os_descriptor");
    mpcabi::os::SharedMemory closed = mpcabi::os::SharedMemory::createNew(name, PageBytes);
    EXPECT_TRUE(closed.nativeDescriptor() == -1);
    mpcabi::os::SharedMemoryOptions options{};
    options.keepDescriptor = true;
    mpcabi::os::SharedMemory kept = mpcabi::os::SharedMemory::openExisting(name, options);
#if defined(_WIN32)
    EXPECT_TRUE(kept.nativeDescriptor() == -1);
#else
    EXPECT_TRUE(kept.nativeDescriptor() >= 0);
    struct stat status
    {
    };
    EXPECT_EQ(::fstat(static_cast<int>(kept.nativeDescriptor()), &status), 0);
    EXPECT_EQ(static_cast<unsigned long long>(status.st_size), static_cast<unsigned long long>(PageBytes));
#endif
}

TEST(Os, SharedMemoryAppliesObjectPermissions)
{
    const std::string name = uniqueObjectName("mpcabi_os_permissions");
    mpcabi::os::SharedMemoryOptions options{};
#if defined(_WIN32)
    // The owner (this account) may only map views: no READ_CONTROL, WRITE_DAC, WRITE_OWNER or DELETE.
    options.access.windowsSecurityDescriptor = "D:P(A;;0x00000006;;;OW)";
    mpcabi::os::SharedMemory owner = mpcabi::os::SharedMemory::createNew(name, PageBytes, options);
    EXPECT_TRUE(mpcabi::os::SharedMemory::openExisting(name).valid());
    const mpcabi::os::SharedMemory opened = mpcabi::os::SharedMemory::createOrOpen(name, PageBytes);
    EXPECT_FALSE(opened.ownsName());
    // A full-access open is refused, so the descriptor was applied.
    EXPECT_TRUE(::OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, ("Local\\" + name).c_str()) == nullptr);
    options.access.windowsSecurityDescriptor = "not an SDDL string";
    EXPECT_THROW(mpcabi::os::SharedMemory::createNew(name + "_bad", PageBytes, options), mpcabi::os::Error);
#else
    options.access.posixMode = 0640U;
    mpcabi::os::SharedMemory owner = mpcabi::os::SharedMemory::createNew(name, PageBytes, options);
    options.keepDescriptor = true;
    mpcabi::os::SharedMemory reader = mpcabi::os::SharedMemory::openExisting(name, options);
    struct stat status
    {
    };
    EXPECT_EQ(::fstat(static_cast<int>(reader.nativeDescriptor()), &status), 0);
    EXPECT_EQ(static_cast<unsigned int>(status.st_mode & 0777U), 0640U);
#endif
}

#if defined(_WIN32)
namespace
{
    /// Message of the os::Error that SharedMemory::createNew throws for `name`; empty when it creates the object.
    std::string createNewError(const std::string& name)
    {
        try
        {
            static_cast<void>(mpcabi::os::SharedMemory::createNew(name, PageBytes));
        }
        catch (const mpcabi::os::Error& error)
        {
            return error.what();
        }
        return std::string{};
    }
} // namespace

TEST(Os, SharedMemoryCreateNewReportsATakenNameWhateverItsDacl)
{
    const std::string open = uniqueObjectName("mpcabi_os_taken_open");
    const mpcabi::os::SharedMemory openOwner = mpcabi::os::SharedMemory::createNew(open, PageBytes);
    const std::string expected = createNewError(open);
    EXPECT_TRUE(expected == "shared memory object already exists");
    // CreateFileMappingA asks for full access to an existing section. The first DACL grants this account only map
    // read and write, the second nothing at all.
    for (const char* const sddl : {"D:P(A;;0x00000006;;;OW)", "D:P"})
    {
        const std::string name = uniqueObjectName("mpcabi_os_taken_restricted");
        mpcabi::os::SharedMemoryOptions options{};
        options.access.windowsSecurityDescriptor = sddl;
        const mpcabi::os::SharedMemory owner = mpcabi::os::SharedMemory::createNew(name, PageBytes, options);
        EXPECT_TRUE(::OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, ("Local\\" + name).c_str()) == nullptr);
        EXPECT_TRUE(createNewError(name) == expected);
    }
}
#endif

TEST(Os, SharedMemoryCreationThatCannotBeBackedFailsCleanly)
{
    const std::string name = uniqueObjectName("mpcabi_os_too_large");
#if defined(_WIN32)
    const std::size_t size = static_cast<std::size_t>(1ULL << 46U);
#else
    struct statvfs status
    {
    };
    EXPECT_EQ(::statvfs("/dev/shm", &status), 0);
    const std::size_t size = 2U * static_cast<std::size_t>(status.f_blocks) * static_cast<std::size_t>(status.f_frsize);
#endif
    bool failed = false;
    try
    {
        mpcabi::os::SharedMemory memory = mpcabi::os::SharedMemory::createNew(name, size);
    }
    catch (const mpcabi::os::Error&)
    {
        failed = true;
    }
    EXPECT_TRUE(failed);
    EXPECT_THROW(mpcabi::os::SharedMemory::openExisting(name), mpcabi::os::Error);
}

TEST(Os, ObjectNamesAreRejectedAtTheConfiguredLimitInsteadOfCut)
{
    const std::string base =
        "mpcabi_os_name_limit_" +
        std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()) %
                       1000000000ULL);
    const std::string longest = base + std::string(mpcabi::os::MaxObjectNameBytes - 1U - base.size(), 'n');
    EXPECT_TRUE(mpcabi::os::isValidObjectName(longest.c_str()));
    EXPECT_FALSE(mpcabi::os::isValidObjectName((longest + "n").c_str()));
    const std::string longestShared = base + std::string(mpcabi::os::MaxSharedObjectNameBytes - 1U - base.size(), 's');
    const std::string tooLong = longestShared + "s";
    EXPECT_TRUE(mpcabi::os::isValidSharedObjectName(longestShared.c_str()));
    EXPECT_FALSE(mpcabi::os::isValidSharedObjectName(tooLong.c_str()));
    EXPECT_THROW(mpcabi::os::SharedMemory::createNew(tooLong, 128U), mpcabi::os::Error);
    mpcabi::os::SharedMemory memory = mpcabi::os::SharedMemory::createNew(longest, 128U);
    EXPECT_TRUE(memory.valid());
    mpcabi::os::SharedMemory reopened = mpcabi::os::SharedMemory::openExisting(longest, 128U);
    static_cast<unsigned char*>(memory.data())[5] = 23U;
    EXPECT_EQ(static_cast<int>(static_cast<const unsigned char*>(reopened.data())[5]), 23);
}

TEST(Os, FullLengthEndpointPlusDerivedSuffixNamesSharedAndKernelObjects)
{
    // Derived objects are named "<endpoint>.<nonce16hex>.<kind><serial>" for any valid endpoint.
    const std::string base = uniqueObjectName("mpcabi_os_derived");
    const std::string endpoint = base + std::string(mpcabi::os::MaxObjectNameBytes - 1U - base.size(), 'e');
    EXPECT_TRUE(mpcabi::os::isValidObjectName(endpoint.c_str()));
    const std::string derived = endpoint + ".0123456789abcdef.k4294967295";
    EXPECT_EQ(derived.size(), endpoint.size() + mpcabi::os::MaxDerivedNameSuffixLength);

    mpcabi::os::SharedMemoryOptions options{};
    options.keepDescriptor = true;
    mpcabi::os::SharedMemory owner = mpcabi::os::SharedMemory::createNew(derived, PageBytes, options);
    EXPECT_TRUE(std::string{owner.name()} == derived);
    mpcabi::os::SharedMemory peer = mpcabi::os::SharedMemory::openExisting(derived, PageBytes, options);
    static_cast<unsigned char*>(owner.data())[9] = 31U;
    EXPECT_EQ(static_cast<int>(static_cast<const unsigned char*>(peer.data())[9]), 31);

    // On Windows the token is a mutex named "Local\<derived>.lv1", which the watch opens by the same name.
    const mpcabi::os::LivenessToken token{owner, 1U};
    EXPECT_TRUE(token.valid());
    mpcabi::os::PeerWatch watch{peer, 1U};
#if defined(_WIN32)
    // Opening the mutex is the check: Windows forbids the probe on the thread that owns the token.
    static_cast<void>(watch);
#else
    EXPECT_TRUE(watch.isAlive());
#endif
}

TEST(Os, WindowGranulesMapOutOfOrderAndAreReleasedOnClose)
{
    constexpr std::size_t granule = PageBytes;
    const std::string name = uniqueObjectName("mpcabi_os_granules");
    mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserve(4U * granule, granule);
    auto* const base = static_cast<unsigned char*>(window.base());
#if defined(_WIN32)
    // Every granule is a placeholder of its own.
    for (std::size_t index = 0U; index < 4U; ++index)
    {
        MEMORY_BASIC_INFORMATION information{};
        EXPECT_TRUE(::VirtualQuery(base + (index * granule), &information, sizeof(information)) != 0U);
        EXPECT_TRUE(information.AllocationBase == base + (index * granule));
        EXPECT_EQ(information.RegionSize, granule);
    }
#endif
    {
        mpcabi::os::SharedMemory third =
            mpcabi::os::SharedMemory::createNewAt(name + "_3", granule, base + (3U * granule));
        mpcabi::os::SharedMemory first = mpcabi::os::SharedMemory::createNewAt(name + "_1", granule, base + granule);
        EXPECT_TRUE(third.data() == base + (3U * granule));
        EXPECT_TRUE(first.data() == base + granule);
        static_cast<unsigned char*>(third.data())[granule - 1U] = 3U;
        const mpcabi::os::SharedMemory reader = mpcabi::os::SharedMemory::openExisting(name + "_3");
        EXPECT_EQ(static_cast<int>(static_cast<const unsigned char*>(reader.data())[granule - 1U]), 3);
    }
    window = mpcabi::os::VirtualAddressWindow{};
    // The whole range was released, so it can be reserved again.
    mpcabi::os::VirtualAddressWindow again = mpcabi::os::VirtualAddressWindow::reserveAt(base, 4U * granule, granule);
    EXPECT_TRUE(again.base() == base);
}

#if defined(_WIN32)
TEST(Os, InteriorRangeOfAnUnsplitWindowMaps)
{
    const std::string name = uniqueObjectName("mpcabi_os_interior");
    mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserve(4U * PageBytes);
    auto* const base = static_cast<unsigned char*>(window.base());
    {
        // Inside the one placeholder: a head and a tail are split off.
        mpcabi::os::SharedMemory interior =
            mpcabi::os::SharedMemory::createNewAt(name + "_2", PageBytes, base + (2U * PageBytes));
        // The tail of the placeholder that is left at the base: only a head is split off.
        mpcabi::os::SharedMemory tail = mpcabi::os::SharedMemory::createNewAt(name + "_1", PageBytes, base + PageBytes);
        // Exact placeholders.
        mpcabi::os::SharedMemory last =
            mpcabi::os::SharedMemory::createNewAt(name + "_3", PageBytes, base + (3U * PageBytes));
        mpcabi::os::SharedMemory head = mpcabi::os::SharedMemory::openExistingAt(name + "_2", PageBytes, base);
        EXPECT_TRUE(interior.data() == base + (2U * PageBytes));
        EXPECT_TRUE(tail.data() == base + PageBytes);
        EXPECT_TRUE(last.data() == base + (3U * PageBytes));
        EXPECT_TRUE(head.data() == base);
        static_cast<unsigned char*>(interior.data())[11] = 47U;
        EXPECT_EQ(static_cast<int>(static_cast<const unsigned char*>(head.data())[11]), 47);
    }
    window = mpcabi::os::VirtualAddressWindow{};
    mpcabi::os::VirtualAddressWindow again = mpcabi::os::VirtualAddressWindow::reserveAt(base, 4U * PageBytes);
    EXPECT_TRUE(again.base() == base);
}

TEST(Os, ConcurrentInteriorMappingsOfAnUnsplitWindow)
{
    // The threads split one placeholder at the same time. Without the split lock a thread can find the placeholder
    // split under it and fail; four threads make that visible more often than two.
    constexpr std::size_t threadCount = 4U;
    const std::string name = uniqueObjectName("mpcabi_os_concurrent_split");
    std::vector<mpcabi::os::SharedMemory> objects{};
    objects.reserve(threadCount);
    for (std::size_t index = 0U; index < threadCount; ++index)
    {
        objects.push_back(mpcabi::os::SharedMemory::createNew(name + "_" + std::to_string(index), PageBytes));
    }
    for (std::size_t round = 0U; round < 8U; ++round)
    {
        // Interior ranges only: one page on each side stays unmapped.
        mpcabi::os::VirtualAddressWindow window =
            mpcabi::os::VirtualAddressWindow::reserve((threadCount + 2U) * PageBytes);
        auto* const base = static_cast<unsigned char*>(window.base());
        std::atomic<bool> start{false};
        std::atomic<int> failures{0};
        std::vector<mpcabi::os::SharedMemory> views(threadCount);
        std::vector<std::thread> threads{};
        threads.reserve(threadCount);
        for (std::size_t index = 0U; index < threadCount; ++index)
        {
            threads.emplace_back(
                [&start, &failures, &views, &name, base, index]()
                {
                    while (!start.load(std::memory_order_acquire))
                    {
                        std::this_thread::yield();
                    }
                    try
                    {
                        views[index] = mpcabi::os::SharedMemory::openExistingAt(
                            name + "_" + std::to_string(index), PageBytes, base + ((index + 1U) * PageBytes));
                    }
                    catch (...)
                    {
                        failures.fetch_add(1, std::memory_order_acq_rel);
                    }
                });
        }
        start.store(true, std::memory_order_release);
        for (std::thread& thread : threads)
        {
            thread.join();
        }
        EXPECT_EQ(failures.load(std::memory_order_acquire), 0);
        for (std::size_t index = 0U; index < threadCount; ++index)
        {
            EXPECT_TRUE(views[index].data() == base + ((index + 1U) * PageBytes));
        }
    }
}
#endif

TEST(Os, LargeReservationIsNotChargedAgainstCommit)
{
#if SIZE_MAX > 0xFFFFFFFFU
    // More than the memory and swap of the test machines: refused if the reservation were charged.
    constexpr std::size_t bytes = static_cast<std::size_t>(64U) << 30U;
    const mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserve(bytes);
    EXPECT_TRUE(window.valid());
    EXPECT_EQ(window.size(), bytes);
#endif
}

#if !defined(_WIN32)
namespace
{
    /// True when part of [address, address + bytes) is mapped: MAP_FIXED_NOREPLACE refuses such a range with EEXIST.
    bool rangeIsMapped(void* const address, const std::size_t bytes)
    {
#if defined(MAP_FIXED_NOREPLACE)
        void* const probe = ::mmap(address, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (probe == MAP_FAILED)
        {
            if (errno == EEXIST)
            {
                return true;
            }
            throw std::runtime_error{"MAP_FIXED_NOREPLACE probe failed"};
        }
        static_cast<void>(::munmap(probe, bytes));
        if (probe != address)
        {
            throw std::runtime_error{"this kernel ignores MAP_FIXED_NOREPLACE"};
        }
        return false;
#else
        static_cast<void>(address);
        static_cast<void>(bytes);
        throw std::runtime_error{"MAP_FIXED_NOREPLACE is not defined"};
#endif
    }

    /// Permissions ("rw-s", "---p", ...) of the /proc/self/maps line that holds `address`; empty when unmapped.
    std::string mappingPermissions(const void* const address)
    {
        const auto target = static_cast<unsigned long long>(mpcabi::detail::addressFromPointer(address));
        std::ifstream maps{"/proc/self/maps"};
        std::string range{};
        std::string permissions{};
        std::string rest{};
        while (maps >> range >> permissions)
        {
            std::getline(maps, rest);
            const std::size_t dash = range.find('-');
            const unsigned long long start = std::stoull(range.substr(0U, dash), nullptr, 16);
            const unsigned long long end = std::stoull(range.substr(dash + 1U), nullptr, 16);
            if ((start <= target) && (target < end))
            {
                return permissions;
            }
        }
        return std::string{};
    }
} // namespace
#endif

TEST(Os, ClosingAFixedMappingKeepsTheRangeReserved)
{
    const std::string name = uniqueObjectName("mpcabi_os_fixed_close");
    mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserve(2U * PageBytes);
    auto* const base = static_cast<unsigned char*>(window.base());
    {
        mpcabi::os::SharedMemory fixed = mpcabi::os::SharedMemory::createNewAt(name, PageBytes, base + PageBytes);
        EXPECT_TRUE(fixed.data() == base + PageBytes);
        static_cast<unsigned char*>(fixed.data())[0] = 5U;
    }
#if defined(_WIN32)
    MEMORY_BASIC_INFORMATION information{};
    EXPECT_TRUE(::VirtualQuery(base + PageBytes, &information, sizeof(information)) != 0U);
    EXPECT_TRUE(information.State == MEM_RESERVE);
    window = mpcabi::os::VirtualAddressWindow{};
    EXPECT_TRUE(::VirtualQuery(base + PageBytes, &information, sizeof(information)) != 0U);
    EXPECT_TRUE(information.State == MEM_FREE);
#else
    // The range still belongs to the window, so no other mapping can land there, and a touch faults on both backends.
    EXPECT_TRUE(rangeIsMapped(base + PageBytes, PageBytes));
    EXPECT_TRUE(mappingPermissions(base + PageBytes) == "---p");
    window = mpcabi::os::VirtualAddressWindow{};
    EXPECT_FALSE(rangeIsMapped(base + PageBytes, PageBytes));
#endif
}

namespace
{
    /// What an initializer saw of the object it filled.
    struct InitializerProbe final
    {
        const char* name;
        bool ran;
        std::size_t size;
        bool visibleInside;
        mpcabi::os::ErrorKind openKindInside;
    };

    /// Writes a marker, then tries to open the object by name while it is still being initialized.
    void probeVisibility(void* const data, const std::size_t size, void* const context)
    {
        auto* const probe = static_cast<InitializerProbe*>(context);
        probe->ran = true;
        probe->size = size;
        static_cast<unsigned char*>(data)[0] = 77U;
        const CaughtError open =
            catchOsError([probe]() { static_cast<void>(mpcabi::os::SharedMemory::openExisting(probe->name)); });
        probe->visibleInside = !open.thrown;
        probe->openKindInside = open.kind;
    }

    /// Thrown by failInitialization, so a test can tell it from an os::Error.
    class InitializerFailure final : public std::runtime_error
    {
      public:
        InitializerFailure() : std::runtime_error{"initializer failed"} {}
    };

    void failInitialization(void* const data, const std::size_t size, void* const context)
    {
        static_cast<void>(data);
        static_cast<void>(size);
        static_cast<void>(context);
        throw InitializerFailure{};
    }

#if !defined(_WIN32)
    /// Permission bits of /dev/shm/<name>, the object that shm_open finds.
    unsigned int objectMode(const std::string& name)
    {
        struct stat status
        {
        };
        if (::stat(("/dev/shm/" + name).c_str(), &status) != 0)
        {
            throw std::runtime_error{"stat of the shared memory object failed"};
        }
        return static_cast<unsigned int>(status.st_mode & 07777U);
    }

    /// Forces the named, non-atomic creation path while it lives.
    class NonAtomicPublication final
    {
      public:
        NonAtomicPublication() noexcept
        {
            mpcabi::os::detail::setPublicationModeForTest(mpcabi::os::detail::PublicationMode::NonAtomic);
        }

        ~NonAtomicPublication()
        {
            mpcabi::os::detail::setPublicationModeForTest(mpcabi::os::detail::PublicationMode::Automatic);
        }

        NonAtomicPublication(const NonAtomicPublication&) = delete;
        NonAtomicPublication& operator=(const NonAtomicPublication&) = delete;
    };
#endif
} // namespace

TEST(Os, CreatedObjectIsInvisibleUntilInitialized)
{
    const std::string name = uniqueObjectName("mpcabi_os_invisible");
    InitializerProbe probe{name.c_str(), false, 0U, true, mpcabi::os::ErrorKind::Other};
    mpcabi::os::SharedMemoryOptions options{};
    options.access.posixMode = 0640U;
    const mpcabi::os::SharedMemory owner =
        mpcabi::os::detail::createInitialized(name.c_str(), PageBytes, nullptr, options, &probeVisibility, &probe);
    EXPECT_TRUE(probe.ran);
    EXPECT_EQ(probe.size, PageBytes);
    EXPECT_TRUE(owner.ownsName());
    const mpcabi::os::SharedMemory opened = mpcabi::os::SharedMemory::openExisting(name);
    EXPECT_EQ(static_cast<int>(static_cast<const unsigned char*>(opened.data())[0]), 77);
    // A taken name is found before the initializer runs.
    InitializerProbe second{name.c_str(), false, 0U, false, mpcabi::os::ErrorKind::Other};
    const CaughtError taken = catchOsError(
        [&]()
        {
            static_cast<void>(mpcabi::os::detail::createInitialized(name.c_str(), PageBytes, nullptr, options,
                                                                    &probeVisibility, &second));
        });
    EXPECT_TRUE(taken.kind == mpcabi::os::ErrorKind::AlreadyExists);
    EXPECT_FALSE(second.ran);
#if defined(_WIN32)
    EXPECT_FALSE(mpcabi::os::detail::atomicPublicationAvailable());
    EXPECT_TRUE(probe.visibleInside);
#else
    // Linux with /proc and O_TMPFILE in /dev/shm, as on every supported system.
    EXPECT_TRUE(mpcabi::os::detail::atomicPublicationAvailable());
    EXPECT_FALSE(probe.visibleInside);
    EXPECT_TRUE(probe.openKindInside == mpcabi::os::ErrorKind::NotFound);
    EXPECT_EQ(objectMode(name), 0640U);
#endif
}

TEST(Os, FailedInitializerLeavesNoObject)
{
    const std::string name = uniqueObjectName("mpcabi_os_failed_init");
    EXPECT_THROW(static_cast<void>(mpcabi::os::detail::createInitialized(name.c_str(), PageBytes, nullptr, {},
                                                                         &failInitialization, nullptr)),
                 InitializerFailure);
    const CaughtError missing =
        catchOsError([&name]() { static_cast<void>(mpcabi::os::SharedMemory::openExisting(name)); });
    EXPECT_TRUE(missing.kind == mpcabi::os::ErrorKind::NotFound);
    const mpcabi::os::SharedMemory created = mpcabi::os::SharedMemory::createNew(name, PageBytes);
    EXPECT_TRUE(created.ownsName());

    // In a window, the range stays reserved and takes the next mapping.
    const std::string fixedName = name + "_fixed";
    mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserve(PageBytes);
    EXPECT_THROW(static_cast<void>(mpcabi::os::detail::createInitialized(fixedName.c_str(), PageBytes, window.base(),
                                                                         {}, &failInitialization, nullptr)),
                 InitializerFailure);
    const mpcabi::os::SharedMemory fixed = mpcabi::os::SharedMemory::createNewAt(fixedName, PageBytes, window.base());
    EXPECT_TRUE(fixed.data() == window.base());
}

#if !defined(_WIN32)
TEST(Os, NonAtomicPublicationFallbackStillCreatesAndOpens)
{
    const NonAtomicPublication forced{};
    EXPECT_FALSE(mpcabi::os::detail::atomicPublicationAvailable());
    const std::string name = uniqueObjectName("mpcabi_os_fallback");
    InitializerProbe probe{name.c_str(), false, 0U, false, mpcabi::os::ErrorKind::Other};
    mpcabi::os::SharedMemoryOptions options{};
    options.access.posixMode = 0640U;
    const mpcabi::os::SharedMemory owner =
        mpcabi::os::detail::createInitialized(name.c_str(), PageBytes, nullptr, options, &probeVisibility, &probe);
    EXPECT_TRUE(probe.ran);
    // The name exists while the object is built.
    EXPECT_TRUE(probe.visibleInside);
    EXPECT_EQ(objectMode(name), 0640U);
    const mpcabi::os::SharedMemory opened = mpcabi::os::SharedMemory::openExisting(name, PageBytes);
    EXPECT_EQ(static_cast<int>(static_cast<const unsigned char*>(opened.data())[0]), 77);

    const CaughtError duplicate =
        catchOsError([&name]() { static_cast<void>(mpcabi::os::SharedMemory::createNew(name, PageBytes)); });
    EXPECT_TRUE(duplicate.kind == mpcabi::os::ErrorKind::AlreadyExists);
    const mpcabi::os::SharedMemory existing = mpcabi::os::SharedMemory::createOrOpen(name, PageBytes);
    EXPECT_FALSE(existing.ownsName());

    mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserve(PageBytes);
    const mpcabi::os::SharedMemory fixed =
        mpcabi::os::SharedMemory::createNewAt(name + "_fixed", PageBytes, window.base());
    EXPECT_TRUE(fixed.data() == window.base());

    const std::string failed = name + "_failed";
    EXPECT_THROW(static_cast<void>(mpcabi::os::detail::createInitialized(failed.c_str(), PageBytes, nullptr, {},
                                                                         &failInitialization, nullptr)),
                 InitializerFailure);
    const CaughtError missing =
        catchOsError([&failed]() { static_cast<void>(mpcabi::os::SharedMemory::openExisting(failed)); });
    EXPECT_TRUE(missing.kind == mpcabi::os::ErrorKind::NotFound);
}
#endif

TEST(Os, ConcurrentCreateOrOpenAgreesOnOneObject)
{
    for (std::size_t round = 0U; round < 8U; ++round)
    {
        const std::string name = uniqueObjectName("mpcabi_os_race") + "_" + std::to_string(round);
        std::atomic<bool> start{false};
        std::atomic<int> failures{0};
        std::vector<mpcabi::os::SharedMemory> objects(2U);
        std::vector<std::thread> threads{};
        threads.reserve(objects.size());
        for (std::size_t index = 0U; index < objects.size(); ++index)
        {
            threads.emplace_back(
                [&start, &failures, &objects, &name, index]()
                {
                    while (!start.load(std::memory_order_acquire))
                    {
                        std::this_thread::yield();
                    }
                    try
                    {
                        objects[index] = mpcabi::os::SharedMemory::createOrOpen(name, PageBytes);
                    }
                    catch (...)
                    {
                        failures.fetch_add(1, std::memory_order_acq_rel);
                    }
                });
        }
        start.store(true, std::memory_order_release);
        for (std::thread& thread : threads)
        {
            thread.join();
        }
        EXPECT_EQ(failures.load(std::memory_order_acquire), 0);
        // Exactly one handle created the object, and both see the same bytes.
        EXPECT_TRUE(objects[0U].ownsName() != objects[1U].ownsName());
        static_cast<unsigned char*>(objects[0U].data())[5] = static_cast<unsigned char>(round + 1U);
        EXPECT_EQ(static_cast<std::size_t>(static_cast<const unsigned char*>(objects[1U].data())[5]), round + 1U);
    }
}

TEST(Os, NoThrowMappingReportsFailureAndLeavesTheRangeUsable)
{
    const std::string name = uniqueObjectName("mpcabi_os_nothrow");
    mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserve(2U * PageBytes);
    void* const base = window.base();

    const std::string missingName = name + "_missing";
    mpcabi::os::RawSharedMemoryMapping missing =
        mpcabi::os::mapSharedMemoryAtNoThrow(missingName.c_str(), mpcabi::os::ObjectNamespace::Local, PageBytes, base);
    EXPECT_TRUE(missing.data == nullptr);
#if defined(_WIN32)
    EXPECT_EQ(missing.error, static_cast<int>(ERROR_FILE_NOT_FOUND));
#else
    EXPECT_EQ(missing.error, ENOENT);
#endif

    mpcabi::os::SharedMemory owner = mpcabi::os::SharedMemory::createNew(name, PageBytes);
    static_cast<unsigned char*>(owner.data())[3] = 9U;
    mpcabi::os::RawSharedMemoryMapping tooLarge =
        mpcabi::os::mapSharedMemoryAtNoThrow(name.c_str(), mpcabi::os::ObjectNamespace::Local, 2U * PageBytes, base);
    EXPECT_TRUE(tooLarge.data == nullptr);
    EXPECT_TRUE(tooLarge.error != 0);
#if defined(_WIN32)
    // Local and Global are separate namespaces.
    mpcabi::os::RawSharedMemoryMapping global =
        mpcabi::os::mapSharedMemoryAtNoThrow(name.c_str(), mpcabi::os::ObjectNamespace::Global, PageBytes, base);
    EXPECT_TRUE(global.data == nullptr);
    EXPECT_EQ(global.error, static_cast<int>(ERROR_FILE_NOT_FOUND));
#else
    EXPECT_EQ(tooLarge.error, EINVAL);
    EXPECT_TRUE(rangeIsMapped(base, 2U * PageBytes));
#endif

    mpcabi::os::RawSharedMemoryMapping mapped =
        mpcabi::os::mapSharedMemoryAtNoThrow(name.c_str(), mpcabi::os::ObjectNamespace::Local, PageBytes, base);
    EXPECT_TRUE(mapped.data == base);
    EXPECT_EQ(mapped.size, PageBytes);
    EXPECT_EQ(mapped.error, 0);
    EXPECT_TRUE(mapped.reservedView);
    EXPECT_EQ(static_cast<int>(static_cast<const unsigned char*>(mapped.data)[3]), 9);
    mpcabi::os::unmapSharedMemoryNoThrow(mapped);
    EXPECT_TRUE(mapped.data == nullptr);
    EXPECT_TRUE(mapped.mappingHandle == nullptr);
}

#if !defined(_WIN32)
TEST(Os, NoThrowUnmapGivesTheRangeBack)
{
    const std::string name = uniqueObjectName("mpcabi_os_nothrow_unmap");
    mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserve(PageBytes);
    void* const base = window.base();
    const mpcabi::os::SharedMemory owner = mpcabi::os::SharedMemory::createNew(name, PageBytes);
    mpcabi::os::RawSharedMemoryMapping mapped =
        mpcabi::os::mapSharedMemoryAtNoThrow(name.c_str(), mpcabi::os::ObjectNamespace::Local, PageBytes, base);
    EXPECT_TRUE(mapped.data == base);
    EXPECT_TRUE(mappingPermissions(base) == "rw-s");
    mpcabi::os::unmapSharedMemoryNoThrow(mapped, mpcabi::os::RangeAfterUnmap::Reserve);
    // A private reservation took the shared view's place, so the window still owns the range. It is inaccessible on
    // both backends: userfaultfd does not serve a fresh read-write range, which would hand out private zero pages.
    EXPECT_TRUE(rangeIsMapped(base, PageBytes));
    EXPECT_TRUE(mappingPermissions(base) == "---p");
    window = mpcabi::os::VirtualAddressWindow{};
    EXPECT_FALSE(rangeIsMapped(base, PageBytes));
}

TEST(Os, NoAccessUnmapLeavesAnInaccessibleReservation)
{
    const std::string name = uniqueObjectName("mpcabi_os_noaccess_unmap");
    mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserve(PageBytes);
    void* const base = window.base();
    const mpcabi::os::SharedMemory owner = mpcabi::os::SharedMemory::createNew(name, PageBytes);
    mpcabi::os::RawSharedMemoryMapping mapped =
        mpcabi::os::mapSharedMemoryAtNoThrow(name.c_str(), mpcabi::os::ObjectNamespace::Local, PageBytes, base);
    EXPECT_TRUE(mapped.data == base);
    mpcabi::os::unmapViewNoThrow(mapped, mpcabi::os::RangeAfterUnmap::NoAccess);
    EXPECT_TRUE(mapped.data == nullptr);
    EXPECT_TRUE(mappingPermissions(base) == "---p");
}
#endif

TEST(Os, ReleaseHandsTheViewToTheCaller)
{
    const std::string name = uniqueObjectName("mpcabi_os_release");
    mpcabi::os::VirtualAddressWindow window = mpcabi::os::VirtualAddressWindow::reserve(PageBytes);
    void* const base = window.base();
    mpcabi::os::SharedMemoryOptions options{};
    options.keepDescriptor = true;
    mpcabi::os::SharedMemory owner = mpcabi::os::SharedMemory::createNewAt(name, PageBytes, base, options);
    mpcabi::os::RawSharedMemoryMapping released = owner.release();
    EXPECT_FALSE(owner.valid());
    EXPECT_FALSE(owner.ownsName());
    EXPECT_TRUE(owner.nativeDescriptor() == -1);
    EXPECT_TRUE(released.data == base);
    EXPECT_EQ(released.size, PageBytes);
    EXPECT_TRUE(released.reservedView);
    static_cast<unsigned char*>(released.data)[8] = 21U;
    {
        // The view and the name outlived the handle.
        const mpcabi::os::SharedMemory reader = mpcabi::os::SharedMemory::openExisting(name);
        EXPECT_EQ(static_cast<int>(static_cast<const unsigned char*>(reader.data())[8]), 21);
    }
    mpcabi::os::unmapSharedMemoryNoThrow(released);
    EXPECT_TRUE(mpcabi::os::unlinkSharedMemory(name.c_str()));
    const CaughtError gone =
        catchOsError([&name]() { static_cast<void>(mpcabi::os::SharedMemory::openExisting(name)); });
    EXPECT_TRUE(gone.kind == mpcabi::os::ErrorKind::NotFound);
#if defined(_WIN32)
    MEMORY_BASIC_INFORMATION information{};
    EXPECT_TRUE(::VirtualQuery(base, &information, sizeof(information)) != 0U);
    EXPECT_TRUE(information.State == MEM_RESERVE);
#else
    EXPECT_TRUE(rangeIsMapped(base, PageBytes));
    EXPECT_FALSE(mpcabi::os::unlinkSharedMemory(name.c_str()));
#endif
}

TEST(Os, ManualResetEventMoveAssignmentReleasesTheReplacedEvent)
{
    mpcabi::os::ManualResetEvent event{false};
#if defined(_WIN32)
    DWORD handlesBefore = 0U;
    EXPECT_TRUE(::GetProcessHandleCount(::GetCurrentProcess(), &handlesBefore) != FALSE);
#endif
    for (std::size_t index = 0U; index < 8U; ++index)
    {
        event = mpcabi::os::ManualResetEvent{false};
    }
#if defined(_WIN32)
    // Each assignment used to leak the replaced event's handle.
    DWORD handlesAfter = 0U;
    EXPECT_TRUE(::GetProcessHandleCount(::GetCurrentProcess(), &handlesAfter) != FALSE);
    EXPECT_TRUE(handlesAfter < (handlesBefore + 4U));
#endif
    std::atomic<bool> woken{false};
    std::thread waiter{[&event, &woken]()
                       {
                           event.wait();
                           woken.store(true, std::memory_order_release);
                       }};
    event.set();
    waiter.join();
    EXPECT_TRUE(woken.load(std::memory_order_acquire));
}
