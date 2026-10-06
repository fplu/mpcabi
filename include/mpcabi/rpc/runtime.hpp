// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Declares the public mpcabi API from runtime.hpp.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/detail/object_representation.hpp>
#include <mpcabi/rpc/callback.hpp>
#include <mpcabi/rpc/detail/fixed_string.hpp>
#include <mpcabi/rpc/detail/validation.hpp>
#include <mpcabi/rpc/channel.hpp>
#include <mpcabi/rpc/function_collection.hpp>
#include <mpcabi/thread/context.hpp>
#include <mpcabi/thread/local_mutex.hpp>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace mpcabi
{

    /// Stores one callback slot lease owned by a frame.
    struct CallbackLease final
    {
        /// Callback type id.
        CallbackTypeId typeId;

        /// Callback slot index.
        CallbackSlotIndex slotIndex;
    };

    /// Stores one active local frame.
    struct LocalFrame final
    {
        /// Frame id.
        FrameId frameId;

        /// Conversation id.
        ConversationId conversationId;

        /// Leases owned by this frame.
        std::array<CallbackLease, MaxCallbackSlotCount> leases;

        /// Number of active leases.
        std::size_t leaseCount;
    };

    /// Stores one known parent relation for descendant checks.
    struct ParentRecord final
    {
        /// Frame id.
        FrameId frameId;

        /// Parent frame id.
        FrameId parentFrameId;
    };

    /// Runs one side of a shared-memory RPC endpoint.
    class Runtime final
    {
      private:
        struct RuntimeThreadStateOwner final
        {
        };

      public:
        /// Creates a runtime for one endpoint side.
        Runtime(const std::string_view endpoint, const ChannelSide side, const TypeRegistry& registry,
                const std::size_t stackBytes, const std::size_t queueCapacity = DefaultQueueMessageCount,
                const HandshakeTimeout handshakeTimeout = HandshakeTimeout{})
            : channel_{endpoint, queueCapacity, side, handshakeTimeout}, side_{side}, registry_{&registry},
              stackBytes_{detail::checkedStackBytes(stackBytes)},
              threadStateOwner_{std::make_shared<RuntimeThreadStateOwner>()},
              callbacks_{}, materializedCallbackExports_{}, callbackFunctionPairs_{},
              pending_{std::make_unique<std::array<WireMessage, MaxPendingMessageCount>>()}, pendingCount_{0U},
              parents_{}, stopped_{false}, activeCollection_{nullptr}, pendingMutex_{}, callbacksMutex_{},
              parentMutex_{}
        {
        }

        /// Requests peer shutdown and releases runtime-owned resources.
        ~Runtime() noexcept
        {
            requestStop();
            releaseCurrentThreadState();
        }

        Runtime(const Runtime&) = delete;
        Runtime& operator=(const Runtime&) = delete;

        /// Returns the runtime currently executing on this thread.
        static Runtime* current() noexcept
        {
            return currentRuntime_;
        }

        /// Sets the runtime currently executing on this thread.
        static void setCurrent(Runtime* const runtime) noexcept
        {
            currentRuntime_ = runtime;
        }

        /// Returns the local side represented by this runtime.
        ChannelSide side() const noexcept
        {
            return side_;
        }

        /// Returns the configured logical stack size in bytes.
        std::size_t stackBytes() const noexcept
        {
            return stackBytes_;
        }

        /// Returns the fixed channel queue capacity.
        std::size_t queueCapacity() const noexcept
        {
            return channel_.queueCapacity();
        }

        /// Returns the type registry used by this runtime.
        const TypeRegistry& registry() const noexcept
        {
            return *registry_;
        }

        /// Rebinds the runtime to an equivalent registry after its owning Remote has moved.
        void rebindRegistry(const TypeRegistry& registry) noexcept
        {
            registry_ = &registry;
        }

        /// Returns a pointer into the argument stack of the currently dispatched function or callback.
        template <typename TType>
        TType* currentStackPointer(const RemoteStackAddress<TType> address)
        {
            RuntimeThreadState& state = threadState();
            if (state.activeArguments == nullptr)
            {
                throw StackError{"no active RPC argument stack"};
            }
            return state.activeArguments->unsafePointer(address);
        }

        /// Exports a local callback handler and returns a wire descriptor.
        template <typename TCallback, typename THandler>
        CallbackDescriptor exportCallbackHandler(THandler&& handler)
        {
            const CallbackTypeId typeId = registry_->callbackTypeId<TCallback>();
            const thread::LocalMutexGuard guard{callbacksMutex_};
            const CallbackObjectId objectId =
                callbacks_.exportHandler<TCallback>(typeId, std::forward<THandler>(handler));
            return CallbackDescriptor{typeId, objectId};
        }

        /// Exports a registered local or already-materialized function pointer as a wire callback descriptor.
        template <typename TCallback>
        CallbackDescriptor exportCallback(TCallback callback)
        {
            if (callback == nullptr)
            {
                return CallbackDescriptor{NoCallbackTypeId, NoCallbackObject};
            }
            const FunctionBytes function = detail::encodeFunctionPointer(callback);
            CallbackDescriptor descriptor{};
            if (findRegisteredCallbackDescriptor(function, descriptor))
            {
                return descriptor;
            }
            throw CallbackError{"callback function pointer is not registered with this runtime"};
        }

        /// Registers a local/remote callback function-pointer pair.
        template <typename TCallback>
        void rememberCallbackFunctionPair(TCallback localFunction, const MaterializedCallback materialized,
                                          const CallbackDescriptor descriptor)
        {
            if (localFunction == nullptr)
            {
                throw CallbackError{"local callback function pointer is null"};
            }
            rememberCallbackFunctionPairBytes(detail::encodeFunctionPointer(localFunction), materialized, descriptor);
        }

        /// Non-throwing form of resolveCallbackPointer().
        template <typename TCallback>
        bool tryResolveCallbackPointer(TCallback localFunction, TCallback& remoteFunction) const noexcept
        {
            try
            {
                if (localFunction == nullptr)
                {
                    remoteFunction = nullptr;
                    return true;
                }
                FunctionBytes remoteBytes{};
                if (!tryResolveCallbackPointerBytes(detail::encodeFunctionPointer(localFunction), remoteBytes))
                {
                    remoteFunction = nullptr;
                    return false;
                }
                remoteFunction = detail::decodeFunctionPointer<TCallback>(remoteBytes);
                return true;
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
                remoteFunction = nullptr;
                return false;
            }
        }

        /// Resolves a registered local callback/function pointer to its peer-local function pointer.
        template <typename TCallback>
        TCallback resolveCallbackPointer(TCallback localFunction) const
        {
            TCallback resolved{};
            if (!tryResolveCallbackPointer(localFunction, resolved))
            {
                throw CallbackError{"callback function pointer is not registered with this runtime"};
            }
            return resolved;
        }

        /// Unregisters one locally exported callback object.
        void unregisterCallbackObject(const CallbackDescriptor descriptor) noexcept
        {
            const thread::LocalMutexGuard guard{callbacksMutex_};
            callbacks_.releaseObject(descriptor.typeId, descriptor.objectId);
        }

        /// Asks the peer to materialize one callback object as a peer-local function pointer.
        template <typename TCallback>
        MaterializedCallback materializeRemoteCallback(const CallbackDescriptor descriptor)
        {
            SharedStack arguments{stackBytes_};
            CallWriter writer{arguments, this};
            writer.write(descriptor);
            const MaterializedCallback materialized =
                callFunction<MaterializedCallback>("__mpcabi_materialize_callback", arguments, writer);
            rememberMaterializedCallbackExport(materialized, descriptor);
            return materialized;
        }

        /// Releases one callback slot materialized in the peer process.
        void releaseRemoteCallback(const CallbackTypeId typeId, const CallbackSlotIndex slotIndex)
        {
            SharedStack arguments{stackBytes_};
            CallWriter writer{arguments, this};
            writer.write(typeId);
            writer.write(slotIndex);
            callFunction<void>("__mpcabi_release_callback", arguments, writer);
            forgetMaterializedCallbackExport(typeId, slotIndex);
        }

        /// Imports a remote callback descriptor and returns a local callback slot.
        template <typename TCallback>
        TCallback importCallback(const CallbackDescriptor descriptor)
        {
            if (descriptor.objectId == NoCallbackObject)
            {
                return nullptr;
            }
            const CallbackTypeId expected = registry_->callbackTypeId<TCallback>();
            if (descriptor.typeId != expected)
            {
                throw CallbackError{"callback descriptor has wrong type"};
            }
            const std::size_t slotCount = registry_->callbackSlotCount<TCallback>();
            const LocalFrame& frame = currentFrame();
            CallbackSlotIndex slotIndex{};
            bool leasedToCurrentFrame = false;
            {
                const thread::LocalMutexGuard guard{callbacksMutex_};
                if (!callbacks_.findSlotForObject(descriptor.typeId, descriptor.objectId, slotIndex))
                {
                    const LogicalThreadId ownerThreadId = (threadState().activeRequestSourceThreadId != 0U)
                                                            ? threadState().activeRequestSourceThreadId
                                                            : thread::currentThreadContext().logicalThreadId();
                    slotIndex = callbacks_.bindSlot(descriptor.typeId, slotCount, frame.conversationId, frame.frameId,
                                                    ownerThreadId, descriptor.objectId);
                    leasedToCurrentFrame = true;
                }
            }
            if (leasedToCurrentFrame)
            {
                addLeaseToCurrentFrame(descriptor.typeId, slotIndex);
            }
            return registry_->callbackSlot<TCallback>(slotIndex);
        }

        /// Resolves a local callback slot binding.
        template <typename TCallback>
        CallbackBinding resolveCallbackSlot(const CallbackSlotIndex slotIndex) const
        {
            const CallbackTypeId typeId = registry_->callbackTypeId<TCallback>();
            const thread::LocalMutexGuard guard{callbacksMutex_};
            return callbacks_.resolveSlot(typeId, slotIndex);
        }

        /// Invokes a remote callback represented by a local slot.
        template <typename TCallback, typename... TArgs>
        typename FunctionTraits<TCallback>::ReturnType invokeRemoteCallback(const CallbackSlotIndex slotIndex,
                                                                            TArgs... args)
        {
            using ReturnType = typename FunctionTraits<TCallback>::ReturnType;
            const CallbackBinding binding = resolveCallbackSlot<TCallback>(slotIndex);
            SharedStack arguments{stackBytes_};
            CallWriter writer{arguments, this};
            auto message = std::make_unique<WireMessage>();
            static_cast<void>(
                std::initializer_list<int>{(writeCallbackInvocationArgument(arguments, writer, *message, args), 0)...});

            message->header.kind = MessageKind::CallbackCall;
            message->header.conversationId = currentFrame().conversationId;
            message->header.frameId = allocateFrame(currentFrame().frameId);
            message->header.parentFrameId = currentFrame().frameId;
            message->header.responseToFrameId = NoFrame;
            message->header.sourceThreadId = thread::currentThreadContext().logicalThreadId();
            message->header.destinationThreadId = binding.ownerThreadId;
            message->callbackTypeId = binding.typeId;
            message->callbackObjectId = binding.callbackObjectId;
            copyStackToMessage(arguments, message->argumentStack, message->argumentBytes, message->argumentTopBytes,
                               message->argumentBottomOffset);
            FrameScope outboundFrame{*this, *message};
            channel_.send(side_, *message);

            auto response = std::make_unique<WireMessage>();
            waitForReturn(message->header.frameId, nullptr, *response);
            return decodeReturnValue<ReturnType>(*response);
        }

        /// Sends a function call and waits for its response.
        template <typename TReturn>
        TReturn callFunction(const char* const functionName, SharedStack& arguments, const CallWriter& writer)
        {
            const RuntimeThreadState& state = threadState();
            const ConversationId conversation =
                (state.frameDepth == 0U) ? channel_.allocateConversationId() : currentFrame().conversationId;
            const FrameId parent = (state.frameDepth == 0U) ? NoFrame : currentFrame().frameId;
            const FrameId frame = allocateFrame(parent);

            auto message = std::make_unique<WireMessage>();
            message->header.kind = MessageKind::FunctionCall;
            message->header.conversationId = conversation;
            message->header.frameId = frame;
            message->header.parentFrameId = parent;
            message->header.responseToFrameId = NoFrame;
            message->header.sourceThreadId = thread::currentThreadContext().logicalThreadId();
            message->header.destinationThreadId = 1U;
            detail::copyCheckedCString(message->functionName, functionName, "function name is null",
                                        "function name is too long");
            copyStackToMessage(arguments, message->argumentStack, message->argumentBytes, message->argumentTopBytes,
                               message->argumentBottomOffset);

            FrameScope outboundFrame{*this, *message};
            channel_.send(side_, *message);
            auto response = std::make_unique<WireMessage>();
            waitForReturn(frame, nullptr, *response);
            performReturnedArgumentCopyBacks(*response, writer);
            return decodeReturnValue<TReturn>(*response);
        }

        /// Throws when a response carries a remote failure.
        static void throwIfFailureResponse(const WireMessage& response)
        {
            if (response.header.kind == MessageKind::Failure)
            {
                throw RpcError{response.errorText.data()};
            }
        }

        /// Applies pointer/reference copy-back payloads returned by a function call.
        void performReturnedArgumentCopyBacks(const WireMessage& response, const CallWriter& writer)
        {
            throwIfFailureResponse(response);
            SharedStack returnedArguments{stackBytes_};
            copyMessageToStack(response.returnedArgumentStack, response.returnedArgumentBytes,
                               response.returnedArgumentTopBytes, response.returnedArgumentBottomOffset,
                               returnedArguments);
            writer.performCopyBacks(returnedArguments);
        }

        /// Decodes a response return stack into a typed value.
        template <typename TReturn>
        TReturn decodeReturnValue(const WireMessage& response)
        {
            throwIfFailureResponse(response);
            SharedStack result{stackBytes_};
            copyMessageToStack(response.returnStack, response.returnBytes, response.returnTopBytes,
                               response.returnBottomOffset, result);
            if constexpr (std::is_void<TReturn>::value)
            {
                return;
            }
            else
            {
                CallReader reader{result, this};
                return readArgument<TReturn>(reader);
            }
        }

        /// Runs server dispatch until stop is requested.
        void runServer(const FunctionCollection& collection)
        {
            RuntimeScope runtimeScope{*this};
            activeCollection_ = &collection;
            auto message = std::make_unique<WireMessage>();
            while (!stopped_.load(std::memory_order_acquire))
            {
                try
                {
                    receiveOrPending(*message);
                }
                catch (const TransportError&)
                {
                    if (stopped_.load(std::memory_order_acquire) || channel_.peerClosed(side_))
                    {
                        stopped_.store(true, std::memory_order_release);
                        break;
                    }
                    throw;
                }
                if (message->header.kind == MessageKind::Stop)
                {
                    stopped_.store(true, std::memory_order_release);
                }
                else
                {
                    dispatchRequest(*message, &collection);
                }
            }
        }

        /// Requests server-loop termination and wakes a blocked server receive when possible.
        void requestStop() noexcept
        {
            stopped_.store(true, std::memory_order_release);
            WireMessage message{};
            message.header.kind = MessageKind::Stop;
            static_cast<void>(channel_.trySend(ChannelSide::Client, message));
        }

        /// Returns true when a message may run during a wait for a frame.
        bool canDispatchWhileWaiting(const FrameId waitedFrame, const WireMessage& message) const noexcept
        {
            if (!isRequestKind(message.header.kind))
            {
                return false;
            }
            const RuntimeThreadState& state = threadState();
            if (state.frameDepth == 0U)
            {
                return false;
            }
            if ((message.header.kind == MessageKind::CallbackCall) &&
                (message.header.destinationThreadId != thread::currentThreadContext().logicalThreadId()))
            {
                return false;
            }
            if (message.header.conversationId != currentFrame().conversationId)
            {
                return false;
            }
            return isDescendantOrDirectChild(message.header.parentFrameId, waitedFrame);
        }

      private:
        /// Temporarily installs a runtime as the current TLS runtime.
        class RuntimeScope final
        {
          public:
            /// Installs a runtime.
            explicit RuntimeScope(Runtime& runtime) noexcept : previous_{Runtime::current()}
            {
                Runtime::setCurrent(&runtime);
            }

            /// Restores the previous runtime.
            ~RuntimeScope()
            {
                Runtime::setCurrent(previous_);
            }

            RuntimeScope(const RuntimeScope&) = delete;
            RuntimeScope& operator=(const RuntimeScope&) = delete;

          private:
            /// Previous TLS runtime pointer.
            Runtime* previous_;
        };

        /// Pushes a local frame and releases its leases on destruction.
        class FrameScope final
        {
          public:
            /// Pushes a local frame into the runtime.
            FrameScope(Runtime& runtime, const WireMessage& message)
                : runtime_{runtime}, frameId_{message.header.frameId}
            {
                runtime_.pushFrame(message.header.conversationId, message.header.frameId, message.header.parentFrameId);
            }

            /// Releases frame-owned callback leases and pops the frame.
            ~FrameScope()
            {
                runtime_.popFrame(frameId_);
            }

            FrameScope(const FrameScope&) = delete;
            FrameScope& operator=(const FrameScope&) = delete;

          private:
            /// Runtime owning the frame stack.
            Runtime& runtime_;

            /// Frame id popped by the destructor.
            FrameId frameId_;
        };

        /// Temporarily exposes the currently dispatched argument stack to low-level handlers.
        class ArgumentStackScope final
        {
          public:
            /// Installs an active argument stack.
            ArgumentStackScope(Runtime& runtime, SharedStack& stack) noexcept
                : runtime_{runtime}, previous_{runtime.threadState().activeArguments}
            {
                runtime_.threadState().activeArguments = &stack;
            }

            /// Restores the previous active argument stack.
            ~ArgumentStackScope()
            {
                runtime_.threadState().activeArguments = previous_;
            }

            ArgumentStackScope(const ArgumentStackScope&) = delete;
            ArgumentStackScope& operator=(const ArgumentStackScope&) = delete;

          private:
            /// Runtime owning the active argument stack.
            Runtime& runtime_;

            /// Previous active argument stack.
            SharedStack* previous_;
        };

        /// Temporarily exposes the source thread id of the active incoming request.
        class RequestSourceThreadScope final
        {
          public:
            /// Installs the active request source thread id.
            RequestSourceThreadScope(Runtime& runtime, const LogicalThreadId sourceThreadId) noexcept
                : runtime_{runtime}, previous_{runtime.threadState().activeRequestSourceThreadId}
            {
                runtime_.threadState().activeRequestSourceThreadId = sourceThreadId;
            }

            /// Restores the previous source thread id.
            ~RequestSourceThreadScope()
            {
                runtime_.threadState().activeRequestSourceThreadId = previous_;
            }

            RequestSourceThreadScope(const RequestSourceThreadScope&) = delete;
            RequestSourceThreadScope& operator=(const RequestSourceThreadScope&) = delete;

          private:
            /// Runtime owning the active request source thread id.
            Runtime& runtime_;

            /// Previous source thread id.
            LogicalThreadId previous_;
        };

        /// Releases a callback object dispatch reference when a callback invocation finishes.
        class CallbackObjectInvocationScope final
        {
          public:
            CallbackObjectInvocationScope(Runtime& runtime, const CallbackTypeId typeId,
                                          const CallbackObjectId objectId) noexcept
                : runtime_{runtime}, typeId_{typeId}, objectId_{objectId}
            {
            }

            ~CallbackObjectInvocationScope()
            {
                const thread::LocalMutexGuard guard{runtime_.callbacksMutex_};
                runtime_.callbacks_.releaseObjectInvocation(typeId_, objectId_);
            }

            CallbackObjectInvocationScope(const CallbackObjectInvocationScope&) = delete;
            CallbackObjectInvocationScope& operator=(const CallbackObjectInvocationScope&) = delete;

          private:
            Runtime& runtime_;
            CallbackTypeId typeId_;
            CallbackObjectId objectId_;
        };

        /// Classifies one received message relative to the frame currently being waited on.
        enum class WaitMessageAction
        {
            Return,
            Dispatch,
            Park
        };

        /// Stores call-frame state owned by one user thread for this runtime.
        struct RuntimeThreadState final
        {
            /// Runtime owner token. Expiration allows lazy pruning from long-lived threads.
            std::weak_ptr<const RuntimeThreadStateOwner> owner;

            /// Local frame stack for this user thread.
            std::array<LocalFrame, MaxFrameDepth> frames{};

            /// Current local frame depth for this user thread.
            std::size_t frameDepth = 0U;

            /// Currently dispatched incoming argument stack for this user thread.
            SharedStack* activeArguments = nullptr;

            /// Source thread id of the active incoming request, or zero outside request dispatch.
            LogicalThreadId activeRequestSourceThreadId = 0U;
        };

        /// Maps a local materialized callback function pointer back to its original exported descriptor.
        struct MaterializedCallbackExport final
        {
            /// Process-local function pointer bytes returned by the peer.
            FunctionBytes function{};

            /// Original local callback descriptor.
            CallbackDescriptor descriptor{};

            /// Peer callback type owning the materialized slot.
            CallbackTypeId remoteTypeId{};

            /// Peer slot index owning the materialized function pointer.
            CallbackSlotIndex remoteSlotIndex{};

            /// True when this entry is active.
            bool active = false;
        };

        /// Maps a user-owned local function pointer to the materialized peer-local callback pointer.
        struct CallbackFunctionPair final
        {
            /// User-owned process-local function pointer.
            FunctionBytes localFunction{};

            /// Peer-local materialized function pointer.
            FunctionBytes remoteFunction{};

            /// Descriptor exported by this runtime for callback calls back into this process.
            CallbackDescriptor descriptor{};

            /// Peer callback type owning the materialized slot.
            CallbackTypeId remoteTypeId{};

            /// Peer slot index owning the materialized function pointer.
            CallbackSlotIndex remoteSlotIndex{};

            /// True when this entry is active.
            bool active = false;
        };

        /// Returns this thread's call-frame state for this runtime.
        RuntimeThreadState& threadState() const
        {
            pruneExpiredThreadStates();
            for (RuntimeThreadState& state : threadStates_)
            {
                std::shared_ptr<const RuntimeThreadStateOwner> owner = state.owner.lock();
                if ((owner != nullptr) && (owner.get() == threadStateOwner_.get()))
                {
                    return state;
                }
            }
            RuntimeThreadState state{};
            state.owner = threadStateOwner_;
            threadStates_.push_back(state);
            return threadStates_.back();
        }

        /// Removes thread-local state slots whose owning runtime has already been destroyed.
        static void pruneExpiredThreadStates() noexcept
        {
            auto read = threadStates_.begin();
            auto write = threadStates_.begin();
            while (read != threadStates_.end())
            {
                if (!read->owner.expired())
                {
                    if (write != read)
                    {
                        *write = std::move(*read);
                    }
                    ++write;
                }
                ++read;
            }
            threadStates_.erase(write, threadStates_.end());
        }

        /// Releases this runtime's state slot for the current thread immediately.
        void releaseCurrentThreadState() const noexcept
        {
            auto read = threadStates_.begin();
            auto write = threadStates_.begin();
            while (read != threadStates_.end())
            {
                std::shared_ptr<const RuntimeThreadStateOwner> owner = read->owner.lock();
                if ((owner != nullptr) && (owner.get() != threadStateOwner_.get()))
                {
                    if (write != read)
                    {
                        *write = std::move(*read);
                    }
                    ++write;
                }
                ++read;
            }
            threadStates_.erase(write, threadStates_.end());
        }

        /// Remembers that a local materialized function pointer is an alias for an already exported descriptor.
        void rememberMaterializedCallbackExport(const MaterializedCallback materialized,
                                                const CallbackDescriptor descriptor)
        {
            const thread::LocalMutexGuard guard{callbacksMutex_};
            for (MaterializedCallbackExport& entry : materializedCallbackExports_)
            {
                if (entry.active && (entry.function == materialized.function))
                {
                    entry.descriptor = descriptor;
                    entry.remoteTypeId = materialized.typeId;
                    entry.remoteSlotIndex = materialized.slotIndex;
                    return;
                }
            }
            for (MaterializedCallbackExport& entry : materializedCallbackExports_)
            {
                if (!entry.active)
                {
                    entry.function = materialized.function;
                    entry.descriptor = descriptor;
                    entry.remoteTypeId = materialized.typeId;
                    entry.remoteSlotIndex = materialized.slotIndex;
                    entry.active = true;
                    return;
                }
            }
            throw CallbackError{"too many materialized callback exports"};
        }

        /// Finds the original exported descriptor for a registered local or materialized function pointer.
        bool findRegisteredCallbackDescriptor(const FunctionBytes& function, CallbackDescriptor& descriptor) const noexcept
        {
            const thread::LocalMutexGuard guard{callbacksMutex_};
            for (const MaterializedCallbackExport& entry : materializedCallbackExports_)
            {
                if (entry.active && (entry.function == function))
                {
                    descriptor = entry.descriptor;
                    return true;
                }
            }
            for (const CallbackFunctionPair& entry : callbackFunctionPairs_)
            {
                if (entry.active && (entry.localFunction == function))
                {
                    descriptor = entry.descriptor;
                    return true;
                }
            }
            return false;
        }

        /// Resolves one registered function pointer to the peer-local function pointer bytes.
        bool tryResolveCallbackPointerBytes(const FunctionBytes& function, FunctionBytes& remoteFunction) const noexcept
        {
            const thread::LocalMutexGuard guard{callbacksMutex_};
            for (const MaterializedCallbackExport& entry : materializedCallbackExports_)
            {
                if (entry.active && (entry.function == function))
                {
                    remoteFunction = function;
                    return true;
                }
            }
            for (const CallbackFunctionPair& entry : callbackFunctionPairs_)
            {
                if (entry.active && (entry.localFunction == function))
                {
                    remoteFunction = entry.remoteFunction;
                    return true;
                }
                if (entry.active && (entry.remoteFunction == function))
                {
                    remoteFunction = entry.remoteFunction;
                    return true;
                }
            }
            return false;
        }

        /// Remembers one user-local function pointer as an alias for a materialized remote callback pointer.
        void rememberCallbackFunctionPairBytes(const FunctionBytes& localFunction, const MaterializedCallback materialized,
                                               const CallbackDescriptor descriptor)
        {
            const thread::LocalMutexGuard guard{callbacksMutex_};
            for (CallbackFunctionPair& entry : callbackFunctionPairs_)
            {
                if (entry.active && (entry.localFunction == localFunction))
                {
                    if ((entry.remoteFunction != materialized.function) || (entry.descriptor.typeId != descriptor.typeId) ||
                        (entry.descriptor.objectId != descriptor.objectId))
                    {
                        throw CallbackError{"local callback function pointer is already registered with another remote pair"};
                    }
                    return;
                }
            }
            for (CallbackFunctionPair& entry : callbackFunctionPairs_)
            {
                if (!entry.active)
                {
                    entry.localFunction = localFunction;
                    entry.remoteFunction = materialized.function;
                    entry.descriptor = descriptor;
                    entry.remoteTypeId = materialized.typeId;
                    entry.remoteSlotIndex = materialized.slotIndex;
                    entry.active = true;
                    return;
                }
            }
            throw CallbackError{"too many callback function pairs"};
        }

        /// Removes remembered callback function pairs once their peer slot has been released.
        void forgetCallbackFunctionPairs(const CallbackTypeId typeId, const CallbackSlotIndex slotIndex) noexcept
        {
            for (CallbackFunctionPair& entry : callbackFunctionPairs_)
            {
                if (entry.active && (entry.remoteTypeId == typeId) && (entry.remoteSlotIndex == slotIndex))
                {
                    entry = CallbackFunctionPair{};
                }
            }
        }

        /// Removes a remembered materialized callback pointer once its peer slot has been released.
        void forgetMaterializedCallbackExport(const CallbackTypeId typeId, const CallbackSlotIndex slotIndex) noexcept
        {
            const thread::LocalMutexGuard guard{callbacksMutex_};
            forgetCallbackFunctionPairs(typeId, slotIndex);
            for (MaterializedCallbackExport& entry : materializedCallbackExports_)
            {
                if (entry.active && (entry.remoteTypeId == typeId) && (entry.remoteSlotIndex == slotIndex))
                {
                    entry = MaterializedCallbackExport{};
                    return;
                }
            }
        }

        /// Allocates a frame id and records its parent.
        FrameId allocateFrame(const FrameId parent)
        {
            const FrameId frame = channel_.allocateFrameId();
            recordParent(frame, parent);
            return frame;
        }

        /// Pushes a local frame.
        void pushFrame(const ConversationId conversation, const FrameId frame, const FrameId parent)
        {
            RuntimeThreadState& state = threadState();
            if (state.frameDepth >= MaxFrameDepth)
            {
                throw RpcError{"maximum frame depth exceeded"};
            }
            recordParent(frame, parent);
            LocalFrame& localFrame = state.frames[state.frameDepth];
            localFrame.frameId = frame;
            localFrame.conversationId = conversation;
            localFrame.leaseCount = 0U;
            ++state.frameDepth;
        }

        /// Pops a local frame and releases its callback leases.
        void popFrame(const FrameId frame) noexcept
        {
            RuntimeThreadState& state = threadState();
            if ((state.frameDepth == 0U) || (state.frames[state.frameDepth - 1U].frameId != frame))
            {
                return;
            }
            LocalFrame& localFrame = state.frames[state.frameDepth - 1U];
            const thread::LocalMutexGuard guard{callbacksMutex_};
            for (std::size_t index = 0U; index < localFrame.leaseCount; ++index)
            {
                callbacks_.releaseSlot(localFrame.leases[index].typeId, localFrame.leases[index].slotIndex);
            }
            localFrame.leaseCount = 0U;
            --state.frameDepth;
            forgetParent(frame);
        }

        /// Returns the current local frame.
        LocalFrame& currentFrame()
        {
            RuntimeThreadState& state = threadState();
            if (state.frameDepth == 0U)
            {
                throw RpcError{"no current RPC frame"};
            }
            return state.frames[state.frameDepth - 1U];
        }

        /// Returns the current local frame.
        const LocalFrame& currentFrame() const
        {
            const RuntimeThreadState& state = threadState();
            if (state.frameDepth == 0U)
            {
                throw RpcError{"no current RPC frame"};
            }
            return state.frames[state.frameDepth - 1U];
        }

        /// Adds a callback lease to the current frame.
        void addLeaseToCurrentFrame(const CallbackTypeId typeId, const CallbackSlotIndex slotIndex)
        {
            LocalFrame& frame = currentFrame();
            if (frame.leaseCount >= frame.leases.size())
            {
                throw CallbackError{"too many callback leases in frame"};
            }
            frame.leases[frame.leaseCount] = CallbackLease{typeId, slotIndex};
            ++frame.leaseCount;
        }

        /// Waits for a return message and dispatches legal nested requests.
        void waitForReturn(const FrameId waitedFrame, const FunctionCollection* const collection, WireMessage& response)
        {
            RuntimeScope runtimeScope{*this};
            auto message = std::make_unique<WireMessage>();
            for (;;)
            {
                WaitMessageAction action = WaitMessageAction::Park;
                if (tryTakePendingForWait(waitedFrame, *message, action))
                {
                    if (action == WaitMessageAction::Return)
                    {
                        response = *message;
                        return;
                    }
                    dispatchWaitableRequest(*message, collection);
                    continue;
                }

                if (!tryReceiveForWait(*message))
                {
                    if (channel_.peerClosed(side_))
                    {
                        throw TransportError{"peer closed shared channel while waiting for RPC response"};
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds{1});
                    continue;
                }
                recordIncomingParent(*message);
                action = classifyForWait(waitedFrame, *message);
                if (action == WaitMessageAction::Return)
                {
                    response = *message;
                    return;
                }
                if (action == WaitMessageAction::Dispatch)
                {
                    dispatchWaitableRequest(*message, collection);
                    continue;
                }
                parkPending(*message);
            }
        }

        /// Dispatches one incoming request message.
        void dispatchRequest(const WireMessage& message, const FunctionCollection* const collection)
        {
            RuntimeScope runtimeScope{*this};
            auto response = std::make_unique<WireMessage>();
            makeResponseHeader(message, *response);
            try
            {
                dispatchRequestBody(message, collection, *response);
            }
            catch (const std::exception& exception)
            {
                response->header.kind = MessageKind::Failure;
                detail::copyTruncatedCString(response->errorText, exception.what());
            }
            catch (...)
            {
                response->header.kind = MessageKind::Failure;
                detail::copyTruncatedCString(response->errorText, "unknown RPC dispatch failure");
            }
            sendResponse(*response);
        }

        /// Builds the response header for one request.
        void makeResponseHeader(const WireMessage& request, WireMessage& response)
        {
            response = WireMessage{};
            response.header.kind = MessageKind::Return;
            response.header.conversationId = request.header.conversationId;
            response.header.frameId = channel_.allocateFrameId();
            response.header.parentFrameId = request.header.frameId;
            response.header.responseToFrameId = request.header.frameId;
            response.header.sourceThreadId = thread::currentThreadContext().logicalThreadId();
            response.header.destinationThreadId = request.header.sourceThreadId;
        }

        /// Runs the request body and serializes returned argument and result stacks.
        void dispatchRequestBody(const WireMessage& message, const FunctionCollection* const collection,
                                 WireMessage& response)
        {
            FrameScope frameScope{*this, message};
            SharedStack arguments{stackBytes_};
            copyMessageToStack(message.argumentStack, message.argumentBytes, message.argumentTopBytes,
                               message.argumentBottomOffset, arguments);
            ArgumentStackScope argumentStackScope{*this, arguments};
            RequestSourceThreadScope sourceThreadScope{*this, message.header.sourceThreadId};
            SharedStack result{stackBytes_};
            dispatchRequestPayload(message, collection, arguments, result);
            copyStackToMessage(arguments, response.returnedArgumentStack, response.returnedArgumentBytes,
                               response.returnedArgumentTopBytes, response.returnedArgumentBottomOffset);
            copyStackToMessage(result, response.returnStack, response.returnBytes, response.returnTopBytes,
                               response.returnBottomOffset);
        }

        /// Dispatches a function or callback request into local code.
        void dispatchRequestPayload(const WireMessage& message, const FunctionCollection* const collection,
                                    SharedStack& arguments, SharedStack& result)
        {
            if (message.header.kind == MessageKind::FunctionCall)
            {
                dispatchFunctionRequest(message.functionName.data(), collection, arguments, result);
                return;
            }
            if (message.header.kind == MessageKind::CallbackCall)
            {
                dispatchLocalCallback(message, arguments, result);
                return;
            }
            throw RpcError{"message kind is not dispatchable"};
        }

        /// Dispatches one incoming function request.
        void dispatchFunctionRequest(const char* const functionName, const FunctionCollection* const collection,
                                     SharedStack& arguments, SharedStack& result)
        {
            if (isInternalFunction(functionName))
            {
                dispatchInternalFunction(functionName, arguments, result);
                return;
            }
            if (collection == nullptr)
            {
                throw RpcError{"function call cannot be dispatched without a collection"};
            }
            collection->dispatch(functionName, arguments, result, *this);
        }

        /// Sends a response through the established session channel.
        ///
        /// Established-session sends are blocking. The bounded queue supplies backpressure; transport failure needs an
        /// explicit closed/broken-channel state, not a timed send over the current exactly-once queue protocol.
        void sendResponse(const WireMessage& response) noexcept
        {
            channel_.send(side_, response);
        }

        /// Dispatches a callback object owned by this runtime.
        void dispatchLocalCallback(const WireMessage& message, SharedStack& arguments, SharedStack& result)
        {
            CallbackObject object{};
            {
                const thread::LocalMutexGuard guard{callbacksMutex_};
                object = callbacks_.acquireObject(message.callbackTypeId, message.callbackObjectId);
            }
            CallbackObjectInvocationScope invocationScope{*this, message.callbackTypeId, message.callbackObjectId};
            if (object.dispatch == nullptr)
            {
                throw CallbackError{"callback object has no dispatcher"};
            }
            validateCallbackPointerCopyCount(message);
            object.dispatch(object.handler, arguments, result, *this, message.callbackPointerCopies.data(),
                            message.callbackPointerCopyCount);
        }

        /// Validates the callback pointer-copy count before passing it to callback dispatch code.
        static void validateCallbackPointerCopyCount(const WireMessage& message)
        {
            if (message.callbackPointerCopyCount > message.callbackPointerCopies.size())
            {
                throw CallbackError{"callback pointer copy count exceeds wire capacity"};
            }
        }

        /// Returns true for one of the private RPC control-plane functions.
        static bool isInternalFunction(const char* const name) noexcept
        {
            return (std::strncmp(name, "__mpcabi_materialize_callback", MaxFunctionNameBytes) == 0) ||
                   (std::strncmp(name, "__mpcabi_release_callback", MaxFunctionNameBytes) == 0);
        }

        /// Dispatches one private callback control-plane request.
        void dispatchInternalFunction(const char* const name, SharedStack& arguments, SharedStack& result)
        {
            if (std::strncmp(name, "__mpcabi_materialize_callback", MaxFunctionNameBytes) == 0)
            {
                CallReader reader{arguments, this};
                const CallbackDescriptor descriptor = reader.read<CallbackDescriptor>();
                const std::size_t slotCount = registry_->callbackSlotCountById(descriptor.typeId);
                CallbackSlotIndex slotIndex{};
                {
                    const thread::LocalMutexGuard guard{callbacksMutex_};
                    const LogicalThreadId ownerThreadId = (threadState().activeRequestSourceThreadId != 0U)
                                                        ? threadState().activeRequestSourceThreadId
                                                        : thread::currentThreadContext().logicalThreadId();
                    slotIndex = callbacks_.bindSlot(descriptor.typeId, slotCount, currentFrame().conversationId,
                                                    currentFrame().frameId, ownerThreadId, descriptor.objectId);
                }
                const FunctionBytes pointer = registry_->callbackSlotById(descriptor.typeId, slotIndex);
                const MaterializedCallback materialized{descriptor.typeId, slotIndex, pointer};
                CallWriter writer{result, this};
                writer.write(materialized);
                return;
            }

            if (std::strncmp(name, "__mpcabi_release_callback", MaxFunctionNameBytes) == 0)
            {
                CallReader reader{arguments, this};
                const CallbackTypeId typeId = reader.read<CallbackTypeId>();
                const CallbackSlotIndex slotIndex = reader.read<CallbackSlotIndex>();
                const thread::LocalMutexGuard guard{callbacksMutex_};
                callbacks_.releaseSlot(typeId, slotIndex);
                return;
            }

            throw RpcError{"unknown internal RPC function"};
        }

        /// Returns true when a message is the expected return.
        static bool isReturnFor(const FrameId waitedFrame, const WireMessage& message) noexcept
        {
            return ((message.header.kind == MessageKind::Return) || (message.header.kind == MessageKind::Failure)) &&
                   (message.header.responseToFrameId == waitedFrame);
        }

        /// Attempts to take a pending message matching the wait condition.
        bool tryTakePendingForWait(const FrameId waitedFrame, WireMessage& message, WaitMessageAction& action)
        {
            const thread::LocalMutexGuard guard{pendingMutex_};
            for (std::size_t index = 0U; index < pendingCount_; ++index)
            {
                const WaitMessageAction candidateAction = classifyForWait(waitedFrame, (*pending_)[index]);
                if (candidateAction != WaitMessageAction::Park)
                {
                    message = (*pending_)[index];
                    action = candidateAction;
                    removePendingAt(index);
                    return true;
                }
            }
            return false;
        }

        /// Attempts to receive one message while waiting for a response.
        bool tryReceiveForWait(WireMessage& message) noexcept
        {
            return channel_.tryReceive(side_, message);
        }

        /// Records the known parent relation carried by one incoming message.
        void recordIncomingParent(const WireMessage& message)
        {
            if (isRequestKind(message.header.kind))
            {
                recordParent(message.header.frameId, message.header.parentFrameId);
            }
        }

        /// Classifies an incoming or pending message relative to one waited frame.
        WaitMessageAction classifyForWait(const FrameId waitedFrame, const WireMessage& message) const noexcept
        {
            if (isReturnFor(waitedFrame, message))
            {
                return WaitMessageAction::Return;
            }
            if (canDispatchWhileWaiting(waitedFrame, message))
            {
                return WaitMessageAction::Dispatch;
            }
            return WaitMessageAction::Park;
        }

        /// Dispatches a request allowed to run while waiting for a nested response.
        void dispatchWaitableRequest(const WireMessage& message, const FunctionCollection* const collection)
        {
            const FunctionCollection* const effectiveCollection =
                (collection != nullptr) ? collection : activeCollection_;
            dispatchRequest(message, effectiveCollection);
        }

        /// Parks an unrelated message in the local pending buffer.
        void parkPending(const WireMessage& message)
        {
            const thread::LocalMutexGuard guard{pendingMutex_};
            if (pendingCount_ >= MaxPendingMessageCount)
            {
                throw TransportError{"too many pending messages"};
            }
            (*pending_)[pendingCount_] = message;
            ++pendingCount_;
        }

        /// Receives from pending storage or the channel for server loop use.
        void receiveOrPending(WireMessage& message)
        {
            {
                const thread::LocalMutexGuard guard{pendingMutex_};
                if (pendingCount_ > 0U)
                {
                    message = (*pending_)[0U];
                    removePendingAt(0U);
                    return;
                }
            }
            channel_.receive(side_, message);
        }

        /// Removes one pending message at an index.
        void removePendingAt(const std::size_t index) noexcept
        {
            if (index >= pendingCount_)
            {
                return;
            }
            for (std::size_t current = index; current + 1U < pendingCount_; ++current)
            {
                (*pending_)[current] = (*pending_)[current + 1U];
            }
            --pendingCount_;
        }

        /// Records a parent relation for descendant checks.
        void recordParent(const FrameId frame, const FrameId parent)
        {
            if (frame == NoFrame)
            {
                return;
            }
            const thread::LocalMutexGuard guard{parentMutex_};
            for (const ParentRecord& record : parents_)
            {
                if (record.frameId == frame)
                {
                    return;
                }
            }
            parents_.push_back(ParentRecord{frame, parent});
        }

        /// Removes a parent relation once its frame is no longer active locally.
        void forgetParent(const FrameId frame) noexcept
        {
            if (frame == NoFrame)
            {
                return;
            }
            const thread::LocalMutexGuard guard{parentMutex_};
            for (std::size_t index = 0U; index < parents_.size(); ++index)
            {
                if (parents_[index].frameId == frame)
                {
                    parents_[index] = parents_.back();
                    parents_.pop_back();
                    return;
                }
            }
        }

        /// Returns true when a frame is the waited frame or one of its descendants.
        bool isDescendantOrDirectChild(FrameId frame, const FrameId waitedFrame) const noexcept
        {
            const thread::LocalMutexGuard guard{parentMutex_};
            while (frame != NoFrame)
            {
                if (frame == waitedFrame)
                {
                    return true;
                }
                bool found = false;
                for (const ParentRecord& record : parents_)
                {
                    if (record.frameId == frame)
                    {
                        frame = record.parentFrameId;
                        found = true;
                        break;
                    }
                }
                if (!found)
                {
                    return false;
                }
            }
            return false;
        }

        /// Writes one callback invocation argument and records a remote-copy mapping for C strings.
        template <typename TArgument>
        static void writeCallbackInvocationArgument(SharedStack& arguments, CallWriter& writer, WireMessage& message,
                                                    const TArgument& argument)
        {
            writeArgument<TArgument>(writer, argument);
            recordCallbackCStringCopy(arguments, message, argument);
        }

        /// Records a null-terminated copy for character pointer callback arguments.
        template <typename TArgument>
        static void recordCallbackCStringCopy(SharedStack& arguments, WireMessage& message, const TArgument& argument)
        {
            using RawArgument = typename std::remove_cv<typename std::remove_reference<TArgument>::type>::type;
            if constexpr (std::is_pointer<RawArgument>::value &&
                          std::is_same<typename std::remove_cv<typename std::remove_pointer<RawArgument>::type>::type,
                                       char>::value)
            {
                if (argument == nullptr)
                {
                    return;
                }
                if (message.callbackPointerCopyCount >= message.callbackPointerCopies.size())
                {
                    throw CallbackError{"too many callback pointer copies"};
                }
                const std::size_t bytes = std::strlen(argument) + 1U;
                const StackBlock block = arguments.pushArray(argument, bytes);
                message.callbackPointerCopies[message.callbackPointerCopyCount] =
                    CallbackPointerCopy{detail::addressFromPointer(argument), block.offset().value(), bytes};
                ++message.callbackPointerCopyCount;
            }
        }

        /// Copies the active low and high stack extents into a wire payload without copying the unused gap.
        static void copyStackToMessage(const SharedStack& stack, std::array<unsigned char, MaxStackBytes>& target,
                                       std::size_t& targetBytes, std::size_t& targetTopBytes,
                                       std::size_t& targetBottomOffset)
        {
            targetBytes = stack.used();
            targetTopBytes = stack.topBytes();
            targetBottomOffset = stack.bottomOffset();
            if (targetTopBytes > 0U)
            {
                mpcabi::detail::copyBytes(target.data(), stack.data(), targetTopBytes);
            }
            if (targetBottomOffset < stack.capacity())
            {
                mpcabi::detail::copyBytes(target.data() + targetBottomOffset, stack.data() + targetBottomOffset,
                                          stack.capacity() - targetBottomOffset);
            }
        }

        /// Copies active wire payload extents into a stack.
        static void copyMessageToStack(const std::array<unsigned char, MaxStackBytes>& source,
                                       const std::size_t sourceBytes, const std::size_t sourceTopBytes,
                                       const std::size_t sourceBottomOffset, SharedStack& stack)
        {
            if ((sourceTopBytes > stack.capacity()) || (sourceBottomOffset > stack.capacity()) ||
                (sourceTopBytes > sourceBottomOffset))
            {
                throw StackError{"message stack extents are invalid"};
            }
            if (sourceBytes != (sourceTopBytes + (stack.capacity() - sourceBottomOffset)))
            {
                throw StackError{"message stack byte count does not match extents"};
            }
            stack.clear();
            if (sourceTopBytes > 0U)
            {
                mpcabi::detail::copyBytes(stack.data(), source.data(), sourceTopBytes);
            }
            if (sourceBottomOffset < stack.capacity())
            {
                mpcabi::detail::copyBytes(stack.data() + sourceBottomOffset, source.data() + sourceBottomOffset,
                                          stack.capacity() - sourceBottomOffset);
            }
            stack.setExtents(sourceTopBytes, sourceBottomOffset);
        }

        /// Shared-memory channel.
        SharedChannel channel_;

        /// Local channel side.
        ChannelSide side_;

        /// Type registry for this runtime.
        const TypeRegistry* registry_;

        /// Logical stack capacity.
        std::size_t stackBytes_;

        /// Shared owner token used by per-thread runtime state slots.
        std::shared_ptr<RuntimeThreadStateOwner> threadStateOwner_;

        /// Callback objects and slot bindings.
        CallbackStore callbacks_;

        /// Local materialized callback pointers that should re-export their original descriptor.
        std::array<MaterializedCallbackExport, MaxCallbackObjectCount> materializedCallbackExports_;

        /// User-local function pointers paired with materialized peer-local callback pointers.
        std::array<CallbackFunctionPair, MaxCallbackObjectCount> callbackFunctionPairs_;

        /// Pending messages consumed by this process but not by their target wait.
        std::unique_ptr<std::array<WireMessage, MaxPendingMessageCount>> pending_;

        /// Number of valid pending messages.
        std::size_t pendingCount_;

        /// Parent records used by descendant checks.
        std::vector<ParentRecord> parents_;

        /// Server-loop stop flag.
        std::atomic<bool> stopped_;

        /// Active server function collection used by reentrant waits.
        const FunctionCollection* activeCollection_;

        /// Protects the local pending queue.
        thread::LocalMutex pendingMutex_;

        /// Protects callback object and slot stores.
        mutable thread::LocalMutex callbacksMutex_;

        /// Protects parent records shared between waiting threads.
        mutable thread::LocalMutex parentMutex_;

        /// Thread-local current runtime.
        static thread_local Runtime* currentRuntime_;

        /// Thread-local call-frame states keyed by runtime owner token.
        static thread_local std::vector<RuntimeThreadState> threadStates_;
    };

    inline thread_local Runtime* Runtime::currentRuntime_ = nullptr;
    inline thread_local std::vector<Runtime::RuntimeThreadState> Runtime::threadStates_{};

    namespace detail
    {

        /// Temporarily installs a runtime as the current thread-local RPC runtime.
        class RuntimeContextGuard final
        {
          public:
            /// Installs a runtime pointer.
            explicit RuntimeContextGuard(Runtime* const runtime) noexcept : previous_{Runtime::current()}
            {
                Runtime::setCurrent(runtime);
            }

            /// Installs a runtime reference.
            explicit RuntimeContextGuard(Runtime& runtime) noexcept : RuntimeContextGuard{&runtime} {}

            /// Restores the previous runtime pointer.
            ~RuntimeContextGuard()
            {
                Runtime::setCurrent(previous_);
            }

            RuntimeContextGuard(const RuntimeContextGuard&) = delete;
            RuntimeContextGuard& operator=(const RuntimeContextGuard&) = delete;

          private:
            /// Previous thread-local runtime pointer.
            Runtime* previous_;
        };

    } // namespace detail

    /// Non-throwing form of resolveCallback().
    template <typename TCallback>
    bool CallWriter::tryResolveCallback(TCallback localFunction, TCallback& remoteFunction) const noexcept
    {
        if (runtime_ == nullptr)
        {
            remoteFunction = nullptr;
            return false;
        }
        return runtime_->tryResolveCallbackPointer(localFunction, remoteFunction);
    }

    /// Resolves a registered local callback/function pointer to its peer-local function pointer.
    template <typename TCallback>
    TCallback CallWriter::resolveCallback(TCallback localFunction) const
    {
        if (runtime_ == nullptr)
        {
            throw CallbackError{"cannot resolve callback without runtime"};
        }
        return runtime_->resolveCallbackPointer(localFunction);
    }

    /// Writes a callback descriptor for a function-pointer callback.
    template <typename TCallback>
    void CallWriter::writeCallback(TCallback callback)
    {
        if (runtime_ == nullptr)
        {
            throw CallbackError{"cannot write callback without runtime"};
        }
        const CallbackDescriptor descriptor = runtime_->exportCallback<TCallback>(callback);
        write(descriptor);
    }

    /// Reads a callback descriptor and materializes a local slot.
    template <typename TCallback>
    TCallback CallReader::readCallback()
    {
        if (runtime_ == nullptr)
        {
            throw CallbackError{"cannot read callback without runtime"};
        }
        const CallbackDescriptor descriptor = read<CallbackDescriptor>();
        return runtime_->importCallback<TCallback>(descriptor);
    }

    /// Invokes a materialized callback slot in the callback-using process.
    template <typename TReturn, typename... TArgs, std::size_t TSlot>
    TReturn CallbackStub<TReturn (*)(TArgs...), TSlot>::call(TArgs... args) noexcept
    {
        try
        {
            Runtime* const runtime = Runtime::current();
            if (runtime == nullptr)
            {
                throw CallbackError{"no current runtime for callback stub"};
            }
            return runtime->invokeRemoteCallback<TReturn (*)(TArgs...)>(static_cast<CallbackSlotIndex>(TSlot), args...);
        }
        catch (const std::exception& exception)
        {
            if constexpr (std::is_void<TReturn>::value)
            {
                CallbackPolicy<TReturn (*)(TArgs...)>::onFailure(exception.what());
                return;
            }
            else
            {
                return CallbackPolicy<TReturn (*)(TArgs...)>::onFailure(exception.what());
            }
        }
        catch (...)
        {
            if constexpr (std::is_void<TReturn>::value)
            {
                CallbackPolicy<TReturn (*)(TArgs...)>::onFailure("unknown callback stub failure");
                return;
            }
            else
            {
                return CallbackPolicy<TReturn (*)(TArgs...)>::onFailure("unknown callback stub failure");
            }
        }
    }

    /// Invokes a materialized noexcept callback slot in the callback-using process.
    template <typename TReturn, typename... TArgs, std::size_t TSlot>
    TReturn CallbackStub<TReturn (*)(TArgs...) noexcept, TSlot>::call(TArgs... args) noexcept
    {
        try
        {
            Runtime* const runtime = Runtime::current();
            if (runtime == nullptr)
            {
                throw CallbackError{"no current runtime for callback stub"};
            }
            return runtime->invokeRemoteCallback<TReturn (*)(TArgs...) noexcept>(static_cast<CallbackSlotIndex>(TSlot),
                                                                                 args...);
        }
        catch (const std::exception& exception)
        {
            if constexpr (std::is_void<TReturn>::value)
            {
                CallbackPolicy<TReturn (*)(TArgs...) noexcept>::onFailure(exception.what());
                return;
            }
            else
            {
                return CallbackPolicy<TReturn (*)(TArgs...) noexcept>::onFailure(exception.what());
            }
        }
        catch (...)
        {
            if constexpr (std::is_void<TReturn>::value)
            {
                CallbackPolicy<TReturn (*)(TArgs...) noexcept>::onFailure("unknown callback stub failure");
                return;
            }
            else
            {
                return CallbackPolicy<TReturn (*)(TArgs...) noexcept>::onFailure("unknown callback stub failure");
            }
        }
    }

} // namespace mpcabi
