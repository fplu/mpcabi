// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The client core and the trampoline pool, defined for src/rpc only: client.cpp and trampolines.cpp.

#pragma once

#include "callback_internal.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/call_context.hpp>
#include <mpcabi/rpc/detail/client_core.hpp>
#include <mpcabi/rpc/detail/trampolines.hpp>
#include <mpcabi/rpc/function_collection.hpp>
#include <mpcabi/rpc/options.hpp>
#include <mpcabi/thread/local_mutex.hpp>
#include <set>
#include <string>
#include <vector>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// The slot TrampolinePool::bind() gave.
    struct BoundSlot final
    {
        std::size_t index;

        /// The slot was free before.
        bool added;
    };

    /// The trampolines of one signature in one module: a slot per thunk, created on first use, bound to a
    /// (core serial, interned function name) or free. Free slots form a FIFO list, which a never-used slot
    /// precedes, so a freed slot is reused as late as possible.
    class TrampolinePool final
    {
      public:
        /// The slot bound to (`serial`, `name`), else the oldest free one, bound to them with `standIn` and `timeout`.
        /// Throws RpcError InvalidArgument naming `name` when its slot has another stand-in or timeout, and RpcError
        /// Exhausted naming `name` and MPCABI_MAX_FUNCTION_COUNT when every slot is bound.
        BoundSlot bind(const std::weak_ptr<ClientCore>& core, std::uint64_t serial, const char* name,
                       const FunctionBytes& standIn, std::chrono::milliseconds timeout);

        /// The core, name and timeout of slot `index`; a null core when the slot is free or its core is gone.
        TrampolineTarget target(std::size_t index) noexcept;

        /// The stand-in of the last binding of slot `index`, kept while the slot is free; all bytes 0 for none.
        FunctionBytes standIn(std::size_t index) noexcept;

        /// Frees every slot bound to `serial`, in index order, to the tail of the free list.
        void release(std::uint64_t serial) noexcept;

      private:
        static constexpr std::uint32_t NoSlot = 0xFFFFFFFFU;

        struct Slot final
        {
            std::weak_ptr<ClientCore> core;

            /// 0 while free: serials start at 1.
            std::uint64_t serial;

            /// Interned by the core, which outlives the binding.
            const char* name;

            /// Kept by release(), so that a call through a closed binding still has it.
            FunctionBytes standIn;

            /// NoTimeout for none.
            std::chrono::milliseconds timeout;

            /// Next slot of the free list.
            std::uint32_t nextFree;
        };

        thread::LocalMutex mutex_;
        std::vector<Slot> slots_;
        std::uint32_t freeHead_ = NoSlot;
        std::uint32_t freeTail_ = NoSlot;
    };

    /// A callback that a Client registered with the server.
    struct CallbackRecord final
    {
        enum class State : std::uint8_t
        {
            /// The registration call is in progress; the handler gets no call.
            Pending,

            Live,

            /// An unregister waits until the calls of the handler on other threads returned, then destroys it or
            /// leaves it Released.
            Releasing,

            /// Unregistered, or the Client closed; the last call of the handler destroys it.
            Released
        };

        std::uint64_t objectId;

        /// Of the wire name (callbackTypeId()).
        std::uint64_t typeId;

        std::uint64_t fingerprint;

        /// The server's stub and its entry in the stub table, once Live.
        FunctionBytes stub;
        std::uint32_t slot;

        /// The local function paired with the stub, when `paired`.
        FunctionBytes local;
        bool paired;

        HandlerBox handler;

        /// Calls of the handler in progress.
        std::uint32_t active;

        State state;
    };

    /// The core of a Client: its connection, and under one mutex the closing flag, the interned function
    /// names, the pools that hold its trampolines and their count, and the callback type names and registrations.
    class ClientCore final : public CallContext, public std::enable_shared_from_this<ClientCore>
    {
      public:
        ClientCore(std::shared_ptr<ClientConnection> connection, const TypeRegistration& types);

        ClientCore(const ClientCore&) = delete;
        ClientCore& operator=(const ClientCore&) = delete;

        /// The registration whose stub or paired local function `function` is.
        CallbackArgument exportCallback(const FunctionBytes& function) const override;

        /// A server sends null callbacks only.
        FunctionBytes importCallback(const CallbackArgument& argument, const void* typeKey) const override;

        bool resolveCallback(const FunctionBytes& function, FunctionBytes& resolved) const noexcept override;

        /// bindTrampoline() once the name and the timeout are valid: under the core's mutex, then under the pool's.
        std::size_t bindTrampoline(TrampolinePool& pool, const char* name, const FunctionBytes& standIn,
                                   std::chrono::milliseconds timeout);

        /// internFunctionName() once the name is valid.
        const char* internName(const char* name);

        /// registerCallback() once the name is valid: the type name and a Pending record under the mutex, the
        /// registration call without it, then the record turns Live or goes.
        Registration registerCallback(const char* name, const void* typeKey, std::uint64_t signature,
                                      const FunctionBytes* localFunction, HandlerBox handler);

        /// unregisterCallback(): unregister() of the Live record whose stub or paired local function `function` is.
        /// Throws CallbackError InvalidArgument when there is none and the Client is not closed.
        void unregisterCallback(const FunctionBytes& function);

        /// The Live record of `objectId` turns Releasing under the mutex; its release is posted without the
        /// mutex; once the calls of its handler on other threads returned, the handler is destroyed outside the
        /// mutex, or by the last call that runs on this thread. False when no Live record has the id.
        bool unregister(std::uint64_t objectId) noexcept;

        /// The ClientHandler's dispatch: runs the handler of the request's registration.
        void dispatch(IncomingRequest& request);

        /// In order: the closing flag and the registrations Released, idle handlers destroyed, the connection's
        /// close, then the trampolines go back to their pools. A Releasing record is its unregister's to destroy.
        void close() noexcept;

        bool isOpen() const noexcept;
        void releaseCurrentThread() noexcept;
        rpc::ClientStats stats() const noexcept;
        Connection& connection() noexcept;

      private:
        using Record = std::list<CallbackRecord>::iterator;

        /// Under mutex_: `name` interned in names_. Throws TransportError Closed once closing_ is set.
        const char* internLocked(const char* name);

        /// Under mutex_: declares `name` for the callback type `typeKey`, or checks that it is its name.
        void declareTypeLocked(const void* typeKey, const char* name);

        /// Under mutex_: the record of `objectId`, or records_.end().
        Record findLocked(std::uint64_t objectId) noexcept;

        /// Under mutex_: the Live record whose stub or paired local function `function` is, or null.
        const CallbackRecord* findLiveLocked(const FunctionBytes& function) const noexcept;

        /// Removes the record of `objectId`, which no call runs (Pending), and returns its handler for the caller to
        /// destroy outside the mutex.
        HandlerBox take(std::uint64_t objectId) noexcept;

        /// Ends a call of the handler of `record`; the last call of a Released record destroys the handler, and the
        /// end of a call of a Releasing record wakes its unregister.
        void endCall(const Record& record) noexcept;

        /// The call of __mpcabi_register_callback.
        RegistrationReply sendRegistration(const char* name, std::uint64_t signature, std::uint64_t objectId);

        const std::shared_ptr<ClientConnection> connection_;

        /// nextConnectionSerial(), never reused: it tells the core's trampolines from those of a later core.
        const std::uint64_t serial_;

        mutable thread::LocalMutex mutex_;

        /// Signalled when a call of the handler of a Releasing record ends.
        std::condition_variable_any callEnded_;

        bool closing_;

        /// Names of bound trampolines and manual functions, kept for the life of the core.
        std::set<std::string, std::less<>> names_;

        /// Pools with a trampoline of this core; fixed once closing_ is set.
        std::vector<TrampolinePool*> pools_;

        std::uint32_t boundTrampolines_;

        /// The wire name of each callback type: from the UseTypes init hooks, then the first registration of a type.
        std::vector<CallbackAccess::TypeName> typeNames_;

        /// A list, so a record stays in place while its handler runs.
        std::list<CallbackRecord> records_;

        /// Never reused, so a server cannot confuse two registrations.
        std::uint64_t nextObjectId_;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
