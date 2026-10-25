// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The callback parts that client.cpp, server.cpp and stubs.cpp share: the stub table and access to the private parts of
// the public callback types.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/rpc/callback.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/call_context.hpp>
#include <mpcabi/rpc/detail/stubs.hpp>
#include <mpcabi/rpc/function_collection.hpp>
#include <mpcabi/rpc/options.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <mpcabi/thread/local_mutex.hpp>
#include <string>
#include <vector>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// "0x" and the 16 hex digits of `value`.
    std::string hexText(std::uint64_t value);

    /// What take() got.
    struct TakenStub final
    {
        bool taken;
        std::uint32_t index;
        std::uint32_t capacity;
        FunctionBytes stub;
    };

    /// The stubs of one callback type in one module. The binding, which the first Server that binds the type
    /// sets, names it on the wire; its capacity is the largest stub count bound since. Entries appear on first use
    /// and are free, bound to a registration of a connection (Live), or being freed (Dead). Free entries form a FIFO
    /// list that a never-used entry precedes, so a freed stub is reused as late as possible. The binding changes only
    /// under the registry's mutex (bindStubSets(), unbindStubSets()), the entries only under the table's.
    class StubTable final
    {
      public:
        explicit StubTable(const void* typeKey);

        StubTable(const StubTable&) = delete;
        StubTable& operator=(const StubTable&) = delete;

        const void* typeKey() const noexcept;

        // The binding; a Server reads the fields of its tables without a lock: they were set before it started.
        bool bound() const noexcept;
        const std::string& name() const noexcept;
        std::uint64_t typeId() const noexcept;
        std::uint64_t fingerprint() const noexcept;
        std::uint64_t copyMask() const noexcept;

        /// Under the registry's mutex: binds an unbound table to `name` and the fingerprint and CopyCString list of
        /// `largest`, then raises the capacity to the stub count of `largest` when it is larger.
        void bind(std::string&& name, const StubSetRecord& largest) noexcept;

        /// Under the registry's mutex: undoes a bind() of a Server that failed to start. True when no other Server
        /// bound the table, which is then unbound with capacity 0.
        bool unbind() noexcept;

        /// Binds the oldest free entry to the registration `objectId` of `connection`, whose call context is
        /// `context`; not taken, with the capacity, when every entry is bound.
        TakenStub take(Connection& connection, CallContext* context, std::uint64_t objectId) noexcept;

        /// What a call of stub `index` uses; a null connection when the entry is not Live or its connection gone.
        StubTarget target(std::size_t index) noexcept;

        /// Freeing step 1: entry `index` turns Dead when it is the Live registration `objectId` of the connection
        /// `serial`.
        void release(std::uint32_t index, std::uint64_t serial, std::uint64_t objectId) noexcept;

        /// Freeing step 3: a Dead entry `index` joins the tail of the free list.
        void free(std::uint32_t index) noexcept;

      private:
        static constexpr std::uint32_t NoEntry = 0xFFFFFFFFU;

        enum class EntryState : std::uint8_t
        {
            Free,
            Live,
            Dead
        };

        struct Entry final
        {
            std::weak_ptr<Connection> connection;
            CallContext* context = nullptr;

            /// The connection's serial; 0 while free.
            std::uint64_t serial = 0U;

            std::uint64_t objectId = 0U;
            EntryState state = EntryState::Free;
            std::uint32_t nextFree = NoEntry;
        };

        const void* const typeKey_;

        /// Servers that bound the table, those that failed to start excepted; under the registry's mutex.
        std::uint32_t binders_;

        bool bound_;
        std::string name_;
        std::uint64_t typeId_;
        std::uint64_t fingerprint_;
        std::uint64_t copyMask_;

        thread::LocalMutex mutex_;

        /// At most MaxCallbackSlotCount, so it fits 32 bits.
        std::uint32_t capacity_;

        /// MaxCallbackSlotCount stubs, the first capacity_ written.
        std::vector<FunctionBytes> stubs_;

        /// Reserved for MaxCallbackSlotCount entries, so take() never allocates.
        std::vector<Entry> entries_;

        std::uint32_t freeHead_;
        std::uint32_t freeTail_;
    };

    /// Server construction: binds the stub sets of `stubs` and `types` and returns their tables, each once.
    /// The names that `types` declares without stubs must agree with the sets. Throws CallbackError InvalidArgument,
    /// naming both values, for a set that gives a type another name or CopyCString list than another set of this or an
    /// earlier Server, or a name or type id of another type; CallbackError Exhausted beyond MaxCallbackTypeCount types
    /// bound in the process. Binds nothing when it throws.
    std::vector<StubTable*> bindStubSets(const CallbackStubs& stubs, const TypeRegistration& types);

    /// Undoes bindStubSets() for a Server that failed to start: a table that no other Server bound returns unbound. A
    /// capacity that the Server raised on a table that another Server bound stays raised.
    void unbindStubSets(const std::vector<StubTable*>& tables) noexcept;

    /// What the library reads of the private parts of the public callback types.
    struct CallbackAccess final
    {
        using TypeName = TypeRegistration::Entry;

        static const std::vector<StubSetRecord>& sets(const CallbackStubs& stubs) noexcept
        {
            return stubs.sets_;
        }

        static const std::vector<StubSetRecord>& sets(const TypeRegistration& types) noexcept
        {
            return types.sets_;
        }

        static const std::vector<TypeName>& names(const TypeRegistration& types) noexcept
        {
            return types.entries_;
        }

        static ReleasedCallback released(const void* const typeKey, const char* const wireName,
                                         const FunctionBytes& stub) noexcept
        {
            return ReleasedCallback{typeKey, wireName, stub};
        }

        static CallbackCall call(const SharedStack& arguments, const WirePointerCopy* const copies,
                                 const std::uint32_t copyCount) noexcept
        {
            return CallbackCall{arguments, copies, copyCount};
        }
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
