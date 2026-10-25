// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <atomic>
#include <cstddef>
#include <cstring>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/rpc/detail/control_block.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/test_hooks.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <new>
#include <string>
#include <utility>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        using mpcabi::detail::LastErrorCode;

        // Roles of the control block's wait words.
        constexpr std::uint32_t ServerDoorbellRole = 0U;
        constexpr std::uint32_t ClientDoorbellRole = 1U;
        constexpr std::uint32_t ReleaseSpaceRole = 2U;

        constexpr std::uint32_t ControlBlockHeaderBytes = static_cast<std::uint32_t>(sizeof(ControlBlockHeader));

        /// One WireValues field and the option it reflects.
        struct WireCheck final
        {
            const char* option;
            std::uint32_t WireValues::*field;
        };

        constexpr std::array<WireCheck, 6U> WireChecks{
            {{"MPCABI_MAX_FUNCTION_NAME_BYTES", &WireValues::maxFunctionNameBytes},
             {"MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES", &WireValues::maxCallbackTypeNameBytes},
             {"MPCABI_MAX_CALLBACK_POINTER_COPY_COUNT", &WireValues::maxCallbackPointerCopyCount},
             {"MPCABI_MAX_OBJECT_NAME_BYTES", &WireValues::maxObjectNameBytes},
             {"error text bytes (ErrorTextBytes)", &WireValues::errorTextBytes},
             {"message header bytes (sizeof(MessageHeader))", &WireValues::messageHeaderBytes}}};

        [[noreturn]] void failMismatch(const std::string& message)
        {
            fail<TransportError>(LastErrorCode::ProtocolMismatch, message);
        }

        std::string text(const std::uint64_t value)
        {
            return std::to_string(value);
        }

        /// Throws ProtocolMismatch naming `field` unless the stored value is the one the layout implies.
        void checkLayoutValue(const std::string& where, const char* const field, const std::uint64_t stored,
                              const std::uint64_t expected)
        {
            if (stored != expected)
            {
                failMismatch(where + " layout: " + field + " is " + text(stored) + ", but its stack size and link " +
                             "limit give " + text(expected));
            }
        }

        /// Validates the copies of a control block's fields and returns its layout.
        ControlBlockLayout validateFields(const ObjectFields& object, const ControlBlockFields& fields,
                                          const std::uint64_t nonce, const std::uint32_t connectionId,
                                          const std::size_t mappedBytes, const ObjectName& name)
        {
            const std::string where = std::string{"control block "} + name.c_str();
            if (object.kind != static_cast<std::uint32_t>(ObjectKind::ControlBlock))
            {
                failMismatch(where + " has object kind " + text(object.kind) + ", not a control block");
            }
            if (object.protocolVersion != ProtocolVersion)
            {
                failMismatch("protocol version: server " + text(object.protocolVersion) + ", client " +
                             text(ProtocolVersion));
            }
            if (object.connectionId != connectionId)
            {
                failMismatch(where + " belongs to connection " + text(object.connectionId) + ", not " +
                             text(connectionId));
            }
            if (object.nonce != nonce)
            {
                failMismatch(where + " carries the server nonce " + nonceHex(object.nonce).data() + ", not " +
                             nonceHex(nonce).data());
            }

            const WireValues local = localWireValues();
            for (const WireCheck& check : WireChecks)
            {
                const std::uint32_t server = fields.wire.*check.field;
                const std::uint32_t client = local.*check.field;
                if (server != client)
                {
                    failMismatch(std::string{check.option} + ": server " + text(server) + ", client " + text(client));
                }
            }

            if (object.abiMarker != TransportAbiMarker)
            {
                failMismatch("the data model of the server differs from this client's (ABI marker: server " +
                             text(object.abiMarker) + ", client " + text(TransportAbiMarker) + ")");
            }

            if ((fields.stackBytes < 64U) || ((fields.stackBytes % 64U) != 0U))
            {
                failMismatch(where + ": the stack size " + text(fields.stackBytes) +
                             " is not a multiple of 64 of at least 64");
            }
            if (fields.stackBytes > MaxStackBytes)
            {
                failMismatch("MPCABI_MAX_STACK_BYTES: server stack size " + text(fields.stackBytes) +
                             ", client bound " + text(MaxStackBytes));
            }

            if ((fields.maxLinksPerDirection == 0U) || (fields.maxLinksPerDirection > 65535U))
            {
                failMismatch(where + ": the link limit " + text(fields.maxLinksPerDirection) + " is outside 1..65535");
            }
            if (fields.releaseCapacity != ReleaseCapacity)
            {
                failMismatch("release ring capacity: server " + text(fields.releaseCapacity) + ", client " +
                             text(ReleaseCapacity));
            }

            const ControlBlockLayout layout =
                ControlBlockLayout::compute(fields.stackBytes, fields.maxLinksPerDirection);
            checkLayoutValue(where, "headerBytes", object.headerBytes, ControlBlockHeaderBytes);
            checkLayoutValue(where, "mailboxBytes", fields.mailboxBytes, layout.mailboxBytes);
            checkLayoutValue(where, "linkBytes", fields.linkBytes, layout.linkBytes);
            checkLayoutValue(where, "requestsOffset[0]", fields.requestsOffset[0], layout.requestsOffset[0]);
            checkLayoutValue(where, "requestsOffset[1]", fields.requestsOffset[1], layout.requestsOffset[1]);
            checkLayoutValue(where, "releaseOffset", fields.releaseOffset, layout.releaseOffset);
            checkLayoutValue(where, "totalBytes", object.totalBytes, layout.totalBytes);
            if (object.totalBytes > mappedBytes)
            {
                failMismatch(where + " has " + text(object.totalBytes) + " bytes, more than the " + text(mappedBytes) +
                             " bytes mapped");
            }
            return layout;
        }

        /// Writes every field and word of a fresh, zero-filled control block except magic.
        void initializeFields(mpcabi::os::SharedMemory& memory, const ControlBlockLayout& layout,
                              const std::uint64_t nonce, const std::uint32_t connectionId, const ProcessRecord& server)
        {
            auto& header = *static_cast<ControlBlockHeader*>(memory.data());
            const ObjectFields object{static_cast<std::uint32_t>(ObjectKind::ControlBlock),
                                      ProtocolVersion,
                                      TransportAbiMarker,
                                      ControlBlockHeaderBytes,
                                      layout.totalBytes,
                                      nonce,
                                      connectionId,
                                      0U,
                                      0U};
            std::memcpy(&header.object.fields, &object, sizeof(object));
            const ControlBlockFields fields{localWireValues(),
                                            layout.stackBytes,
                                            layout.mailboxBytes,
                                            layout.linkBytes,
                                            layout.maxLinksPerDirection,
                                            layout.releaseCapacity,
                                            layout.requestsOffset,
                                            layout.releaseOffset,
                                            0U,
                                            server,
                                            {}};
            std::memcpy(&header.fields, &fields, sizeof(fields));

            // Nobody can reach a word before magic is published, so constructing the atomics in place is safe.
            new (&header.attach.state) std::atomic<std::uint32_t>{static_cast<std::uint32_t>(AttachState::Pending)};
            new (&header.attach.callbacksReady) std::atomic<std::uint32_t>{0U};
            thread::initializeSharedWaitWord(header.serverDoorbell.word, 0U);
            thread::initializeSharedWaitWord(header.clientDoorbell.word, 0U);
            new (&header.releaseHead.value) std::atomic<std::uint32_t>{0U};
            new (&header.releaseTail.value) std::atomic<std::uint32_t>{0U};
            thread::initializeSharedWaitWord(header.releaseSpace.word, 0U);
            auto* const base = static_cast<unsigned char*>(memory.data());
            for (const std::uint32_t offset : layout.requestsOffset)
            {
                for (std::uint32_t index = 0U; index < layout.maxLinksPerDirection; ++index)
                {
                    auto* const slot = reinterpret_cast<LinkRequestSlot*>(
                        base + offset + (std::size_t{index} * sizeof(LinkRequestSlot)));
                    new (&slot->state) std::atomic<std::uint32_t>{requestSlotWord(0U, RequestState::Free)};
                }
            }
        }

        thread::SharedWaitWordRef wordRef(thread::SharedWaitWord& word, const ObjectName& name,
                                          const std::uint32_t role, const thread::WaitWordSide side,
                                          const mpcabi::os::ObjectAccess& access)
        {
            return thread::SharedWaitWordRef{word, name.c_str(), role, side, thread::WakeMode::SingleSleeper, access};
        }

        /// `endpoint`, which controlBlockName() validated, as an ObjectName.
        ObjectName endpointName(const char* const endpoint) noexcept
        {
            ObjectName name{};
            static_cast<void>(name.append(endpoint));
            return name;
        }

        /// Marks the attach of a mapped control block Abandoned and rings the server doorbell, so the server's
        /// watcher closes the connection. A doorbell that cannot be opened only delays the server until its attach
        /// deadline.
        void abandonAttach(ControlBlockHeader& header, const ObjectName& name,
                           const mpcabi::os::ObjectAccess& access) noexcept
        {
            auto pending = static_cast<std::uint32_t>(AttachState::Pending);
            static_cast<void>(header.attach.state.compare_exchange_strong(
                pending, static_cast<std::uint32_t>(AttachState::Abandoned), std::memory_order_acq_rel));
            header.serverDoorbell.word.value.fetch_add(DoorbellRing, std::memory_order_acq_rel);
            try
            {
                thread::SharedWaitWordRef doorbell =
                    wordRef(header.serverDoorbell.word, name, ServerDoorbellRole, thread::WaitWordSide::Opener, access);
                static_cast<void>(doorbell.wakeOne());
            }
            catch (...) // NOLINT(bugprone-empty-catch): the server then notices at its attach deadline
            {
            }
        }
    } // namespace

    ControlBlockLayout ControlBlockLayout::compute(const std::uint32_t stackBytes,
                                                   const std::uint32_t maxLinksPerDirection) noexcept
    {
        constexpr auto slotBytes = static_cast<std::uint32_t>(sizeof(LinkRequestSlot));
        constexpr auto entryBytes = static_cast<std::uint32_t>(sizeof(ReleaseEntry));
        ControlBlockLayout layout{};
        layout.stackBytes = stackBytes;
        layout.mailboxBytes = static_cast<std::uint32_t>(mailboxBytesFor(stackBytes));
        layout.linkBytes = linkBytesFor(stackBytes);
        layout.maxLinksPerDirection = maxLinksPerDirection;
        layout.releaseCapacity = ReleaseCapacity;
        layout.requestsOffset[0] = ControlBlockHeaderBytes;
        layout.requestsOffset[1] = ControlBlockHeaderBytes + (slotBytes * maxLinksPerDirection);
        layout.releaseOffset = ControlBlockHeaderBytes + (2U * slotBytes * maxLinksPerDirection);
        layout.totalBytes = std::uint64_t{layout.releaseOffset} + (std::uint64_t{entryBytes} * ReleaseCapacity);
        return layout;
    }

    ControlBlockLayout ControlBlockLayout::compute(const ServerSettings& settings) noexcept
    {
        return compute(static_cast<std::uint32_t>(roundStackBytes(settings.stackBytes)),
                       settings.maxLinksPerConnection);
    }

    bool ringDoorbell(thread::SharedWaitWordRef& doorbell) noexcept
    {
        doorbell.value().fetch_add(DoorbellRing, std::memory_order_acq_rel);
        return doorbell.wakeOne();
    }

    bool closeDoorbell(thread::SharedWaitWordRef& doorbell) noexcept
    {
        doorbell.value().fetch_or(DoorbellClosed, std::memory_order_acq_rel);
        return doorbell.wakeOne();
    }

    ControlBlock::ControlBlock(mpcabi::os::SharedMemory&& memory, const ControlBlockLayout& layout,
                               const std::uint64_t nonce, const std::uint32_t connectionId, const ObjectName& name,
                               const ObjectName& endpoint, thread::SharedWaitWordRef&& serverDoorbell,
                               thread::SharedWaitWordRef&& clientDoorbell,
                               thread::SharedWaitWordRef&& releaseSpace) noexcept
        : memory_{std::move(memory)}, layout_{layout}, nonce_{nonce}, connectionId_{connectionId}, name_{name},
          endpoint_{endpoint}, serverDoorbell_{std::move(serverDoorbell)}, clientDoorbell_{std::move(clientDoorbell)},
          releaseSpace_{std::move(releaseSpace)}
    {
    }

    ControlBlock ControlBlock::create(const char* const endpoint, const std::uint64_t nonce,
                                      const std::uint32_t connectionId, const ControlBlockLayout& layout,
                                      const ProcessRecord& server, const mpcabi::os::ObjectAccess& access)
    {
        const ObjectName name = controlBlockName(endpoint, nonce, connectionId);
        try
        {
            mpcabi::os::SharedMemoryOptions options{};
            options.access = access;
            options.preallocate = true;
            options.keepDescriptor = true;
            mpcabi::os::SharedMemory memory =
                mpcabi::os::SharedMemory::createNew(name.c_str(), static_cast<std::size_t>(layout.totalBytes), options);
            initializeFields(memory, layout, nonce, connectionId, server);
            auto& header = *static_cast<ControlBlockHeader*>(memory.data());
            const thread::WaitWordSide creator = thread::WaitWordSide::Creator;
            thread::SharedWaitWordRef serverDoorbell =
                wordRef(header.serverDoorbell.word, name, ServerDoorbellRole, creator, access);
            thread::SharedWaitWordRef clientDoorbell =
                wordRef(header.clientDoorbell.word, name, ClientDoorbellRole, creator, access);
            thread::SharedWaitWordRef releaseSpace =
                wordRef(header.releaseSpace.word, name, ReleaseSpaceRole, creator, access);
            const TestHooks::ControlBlockCreated hook = TestHooks::controlBlockCreated.load(std::memory_order_acquire);
            if (hook != nullptr)
            {
                hook(memory);
            }
            header.object.magic.store(ObjectMagic, std::memory_order_release);
            return ControlBlock{std::move(memory),
                                layout,
                                nonce,
                                connectionId,
                                name,
                                endpointName(endpoint),
                                std::move(serverDoorbell),
                                std::move(clientDoorbell),
                                std::move(releaseSpace)};
        }
        catch (const mpcabi::os::Error& error)
        {
            fail<RpcError>(LastErrorCode::OsError,
                           std::string{"cannot create control block "} + name.c_str() + ": " + error.what());
        }
    }

    ControlBlock ControlBlock::open(const char* const endpoint, const std::uint64_t nonce,
                                    const std::uint32_t connectionId, const mpcabi::os::ObjectAccess& access)
    {
        const ObjectName name = controlBlockName(endpoint, nonce, connectionId);
        mpcabi::os::SharedMemory memory{};
        try
        {
            mpcabi::os::SharedMemoryOptions options{};
            options.access = access;
            options.preallocate = false;
            options.keepDescriptor = true;
            memory = mpcabi::os::SharedMemory::openExisting(name.c_str(), sizeof(ControlBlockHeader), options);
        }
        catch (const mpcabi::os::Error& error)
        {
            fail<RpcError>(LastErrorCode::OsError,
                           std::string{"cannot open control block "} + name.c_str() + ": " + error.what());
        }

        auto& header = *static_cast<ControlBlockHeader*>(memory.data());
        try
        {
            if (header.object.magic.load(std::memory_order_acquire) != ObjectMagic)
            {
                failMismatch(std::string{"control block "} + name.c_str() + " is not published");
            }
            ObjectFields object{};
            std::memcpy(&object, &header.object.fields, sizeof(object));
            ControlBlockFields fields{};
            std::memcpy(&fields, &header.fields, sizeof(fields));
            const ControlBlockLayout layout = validateFields(object, fields, nonce, connectionId, memory.size(), name);
            const thread::WaitWordSide opener = thread::WaitWordSide::Opener;
            thread::SharedWaitWordRef serverDoorbell =
                wordRef(header.serverDoorbell.word, name, ServerDoorbellRole, opener, access);
            thread::SharedWaitWordRef clientDoorbell =
                wordRef(header.clientDoorbell.word, name, ClientDoorbellRole, opener, access);
            thread::SharedWaitWordRef releaseSpace =
                wordRef(header.releaseSpace.word, name, ReleaseSpaceRole, opener, access);
            return ControlBlock{std::move(memory),
                                layout,
                                nonce,
                                connectionId,
                                name,
                                endpointName(endpoint),
                                std::move(serverDoorbell),
                                std::move(clientDoorbell),
                                std::move(releaseSpace)};
        }
        catch (const mpcabi::os::Error& error)
        {
            abandonAttach(header, name, access);
            fail<RpcError>(LastErrorCode::OsError, std::string{"cannot open the wait words of control block "} +
                                                       name.c_str() + ": " + error.what());
        }
        catch (...)
        {
            abandonAttach(header, name, access);
            throw;
        }
    }

    ControlBlockHeader& ControlBlock::header() noexcept
    {
        return *static_cast<ControlBlockHeader*>(memory_.data());
    }

    LinkRequestSlot& ControlBlock::requestSlot(const LinkKind kind, const std::uint32_t index) noexcept
    {
        const std::uint32_t offset = layout_.requestsOffset[(kind == LinkKind::Call) ? 0U : 1U];
        auto* const base = static_cast<unsigned char*>(memory_.data());
        return *reinterpret_cast<LinkRequestSlot*>(base + offset + (std::size_t{index} * sizeof(LinkRequestSlot)));
    }

    ReleaseEntry& ControlBlock::releaseEntry(const std::uint32_t index) noexcept
    {
        auto* const base = static_cast<unsigned char*>(memory_.data());
        return *reinterpret_cast<ReleaseEntry*>(base + layout_.releaseOffset +
                                                (std::size_t{index} * sizeof(ReleaseEntry)));
    }

    const ControlBlockLayout& ControlBlock::layout() const noexcept
    {
        return layout_;
    }

    std::uint64_t ControlBlock::nonce() const noexcept
    {
        return nonce_;
    }

    std::uint32_t ControlBlock::connectionId() const noexcept
    {
        return connectionId_;
    }

    const ObjectName& ControlBlock::name() const noexcept
    {
        return name_;
    }

    const ObjectName& ControlBlock::endpoint() const noexcept
    {
        return endpoint_;
    }

    mpcabi::os::SharedMemory& ControlBlock::memory() noexcept
    {
        return memory_;
    }

    thread::SharedWaitWordRef& ControlBlock::serverDoorbell() noexcept
    {
        return serverDoorbell_;
    }

    thread::SharedWaitWordRef& ControlBlock::clientDoorbell() noexcept
    {
        return clientDoorbell_;
    }

    thread::SharedWaitWordRef& ControlBlock::releaseSpace() noexcept
    {
        return releaseSpace_;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
