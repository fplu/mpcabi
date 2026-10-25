// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "callback_internal.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/call_context.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/fingerprint.hpp>
#include <mpcabi/rpc/detail/server_state.hpp>
#include <mpcabi/rpc/detail/settings.hpp>
#include <mpcabi/rpc/detail/stubs.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/function_collection.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/rpc/options.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <mpcabi/thread/local_mutex.hpp>
#include <string>
#include <vector>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    struct FunctionCollectionAccess final
    {
        static const std::vector<FunctionEntry>& entries(const FunctionCollection& functions) noexcept
        {
            return functions.entries_;
        }

        static const TypeRegistration& types(const FunctionCollection& functions) noexcept
        {
            return functions.types_;
        }
    };

    namespace
    {
        using mpcabi::detail::LastErrorCode;

        /// Registrations that one connection holds at most. The client keeps to MaxCallbackObjectCount, and a stub
        /// that it unregistered stays bound until N took its entry out of the release ring: at most ReleaseCapacity
        /// more, as N moves the ring's head past the entries it took only afterwards.
        constexpr std::size_t MaxBoundStubs = MaxCallbackObjectCount + ReleaseCapacity;

        /// A callback registration of a connection: the stub it holds.
        struct BoundStub final
        {
            StubTable* table;
            std::uint32_t index;
            std::uint64_t objectId;
            FunctionBytes stub;
        };

        /// The callback registrations of one connection of a Server, and the call context of its requests.
        class ConnectionCallbacks final : public CallContext
        {
          public:
            /// `tables` belong to the Server's handler, which outlives the connection's context.
            explicit ConnectionCallbacks(const std::vector<StubTable*>& tables) : tables_{tables} {}

            CallbackArgument exportCallback(const FunctionBytes& /*function*/) const override
            {
                fail<CallbackError>(LastErrorCode::InvalidArgument, "a server sends no callback but null");
            }

            FunctionBytes importCallback(const CallbackArgument& argument, const void* const typeKey) const override
            {
                const StubTable* table = nullptr;
                for (const StubTable* const candidate : tables_)
                {
                    if (candidate->typeKey() == typeKey)
                    {
                        table = candidate;
                    }
                }
                if (table == nullptr)
                {
                    fail<CallbackError>(LastErrorCode::InvalidArgument,
                                        "the server binds no stubs for the type of this callback parameter");
                }
                if (argument.typeId != table->typeId())
                {
                    fail<CallbackError>(LastErrorCode::InvalidArgument,
                                        "a callback of type id " + hexText(argument.typeId) +
                                            " arrived for a parameter of callback type \"" + table->name() + "\"");
                }
                {
                    const thread::LocalMutexGuard lock{mutex_};
                    for (const BoundStub& bound : bound_)
                    {
                        if ((bound.table == table) && (bound.objectId == argument.objectId))
                        {
                            return bound.stub;
                        }
                    }
                }
                fail<CallbackError>(LastErrorCode::InvalidArgument,
                                    "no callback of type \"" + table->name() + "\" and object id " +
                                        std::to_string(argument.objectId) + " is registered on this connection");
            }

            bool resolveCallback(const FunctionBytes& /*function*/, FunctionBytes& /*resolved*/) const noexcept override
            {
                return false;
            }

            /// Adds a registration and what onDisconnect reports of it. False, adding nothing, when the connection
            /// holds the object id already or MaxBoundStubs registrations. Throws std::bad_alloc.
            bool add(const BoundStub& bound, const ReleasedCallback& released)
            {
                const thread::LocalMutexGuard lock{mutex_};
                if (bound_.size() >= MaxBoundStubs)
                {
                    return false;
                }
                for (const BoundStub& other : bound_)
                {
                    if (other.objectId == bound.objectId)
                    {
                        return false;
                    }
                }
                bound_.push_back(bound);
                try
                {
                    released_.push_back(released);
                }
                catch (...)
                {
                    bound_.pop_back();
                    throw;
                }
                return true;
            }

            /// Takes every registration out, for onDisconnect.
            void take(std::vector<BoundStub>& bound, std::vector<ReleasedCallback>& released) noexcept
            {
                const thread::LocalMutexGuard lock{mutex_};
                bound.swap(bound_);
                released.swap(released_);
            }

            /// Takes out the registration that a release entry names: stub `slot` of the table of `typeId`, bound to
            /// `objectId`. False, taking nothing, when the connection holds no such registration.
            bool take(const std::uint64_t typeId, const std::uint64_t slot, const std::uint64_t objectId,
                      BoundStub& bound) noexcept
            {
                const thread::LocalMutexGuard lock{mutex_};
                for (std::size_t index = 0U; index < bound_.size(); ++index)
                {
                    const BoundStub& candidate = bound_[index];
                    if ((candidate.table->typeId() == typeId) && (candidate.index == slot) &&
                        (candidate.objectId == objectId))
                    {
                        bound = candidate;
                        const auto offset = static_cast<std::ptrdiff_t>(index);
                        bound_.erase(bound_.begin() + offset);
                        released_.erase(released_.begin() + offset);
                        return true;
                    }
                }
                return false;
            }

          private:
            const std::vector<StubTable*>& tables_;
            mutable thread::LocalMutex mutex_;
            std::vector<BoundStub> bound_;

            /// released_[i] reports the stub of bound_[i].
            std::vector<ReleasedCallback> released_;
        };

        /// Throws DispatchFailure SignatureMismatch, naming the function, unless the request's fingerprint is
        /// `expected`. Called before the arguments are read: a mismatch would read them as other types.
        void checkFingerprint(const RequestView& view, const std::uint64_t expected)
        {
            if (view.fingerprint != expected)
            {
                const std::string text = "function " + std::string{view.functionName} +
                                         " has the signature fingerprint " + hexText(expected) + ", the caller " +
                                         hexText(view.fingerprint);
                throw DispatchFailure{FailureCode::SignatureMismatch, text.c_str()};
            }
        }

        ServerSettings settingsOf(const ServerOptions& options)
        {
            ServerSettings settings{};
            settings.stackBytes = options.stackBytes;
            settings.livenessPeriod = options.livenessPeriod;
            settings.handshakeTimeout = options.handshakeTimeout;
            settings.maxLinksPerConnection = options.maxLinksPerConnection;
            settings.maxResponderThreads = options.maxResponderThreads;
            settings.access = options.access;
            settings.threadOptions = options.threadOptions;
            return settings;
        }
    } // namespace

    /// The handler of a Server: dispatches each request on its copy of the collection, which the transport keeps while
    /// any connection does, registers callbacks on the stub tables it bound, and runs the hooks of its options.
    class ServerState final : public ServerHandler
    {
      public:
        ServerState(const FunctionCollection& functions, const ServerOptions& options)
            : functions_{functions}, onConnect_{options.onConnect}, onDisconnect_{options.onDisconnect},
              onCallbackReleased_{options.onCallbackReleased},
              tables_{bindStubSets(options.callbackStubs, FunctionCollectionAccess::types(functions_))},
              stubEntries_{0U}
        {
        }

        /// Undoes the stub bindings of a Server that failed to start; no connection used them.
        void unbind() noexcept
        {
            unbindStubSets(tables_);
        }

        std::uint32_t stubEntries() const noexcept
        {
            return stubEntries_.load(std::memory_order_relaxed);
        }

        std::shared_ptr<void> makeConnectionContext(const ConnectionInfo& /*connection*/) override
        {
            return std::make_shared<ConnectionCallbacks>(tables_);
        }

        void onConnect(const ConnectionInfo& connection) noexcept override
        {
            try
            {
                if (onConnect_)
                {
                    onConnect_(connection.connectionId);
                }
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                // Dropped (ServerOptions::onConnect).
            }
        }

        /// Frees the connection's stubs in three steps, around the hook.
        void onDisconnect(const ConnectionInfo& connection) noexcept override
        {
            std::vector<BoundStub> bound;
            std::vector<ReleasedCallback> released;
            static_cast<ConnectionCallbacks*>(connection.context)->take(bound, released);
            for (const BoundStub& stub : bound)
            {
                stub.table->release(stub.index, connection.serial, stub.objectId);
            }
            try
            {
                if (onDisconnect_)
                {
                    onDisconnect_(connection.connectionId, released.empty() ? nullptr : released.data(),
                                  released.size());
                }
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                // Dropped (ServerOptions::onDisconnect).
            }
            // Only now may a registration take the stubs, so the hook never reports one that is bound again.
            for (const BoundStub& stub : bound)
            {
                stub.table->free(stub.index);
            }
            // At most MaxBoundStubs, below 2^17.
            stubEntries_.fetch_sub(static_cast<std::uint32_t>(bound.size()), std::memory_order_relaxed);
        }

        /// Frees the stub that a client unregistered in three steps, around the hook. An entry of another
        /// kind, or one that names no registration of this connection, is ignored.
        void onRelease(const ConnectionInfo& connection, const ReleaseEntry& entry) noexcept override
        {
            auto& callbacks = *static_cast<ConnectionCallbacks*>(connection.context);
            BoundStub bound{};
            if ((entry.kind != ReleaseCallbackKind) || (!callbacks.take(entry.first, entry.second, entry.third, bound)))
            {
                return;
            }
            bound.table->release(bound.index, connection.serial, bound.objectId);
            const ReleasedCallback released =
                CallbackAccess::released(bound.table->typeKey(), bound.table->name().c_str(), bound.stub);
            try
            {
                if (onCallbackReleased_)
                {
                    onCallbackReleased_(connection.connectionId, released);
                }
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                // Dropped (ServerOptions::onCallbackReleased).
            }
            bound.table->free(bound.index);
            stubEntries_.fetch_sub(1U, std::memory_order_relaxed);
        }

        void dispatch(IncomingRequest& request) override
        {
            const RequestView& view = request.request;
            if (view.kind != MessageKind::FunctionCall)
            {
                throw DispatchFailure{FailureCode::Exception, "a server serves function calls only"};
            }
            if (std::strncmp(view.functionName, RegisterCallbackFunction, MaxFunctionNameBytes) == 0)
            {
                checkFingerprint(view, fingerprint<RegisterCallbackSignature>());
                CallWriter writer{request.result, nullptr};
                writer.write(registerCallback(request));
                return;
            }
            const FunctionEntry* const entry = find(view.functionName);
            if (entry == nullptr)
            {
                throw DispatchFailure{FailureCode::NotBound, "no function of this name is bound"};
            }
            checkFingerprint(view, entry->fingerprint);
            entry->dispatch(entry->function, request.arguments, request.result,
                            static_cast<ConnectionCallbacks*>(request.connection.context));
        }

      private:
        const FunctionEntry* find(const char* const name) const noexcept
        {
            for (const FunctionEntry& entry : FunctionCollectionAccess::entries(functions_))
            {
                if (std::strncmp(entry.name.data(), name, MaxFunctionNameBytes) == 0)
                {
                    return &entry;
                }
            }
            return nullptr;
        }

        /// __mpcabi_register_callback: binds a free stub of the wire name's table to the client's object id.
        RegistrationReply registerCallback(IncomingRequest& request)
        {
            RegistrationReply reply{RegistrationStatus::Malformed, 0U, 0U, 0U, 0U, FunctionBytes{}};
            const char* name = nullptr;
            std::uint64_t signature = 0U;
            std::uint64_t objectId = 0U;
            try
            {
                CallReader reader{request.arguments, nullptr};
                const auto address = reader.read<RemoteStackAddress<char>>();
                signature = reader.read<std::uint64_t>();
                objectId = reader.read<std::uint64_t>();
                // The name lies in the received data and ends at its only terminator.
                if ((address.count() != 0U) && (address.count() <= MaxCallbackTypeNameBytes))
                {
                    const char* const text = reader.pointer(address);
                    if (std::memchr(text, '\0', address.count()) == (text + (address.count() - 1U)))
                    {
                        name = text;
                    }
                }
            }
            catch (const StackError&)
            {
                return reply;
            }
            if ((name == nullptr) || (objectId == 0U))
            {
                return reply;
            }
            StubTable* table = nullptr;
            for (StubTable* const candidate : tables_)
            {
                if (candidate->name() == name)
                {
                    table = candidate;
                }
            }
            if (table == nullptr)
            {
                reply.status = RegistrationStatus::UnknownType;
                return reply;
            }
            if (table->fingerprint() != signature)
            {
                reply.status = RegistrationStatus::SignatureMismatch;
                reply.fingerprint = table->fingerprint();
                return reply;
            }
            auto& callbacks = *static_cast<ConnectionCallbacks*>(request.connection.context);
            const TakenStub taken = table->take(request.core, &callbacks, objectId);
            reply.capacity = taken.capacity;
            if (!taken.taken)
            {
                reply.status = RegistrationStatus::NoStub;
                return reply;
            }
            bool added = false;
            try
            {
                added = callbacks.add(BoundStub{table, taken.index, objectId, taken.stub},
                                      CallbackAccess::released(table->typeKey(), table->name().c_str(), taken.stub));
            }
            catch (...)
            {
                table->release(taken.index, request.connection.serial, objectId);
                table->free(taken.index);
                throw;
            }
            if (!added)
            {
                table->release(taken.index, request.connection.serial, objectId);
                table->free(taken.index);
                return reply;
            }
            stubEntries_.fetch_add(1U, std::memory_order_relaxed);
            reply.status = RegistrationStatus::Registered;
            reply.slot = taken.index;
            reply.stub = taken.stub;
            return reply;
        }

        const FunctionCollection functions_;
        const std::function<void(ConnectionId)> onConnect_;
        const std::function<void(ConnectionId, const ReleasedCallback*, std::size_t)> onDisconnect_;
        const std::function<void(ConnectionId, const ReleasedCallback&)> onCallbackReleased_;

        /// Bound after the members that may throw: a constructor that throws leaves no binding.
        const std::vector<StubTable*> tables_;

        std::atomic<std::uint32_t> stubEntries_;
    };

    StartedServer startRpcServer(const char* const endpoint, const FunctionCollection& functions,
                                 const ServerOptions& options)
    {
        try
        {
            std::shared_ptr<ServerState> state = std::make_shared<ServerState>(functions, options);
            try
            {
                std::shared_ptr<ServerCore> core = startServer(endpoint, settingsOf(options), state);
                return StartedServer{std::move(core), std::move(state)};
            }
            catch (...)
            {
                state->unbind();
                throw;
            }
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    rpc::ServerStats serverStats(const ServerCore& core, const ServerState& state) noexcept
    {
        const ServerStats transport = serverStats(core);
        rpc::ServerStats result{};
        result.connections = transport.connections;
        result.responderThreads = transport.responderThreads;
        result.callLinks = transport.callLinks;
        result.callbackLinks = transport.callbackLinks;
        result.stubEntries = state.stubEntries();
        result.acceptedConnections = transport.acceptedConnections;
        result.rejectedConnections = transport.rejectedConnections;
        result.rejectedLinks = transport.rejectedLinks;
        result.brokenLinks = transport.brokenLinks;
        result.failedDispatches = transport.failedDispatches;
        return result;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
