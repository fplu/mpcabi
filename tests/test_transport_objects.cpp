// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Transport objects without library threads: the shared layouts, the object names, the control block and the
// listener with its accept-side and connect-side steps.

#include "support/transport_harness.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/os/liveness.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc/detail/control_block.hpp>
#include <mpcabi/rpc/detail/listener.hpp>
#include <mpcabi/rpc/detail/names.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/detail/settings.hpp>
#include <mpcabi/rpc/detail/shared_layout.hpp>
#include <mpcabi/rpc/detail/test_hooks.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/thread/wait_word.hpp>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace
{
    namespace rd = mpcabi::rpc::detail;
    using mpcabi::detail::LastErrorCode;
    using mpcabi::test::expectFailure;
    using mpcabi::test::ListenerStall;
    using mpcabi::test::stallListenerStartOnce;
    using mpcabi::test::ThrewNothing;
    using mpcabi::test::ThrewRpcError;
    using mpcabi::test::ThrewTransportError;
    using mpcabi::test::Thrown;
    using mpcabi::test::thrownBy;

    /// Byte offset of `member` inside `object`. For structs that hold atomics, where offsetof is not portable.
    template <typename TObject, typename TMember>
    std::size_t offsetIn(const TObject& object, const TMember& member) noexcept
    {
        return static_cast<std::size_t>(reinterpret_cast<const unsigned char*>(&member) -
                                        reinterpret_cast<const unsigned char*>(&object));
    }

    /// Whether this build uses the default wire limits, which the sizes in bytes below assume.
    constexpr bool DefaultWireLimits = (mpcabi::rpc::MaxFunctionNameBytes == 128U) &&
                                       (mpcabi::rpc::MaxCallbackTypeNameBytes == 512U) &&
                                       (mpcabi::rpc::MaxCallbackPointerCopyCount == 8U);

    constexpr auto AttachPending = static_cast<std::uint32_t>(rd::AttachState::Pending);
    constexpr auto AttachAbandoned = static_cast<std::uint32_t>(rd::AttachState::Abandoned);

    // What the controlBlockCreated hook of TransportControlBlock.OpensWhatItCreated saw.
    std::atomic<int> gControlBlockHookCalls{0};
    std::atomic<std::uint32_t> gControlBlockMagicInHook{1U};
    std::atomic<std::uint32_t> gControlBlockAttachInHook{1U};

    void recordControlBlockCreated(mpcabi::os::SharedMemory& controlBlock) noexcept
    {
        const auto& header = *static_cast<const rd::ControlBlockHeader*>(controlBlock.data());
        gControlBlockMagicInHook.store(header.object.magic.load());
        gControlBlockAttachInHook.store(header.attach.state.load());
        gControlBlockHookCalls.fetch_add(1);
    }

    /// Creates the control block of connection `connectionId` with `settings`.
    rd::ControlBlock createControlBlock(const std::string& endpoint, const std::uint64_t nonce,
                                        const std::uint32_t connectionId,
                                        const rd::ServerSettings& settings = rd::ServerSettings{})
    {
        return rd::ControlBlock::create(endpoint.c_str(), nonce, connectionId,
                                        rd::ControlBlockLayout::compute(settings), rd::processRecord(),
                                        mpcabi::os::ObjectAccess{});
    }

    /// What opening the control block of `connectionId` threw.
    Thrown openFailure(const std::string& endpoint, const std::uint64_t nonce, const std::uint32_t connectionId)
    {
        return thrownBy(
            [&endpoint, nonce, connectionId] {
                static_cast<void>(
                    rd::ControlBlock::open(endpoint.c_str(), nonce, connectionId, mpcabi::os::ObjectAccess{}));
            });
    }

    /// Expects opening `block` to fail with ProtocolMismatch naming every one of `parts`, to abandon the attach and
    /// to ring the server doorbell; then puts the attach back to Pending for the next case.
    void expectOpenMismatch(rd::ControlBlock& block, const std::string& endpoint, const std::vector<std::string>& parts,
                            const std::string& what)
    {
        const std::uint32_t doorbell = block.serverDoorbell().value().load();
        expectFailure(openFailure(endpoint, block.nonce(), block.connectionId()), ThrewTransportError,
                      LastErrorCode::ProtocolMismatch, parts, what);
        if ((block.header().attach.state.load() != AttachAbandoned) ||
            (block.serverDoorbell().value().load() != (doorbell + rd::DoorbellRing)))
        {
            throw std::runtime_error{what + ": the failed open did not abandon the attach and ring the server"};
        }
        block.header().attach.state.store(AttachPending);
    }

    using Clock = std::chrono::steady_clock;

    /// Whether liveness token `role` of `object` is held, probed from a new thread: the calling thread may hold it,
    /// and on Windows a mutex is recursive.
    bool tokenHeldSeenFromAnotherThread(const mpcabi::os::SharedMemory& object, const std::uint32_t role)
    {
        bool held = false;
        std::thread probe{[&object, role, &held] { held = !rd::livenessTokenFree(object, role); }};
        probe.join();
        return held;
    }

    /// A listener owner on its own thread, as a server's accept thread holds it: on Windows the owner token belongs
    /// to the thread that took it, and on the testing thread it would be taken again.
    class OwnerThread final
    {
      public:
        /// Starts the listener of `endpoint` on a new thread; with `waitForStart`, returns once start() returned or
        /// threw.
        explicit OwnerThread(std::string endpoint, const bool waitForStart = true) : endpoint_{std::move(endpoint)}
        {
            thread_ = std::thread{[this] { run(); }};
            if (waitForStart)
            {
                std::unique_lock<std::mutex> lock{mutex_};
                changed_.wait(lock, [this] { return started_; });
            }
        }

        ~OwnerThread() noexcept
        {
            stop();
        }

        OwnerThread(const OwnerThread&) = delete;
        OwnerThread& operator=(const OwnerThread&) = delete;

        /// Waits at most `timeout` for start() to return or throw. Returns whether it did.
        bool waitStarted(const std::chrono::milliseconds timeout)
        {
            std::unique_lock<std::mutex> lock{mutex_};
            return changed_.wait_for(lock, timeout, [this] { return started_; });
        }

        std::uint64_t nonce() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return nonce_;
        }

        bool tookOver() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return tookOver_;
        }

        /// What start() threw; empty when it succeeded.
        std::string failure() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return failure_;
        }

        /// Tears the listener down on its thread and joins it.
        void stop() noexcept
        {
            {
                const std::lock_guard<std::mutex> lock{mutex_};
                stopping_ = true;
            }
            changed_.notify_all();
            if (thread_.joinable())
            {
                thread_.join();
            }
        }

      private:
        void run() noexcept
        {
            std::unique_ptr<rd::ListenerOwner> owner;
            std::string failure;
            try
            {
                owner =
                    rd::ListenerOwner::start(endpoint_.c_str(), mpcabi::os::ObjectAccess{}, std::chrono::seconds{1});
            }
            catch (const std::exception& error)
            {
                failure = error.what();
            }
            {
                const std::lock_guard<std::mutex> lock{mutex_};
                nonce_ = (owner != nullptr) ? owner->nonce() : 0U;
                tookOver_ = (owner != nullptr) && owner->tookOver();
                failure_ = failure;
                started_ = true;
            }
            changed_.notify_all();
            std::unique_lock<std::mutex> lock{mutex_};
            changed_.wait(lock, [this] { return stopping_; });
            lock.unlock();
            if (owner != nullptr)
            {
                owner->teardown();
            }
        }

        std::string endpoint_;
        mutable std::mutex mutex_;
        std::condition_variable changed_;
        bool started_ = false;
        bool stopping_ = false;
        std::uint64_t nonce_ = 0U;
        bool tookOver_ = false;
        std::string failure_;
        std::thread thread_;
    };
} // namespace

TEST(TransportLayout, ComputedSizesMatchThePlan)
{
    static_assert(rd::ListenerBytes == 4288U, "the listener layout is part of the protocol: 4288 bytes");
    EXPECT_EQ(rd::ListenerBytes, 4288U);
    EXPECT_EQ(sizeof(rd::ListenerHeader), 192U);
    EXPECT_EQ(sizeof(rd::ControlBlockHeader), 576U);
    EXPECT_EQ(sizeof(rd::LinkHeader), 128U);

    // Offsets of the structs that hold atomics, measured on real objects.
    const rd::ListenerHeader listener{};
    EXPECT_EQ(offsetIn(listener, listener.fields), 64U);
    EXPECT_EQ(offsetIn(listener, listener.doorbell), 128U);
    const rd::ListenerSlot slot{};
    EXPECT_EQ(offsetIn(slot, slot.request), 16U);
    EXPECT_EQ(offsetIn(slot, slot.result), 48U);
    const rd::ControlBlockHeader controlBlock{};
    EXPECT_EQ(offsetIn(controlBlock, controlBlock.object.fields), 16U);
    EXPECT_EQ(offsetIn(controlBlock, controlBlock.fields), 64U);
    EXPECT_EQ(offsetIn(controlBlock, controlBlock.attach), 192U);
    EXPECT_EQ(offsetIn(controlBlock, controlBlock.attach.client), 200U);
    EXPECT_EQ(offsetIn(controlBlock, controlBlock.serverDoorbell), 256U);
    EXPECT_EQ(offsetIn(controlBlock, controlBlock.clientDoorbell), 320U);
    EXPECT_EQ(offsetIn(controlBlock, controlBlock.releaseHead), 384U);
    EXPECT_EQ(offsetIn(controlBlock, controlBlock.releaseTail), 448U);
    EXPECT_EQ(offsetIn(controlBlock, controlBlock.releaseSpace), 512U);
    const rd::LinkRequestSlot request{};
    EXPECT_EQ(offsetIn(request, request.payload), 8U);
    EXPECT_EQ(offsetIn(request, request.outcome), 24U);
    const rd::LinkHeader link{};
    EXPECT_EQ(offsetIn(link, link.state), 64U);
    EXPECT_EQ(offsetIn(link, link.fields), 72U);

    // Link: 128 + 2 * (64 + roundUp64(sizeof(MessageHeader)) + 2 * stackBytes).
    EXPECT_EQ(rd::MessageHeaderStride % 64U, 0U);
    EXPECT_EQ(rd::linkBytesFor(65536U), 128U + (2U * (64U + rd::MessageHeaderStride + (2U * 65536U))));
    EXPECT_EQ(rd::linkBytesFor(64U) % 64U, 0U);
    if constexpr (DefaultWireLimits)
    {
        EXPECT_EQ(sizeof(rd::MessageHeader), 1080U);
        EXPECT_EQ(rd::MessageHeaderStride, 1088U);
        EXPECT_EQ(rd::linkBytesFor(65536U), 264576U);
    }
    else
    {
        EXPECT_EQ(rd::MessageHeaderStride, ((sizeof(rd::MessageHeader) + 63U) / 64U) * 64U);
    }

    // Control block: 576 + 2 * 64 * links + 32 * ReleaseCapacity; the defaults give 41,536 bytes.
    const rd::ControlBlockLayout defaults = rd::ControlBlockLayout::compute(rd::ServerSettings{});
    if constexpr (mpcabi::rpc::MaxStackBytes >= 65536U)
    {
        EXPECT_EQ(mpcabi::rpc::DefaultStackBytes, 65536U);
    }
    EXPECT_EQ(defaults.stackBytes, mpcabi::rpc::DefaultStackBytes);
    EXPECT_EQ(defaults.maxLinksPerDirection, 256U);
    EXPECT_EQ(defaults.totalBytes, 41536U);
    EXPECT_EQ(defaults.mailboxBytes, rd::mailboxBytesFor(mpcabi::rpc::DefaultStackBytes));
    EXPECT_EQ(defaults.linkBytes, rd::linkBytesFor(mpcabi::rpc::DefaultStackBytes));
    const rd::ControlBlockLayout smallest = rd::ControlBlockLayout::compute(64U, 1U);
    EXPECT_EQ(smallest.requestsOffset[1], 640U);
    EXPECT_EQ(smallest.releaseOffset, 704U);
    EXPECT_EQ(smallest.totalBytes, 704U + (32U * rd::ReleaseCapacity));
    const rd::ControlBlockLayout largest = rd::ControlBlockLayout::compute(64U, 65535U);
    EXPECT_EQ(largest.totalBytes, 576U + (128U * 65535U) + (32U * rd::ReleaseCapacity));

    // The wire values describe this build.
    const rd::WireValues wire = rd::localWireValues();
    EXPECT_EQ(wire.maxFunctionNameBytes, mpcabi::rpc::MaxFunctionNameBytes);
    EXPECT_EQ(wire.maxObjectNameBytes, mpcabi::rpc::MaxEndpointNameBytes);
    EXPECT_EQ(wire.messageHeaderBytes, sizeof(rd::MessageHeader));

    // The marker follows the data model.
    const rd::DataModel narrow{4U, 4U, 4U, 8U};
    EXPECT_TRUE(rd::abiMarkerFor(narrow) != rd::TransportAbiMarker);
    EXPECT_EQ(rd::abiMarkerFor(rd::NativeDataModel), rd::TransportAbiMarker);

    // Slot words: sequence in the upper 24 bits.
    EXPECT_EQ(rd::listenerSlotWord(0x123456U, rd::ListenerSlotState::Claimed), 0x12345601U);
    EXPECT_EQ(rd::slotSequence(0x12345601U), 0x123456U);
    EXPECT_EQ(rd::slotState(0x12345601U), 1U);
    EXPECT_EQ(rd::nextSlotSequence(0xFFFFFFU), 0U);
}

TEST(TransportNames, BuildsEveryNameUpToTheMaximumEndpoint)
{
    // Unique, so that an object a crashed run left behind cannot collide, and padded to the longest valid endpoint.
    std::string endpoint = mpcabi::test::uniqueEndpoint("names");
    endpoint.resize(mpcabi::os::MaxObjectNameBytes - 1U, 'e');
    const std::uint64_t nonce = 0x0123456789ABCDEFULL;
    const std::uint32_t serial = 4294967295U;
    rd::validateEndpoint(endpoint.c_str());

    const rd::ObjectName listener = rd::listenerObjectName(endpoint.c_str());
    const rd::ObjectName words = rd::listenerWordName(endpoint.c_str(), nonce);
    const rd::ObjectName controlBlock = rd::controlBlockName(endpoint.c_str(), nonce, serial);
    const rd::ObjectName call = rd::linkName(endpoint.c_str(), nonce, rd::LinkKind::Call, serial);
    const rd::ObjectName callback = rd::linkName(endpoint.c_str(), nonce, rd::LinkKind::Callback, serial);
    EXPECT_TRUE(std::string{listener.c_str()} == endpoint + ".l");
    EXPECT_TRUE(std::string{words.c_str()} == endpoint + ".0123456789abcdef.l");
    EXPECT_TRUE(std::string{controlBlock.c_str()} == endpoint + ".0123456789abcdef.k4294967295");
    EXPECT_TRUE(std::string{call.c_str()} == endpoint + ".0123456789abcdef.c4294967295");
    EXPECT_TRUE(std::string{callback.c_str()} == endpoint + ".0123456789abcdef.b4294967295");
    EXPECT_EQ(controlBlock.size(), endpoint.size() + rd::MaxNameSuffixLength);
    for (const rd::ObjectName* const name : {&listener, &words, &controlBlock, &call, &callback})
    {
        EXPECT_TRUE(mpcabi::os::isValidSharedObjectName(name->c_str()));
        EXPECT_EQ(name->size(), std::strlen(name->c_str()));
    }
    EXPECT_TRUE(std::string{rd::controlBlockName("ep", 1U, 1U).c_str()} == "ep.0000000000000001.k1");
    EXPECT_TRUE(std::string{rd::nonceHex(0xFEDCBA9876543210ULL).data()} == "fedcba9876543210");

    // The OS accepts the longest names together with the kernel objects derived from them: a liveness token of the
    // highest listener role and a wait word of that role keyed by the listener word name.
    mpcabi::os::SharedMemoryOptions options{};
    options.keepDescriptor = true;
    mpcabi::os::SharedMemory object = mpcabi::os::SharedMemory::createNew(controlBlock.c_str(), 4096U, options);
    const mpcabi::os::LivenessToken token{object, rd::ListenerSlotCount};
    EXPECT_TRUE(token.valid());
    auto* const word = static_cast<mpcabi::thread::SharedWaitWord*>(object.data());
    mpcabi::thread::initializeSharedWaitWord(*word, 0U);
    mpcabi::thread::SharedWaitWordRef creator{*word, words.c_str(), rd::ListenerSlotCount,
                                              mpcabi::thread::WaitWordSide::Creator,
                                              mpcabi::thread::WakeMode::SingleSleeper};
    EXPECT_TRUE(creator.wakeOne());

    // Invalid endpoints never reach a builder.
    const std::string tooLong(mpcabi::os::MaxObjectNameBytes, 'e');
    for (const char* const invalid : {static_cast<const char*>(nullptr), "", tooLong.c_str(), "bad/name", "with space"})
    {
        expectFailure(thrownBy([invalid] { rd::validateEndpoint(invalid); }), ThrewRpcError, LastErrorCode::InvalidName,
                      {"endpoint name is invalid"}, "validateEndpoint");
        expectFailure(thrownBy([invalid] { static_cast<void>(rd::listenerObjectName(invalid)); }), ThrewRpcError,
                      LastErrorCode::InvalidName, {"endpoint name is invalid"}, "listenerObjectName");
        expectFailure(thrownBy([invalid] { static_cast<void>(rd::controlBlockName(invalid, 1U, 1U)); }), ThrewRpcError,
                      LastErrorCode::InvalidName, {"endpoint name is invalid"}, "controlBlockName");
    }
    EXPECT_EQ(static_cast<int>(mpcabi::detail::lastErrorCode()), static_cast<int>(LastErrorCode::InvalidName));
    mpcabi::detail::clearLastError();

    // Nonces are never 0, never the previous one, and differ between draws.
    std::set<std::uint64_t> nonces;
    std::uint64_t previous = 0U;
    for (int draw = 0; draw < 16; ++draw)
    {
        const std::uint64_t next = rd::makeNonce(previous);
        EXPECT_TRUE(next != 0U);
        EXPECT_TRUE(next != previous);
        nonces.insert(next);
        previous = next;
    }
    EXPECT_EQ(nonces.size(), 16U);
}

TEST(TransportControlBlock, OpensWhatItCreated)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cbopen");
    const std::uint64_t nonce = rd::makeNonce(0U);
    rd::ServerSettings settings{};
    settings.stackBytes = 1000U;
    settings.maxLinksPerConnection = 8U;
    const rd::ControlBlockLayout layout = rd::ControlBlockLayout::compute(settings);
    EXPECT_EQ(layout.stackBytes, 1024U);
    EXPECT_EQ(layout.maxLinksPerDirection, 8U);

    gControlBlockHookCalls.store(0);
    gControlBlockMagicInHook.store(1U);
    gControlBlockAttachInHook.store(1U);
    rd::ControlBlock created = [&endpoint, nonce, &layout]
    {
        const mpcabi::test::ScopedTestHook<rd::TestHooks::ControlBlockCreated> hook{rd::TestHooks::controlBlockCreated,
                                                                                    &recordControlBlockCreated};
        return rd::ControlBlock::create(endpoint.c_str(), nonce, 7U, layout, rd::processRecord(),
                                        mpcabi::os::ObjectAccess{});
    }();
    // The hook ran once, on an initialized object whose magic was not published yet.
    EXPECT_EQ(gControlBlockHookCalls.load(), 1);
    EXPECT_EQ(gControlBlockMagicInHook.load(), 0U);
    EXPECT_EQ(gControlBlockAttachInHook.load(), AttachPending);
    EXPECT_EQ(created.header().object.magic.load(), rd::ObjectMagic);

    rd::ControlBlock opened = rd::ControlBlock::open(endpoint.c_str(), nonce, 7U, mpcabi::os::ObjectAccess{});
    EXPECT_EQ(opened.connectionId(), 7U);
    EXPECT_EQ(opened.nonce(), nonce);
    EXPECT_TRUE(std::strcmp(opened.name().c_str(), created.name().c_str()) == 0);
    const rd::ControlBlockLayout& seen = opened.layout();
    EXPECT_EQ(seen.stackBytes, layout.stackBytes);
    EXPECT_EQ(seen.mailboxBytes, layout.mailboxBytes);
    EXPECT_EQ(seen.linkBytes, layout.linkBytes);
    EXPECT_EQ(seen.maxLinksPerDirection, layout.maxLinksPerDirection);
    EXPECT_EQ(seen.releaseCapacity, rd::ReleaseCapacity);
    EXPECT_EQ(seen.requestsOffset[0], 576U);
    EXPECT_EQ(seen.requestsOffset[1], 576U + (64U * 8U));
    EXPECT_EQ(seen.releaseOffset, 576U + (128U * 8U));
    EXPECT_EQ(seen.totalBytes, layout.totalBytes);

    // Two mappings of one object, both showing the initial header.
    rd::ControlBlockHeader& header = opened.header();
    EXPECT_TRUE(&header != &created.header());
    EXPECT_EQ(header.attach.state.load(), AttachPending);
    EXPECT_EQ(header.attach.callbacksReady.load(), 0U);
    EXPECT_EQ(header.serverDoorbell.word.value.load(), 0U);
    EXPECT_EQ(header.clientDoorbell.word.value.load(), 0U);
    EXPECT_EQ(header.releaseHead.value.load(), 0U);
    EXPECT_EQ(header.releaseTail.value.load(), 0U);
    EXPECT_EQ(header.fields.server.processId, rd::processRecord().processId);
    EXPECT_EQ(header.fields.server.startToken, rd::processRecord().startToken);
    for (const rd::LinkKind kind : {rd::LinkKind::Call, rd::LinkKind::Callback})
    {
        for (std::uint32_t index = 0U; index < layout.maxLinksPerDirection; ++index)
        {
            EXPECT_EQ(opened.requestSlot(kind, index).state.load(), rd::requestSlotWord(0U, rd::RequestState::Free));
        }
    }
    created.requestSlot(rd::LinkKind::Callback, 7U).state.store(rd::requestSlotWord(5U, rd::RequestState::Requested));
    EXPECT_EQ(opened.requestSlot(rd::LinkKind::Callback, 7U).state.load(),
              rd::requestSlotWord(5U, rd::RequestState::Requested));
    created.releaseEntry(rd::ReleaseCapacity - 1U).second = 42U;
    EXPECT_EQ(opened.releaseEntry(rd::ReleaseCapacity - 1U).second, 42U);

    // The wait words connect the two handles: rings add 2 and leave the close bit alone.
    const std::uint32_t seenDoorbell = created.serverDoorbell().value().load();
    EXPECT_TRUE(rd::ringDoorbell(opened.serverDoorbell()));
    EXPECT_EQ(created.serverDoorbell().value().load(), seenDoorbell + rd::DoorbellRing);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    EXPECT_TRUE(created.serverDoorbell().wait(seenDoorbell, deadline) == mpcabi::thread::WaitResult::Woken);
    EXPECT_TRUE(rd::closeDoorbell(created.clientDoorbell()));
    EXPECT_TRUE(rd::ringDoorbell(created.clientDoorbell()));
    EXPECT_EQ(opened.clientDoorbell().value().load(), rd::DoorbellClosed + rd::DoorbellRing);
    EXPECT_TRUE(opened.releaseSpace().wakeOne());

    // A missing control block is an OS error. One whose header disagrees with its name is a protocol mismatch, and
    // the failed open abandons the attach.
    expectFailure(openFailure(endpoint, nonce, 8U), ThrewRpcError, LastErrorCode::OsError, {"control block"},
                  "a missing control block");
    rd::ControlBlockHeader& stored = created.header();
    stored.object.fields.connectionId = 9U;
    expectOpenMismatch(created, endpoint, {"belongs to connection 9, not 7"}, "another connection id");
    stored.object.fields.connectionId = 7U;
    stored.object.fields.nonce = nonce ^ 1U;
    expectOpenMismatch(created, endpoint, {"server nonce"}, "another nonce");
    stored.object.fields.nonce = nonce;
    stored.object.fields.kind = static_cast<std::uint32_t>(rd::ObjectKind::Link);
    expectOpenMismatch(created, endpoint, {"object kind 3"}, "another object kind");
    stored.object.fields.kind = static_cast<std::uint32_t>(rd::ObjectKind::ControlBlock);
    stored.object.magic.store(0U);
    expectOpenMismatch(created, endpoint, {"is not published"}, "an unpublished control block");
    stored.object.magic.store(rd::ObjectMagic);
    static_cast<void>(rd::ControlBlock::open(endpoint.c_str(), nonce, 7U, mpcabi::os::ObjectAccess{}));
    mpcabi::detail::clearLastError();
}

TEST(TransportControlBlock, WireValueMismatchNamesTheOption)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cbwire");
    rd::ControlBlock created = createControlBlock(endpoint, rd::makeNonce(0U), 1U);
    struct WireField final
    {
        const char* option;
        std::uint32_t rd::WireValues::*field;
    };
    const WireField fields[] = {
        {"MPCABI_MAX_FUNCTION_NAME_BYTES", &rd::WireValues::maxFunctionNameBytes},
        {"MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES", &rd::WireValues::maxCallbackTypeNameBytes},
        {"MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT", &rd::WireValues::maxCallbackPointerCopyCount},
        {"MPCABI_MAX_OBJECT_NAME_BYTES", &rd::WireValues::maxObjectNameBytes},
        {"ErrorTextBytes", &rd::WireValues::errorTextBytes},
        {"sizeof(MessageHeader)", &rd::WireValues::messageHeaderBytes}};
    rd::WireValues& wire = created.header().fields.wire;
    for (const WireField& field : fields)
    {
        const std::uint32_t client = wire.*field.field;
        const std::uint32_t server = client + 8U;
        wire.*field.field = server;
        expectOpenMismatch(
            created, endpoint,
            {std::string{field.option}, "server " + std::to_string(server) + ", client " + std::to_string(client)},
            field.option);
        wire.*field.field = client;
    }
    // A later success leaves the last error alone.
    static_cast<void>(rd::ControlBlock::open(endpoint.c_str(), created.nonce(), 1U, mpcabi::os::ObjectAccess{}));
    EXPECT_EQ(static_cast<int>(mpcabi::detail::lastErrorCode()), static_cast<int>(LastErrorCode::ProtocolMismatch));
    mpcabi::detail::clearLastError();
}

TEST(TransportControlBlock, ReservedFieldsDoNotMatter)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cbreserved");
    rd::ServerSettings settings{};
    settings.maxLinksPerConnection = 4U;
    rd::ControlBlock created = createControlBlock(endpoint, rd::makeNonce(0U), 3U, settings);
    constexpr std::uint32_t pattern32 = 0xA5A5A5A5U;
    constexpr std::uint64_t pattern64 = 0x5A5A5A5A5A5A5A5AULL;
    rd::ControlBlockHeader& header = created.header();
    header.object.reserved0 = pattern32;
    header.object.reserved1 = pattern64;
    header.object.fields.reserved0 = pattern32;
    header.object.fields.reserved1 = pattern64;
    header.fields.reserved0 = pattern32;
    header.fields.reserved1.fill(pattern64);
    header.attach.reserved.fill(pattern64);
    for (const rd::LinkKind kind : {rd::LinkKind::Call, rd::LinkKind::Callback})
    {
        for (std::uint32_t index = 0U; index < settings.maxLinksPerConnection; ++index)
        {
            rd::LinkRequestSlot& slot = created.requestSlot(kind, index);
            slot.reserved0 = pattern32;
            slot.payload.reserved = pattern64;
            slot.outcome.reserved = pattern64;
            slot.reserved1.fill(pattern64);
        }
    }
    for (std::uint32_t index = 0U; index < rd::ReleaseCapacity; ++index)
    {
        created.releaseEntry(index).reserved = pattern32;
    }
    const rd::ControlBlock opened =
        rd::ControlBlock::open(endpoint.c_str(), created.nonce(), 3U, mpcabi::os::ObjectAccess{});
    EXPECT_EQ(opened.layout().totalBytes, created.layout().totalBytes);
    EXPECT_EQ(created.header().attach.state.load(), AttachPending);
}

TEST(TransportControlBlock, RejectsAnotherProtocolVersionOrDataModel)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cbversion");
    rd::ControlBlock created = createControlBlock(endpoint, rd::makeNonce(0U), 2U);
    rd::ObjectFields& object = created.header().object.fields;
    object.protocolVersion = mpcabi::ProtocolVersion + 1U;
    expectOpenMismatch(created, endpoint,
                       {"protocol version: server " + std::to_string(mpcabi::ProtocolVersion + 1U) + ", client " +
                        std::to_string(mpcabi::ProtocolVersion)},
                       "another protocol version");
    object.protocolVersion = mpcabi::ProtocolVersion;

    // A 32-bit build has another marker.
    object.abiMarker = rd::abiMarkerFor(rd::DataModel{4U, 4U, 4U, 8U});
    expectOpenMismatch(created, endpoint, {"data model"}, "another data model");
    object.abiMarker = rd::TransportAbiMarker;
    static_cast<void>(rd::ControlBlock::open(endpoint.c_str(), created.nonce(), 2U, mpcabi::os::ObjectAccess{}));
    mpcabi::detail::clearLastError();
}

TEST(TransportControlBlock, LayoutMismatchFailsTheOpen)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cblayout");
    rd::ControlBlock created = createControlBlock(endpoint, rd::makeNonce(0U), 4U);
    rd::ControlBlockHeader& header = created.header();
    const rd::ObjectFields savedObject = header.object.fields;
    const rd::ControlBlockFields savedFields = header.fields;
    const auto expectMismatch = [&created, &endpoint, &header, &savedObject,
                                 &savedFields](const std::vector<std::string>& parts, const std::string& what)
    {
        expectOpenMismatch(created, endpoint, parts, what);
        header.object.fields = savedObject;
        header.fields = savedFields;
    };

    header.object.fields.headerBytes += 64U;
    expectMismatch({"headerBytes is 640"}, "headerBytes");
    header.fields.mailboxBytes += 64U;
    expectMismatch({"mailboxBytes"}, "mailboxBytes");
    header.fields.linkBytes += 64U;
    expectMismatch({"linkBytes"}, "linkBytes");
    header.fields.requestsOffset[0] += 64U;
    expectMismatch({"requestsOffset[0]"}, "requestsOffset[0]");
    header.fields.requestsOffset[1] += 64U;
    expectMismatch({"requestsOffset[1]"}, "requestsOffset[1]");
    header.fields.releaseOffset += 64U;
    expectMismatch({"releaseOffset"}, "releaseOffset");
    header.object.fields.totalBytes += 64U;
    expectMismatch({"totalBytes"}, "totalBytes");
    header.fields.maxLinksPerDirection = 0U;
    expectMismatch({"link limit 0 is outside 1..65535"}, "no links");
    header.fields.maxLinksPerDirection = 65536U;
    expectMismatch({"link limit 65536 is outside 1..65535"}, "too many links");
    header.fields.releaseCapacity = rd::ReleaseCapacity / 2U;
    expectMismatch({"release ring capacity: server " + std::to_string(rd::ReleaseCapacity / 2U)}, "release capacity");

    // A layout that is consistent but larger than the object.
    const rd::ControlBlockLayout larger = rd::ControlBlockLayout::compute(savedFields.stackBytes, 1024U);
    header.fields.maxLinksPerDirection = larger.maxLinksPerDirection;
    header.fields.requestsOffset = larger.requestsOffset;
    header.fields.releaseOffset = larger.releaseOffset;
    header.object.fields.totalBytes = larger.totalBytes;
    expectMismatch({std::to_string(larger.totalBytes) + " bytes, more than the", "bytes mapped"}, "beyond the mapping");

    static_cast<void>(rd::ControlBlock::open(endpoint.c_str(), created.nonce(), 4U, mpcabi::os::ObjectAccess{}));
    mpcabi::detail::clearLastError();
}

TEST(TransportControlBlock, StackAboveTheClientBoundNamesTheOption)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cbstack");
    rd::ControlBlock created = createControlBlock(endpoint, rd::makeNonce(0U), 5U);
    rd::ControlBlockFields& fields = created.header().fields;
    const std::uint32_t saved = fields.stackBytes;
    const auto above = static_cast<std::uint32_t>(mpcabi::rpc::MaxStackBytes + 64U);
    fields.stackBytes = above;
    expectOpenMismatch(created, endpoint,
                       {"MPCABI_MAX_STACK_BYTES", "server stack size " + std::to_string(above),
                        "client bound " + std::to_string(mpcabi::rpc::MaxStackBytes)},
                       "a stack above the client bound");
    for (const std::uint32_t invalid : {0U, 32U, 1000U})
    {
        fields.stackBytes = invalid;
        expectOpenMismatch(created, endpoint, {"stack size " + std::to_string(invalid), "multiple of 64"},
                           "a stack size that is not a multiple of 64");
    }
    fields.stackBytes = saved;
    static_cast<void>(rd::ControlBlock::open(endpoint.c_str(), created.nonce(), 5U, mpcabi::os::ObjectAccess{}));
    mpcabi::detail::clearLastError();
}

TEST(TransportListener, ClientValidatesEveryHeaderField)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lsvalidate");
    const auto owner = rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{}, std::chrono::seconds{1});
    {
        const rd::ListenerClient client =
            rd::ListenerClient::open(endpoint.c_str(), Clock::now() + std::chrono::seconds{2}, {});
        EXPECT_EQ(client.nonce(), owner->nonce());
    }
    rd::ListenerHeader& header = owner->header();
    const rd::ObjectFields savedObject = header.object.fields;
    const rd::ListenerFields savedFields = header.fields;
    const auto restore = [&header, &savedObject, &savedFields]
    {
        header.object.fields = savedObject;
        header.fields = savedFields;
        header.object.magic.store(rd::ObjectMagic);
    };

    // Every other failure is retried until the deadline, because the server may still be creating or taking over
    // the object; the timeout names the last failure.
    const auto expectRetried = [&endpoint, &restore](const std::string& part, const std::string& what)
    {
        const Clock::time_point start = Clock::now();
        expectFailure(thrownBy(
                          [&endpoint] {
                              static_cast<void>(rd::ListenerClient::open(
                                  endpoint.c_str(), Clock::now() + std::chrono::milliseconds{60}, {}));
                          }),
                      ThrewTransportError, LastErrorCode::Timeout, {part}, what);
        if ((Clock::now() - start) < std::chrono::milliseconds{50})
        {
            throw std::runtime_error{what + ": the client gave up before its deadline"};
        }
        restore();
    };
    header.object.magic.store(0U);
    expectRetried("not published", "unpublished listener");
    header.object.fields.kind = static_cast<std::uint32_t>(rd::ObjectKind::ControlBlock);
    expectRetried("object kind 2 is not a listener", "kind");
    header.object.fields.headerBytes = 256U;
    expectRetried("headerBytes is 256", "headerBytes");
    header.object.fields.totalBytes = rd::ListenerBytes + 64U;
    expectRetried("totalBytes is " + std::to_string(rd::ListenerBytes + 64U), "totalBytes");
    header.fields.slotCount = 32U;
    expectRetried("slotCount is 32", "slotCount");
    header.fields.slotsOffset = 256U;
    expectRetried("slotsOffset is 256", "slotsOffset");
    header.object.fields.nonce = 0U;
    expectRetried("nonce is 0", "nonce");

    // Another protocol version or data model fails at once.
    const auto expectMismatch = [&endpoint, &restore](const std::string& part, const std::string& what)
    {
        const Clock::time_point start = Clock::now();
        expectFailure(thrownBy(
                          [&endpoint] {
                              static_cast<void>(rd::ListenerClient::open(endpoint.c_str(),
                                                                         Clock::now() + std::chrono::seconds{5}, {}));
                          }),
                      ThrewTransportError, LastErrorCode::ProtocolMismatch, {part}, what);
        if ((Clock::now() - start) > std::chrono::seconds{2})
        {
            throw std::runtime_error{what + ": the client waited instead of failing at once"};
        }
        restore();
    };
    header.object.fields.protocolVersion = mpcabi::ProtocolVersion + 1U;
    expectMismatch("protocol version: server " + std::to_string(mpcabi::ProtocolVersion + 1U), "protocol version");
    header.object.fields.abiMarker = rd::abiMarkerFor(rd::DataModel{4U, 4U, 4U, 8U});
    expectMismatch("data model", "data model");

    // After its claim the client reads magic and nonce again; a change undoes the claim.
    rd::ListenerClient client = rd::ListenerClient::open(endpoint.c_str(), Clock::now() + std::chrono::seconds{2}, {});
    const std::uint32_t index = client.claim();
    header.object.fields.nonce = owner->nonce() ^ 1U;
    EXPECT_FALSE(client.confirmClaim());
    EXPECT_FALSE(client.holdsSlot());
    EXPECT_EQ(rd::slotState(owner->slot(index).word.value.load()),
              static_cast<std::uint32_t>(rd::ListenerSlotState::Free));
    EXPECT_FALSE(tokenHeldSeenFromAnotherThread(owner->memory(), rd::claimantRole(index)));
    restore();

    // The words of the nonce read at open() may be gone by then (Windows: another server took over under new names):
    // the claim is undone and the connect starts over all the same. Only the doorbell of that nonce exists here, so
    // open() succeeds and the slot word cannot be opened.
    const std::uint64_t vanished = owner->nonce() ^ 2U;
    header.object.fields.nonce = vanished;
    {
        // Role 0 is the doorbell's.
        mpcabi::thread::SharedWaitWordRef doorbell{
            header.doorbell.word, rd::listenerWordName(endpoint.c_str(), vanished).c_str(), 0U,
            mpcabi::thread::WaitWordSide::Creator, mpcabi::thread::WakeMode::SingleSleeper};
        rd::ListenerClient stale =
            rd::ListenerClient::open(endpoint.c_str(), Clock::now() + std::chrono::seconds{2}, {});
        EXPECT_EQ(stale.nonce(), vanished);
        const std::uint32_t claimed = stale.claim();
        header.object.fields.nonce = owner->nonce();
        EXPECT_FALSE(stale.confirmClaim());
        EXPECT_FALSE(stale.holdsSlot());
        EXPECT_EQ(rd::slotState(owner->slot(claimed).word.value.load()),
                  static_cast<std::uint32_t>(rd::ListenerSlotState::Free));
        EXPECT_FALSE(tokenHeldSeenFromAnotherThread(owner->memory(), rd::claimantRole(claimed)));
    }
    restore();
    mpcabi::detail::clearLastError();
}

TEST(TransportListener, EndpointInUseWhileTheOwnerTokenIsHeld)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lsinuse");
    OwnerThread server{endpoint};
    EXPECT_TRUE(server.failure().empty());
    EXPECT_TRUE(server.nonce() != 0U);

    const Clock::time_point start = Clock::now();
    expectFailure(thrownBy(
                      [&endpoint]
                      {
                          static_cast<void>(rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{},
                                                                     std::chrono::seconds{1}));
                      }),
                  ThrewRpcError, LastErrorCode::OsError, {"endpoint " + endpoint + " is in use by a live server"},
                  "a second server");
    // A published listener is not waited for.
    EXPECT_TRUE((Clock::now() - start) < rd::ListenerStartGrace);

    // The failed start changed nothing.
    const rd::ListenerClient client =
        rd::ListenerClient::open(endpoint.c_str(), Clock::now() + std::chrono::seconds{2}, {});
    EXPECT_EQ(client.nonce(), server.nonce());
    server.stop();
    mpcabi::detail::clearLastError();
}

TEST(TransportListener, TakesOverAnObjectWhoseOwnerIsGone)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lstakeover");
    constexpr std::uint64_t staleNonce = 0x1122334455667788ULL;
    const auto staleSequence = static_cast<std::uint32_t>(staleNonce & rd::SlotSequenceMask);
    mpcabi::os::SharedMemory stale = mpcabi::test::createStaleListener(endpoint, staleNonce, 0640U);
    auto& staleHeader = *static_cast<rd::ListenerHeader*>(stale.data());
    // Leftovers of the dead server: an accept thread counted asleep on the doorbell, claimants that died in several
    // states, one of them asleep on its word, and a slot word holding garbage.
    staleHeader.doorbell.word.value.store(5U);
    staleHeader.doorbell.word.sleepers.store(1U);
    rd::listenerSlotAt(stale.data(), 2U)
        .word.value.store(rd::listenerSlotWord(staleSequence + 1U, rd::ListenerSlotState::Claimed));
    rd::listenerSlotAt(stale.data(), 2U).word.sleepers.store(1U);
    rd::listenerSlotAt(stale.data(), 9U)
        .word.value.store(rd::listenerSlotWord(staleSequence + 1U, rd::ListenerSlotState::Accepted));
    rd::listenerSlotAt(stale.data(), 63U).word.value.store(0xDEADBEEFU);

    const Clock::time_point start = Clock::now();
    const auto owner = rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{}, std::chrono::seconds{1});
    EXPECT_TRUE((Clock::now() - start) < rd::ListenerStartGrace);
    EXPECT_TRUE(owner->tookOver());
    EXPECT_TRUE((owner->nonce() != staleNonce) && (owner->nonce() != 0U));

    // The stale handle maps the same object: the new incarnation is published there.
    EXPECT_EQ(staleHeader.object.magic.load(), rd::ObjectMagic);
    EXPECT_EQ(staleHeader.object.fields.nonce, owner->nonce());
    EXPECT_EQ(staleHeader.doorbell.word.value.load(), 6U);
    EXPECT_EQ(staleHeader.doorbell.word.sleepers.load(), 0U);
    const auto sequence = static_cast<std::uint32_t>(owner->nonce() & rd::SlotSequenceMask);
    for (std::uint32_t index = 0U; index < rd::ListenerSlotCount; ++index)
    {
        const mpcabi::thread::SharedWaitWord& word = rd::listenerSlotAt(stale.data(), index).word;
        EXPECT_EQ(word.value.load(), rd::listenerSlotWord(sequence, rd::ListenerSlotState::Free));
        EXPECT_EQ(word.sleepers.load(), 0U);
    }
#if !defined(_WIN32)
    // The server's own mode applies.
    struct stat status
    {
    };
    EXPECT_EQ(::fstat(static_cast<int>(stale.nativeDescriptor()), &status), 0);
    EXPECT_EQ(static_cast<std::uint32_t>(status.st_mode & 0777U), 0600U);
#endif

    // Clients find the new incarnation under the new names.
    {
        rd::ListenerClient client =
            rd::ListenerClient::open(endpoint.c_str(), Clock::now() + std::chrono::seconds{2}, {});
        EXPECT_EQ(client.nonce(), owner->nonce());
        EXPECT_EQ(client.claim(), 0U);
        EXPECT_TRUE(client.confirmClaim());
    }
    owner->teardown();
    EXPECT_EQ(staleHeader.object.magic.load(), 0U);
}

TEST(TransportListener, TakeoverRevokesSlotsOfLiveClaimants)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lsrevoke");
    constexpr std::uint64_t staleNonce = 0x0F0E0D0C0B0A0908ULL;
    const auto staleSequence = static_cast<std::uint32_t>(staleNonce & rd::SlotSequenceMask);
    mpcabi::os::SharedMemory stale = mpcabi::test::createStaleListener(endpoint, staleNonce);
    // A live claimant of the earlier incarnation holds token 4 and slot 3, and sleeps on its word.
    mpcabi::test::ClaimantHelper claimant{stale, {3U}, true};
    EXPECT_EQ(claimant.held(), 1U);
    mpcabi::thread::SharedWaitWord& slot3 = rd::listenerSlotAt(stale.data(), 3U).word;
    const std::uint32_t claimed = slot3.value.load();
    EXPECT_EQ(claimed, rd::listenerSlotWord(staleSequence + 1U, rd::ListenerSlotState::Claimed));
    slot3.sleepers.store(1U);

    const auto owner = rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{}, std::chrono::seconds{1});
    EXPECT_TRUE(owner->tookOver());
    // Revoked with its sequence, and its sleeper still counted.
    EXPECT_EQ(slot3.value.load(), rd::listenerSlotWord(staleSequence + 1U, rd::ListenerSlotState::Revoked));
    EXPECT_EQ(slot3.sleepers.load(), 1U);
    const auto sequence = static_cast<std::uint32_t>(owner->nonce() & rd::SlotSequenceMask);
    EXPECT_EQ(owner->slot(4U).word.value.load(), rd::listenerSlotWord(sequence, rd::ListenerSlotState::Free));

    // A connect claims another slot at once.
    const Clock::time_point start = Clock::now();
    {
        rd::ListenerClient client =
            rd::ListenerClient::open(endpoint.c_str(), Clock::now() + std::chrono::seconds{2}, {});
        const std::uint32_t index = client.claim();
        EXPECT_TRUE(index != 3U);
        EXPECT_TRUE(client.confirmClaim());
    }
    EXPECT_TRUE((Clock::now() - start) < std::chrono::seconds{1});

    // While the claimant lives, probes leave its slot alone; once it released its token, the slot comes back.
    const rd::ListenerScan scan = owner->scan(Clock::now());
    EXPECT_EQ(scan.watched, std::uint64_t{1U} << 3U);
    static_cast<void>(owner->probeAndReclaim(Clock::now() + std::chrono::hours{1}));
    EXPECT_EQ(slot3.value.load(), rd::listenerSlotWord(staleSequence + 1U, rd::ListenerSlotState::Revoked));
    claimant.release();
    static_cast<void>(owner->scan(Clock::now()));
    // The probe above, an hour ahead, scheduled the next one a period after that.
    static_cast<void>(owner->probeAndReclaim(Clock::now() + std::chrono::hours{2}));
    EXPECT_EQ(slot3.value.load(), rd::listenerSlotWord(staleSequence + 2U, rd::ListenerSlotState::Free));
    EXPECT_EQ(slot3.sleepers.load(), 0U);
    EXPECT_TRUE(owner->nextProbe() == Clock::time_point::max());
}

TEST(TransportListener, UnpublishedObjectIsBusyDuringTheGracePeriod)
{
    // An object that is not published yet belongs to a server still creating it: it is taken over only once the
    // grace period passed.
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lsgrace");
    mpcabi::os::SharedMemoryOptions options{};
    options.keepDescriptor = true;
    mpcabi::os::SharedMemory unpublished = mpcabi::os::SharedMemory::createNew(
        rd::listenerObjectName(endpoint.c_str()).c_str(), rd::ListenerBytes, options);
    Clock::time_point start = Clock::now();
    const auto owner = rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{}, std::chrono::seconds{1});
    Clock::duration elapsed = Clock::now() - start;
    EXPECT_TRUE(elapsed >= (rd::ListenerStartGrace - std::chrono::milliseconds{20}));
    EXPECT_TRUE(elapsed < std::chrono::seconds{5});
    EXPECT_TRUE(owner->tookOver());
    EXPECT_EQ(owner->header().object.magic.load(), rd::ObjectMagic);
    owner->teardown();

    // An object too small for a listener stays unusable.
    const std::string small = mpcabi::test::uniqueEndpoint("lssmall");
    mpcabi::os::SharedMemory tooSmall =
        mpcabi::os::SharedMemory::createNew(rd::listenerObjectName(small.c_str()).c_str(), 64U, options);
    start = Clock::now();
    expectFailure(thrownBy(
                      [&small] {
                          static_cast<void>(rd::ListenerOwner::start(small.c_str(), mpcabi::os::ObjectAccess{},
                                                                     std::chrono::seconds{1}));
                      }),
                  ThrewRpcError, LastErrorCode::OsError,
                  {"is unusable; remove it if no server is running", "fewer than the 4288"}, "a short object");
    elapsed = Clock::now() - start;
    EXPECT_TRUE(elapsed >= (rd::ListenerStartGrace - std::chrono::milliseconds{20}));
    mpcabi::detail::clearLastError();
}

TEST(TransportListener, StalledCreatorStartsWhereClientsFindIt)
{
    // A creator stalls between createNew and its owner token. Another server waits out the grace period, takes the
    // unpublished object over and stops again, so the creator then gets a free token on an object that was used.
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lsstalled");
    const std::size_t leakedBefore = rd::leakedBoxCount();
    const mpcabi::test::ScopedTestHook<rd::TestHooks::AfterListenerCreated> hook{rd::TestHooks::afterListenerCreated,
                                                                                 &stallListenerStartOnce};
    std::unique_ptr<OwnerThread> creator;
    ListenerStall stall;
    creator = std::make_unique<OwnerThread>(endpoint, false);
    EXPECT_TRUE(stall.waitStalled());
    {
        OwnerThread other{endpoint};
        EXPECT_TRUE(other.failure().empty());
        EXPECT_TRUE(other.tookOver());
        other.stop();
    }
    stall.release();
    EXPECT_TRUE(creator->waitStarted(std::chrono::seconds{10}));
    EXPECT_TRUE(creator->failure().empty());

    // Clients reach the creator, and it holds the endpoint.
    {
        const rd::ListenerClient client =
            rd::ListenerClient::open(endpoint.c_str(), Clock::now() + std::chrono::seconds{2}, {});
        EXPECT_EQ(client.nonce(), creator->nonce());
    }
    expectFailure(thrownBy(
                      [&endpoint]
                      {
                          static_cast<void>(rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{},
                                                                     std::chrono::seconds{1}));
                      }),
                  ThrewRpcError, LastErrorCode::OsError, {"endpoint " + endpoint + " is in use by a live server"},
                  "a server while the creator runs");
#if !defined(_WIN32)
    // The other server's teardown removed the name. The creator kept its creating handle, which would remove the name
    // again, and created a new object.
    EXPECT_FALSE(creator->tookOver());
    EXPECT_EQ(rd::leakedBoxCount(), leakedBefore + 1U);
#else
    // A section keeps its name while a handle is open, so the creator took its object over in place.
    EXPECT_TRUE(creator->tookOver());
    EXPECT_EQ(rd::leakedBoxCount(), leakedBefore);
#endif
    creator->stop();
    mpcabi::detail::clearLastError();
}

TEST(TransportListener, TakeoverRacingTheOwnersTeardownStartsWhereClientsFindIt)
{
    // A server opens a published listener, and its owner tears down before that server takes the owner token: magic
    // 0, the name removed (Linux), then the token released.
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lsraced");
    auto owner = std::make_unique<OwnerThread>(endpoint);
    EXPECT_TRUE(owner->failure().empty());
    const mpcabi::test::ScopedTestHook<rd::TestHooks::BeforeListenerTakeover> hook{
        rd::TestHooks::beforeListenerTakeover, &stallListenerStartOnce};
    std::unique_ptr<OwnerThread> taker;
    ListenerStall stall;
    taker = std::make_unique<OwnerThread>(endpoint, false);
    EXPECT_TRUE(stall.waitStalled());
    owner->stop();
    owner.reset();
    stall.release();
    EXPECT_TRUE(taker->waitStarted(std::chrono::seconds{10}));
    EXPECT_TRUE(taker->failure().empty());
    {
        const rd::ListenerClient client =
            rd::ListenerClient::open(endpoint.c_str(), Clock::now() + std::chrono::seconds{2}, {});
        EXPECT_EQ(client.nonce(), taker->nonce());
    }
#if !defined(_WIN32)
    // The name was gone, so the taker created a new object.
    EXPECT_FALSE(taker->tookOver());
#else
    // The taker's handle kept the section and its name, so it took the object over.
    EXPECT_TRUE(taker->tookOver());
#endif
    taker->stop();
}

TEST(TransportListener, LateTeardownLeavesANewerServerAlone)
{
#if defined(_WIN32)
    // Windows releases the owner mutex when the thread that took it exits, and a newer server takes the object over.
    // The earlier ListenerOwner, destroyed later on another thread, must not unpublish the newer server.
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lslate");
    std::unique_ptr<rd::ListenerOwner> abandoned;
    mpcabi::test::ThreadGroup starter;
    starter.spawn(
        [&endpoint, &abandoned] {
            abandoned = rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{}, std::chrono::seconds{1});
        });
    starter.joinAll();
    mpcabi::test::expectNoWorkerFailure(starter);
    EXPECT_TRUE(abandoned != nullptr);
    OwnerThread newer{endpoint};
    EXPECT_TRUE(newer.failure().empty());
    EXPECT_TRUE(newer.tookOver());
    abandoned.reset();
    {
        const rd::ListenerClient client =
            rd::ListenerClient::open(endpoint.c_str(), Clock::now() + std::chrono::seconds{2}, {});
        EXPECT_EQ(client.nonce(), newer.nonce());
    }
    newer.stop();
#else
    std::cout << "Linux keeps the owner token when the thread that took it exits\n";
#endif
}

TEST(TransportListener, SlotStateMachineRoundTrip)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lsroundtrip");
    const auto owner = rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{}, std::chrono::seconds{1});
    const auto base = static_cast<std::uint32_t>(owner->nonce() & rd::SlotSequenceMask);
    rd::ListenerClient client = rd::ListenerClient::open(endpoint.c_str(), Clock::now() + std::chrono::seconds{2}, {});
    EXPECT_EQ(client.nonce(), owner->nonce());
    const std::atomic<std::uint32_t>& doorbell = owner->doorbell().value();
    const std::uint32_t rung = doorbell.load();

    const std::uint32_t index = client.claim();
    std::atomic<std::uint32_t>& word = owner->slot(index).word.value;
    EXPECT_EQ(index, 0U);
    EXPECT_EQ(word.load(), rd::listenerSlotWord(base + 1U, rd::ListenerSlotState::Claimed));
    EXPECT_EQ(doorbell.load(), rung + 1U);
    EXPECT_TRUE(tokenHeldSeenFromAnotherThread(owner->memory(), rd::claimantRole(index)));
    EXPECT_TRUE(client.confirmClaim());

    const rd::ProcessRecord self = rd::processRecord();
    client.request(self, static_cast<std::uint32_t>(mpcabi::rpc::MaxStackBytes));
    EXPECT_EQ(word.load(), rd::listenerSlotWord(base + 1U, rd::ListenerSlotState::Requested));
    EXPECT_EQ(doorbell.load(), rung + 2U);

    const rd::ListenerScan scan = owner->scan(Clock::now());
    EXPECT_EQ(scan.requested, std::uint64_t{1U} << index);
    EXPECT_EQ(scan.watched, std::uint64_t{1U} << index);
    const std::uint32_t requested = word.load();
    rd::ListenerRequest request{};
    EXPECT_TRUE(owner->beginServe(index, requested, request));
    EXPECT_EQ(word.load(), rd::listenerSlotWord(base + 1U, rd::ListenerSlotState::Creating));
    EXPECT_EQ(request.client.processId, self.processId);
    EXPECT_EQ(request.client.startToken, self.startToken);
    EXPECT_EQ(request.clientStackBound, mpcabi::rpc::MaxStackBytes);
    EXPECT_FALSE(owner->beginServe(index, requested, request));
    EXPECT_TRUE(owner->finishServe(index, requested, rd::ConnectRejectReason::None, 42U));
    EXPECT_EQ(word.load(), rd::listenerSlotWord(base + 1U, rd::ListenerSlotState::Accepted));

    client.waitForResult(Clock::now() + std::chrono::seconds{2});
    EXPECT_TRUE(client.holdsSlot());
    EXPECT_EQ(client.finish(), 42U);
    EXPECT_FALSE(client.holdsSlot());
    EXPECT_EQ(word.load(), rd::listenerSlotWord(base + 1U, rd::ListenerSlotState::Free));
    EXPECT_FALSE(tokenHeldSeenFromAnotherThread(owner->memory(), rd::claimantRole(index)));
    EXPECT_EQ(owner->scan(Clock::now()).watched, 0U);
    EXPECT_TRUE(owner->nextProbe() == Clock::time_point::max());
}

TEST(TransportListener, ClaimAndFullListenerRingTheDoorbell)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lsfull");
    const auto owner = rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{}, std::chrono::seconds{1});
    const std::atomic<std::uint32_t>& doorbell = owner->doorbell().value();
    rd::ListenerClient client = rd::ListenerClient::open(endpoint.c_str(), Clock::now() + std::chrono::seconds{2}, {});
    const std::uint32_t rung = doorbell.load();
    const std::uint32_t index = client.claim();
    EXPECT_EQ(doorbell.load(), rung + 1U);
    EXPECT_TRUE(client.confirmClaim());
    client.request(rd::processRecord(), static_cast<std::uint32_t>(mpcabi::rpc::MaxStackBytes));
    EXPECT_EQ(doorbell.load(), rung + 2U);
    // A cancel rings too and gives the slot back.
    EXPECT_TRUE(client.cancel());
    EXPECT_EQ(doorbell.load(), rung + 3U);
    EXPECT_FALSE(client.holdsSlot());
    EXPECT_EQ(rd::slotState(owner->slot(index).word.value.load()),
              static_cast<std::uint32_t>(rd::ListenerSlotState::Free));
    EXPECT_FALSE(tokenHeldSeenFromAnotherThread(owner->memory(), rd::claimantRole(index)));

    // A full listener fails at once, after ringing so that the accept thread probes the busy slots.
    std::vector<std::uint32_t> every(rd::ListenerSlotCount);
    for (std::uint32_t slot = 0U; slot < rd::ListenerSlotCount; ++slot)
    {
        every[slot] = slot;
    }
    mpcabi::test::ClaimantHelper claimants{owner->memory(), every, true};
    EXPECT_EQ(claimants.held(), rd::ListenerSlotCount);
    const std::uint32_t full = doorbell.load();
    const Clock::time_point start = Clock::now();
    expectFailure(thrownBy([&client] { static_cast<void>(client.claim()); }), ThrewRpcError, LastErrorCode::Exhausted,
                  {"all 64 listener slots of endpoint " + endpoint + " are busy; retry"}, "a full listener");
    // At once: nothing is waited for. The margin covers a loaded machine.
    EXPECT_TRUE((Clock::now() - start) < std::chrono::milliseconds{500});
    EXPECT_EQ(doorbell.load(), full + 1U);

    // Once the claimants are gone, the accept side reclaims their slots and claims work again.
    claimants.release();
    static_cast<void>(owner->scan(Clock::now()));
    static_cast<void>(owner->probeAndReclaim(Clock::now() + std::chrono::hours{1}));
    EXPECT_EQ(client.claim(), 0U);
    mpcabi::detail::clearLastError();
}

TEST(TransportListener, ReclaimsTheSlotOfADeadClaimant)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lsreclaim");
    const std::chrono::milliseconds period{50};
    const auto owner = rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{}, period);
    mpcabi::test::ClaimantHelper dead{owner->memory(), {5U}, true};
    mpcabi::test::ClaimantHelper alive{owner->memory(), {6U}, true};
    mpcabi::thread::SharedWaitWord& slot5 = owner->slot(5U).word;
    const std::uint32_t claimed5 = slot5.value.load();
    const std::uint32_t claimed6 = owner->slot(6U).word.value.load();
    EXPECT_EQ(rd::slotState(claimed5), static_cast<std::uint32_t>(rd::ListenerSlotState::Claimed));
    // It died asleep; Windows still counts it.
    slot5.sleepers.store(1U);
    dead.release();

    const Clock::time_point now = Clock::now();
    const rd::ListenerScan scan = owner->scan(now);
    EXPECT_EQ(scan.watched, (std::uint64_t{1U} << 5U) | (std::uint64_t{1U} << 6U));
    EXPECT_EQ(scan.requested, 0U);
    EXPECT_TRUE(owner->nextProbe() == (now + period));
    // Not due yet: nothing is probed.
    EXPECT_TRUE(owner->probeAndReclaim(now) == (now + period));
    EXPECT_EQ(slot5.value.load(), claimed5);

    EXPECT_TRUE(owner->probeAndReclaim(now + period) == (now + (2 * period)));
    EXPECT_EQ(slot5.value.load(),
              rd::listenerSlotWord(rd::nextSlotSequence(rd::slotSequence(claimed5)), rd::ListenerSlotState::Free));
    EXPECT_EQ(slot5.sleepers.load(), 0U);
    EXPECT_EQ(owner->slot(6U).word.value.load(), claimed6);

    alive.release();
    EXPECT_TRUE(owner->probeAndReclaim(now + (2 * period)) == Clock::time_point::max());
    EXPECT_EQ(rd::slotState(owner->slot(6U).word.value.load()),
              static_cast<std::uint32_t>(rd::ListenerSlotState::Free));
}

TEST(TransportWaitWord, SleeperCountResetUnderASleeperStaysAtZero)
{
#if defined(_WIN32)
    // A listener reclaim stores 0 into the sleeper count of a slot word whose claimant token looks free, and a live
    // claimant that the probe could not see may still sleep there.
    mpcabi::thread::SharedWaitWord word{};
    mpcabi::thread::initializeSharedWaitWord(word, 0U);
    mpcabi::thread::SharedWaitWordRef ref{word, nullptr, 0U, mpcabi::thread::WaitWordSide::Creator,
                                          mpcabi::thread::WakeMode::SingleSleeper};
    std::atomic<int> first{-1};
    std::atomic<int> second{-1};
    mpcabi::test::ThreadGroup group;
    group.spawn([&ref, &first]
                { first.store(static_cast<int>(ref.wait(0U, Clock::now() + std::chrono::milliseconds{300}))); });
    EXPECT_TRUE(mpcabi::test::waitUntil([&word] { return word.sleepers.load() == 1U; }, std::chrono::seconds{5}));
    word.sleepers.store(0U);
    group.joinAll();
    EXPECT_EQ(first.load(), static_cast<int>(mpcabi::thread::WaitResult::TimedOut));
    EXPECT_EQ(word.sleepers.load(), 0U);

    // The word takes the next sleeper, and a wake reaches it.
    group.spawn([&ref, &second]
                { second.store(static_cast<int>(ref.wait(0U, Clock::now() + std::chrono::seconds{5}))); });
    EXPECT_TRUE(mpcabi::test::waitUntil([&word] { return word.sleepers.load() == 1U; }, std::chrono::seconds{5}));
    word.value.store(1U);
    EXPECT_TRUE(ref.wakeOne());
    group.joinAll();
    EXPECT_EQ(second.load(), static_cast<int>(mpcabi::thread::WaitResult::Woken));
    EXPECT_EQ(word.sleepers.load(), 0U);
    EXPECT_FALSE(ref.broken());
#else
    std::cout << "Linux sleeps on the word with a futex and keeps no sleeper count\n";
#endif
}

TEST(TransportListener, ReclaimingAClaimantTheProbeCannotSeeKeepsTheSlotUsable)
{
#if defined(_WIN32)
    // A client grants the server's account SYNCHRONIZE on its claimant mutex. This client's DACL
    // denies it to everyone, so the probe cannot open the mutex and takes the live claimant's token for free.
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lshidden");
    const auto owner = rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{}, std::chrono::seconds{1});
    std::atomic<int> hiddenSlot{-1};
    std::atomic<std::int64_t> endedAt{0};
    Thrown thrown{ThrewNothing, -1, std::string{}};
    std::atomic<int> nextSlot{-1};
    std::atomic<std::uint32_t> connectionId{0U};
    mpcabi::test::ThreadGroup group;
    group.spawn(
        [&endpoint, &hiddenSlot, &endedAt, &thrown, &group]
        {
            mpcabi::os::ObjectAccess hidden{};
            hidden.windowsSecurityDescriptor = "D:P(D;;0x00100000;;;WD)(A;;GA;;;WD)";
            rd::ListenerClient client =
                rd::ListenerClient::open(endpoint.c_str(), Clock::now() + std::chrono::seconds{5}, hidden);
            const std::uint32_t index = client.claim();
            group.check(client.confirmClaim(), "the hidden claim stands");
            client.request(rd::processRecord(), static_cast<std::uint32_t>(mpcabi::rpc::MaxStackBytes));
            hiddenSlot.store(static_cast<int>(index));
            thrown = thrownBy([&client] { client.waitForResult(Clock::now() + std::chrono::seconds{5}); });
            endedAt.store(static_cast<std::int64_t>(Clock::now().time_since_epoch().count()));
        });
    EXPECT_TRUE(mpcabi::test::waitUntil([&hiddenSlot] { return hiddenSlot.load() >= 0; }, std::chrono::seconds{5}));
    const auto index = static_cast<std::uint32_t>(hiddenSlot.load());
    mpcabi::thread::SharedWaitWord& word = owner->slot(index).word;
    EXPECT_TRUE(mpcabi::test::waitUntil([&word] { return word.sleepers.load() == 1U; }, std::chrono::seconds{5}));
    EXPECT_TRUE(rd::livenessTokenFree(owner->memory(), rd::claimantRole(index)));
    const std::uint32_t requested = word.value.load();
    static_cast<void>(owner->scan(Clock::now()));
    const Clock::time_point reclaimedAt = Clock::now();
    static_cast<void>(owner->probeAndReclaim(Clock::now() + std::chrono::hours{1}));
    group.joinAll();
    mpcabi::test::expectNoWorkerFailure(group);

    // The reclaim woke the live claimant, which failed at once rather than at its deadline, and its wait left the
    // sleeper count at 0.
    expectFailure(thrown, ThrewTransportError, LastErrorCode::Timeout, {"was reclaimed while connecting"},
                  "a reclaimed live claimant");
    const Clock::time_point ended{Clock::duration{endedAt.load()}};
    EXPECT_TRUE((ended - reclaimedAt) < std::chrono::seconds{2});
    EXPECT_EQ(word.sleepers.load(), 0U);
    EXPECT_EQ(word.value.load(),
              rd::listenerSlotWord(rd::nextSlotSequence(rd::slotSequence(requested)), rd::ListenerSlotState::Free));

    // The next client claims the same slot, sleeps on its word and is served.
    group.spawn(
        [&endpoint, &nextSlot, &connectionId, &group]
        {
            rd::ListenerClient client =
                rd::ListenerClient::open(endpoint.c_str(), Clock::now() + std::chrono::seconds{5}, {});
            const std::uint32_t claimed = client.claim();
            group.check(client.confirmClaim(), "the next claim stands");
            client.request(rd::processRecord(), static_cast<std::uint32_t>(mpcabi::rpc::MaxStackBytes));
            nextSlot.store(static_cast<int>(claimed));
            client.waitForResult(Clock::now() + std::chrono::seconds{5});
            connectionId.store(client.finish());
        });
    EXPECT_TRUE(mpcabi::test::waitUntil([&nextSlot] { return nextSlot.load() >= 0; }, std::chrono::seconds{5}));
    EXPECT_EQ(nextSlot.load(), static_cast<int>(index));
    EXPECT_TRUE(mpcabi::test::waitUntil([&word] { return word.sleepers.load() == 1U; }, std::chrono::seconds{5}));
    const std::uint32_t nextRequested = word.value.load();
    rd::ListenerRequest request{};
    EXPECT_TRUE(owner->beginServe(index, nextRequested, request));
    EXPECT_TRUE(owner->finishServe(index, nextRequested, rd::ConnectRejectReason::None, 11U));
    group.joinAll();
    mpcabi::test::expectNoWorkerFailure(group);
    EXPECT_EQ(connectionId.load(), 11U);
    EXPECT_EQ(word.sleepers.load(), 0U);
    mpcabi::detail::clearLastError();
#else
    std::cout << "Linux probes claimant tokens through the listener's descriptor and sees every live claimant\n";
#endif
}

TEST(TransportListener, WaitingClientFailsAtOnceWhenItsSlotWordChanges)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lschange");
    const auto owner = rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{}, std::chrono::seconds{1});
    for (int change = 0; change < 3; ++change)
    {
        std::atomic<int> requestedSlot{-1};
        std::atomic<std::int64_t> endedAt{0};
        Thrown thrown{ThrewNothing, -1, std::string{}};
        bool stillHolds = true;
        bool tokenHeld = true;
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [&endpoint, &requestedSlot, &endedAt, &thrown, &stillHolds, &tokenHeld, &group]
            {
                rd::ListenerClient client =
                    rd::ListenerClient::open(endpoint.c_str(), Clock::now() + std::chrono::seconds{5}, {});
                const std::uint32_t index = client.claim();
                group.check(client.confirmClaim(), "the claim stands");
                client.request(rd::processRecord(), static_cast<std::uint32_t>(mpcabi::rpc::MaxStackBytes));
                requestedSlot.store(static_cast<int>(index));
                thrown = thrownBy([&client] { client.waitForResult(Clock::now() + std::chrono::seconds{5}); });
                endedAt.store(static_cast<std::int64_t>(Clock::now().time_since_epoch().count()));
                stillHolds = client.holdsSlot();
                // Before the client goes: its destructor would release the token too.
                tokenHeld = tokenHeldSeenFromAnotherThread(client.memory(), rd::claimantRole(index));
            });
        EXPECT_TRUE(
            mpcabi::test::waitUntil([&requestedSlot] { return requestedSlot.load() >= 0; }, std::chrono::seconds{5}));
        const auto index = static_cast<std::uint32_t>(requestedSlot.load());
        std::atomic<std::uint32_t>& word = owner->slot(index).word.value;
        const std::uint32_t sequence = rd::slotSequence(word.load());
        // Revoked, an unknown state, then another sequence.
        const std::uint32_t changed = (change == 0) ? rd::listenerSlotWord(sequence, rd::ListenerSlotState::Revoked)
                                      : (change == 1)
                                          ? rd::makeSlotWord(sequence, 0x5AU)
                                          : rd::listenerSlotWord(sequence + 7U, rd::ListenerSlotState::Requested);
        const Clock::time_point changedAt = Clock::now();
        word.store(changed);
        EXPECT_TRUE(owner->slotWord(index).wakeOne());
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);

        expectFailure(thrown, ThrewTransportError, LastErrorCode::Timeout, {"was reclaimed while connecting"},
                      "a changed slot word");
        const Clock::time_point ended{Clock::duration{endedAt.load()}};
        EXPECT_TRUE((ended - changedAt) < std::chrono::milliseconds{100});
        EXPECT_FALSE(stillHolds);
        EXPECT_FALSE(tokenHeld);
        EXPECT_EQ(word.load(), changed);

        // The accept side reclaims the slot for the next round.
        static_cast<void>(owner->scan(Clock::now()));
        static_cast<void>(owner->probeAndReclaim(Clock::now() + std::chrono::hours{1}));
        EXPECT_EQ(rd::slotState(word.load()), static_cast<std::uint32_t>(rd::ListenerSlotState::Free));
    }
    mpcabi::detail::clearLastError();
}

TEST(TransportListener, RejectionsMapToTheirErrors)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lsreject");
    const auto owner = rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{}, std::chrono::seconds{1});
    struct Rejection final
    {
        std::uint32_t reason;
        int kind;
        LastErrorCode code;
        const char* part;
    };
    const Rejection rejections[] = {
        {static_cast<std::uint32_t>(rd::ConnectRejectReason::Stopping), ThrewTransportError, LastErrorCode::Closed,
         "is stopping"},
        {static_cast<std::uint32_t>(rd::ConnectRejectReason::StackBound), ThrewTransportError,
         LastErrorCode::ProtocolMismatch, "MPCABI_MAX_STACK_BYTES"},
        {static_cast<std::uint32_t>(rd::ConnectRejectReason::ConnectionLimit), ThrewRpcError, LastErrorCode::Exhausted,
         "no connection ids left"},
        {static_cast<std::uint32_t>(rd::ConnectRejectReason::ThreadStart), ThrewRpcError, LastErrorCode::Exhausted,
         "could not start the thread"},
        {static_cast<std::uint32_t>(rd::ConnectRejectReason::ObjectCreation), ThrewRpcError, LastErrorCode::OsError,
         "could not create the control block"},
        {static_cast<std::uint32_t>(rd::ConnectRejectReason::HandlerRefused), ThrewRpcError,
         LastErrorCode::RuntimeError, "refused the connection"},
        {static_cast<std::uint32_t>(rd::ConnectRejectReason::InvalidRequest), ThrewTransportError,
         LastErrorCode::ProtocolMismatch, "found the connect request invalid"},
        {99U, ThrewTransportError, LastErrorCode::ProtocolMismatch, "unknown reject reason 99"}};
    for (const Rejection& rejection : rejections)
    {
        rd::ListenerClient client =
            rd::ListenerClient::open(endpoint.c_str(), Clock::now() + std::chrono::seconds{2}, {});
        const std::uint32_t index = client.claim();
        EXPECT_TRUE(client.confirmClaim());
        client.request(rd::processRecord(), static_cast<std::uint32_t>(mpcabi::rpc::MaxStackBytes));
        if (rejection.reason == static_cast<std::uint32_t>(rd::ConnectRejectReason::Stopping))
        {
            // A stopping server rejects every pending request at once.
            EXPECT_EQ(owner->rejectRequested(rd::ConnectRejectReason::Stopping), 1U);
        }
        else
        {
            const std::uint32_t requested = owner->slot(index).word.value.load();
            rd::ListenerRequest request{};
            EXPECT_TRUE(owner->beginServe(index, requested, request));
            EXPECT_TRUE(
                owner->finishServe(index, requested, static_cast<rd::ConnectRejectReason>(rejection.reason), 0U));
        }
        expectFailure(thrownBy([&client] { client.waitForResult(Clock::now() + std::chrono::seconds{2}); }),
                      rejection.kind, rejection.code, {rejection.part}, rejection.part);
        EXPECT_FALSE(client.holdsSlot());
        EXPECT_EQ(rd::slotState(owner->slot(index).word.value.load()),
                  static_cast<std::uint32_t>(rd::ListenerSlotState::Free));
        EXPECT_FALSE(tokenHeldSeenFromAnotherThread(owner->memory(), rd::claimantRole(index)));
    }
    mpcabi::detail::clearLastError();
}

TEST(TransportListener, TeardownUnpublishesAndFreesTheEndpoint)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lsteardown");
    auto owner = rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{}, std::chrono::seconds{1});
    EXPECT_FALSE(owner->tookOver());
    owner->teardown();
    owner->teardown();
    EXPECT_EQ(owner->header().object.magic.load(), 0U);
    EXPECT_FALSE(tokenHeldSeenFromAnotherThread(owner->memory(), rd::ListenerOwnerRole));
    // A client sees no listener; once the old owner is gone, a new server creates a fresh one at once.
    expectFailure(thrownBy(
                      [&endpoint] {
                          static_cast<void>(rd::ListenerClient::open(endpoint.c_str(),
                                                                     Clock::now() + std::chrono::milliseconds{30}, {}));
                      }),
                  ThrewTransportError, LastErrorCode::Timeout, {"no listener of endpoint " + endpoint},
                  "after teardown");
    owner.reset();
    const Clock::time_point start = Clock::now();
    const auto next = rd::ListenerOwner::start(endpoint.c_str(), mpcabi::os::ObjectAccess{}, std::chrono::seconds{1});
    EXPECT_FALSE(next->tookOver());
    EXPECT_TRUE((Clock::now() - start) < rd::ListenerStartGrace);
    mpcabi::detail::clearLastError();
}
