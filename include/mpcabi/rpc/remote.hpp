// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from remote.hpp.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <mpcabi/rpc/detail/fixed_string.hpp>
#include <mpcabi/rpc/detail/validation.hpp>
#include <mpcabi/rpc/listener.hpp>
#include <mpcabi/rpc/manual_call.hpp>
#include <mpcabi/rpc/runtime.hpp>
#include <mpcabi/thread/local_mutex.hpp>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace mpcabi
{

    /// Strong type naming the per-call RPC stack payload capacity.
    class StackBytes final
    {
      public:
        /// Creates a stack-size value.
        explicit constexpr StackBytes(const std::size_t value = DefaultStackBytes) noexcept : value_{value} {}

        /// Returns the byte count.
        constexpr std::size_t value() const noexcept
        {
            return value_;
        }

      private:
        /// Stack payload capacity in bytes.
        std::size_t value_;
    };

    /// Strong type naming the bounded channel queue capacity.
    class QueueCapacity final
    {
      public:
        /// Creates a queue-capacity value.
        explicit constexpr QueueCapacity(const std::size_t value = DefaultQueueMessageCount) noexcept : value_{value} {}

        /// Returns the message count.
        constexpr std::size_t value() const noexcept
        {
            return value_;
        }

      private:
        /// Queue capacity in messages.
        std::size_t value_;
    };

    namespace detail
    {

        /// Static trampoline storage used when a remote function is exposed as a plain function pointer.
        template <typename TFunction, std::size_t TSlot>
        class RemoteFunctionPointerSlot;

        template <typename TReturn, typename... TArgs, std::size_t TSlot>
        class RemoteFunctionPointerSlot<TReturn (*)(TArgs...), TSlot> final
        {
          public:
            using FunctionType = TReturn (*)(TArgs...);

            struct Binding final
            {
                FunctionType function;
                std::uint64_t token;
            };

            static Binding bind(Runtime& runtime, const char* const functionName)
            {
                const thread::LocalMutexGuard guard{mutex_};
                std::uint64_t token = generation_ + 1U;
                if (token == 0U)
                {
                    token = 1U;
                }
                generation_ = token;
                activeToken_ = token;
                runtime_ = &runtime;
                detail::copyCheckedCString(functionName_, functionName, "invalid remote function name",
                                           "function name is too long");
                return Binding{&invoke, token};
            }

            static void unbind(const std::uint64_t token) noexcept
            {
                const thread::LocalMutexGuard guard{mutex_};
                if (activeToken_ != token)
                {
                    return;
                }
                activeToken_ = 0U;
                runtime_ = nullptr;
                functionName_.fill('\0');
            }

          private:
            static TReturn invoke(TArgs... args)
            {
                Runtime* runtime = nullptr;
                std::array<char, MaxFunctionNameBytes> functionName{};
                {
                    const thread::LocalMutexGuard guard{mutex_};
                    runtime = runtime_;
                    functionName = functionName_;
                }
                if (runtime == nullptr)
                {
                    throw RpcError{"remote function pointer is not bound"};
                }

                RuntimeContextGuard runtimeGuard{runtime};
                SharedStack arguments{runtime->stackBytes()};
                CallWriter writer{arguments, runtime};
                static_cast<void>(std::initializer_list<int>{(writeArgument<TArgs>(writer, args), 0)...});
                if constexpr (std::is_void<TReturn>::value)
                {
                    runtime->callFunction<void>(functionName.data(), arguments, writer);
                    return;
                }
                else
                {
                    return runtime->callFunction<TReturn>(functionName.data(), arguments, writer);
                }
            }

            static inline thread::LocalMutex mutex_{};
            static inline Runtime* runtime_ = nullptr;
            static inline std::array<char, MaxFunctionNameBytes> functionName_{};
            static inline std::uint64_t generation_ = 0U;
            static inline std::uint64_t activeToken_ = 0U;
        };

    } // namespace detail

    /// Owns a client-side RPC connection to one accepted session.
    class Remote final
    {
      public:
        /// Creates a remote connected through an endpoint listener.
        template <typename... TTypes>
        Remote(const char* const endpoint, UseTypes<TTypes...> types,
               const HandshakeTimeout handshakeTimeout = HandshakeTimeout{})
            : registry_{}, runtime_{}, resetters_{}, resetterCount_{0U}, callbackRegistrations_{},
              callbackRegistrationsMutex_{}
        {
            registry_.initialize(types);
            ClientConnector connector{endpoint, handshakeTimeout};
            const std::array<char, MaxEndpointNameBytes> sessionEndpoint = connector.connect();
            runtime_ = std::make_unique<Runtime>(sessionEndpoint.data(), ChannelSide::Client, registry_,
                                                 connector.stackBytes(), connector.queueCapacity(), handshakeTimeout);
        }

        /// Closes the client session.
        ~Remote() noexcept
        {
            close();
        }

        Remote(const Remote&) = delete;
        Remote& operator=(const Remote&) = delete;

        /// Moves a remote connection.
        Remote(Remote&& other) noexcept
            : registry_{other.registry_}, runtime_{std::move(other.runtime_)}, resetters_{other.resetters_},
              resetterCount_{other.resetterCount_}, callbackRegistrations_{other.callbackRegistrations_},
              callbackRegistrationsMutex_{}
        {
            if (runtime_ != nullptr)
            {
                runtime_->rebindRegistry(registry_);
            }
            other.resetters_ = {};
            other.resetterCount_ = 0U;
            other.callbackRegistrations_ = {};
        }

        /// Move-assigns a remote connection.
        Remote& operator=(Remote&& other) noexcept
        {
            if (this != &other)
            {
                close();
                registry_ = other.registry_;
                runtime_ = std::move(other.runtime_);
                resetters_ = other.resetters_;
                resetterCount_ = other.resetterCount_;
                callbackRegistrations_ = other.callbackRegistrations_;
                if (runtime_ != nullptr)
                {
                    runtime_->rebindRegistry(registry_);
                }
                other.resetters_ = {};
                other.resetterCount_ = 0U;
                other.callbackRegistrations_ = {};
            }
            return *this;
        }

        /// Closes the client session without throwing.
        void close() noexcept
        {
            unregisterAllCallbacks();
            resetFunctionPointers();
            if (runtime_ != nullptr)
            {
                runtime_->requestStop();
                runtime_.reset();
            }
        }

        /// Returns a plain function pointer that forwards to the named remote function.
        ///
        /// The returned pointer is backed by one process-global trampoline per `(TFunction, TSlot)`. Binding another
        /// remote with the same function signature and slot replaces that trampoline target. Pick distinct `TSlot`
        /// values for simultaneously live bindings with the same signature.
        template <typename TFunction, std::size_t TSlot = 0U>
        TFunction get(const char* const functionName)
        {
            static_assert(std::is_pointer<TFunction>::value, "remote functions must be function pointer types");
            if (runtime_ == nullptr)
            {
                throw RpcError{"remote is closed"};
            }
            const auto binding = detail::RemoteFunctionPointerSlot<TFunction, TSlot>::bind(*runtime_, functionName);
            rememberResetter(&detail::RemoteFunctionPointerSlot<TFunction, TSlot>::unbind, binding.token);
            return binding.function;
        }

        /// Returns a callable low-level remote function with user-controlled stack serialization.
        template <typename TFunction, typename TEncoder>
        ManualRemoteFunction<TFunction, typename std::decay<TEncoder>::type> getManual(const char* const functionName,
                                                                                       TEncoder&& encoder)
        {
            static_assert(std::is_pointer<TFunction>::value, "manual remote functions must use function pointer types");
            if (runtime_ == nullptr)
            {
                throw RpcError{"remote is closed"};
            }
            using EncoderType = typename std::decay<TEncoder>::type;
            return ManualRemoteFunction<TFunction, EncoderType>{*runtime_, functionName,
                                                                std::forward<TEncoder>(encoder)};
        }

        /// Registers a callback and returns a guard releasing the local object and remote stub slot.
        template <typename TCallback, typename THandler>
        RemoteCallbackGuard<TCallback> registerCallbackWithGuard(const char* const name, THandler&& handler)
        {
            const TCallback pointer = registerCallback<TCallback>(name, std::forward<THandler>(handler));
            return RemoteCallbackGuard<TCallback>{*this, pointer};
        }

        /// Registers a callback and pairs a user-local function pointer with the materialized peer pointer.
        template <typename TCallback, typename THandler>
        RemoteCallbackGuard<TCallback> registerCallbackWithGuard(const char* const name, TCallback localFunction,
                                                                 THandler&& handler)
        {
            const TCallback pointer = registerCallback<TCallback>(name, localFunction, std::forward<THandler>(handler));
            return RemoteCallbackGuard<TCallback>{*this, pointer};
        }

        /// Registers a callback and pairs a user-local function pointer with the materialized peer pointer.
        template <typename TCallback, typename THandler>
        TCallback registerCallback(const char* const name, TCallback localFunction, THandler&& handler)
        {
            static_assert(std::is_pointer<TCallback>::value, "callbacks must be function pointer types");
            if (localFunction == nullptr)
            {
                throw CallbackError{"local callback function pointer is null"};
            }
            const TCallback pointer = registerCallback<TCallback>(name, std::forward<THandler>(handler));
            try
            {
                rememberCallbackFunctionPairForPointer(localFunction, pointer);
            }
            catch (...)
            {
                unregisterCallback(pointer);
                throw;
            }
            return pointer;
        }

        /// Registers a callback and returns the materialized remote-process function pointer value.
        /// Re-registering the same lvalue callable object for the same callback type reuses the
        /// existing materialized stub and increments its atomic ownership count.
        template <typename TCallback, typename THandler>
        TCallback registerCallback(const char* const name, THandler&& handler)
        {
            static_assert(std::is_pointer<TCallback>::value, "callbacks must be function pointer types");
            if (runtime_ == nullptr)
            {
                throw RpcError{"remote is closed"};
            }
            registry_.registerCallbackType<TCallback>(name);
            const CallbackTypeId localTypeId = registry_.callbackTypeId<TCallback>();
            const void* const handlerAddress = callbackHandlerAddress<THandler>(handler);

            const thread::LocalMutexGuard guard{callbackRegistrationsMutex_};
            if (handlerAddress != nullptr)
            {
                CallbackRegistration* const existing = findReusableCallbackRegistration(localTypeId, handlerAddress);
                if (existing != nullptr)
                {
                    existing->ownerCount->fetch_add(1U, std::memory_order_acq_rel);
                    return detail::decodeFunctionPointer<TCallback>(existing->remotePointer);
                }
            }

            const CallbackDescriptor descriptor =
                runtime_->exportCallbackHandler<TCallback>(std::forward<THandler>(handler));
            MaterializedCallback materialized{};
            bool materializedCreated = false;
            try
            {
                materialized = runtime_->materializeRemoteCallback<TCallback>(descriptor);
                materializedCreated = true;
                TCallback pointer = detail::decodeFunctionPointer<TCallback>(materialized.function);
                rememberCallbackRegistrationUnlocked<TCallback>(pointer, handlerAddress, descriptor, materialized);
                return pointer;
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                if (materializedCreated)
                {
                    try
                    {
                        runtime_->releaseRemoteCallback(materialized.typeId, materialized.slotIndex);
                    }
                    catch (...) // NOLINT(bugprone-empty-catch)
                    {
                    }
                }
                runtime_->unregisterCallbackObject(descriptor);
                throw;
            }
        }

        /// Unregisters one callback previously registered by this remote.
        template <typename TCallback>
        void unregisterCallback(TCallback pointer) noexcept
        {
            if (runtime_ == nullptr)
            {
                return;
            }
            const FunctionBytes bytes = detail::encodeFunctionPointer(pointer);
            CallbackRegistration released{};
            bool shouldRelease = false;
            {
                const thread::LocalMutexGuard guard{callbackRegistrationsMutex_};
                for (CallbackRegistration& registration : callbackRegistrations_)
                {
                    if (registration.active && (registration.remotePointer == bytes))
                    {
                        if ((registration.ownerCount != nullptr) &&
                            (registration.ownerCount->fetch_sub(1U, std::memory_order_acq_rel) > 1U))
                        {
                            return;
                        }
                        released = registration;
                        registration = CallbackRegistration{};
                        shouldRelease = true;
                        break;
                    }
                }
            }
            if (shouldRelease)
            {
                releaseCallbackRegistration(released);
            }
        }

        /// Returns the underlying session runtime.
        Runtime& runtime() noexcept
        {
            return *runtime_;
        }

      private:
        using RemoteFunctionResetter = void (*)(std::uint64_t) noexcept;

        struct RemoteFunctionBinding final
        {
            RemoteFunctionResetter resetter = nullptr;
            std::uint64_t token = 0U;
        };

        struct CallbackRegistration final
        {
            FunctionBytes remotePointer{};
            CallbackTypeId localTypeId{};
            CallbackObjectId localObjectId{};
            CallbackTypeId remoteTypeId{};
            CallbackSlotIndex remoteSlotIndex{};
            const void* localHandlerAddress = nullptr;
            std::shared_ptr<std::atomic<std::uint32_t>> ownerCount{};
            bool active = false;
        };

        static constexpr std::size_t MaxRemoteFunctionPointerBindings = 32U;

        void rememberResetter(const RemoteFunctionResetter resetter, const std::uint64_t token)
        {
            for (std::size_t index = 0U; index < resetterCount_; ++index)
            {
                if (resetters_[index].resetter == resetter)
                {
                    resetters_[index].token = token;
                    return;
                }
            }
            if (resetterCount_ >= resetters_.size())
            {
                throw RpcError{"too many remote function pointer bindings"};
            }
            resetters_[resetterCount_] = RemoteFunctionBinding{resetter, token};
            ++resetterCount_;
        }

        template <typename THandler>
        static const void* callbackHandlerAddress(const THandler& handler) noexcept
        {
            if constexpr (std::is_lvalue_reference<THandler>::value)
            {
                return static_cast<const void*>(std::addressof(handler));
            }
            else
            {
                return nullptr;
            }
        }

        CallbackRegistration* findReusableCallbackRegistration(const CallbackTypeId localTypeId,
                                                               const void* const localHandlerAddress) noexcept
        {
            for (CallbackRegistration& registration : callbackRegistrations_)
            {
                if (registration.active && (registration.localTypeId == localTypeId) &&
                    (registration.localHandlerAddress == localHandlerAddress) && (registration.ownerCount != nullptr))
                {
                    return &registration;
                }
            }
            return nullptr;
        }

        template <typename TCallback>
        void rememberCallbackRegistrationUnlocked(TCallback pointer, const void* const localHandlerAddress,
                                                  const CallbackDescriptor descriptor,
                                                  const MaterializedCallback materialized)
        {
            for (CallbackRegistration& registration : callbackRegistrations_)
            {
                if (!registration.active)
                {
                    registration.remotePointer = detail::encodeFunctionPointer(pointer);
                    registration.localTypeId = descriptor.typeId;
                    registration.localObjectId = descriptor.objectId;
                    registration.remoteTypeId = materialized.typeId;
                    registration.remoteSlotIndex = materialized.slotIndex;
                    registration.localHandlerAddress = localHandlerAddress;
                    registration.ownerCount = std::make_shared<std::atomic<std::uint32_t>>(1U);
                    registration.active = true;
                    return;
                }
            }
            throw CallbackError{"too many registered remote callbacks"};
        }

        template <typename TCallback>
        void rememberCallbackFunctionPairForPointer(TCallback localFunction, TCallback remoteFunction)
        {
            if (runtime_ == nullptr)
            {
                throw RpcError{"remote is closed"};
            }
            const FunctionBytes remoteBytes = detail::encodeFunctionPointer(remoteFunction);
            CallbackRegistration registration{};
            bool found = false;
            {
                const thread::LocalMutexGuard guard{callbackRegistrationsMutex_};
                for (const CallbackRegistration& candidate : callbackRegistrations_)
                {
                    if (candidate.active && (candidate.remotePointer == remoteBytes))
                    {
                        registration = candidate;
                        found = true;
                        break;
                    }
                }
            }
            if (!found)
            {
                throw CallbackError{"materialized callback pointer is not registered"};
            }
            const CallbackDescriptor descriptor{registration.localTypeId, registration.localObjectId};
            const MaterializedCallback materialized{registration.remoteTypeId, registration.remoteSlotIndex,
                                                    registration.remotePointer};
            runtime_->rememberCallbackFunctionPair(localFunction, materialized, descriptor);
        }

        void releaseCallbackRegistration(const CallbackRegistration& registration) noexcept
        {
            if (runtime_ == nullptr)
            {
                return;
            }
            try
            {
                runtime_->releaseRemoteCallback(registration.remoteTypeId, registration.remoteSlotIndex);
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                // Best-effort cleanup from a noexcept path.
            }
            runtime_->unregisterCallbackObject(
                CallbackDescriptor{registration.localTypeId, registration.localObjectId});
        }

        void unregisterAllCallbacks() noexcept
        {
            if (runtime_ == nullptr)
            {
                return;
            }
            std::array<CallbackRegistration, MaxCallbackObjectCount> released{};
            std::size_t releasedCount = 0U;
            {
                const thread::LocalMutexGuard guard{callbackRegistrationsMutex_};
                for (CallbackRegistration& registration : callbackRegistrations_)
                {
                    if (registration.active)
                    {
                        if (registration.ownerCount != nullptr)
                        {
                            registration.ownerCount->store(0U, std::memory_order_release);
                        }
                        released[releasedCount] = registration;
                        ++releasedCount;
                        registration = CallbackRegistration{};
                    }
                }
            }
            for (std::size_t index = 0U; index < releasedCount; ++index)
            {
                releaseCallbackRegistration(released[index]);
            }
        }

        void resetFunctionPointers() noexcept
        {
            for (std::size_t index = resetterCount_; index > 0U; --index)
            {
                if (resetters_[index - 1U].resetter != nullptr)
                {
                    resetters_[index - 1U].resetter(resetters_[index - 1U].token);
                }
                resetters_[index - 1U] = RemoteFunctionBinding{};
            }
            resetterCount_ = 0U;
        }

        /// Type registry used by this connection.
        TypeRegistry registry_;

        /// Client-side session runtime.
        std::unique_ptr<Runtime> runtime_;

        /// Function-pointer trampoline resetters owned by this connection.
        std::array<RemoteFunctionBinding, MaxRemoteFunctionPointerBindings> resetters_;

        /// Number of active trampoline resetters.
        std::size_t resetterCount_;

        /// Callback registrations owned by this remote.
        std::array<CallbackRegistration, MaxCallbackObjectCount> callbackRegistrations_;

        /// Protects callback registration lookup and ownership counters.
        thread::LocalMutex callbackRegistrationsMutex_;
    };

    template <typename TCallback>
    void RemoteCallbackGuard<TCallback>::reset() noexcept
    {
        if ((remote_ != nullptr) && (pointer_ != nullptr))
        {
            remote_->unregisterCallback(pointer_);
        }
        remote_ = nullptr;
        pointer_ = nullptr;
    }

    /// Owns one server-side client session and its dispatch thread.
    class ServerSessionThread final
    {
      public:
        /// Starts one server worker thread for an accepted client session.
        ServerSessionThread(const AcceptedSession& session, const FunctionCollection& collection,
                            const TypeRegistry& runtimeRegistry)
            : collection_{collection},
              runtime_{std::make_shared<Runtime>(session.endpoint.data(), ChannelSide::Server, runtimeRegistry,
                                                 session.stackBytes, session.queueCapacity)},
              finished_{false}, thread_{[this]() { runThread(); }}
        {
        }

        /// Requests stop and joins the worker thread.
        ~ServerSessionThread() noexcept
        {
            runtime_->requestStop();
            if (thread_.joinable())
            {
                thread_.join();
            }
        }

        ServerSessionThread(const ServerSessionThread&) = delete;
        ServerSessionThread& operator=(const ServerSessionThread&) = delete;

        /// Returns true once the worker thread left its dispatch loop.
        bool finished() const noexcept
        {
            return finished_.load(std::memory_order_acquire);
        }

        /// Returns a lifetime-owning handle to the session runtime.
        std::shared_ptr<Runtime> runtimeHandle() noexcept
        {
            return runtime_;
        }

      private:
        /// Runs the server session and records completion without escaping exceptions through std::thread.
        void runThread() noexcept
        {
            try
            {
                runtime_->runServer(collection_);
            }
            catch (const std::exception& exception)
            {
                mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::RuntimeError, exception.what());
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::RuntimeError,
                                             "unknown server session failure");
            }
            finished_.store(true, std::memory_order_release);
        }

        /// Server function collection shared by all sessions.
        const FunctionCollection& collection_;

        /// Runtime dedicated to this accepted client.
        std::shared_ptr<Runtime> runtime_;

        /// Set once the worker thread exits.
        std::atomic<bool> finished_;

        /// Server worker thread dedicated to this accepted client.
        std::thread thread_;
    };

    /// Owns a listener endpoint and one server worker thread per client.
    class Server final
    {
      public:
        /// Creates a listening server endpoint and function collection binding.
        Server(const char* const endpoint, const FunctionCollection& collection,
               const StackBytes stackBytes = StackBytes{DefaultStackBytes},
               const QueueCapacity queueCapacity = QueueCapacity{DefaultServerQueueCapacity})
            : Server{endpoint, collection, collection.registry(), stackBytes, queueCapacity}
        {
        }

        /// Creates a listening server endpoint with explicit callback stub signatures.
        Server(const char* const endpoint, const FunctionCollection& collection, const CallbackStubs& callbackStubs,
               const StackBytes stackBytes = StackBytes{DefaultStackBytes},
               const QueueCapacity queueCapacity = QueueCapacity{DefaultServerQueueCapacity})
            : Server{endpoint, collection, callbackStubs.registry(), stackBytes, queueCapacity}
        {
        }

        /// Stops sessions and releases listener resources.
        ~Server() noexcept
        {
            requestStop();
            stopAcceptThread();
            stopSessions();
        }

        Server(const Server&) = delete;
        Server& operator=(const Server&) = delete;

        /// Waits until the server's background accept loop stops.
        void run()
        {
            stopAcceptThread();
        }

        /// Requests listener-loop and session termination.
        void requestStop() noexcept
        {
            stopped_.store(true, std::memory_order_release);
            Listener::requestStop(endpoint_.c_str());
        }

        /// Returns a lifetime-owning handle to the first active session runtime.
        std::shared_ptr<Runtime> runtimeHandle()
        {
            const thread::LocalMutexGuard guard{sessionsMutex_};
            return runtimeHandleLocked();
        }

        /// Returns the first active session runtime. The returned reference is valid until this server is destroyed.
        Runtime& runtime()
        {
            const thread::LocalMutexGuard guard{sessionsMutex_};
            std::shared_ptr<Runtime> handle = runtimeHandleLocked();
            Runtime& runtime = *handle;
            runtimeReferenceLeases_.push_back(std::move(handle));
            return runtime;
        }

      private:
        /// Creates a listening server endpoint with an already-selected runtime registry.
        Server(const char* const endpoint, const FunctionCollection& collection, const TypeRegistry& runtimeRegistry,
               const StackBytes stackBytes, const QueueCapacity queueCapacity)
            : endpoint_{checkedEndpointName(endpoint)}, collection_{collection}, runtimeRegistry_{&runtimeRegistry},
              listener_{}, stopped_{false}, sessions_{}, runtimeReferenceLeases_{}, sessionsMutex_{}, acceptThread_{}
        {
            listener_.emplace(endpoint_.c_str(), detail::checkedSessionQueueCapacity(queueCapacity.value()),
                              detail::checkedStackBytes(stackBytes.value()));
            startAcceptThread();
        }

        /// Returns an owning handle to the first active session runtime while the session mutex is held.
        std::shared_ptr<Runtime> runtimeHandleLocked()
        {
            for (const std::unique_ptr<ServerSessionThread>& session : sessions_)
            {
                if ((session != nullptr) && (!session->finished()))
                {
                    return session->runtimeHandle();
                }
            }
            throw RpcError{"server has no active session runtime"};
        }

        /// Starts the default background accept loop.
        void startAcceptThread()
        {
            acceptThread_ = std::thread{[this]() { runAcceptLoop(); }};
        }

        /// Joins the background accept loop when it is running.
        void stopAcceptThread() noexcept
        {
            if (acceptThread_.joinable())
            {
                acceptThread_.join();
            }
        }

        /// Runs the accept loop until stop is requested.
        void runAcceptLoop() noexcept
        {
            try
            {
                if (!listener_.has_value())
                {
                    return;
                }
                while (!stopped_.load(std::memory_order_acquire))
                {
                    AcceptedSession session{};
                    if (listener_->accept(session) && !startSession(session))
                    {
                        listener_->rejectAccept(session);
                    }
                }
                stopSessions();
            }
            catch (const std::exception& exception)
            {
                mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::RuntimeError, exception.what());
            }
            catch (...)
            {
                mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::RuntimeError,
                                             "unknown server accept-loop failure");
            }
        }

        /// Starts one dynamically stored session thread and conditionally publishes it to the requesting client.
        bool startSession(const AcceptedSession& session) noexcept
        {
            try
            {
                reapCompletedSessions();
                auto storedSession = std::make_unique<ServerSessionThread>(session, collection_, *runtimeRegistry_);
                ServerSessionThread* const identity = storedSession.get();
                {
                    const thread::LocalMutexGuard guard{sessionsMutex_};
                    sessions_.push_back(std::move(storedSession));
                }

                if (listener_->tryCompleteAccept(session))
                {
                    return true;
                }

                // Cancellation/shutdown won Creating -> Accepted. The unadvertised worker must not survive.
                std::unique_ptr<ServerSessionThread> orphan = takeSession(identity);
                orphan.reset();
                return false;
            }
            catch (const std::exception& exception)
            {
                mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::RuntimeError, exception.what());
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                mpcabi::detail::setLastError(mpcabi::detail::LastErrorCode::RuntimeError,
                                             "unknown server session start failure");
            }
            return false;
        }

        /// Removes one stored session by identity and returns it for destruction outside sessionsMutex_.
        std::unique_ptr<ServerSessionThread> takeSession(ServerSessionThread* const identity) noexcept
        {
            const thread::LocalMutexGuard guard{sessionsMutex_};
            for (auto iterator = sessions_.begin(); iterator != sessions_.end(); ++iterator)
            {
                if (iterator->get() == identity)
                {
                    std::unique_ptr<ServerSessionThread> result = std::move(*iterator);
                    sessions_.erase(iterator);
                    return result;
                }
            }
            return nullptr;
        }

        /// Retires completed workers without running destructors or joins while sessionsMutex_ is held.
        void reapCompletedSessions() noexcept
        {
            std::vector<std::unique_ptr<ServerSessionThread>> retired{};
            {
                const thread::LocalMutexGuard guard{sessionsMutex_};
                auto read = sessions_.begin();
                auto write = sessions_.begin();
                while (read != sessions_.end())
                {
                    if (((*read) != nullptr) && (!(*read)->finished()))
                    {
                        if (write != read)
                        {
                            *write = std::move(*read);
                        }
                        ++write;
                    }
                    else
                    {
                        retired.push_back(std::move(*read));
                    }
                    ++read;
                }
                sessions_.erase(write, sessions_.end());
            }
        }

        /// Stops and destroys every active session without joining worker threads under sessionsMutex_.
        void stopSessions() noexcept
        {
            std::vector<std::unique_ptr<ServerSessionThread>> sessionsToStop{};
            {
                const thread::LocalMutexGuard guard{sessionsMutex_};
                sessionsToStop.swap(sessions_);
            }
        }

        /// Public listener endpoint name.
        std::string endpoint_;

        /// Function collection shared by accepted sessions.
        const FunctionCollection& collection_;

        /// Runtime registry containing callback stub materialization signatures.
        const TypeRegistry* runtimeRegistry_;

        /// Listener created synchronously so construction reports endpoint creation failures.
        std::optional<Listener> listener_;

        /// Stop flag shared with requestStop().
        std::atomic<bool> stopped_;

        /// Dynamically stored server worker sessions.
        std::vector<std::unique_ptr<ServerSessionThread>> sessions_;

        /// Runtime references returned through the legacy raw-reference accessor.
        std::vector<std::shared_ptr<Runtime>> runtimeReferenceLeases_;

        /// Protects the session table and reference leases.
        thread::LocalMutex sessionsMutex_;

        /// Default background listener thread.
        std::thread acceptThread_;
    };

} // namespace mpcabi
