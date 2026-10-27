// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "client_internal.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <list>
#include <memory>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/fingerprint.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/detail/settings.hpp>
#include <mpcabi/rpc/detail/stubs.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mutex>
#include <string>
#include <utility>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        using mpcabi::detail::LastErrorCode;

        ConnectSettings settingsOf(const ConnectOptions& options)
        {
            ConnectSettings settings{};
            settings.handshakeTimeout = options.handshakeTimeout;
            settings.livenessPeriod = options.livenessPeriod;
            settings.access = options.access;
            settings.threadOptions = options.threadOptions;
            return settings;
        }

        /// Throws RpcError InvalidName unless `name` is not null and shorter than MaxFunctionNameBytes.
        void validateFunctionName(const char* const name)
        {
            if (name == nullptr)
            {
                fail<RpcError>(LastErrorCode::InvalidName, "a function name must not be null");
            }
            for (std::size_t index = 0U; index < MaxFunctionNameBytes; ++index)
            {
                if (name[index] == '\0')
                {
                    return;
                }
            }
            fail<RpcError>(LastErrorCode::InvalidName,
                           "function name \"" + std::string{name, 32U} +
                               "...\" is not shorter than MPCABI_MAX_FUNCTION_NAME_BYTES = " +
                               std::to_string(MaxFunctionNameBytes) + " bytes");
        }

        [[noreturn]] void failEmptyClient(const char* const name)
        {
            fail<TransportError>(LastErrorCode::Closed, "cannot bind function \"" + std::string{name} +
                                                            "\": the Client is empty, default-constructed or moved "
                                                            "from");
        }

        /// Throws the CallbackError of a registration of `name` that the server refused with `reply`, or
        /// TransportError ProtocolMismatch for a reply out of range.
        void checkReply(const RegistrationReply& reply, const char* const name, const std::uint64_t signature)
        {
            const std::string type = "callback type \"" + std::string{name} + "\"";
            switch (reply.status)
            {
            case RegistrationStatus::Registered:
                if ((reply.capacity <= MaxCallbackSlotCount) && (reply.slot < reply.capacity))
                {
                    return;
                }
                break;
            case RegistrationStatus::UnknownType:
                fail<CallbackError>(LastErrorCode::InvalidName, "the server binds no stubs for " + type);
            case RegistrationStatus::SignatureMismatch:
                fail<CallbackError>(LastErrorCode::ProtocolMismatch,
                                    type + " has the signature fingerprint " + hexText(reply.fingerprint) +
                                        " on the server, " + hexText(signature) + " here");
            case RegistrationStatus::NoStub:
                fail<CallbackError>(LastErrorCode::Exhausted,
                                    "cannot register " + type + ": all " + std::to_string(reply.capacity) +
                                        " stubs of its CallbackStubSet<T, N> on the server are bound; N is at most "
                                        "MPCABI_MAX_CALLBACK_SLOT_COUNT = " +
                                        std::to_string(MaxCallbackSlotCount));
            case RegistrationStatus::Malformed:
                fail<CallbackError>(LastErrorCode::InvalidArgument,
                                    "the server refused the registration of " + type + " as malformed");
            default:
                break;
            }
            fail<TransportError>(LastErrorCode::ProtocolMismatch,
                                 "the server answered the registration of " + type + " with status " +
                                     std::to_string(static_cast<std::uint32_t>(reply.status)) + ", slot " +
                                     std::to_string(reply.slot) + " and capacity " + std::to_string(reply.capacity));
        }

        /// A call of a handler in progress on this thread.
        struct Invocation final
        {
            const ClientCore* core;
            std::uint64_t objectId;
            const Invocation* outer;
        };

        /// The innermost call of a handler on this thread.
        thread_local const Invocation* tInvocations = nullptr;

        /// Lists a call of a handler on this thread while it runs.
        class InvocationScope final
        {
          public:
            InvocationScope(const ClientCore& core, const std::uint64_t objectId) noexcept
                : invocation_{&core, objectId, tInvocations}
            {
                tInvocations = &invocation_;
            }

            ~InvocationScope()
            {
                tInvocations = invocation_.outer;
            }

            InvocationScope(const InvocationScope&) = delete;
            InvocationScope& operator=(const InvocationScope&) = delete;

          private:
            const Invocation invocation_;
        };

        /// Calls of the handler of registration `objectId` of `core` in progress on this thread.
        std::uint32_t invocationsHere(const ClientCore& core, const std::uint64_t objectId) noexcept
        {
            std::uint32_t count = 0U;
            for (const Invocation* invocation = tInvocations; invocation != nullptr; invocation = invocation->outer)
            {
                count += ((invocation->core == &core) && (invocation->objectId == objectId)) ? 1U : 0U;
            }
            return count;
        }

        /// The ClientHandler of a Client: the client's dispatches go to its core while the core lives.
        class ClientDispatcher final : public ClientHandler
        {
          public:
            /// Called once, before the connection can carry a request for the core: no callback is registered yet.
            void attach(const std::shared_ptr<ClientCore>& core) noexcept
            {
                core_ = core;
            }

            void dispatch(IncomingRequest& request) override
            {
                const std::shared_ptr<ClientCore> core = core_.lock();
                if (core == nullptr)
                {
                    throw DispatchFailure{FailureCode::Released, "the Client of the callback is gone"};
                }
                core->dispatch(request);
            }

          private:
            std::weak_ptr<ClientCore> core_;
        };
    } // namespace

    ClientCore::ClientCore(std::shared_ptr<ClientConnection> connection, const TypeRegistration& types)
        : connection_{std::move(connection)}, serial_{nextConnectionSerial()}, mutex_{}, callEnded_{}, closing_{false},
          names_{}, pools_{}, boundTrampolines_{0U}, typeNames_{CallbackAccess::names(types)}, records_{},
          nextObjectId_{1U}
    {
    }

    CallbackArgument ClientCore::exportCallback(const FunctionBytes& function) const
    {
        {
            const thread::LocalMutexGuard lock{mutex_};
            const CallbackRecord* const record = findLiveLocked(function);
            if (record != nullptr)
            {
                return CallbackArgument{record->typeId, record->objectId};
            }
        }
        fail<CallbackError>(LastErrorCode::InvalidArgument, "the callback pointer is not registered with this Client");
    }

    FunctionBytes ClientCore::importCallback(const CallbackArgument& /*argument*/, const void* /*typeKey*/) const
    {
        fail<CallbackError>(LastErrorCode::InvalidArgument, "the server sent a callback that is not null");
    }

    bool ClientCore::resolveCallback(const FunctionBytes& function, FunctionBytes& resolved) const noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        const CallbackRecord* const record = findLiveLocked(function);
        if (record == nullptr)
        {
            return false;
        }
        resolved = record->stub;
        return true;
    }

    const CallbackRecord* ClientCore::findLiveLocked(const FunctionBytes& function) const noexcept
    {
        for (const CallbackRecord& record : records_)
        {
            if ((record.state == CallbackRecord::State::Live) &&
                ((record.stub == function) || (record.paired && (record.local == function))))
            {
                return &record;
            }
        }
        return nullptr;
    }

    const char* ClientCore::internName(const char* const name)
    {
        const thread::LocalMutexGuard lock{mutex_};
        return internLocked(name);
    }

    const char* ClientCore::internLocked(const char* const name)
    {
        if (closing_)
        {
            fail<TransportError>(LastErrorCode::Closed,
                                 "cannot bind function \"" + std::string{name} + "\": the Client is closed");
        }
        auto interned = names_.find(name);
        if (interned == names_.end())
        {
            interned = names_.emplace(name).first;
        }
        return interned->c_str();
    }

    std::size_t ClientCore::bindTrampoline(TrampolinePool& pool, const char* const name, const FunctionBytes& standIn,
                                           const std::chrono::milliseconds timeout)
    {
        const thread::LocalMutexGuard lock{mutex_};
        const char* const interned = internLocked(name);
        if (std::find(pools_.begin(), pools_.end(), &pool) == pools_.end())
        {
            pools_.push_back(&pool);
        }
        const BoundSlot slot = pool.bind(weak_from_this(), serial_, interned, standIn, timeout);
        if (slot.added)
        {
            ++boundTrampolines_;
        }
        return slot.index;
    }

    void ClientCore::declareTypeLocked(const void* const typeKey, const char* const name)
    {
        for (const CallbackAccess::TypeName& declared : typeNames_)
        {
            if ((declared.type == typeKey) && (declared.name == name))
            {
                return;
            }
            if (declared.type == typeKey)
            {
                fail<CallbackError>(LastErrorCode::InvalidArgument,
                                    "cannot register callback type \"" + std::string{name} +
                                        "\": this Client names its C++ type \"" + declared.name + "\"");
            }
            if (declared.name == name)
            {
                fail<CallbackError>(LastErrorCode::InvalidArgument,
                                    "callback type name \"" + std::string{name} +
                                        "\" belongs to another C++ type on this Client");
            }
        }
        if (typeNames_.size() >= MaxCallbackTypeCount)
        {
            fail<CallbackError>(LastErrorCode::Exhausted, "cannot register callback type \"" + std::string{name} +
                                                              "\": this Client has MPCABI_MAX_CALLBACK_TYPE_COUNT = " +
                                                              std::to_string(MaxCallbackTypeCount) + " types");
        }
        typeNames_.push_back(CallbackAccess::TypeName{typeKey, name});
    }

    ClientCore::Record ClientCore::findLocked(const std::uint64_t objectId) noexcept
    {
        return std::find_if(records_.begin(), records_.end(),
                            [objectId](const CallbackRecord& record) { return record.objectId == objectId; });
    }

    HandlerBox ClientCore::take(const std::uint64_t objectId) noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        const Record record = findLocked(objectId);
        if (record == records_.end())
        {
            return HandlerBox{};
        }
        HandlerBox handler = std::move(record->handler);
        records_.erase(record);
        return handler;
    }

    RegistrationReply ClientCore::sendRegistration(const char* const name, const std::uint64_t signature,
                                                   const std::uint64_t objectId)
    {
        Connection& target = connection();
        CallStacksLease lease = acquireCallStacks(target);
        CallStacks& stacks = lease.stacks();
        CallWriter writer{stacks.arguments, nullptr};
        writer.write(writer.pushArray(name, std::strlen(name) + 1U));
        writer.write(signature);
        writer.write(objectId);
        const RequestHead head{MessageKind::FunctionCall,
                               RegisterCallbackFunction,
                               nullptr,
                               0U,
                               fingerprint<RegisterCallbackSignature>(),
                               nullptr,
                               0U,
                               0U};
        call(target, head, stacks.arguments, stacks);
        CallReader reader{stacks.result, nullptr};
        return reader.read<RegistrationReply>();
    }

    Registration ClientCore::registerCallback(const char* const name, const void* const typeKey,
                                              const std::uint64_t signature, const FunctionBytes* const localFunction,
                                              HandlerBox handler)
    {
        // Allocated before the mutex is taken, and destroyed after it is released when a check below throws.
        std::list<CallbackRecord> created;
        created.push_back(CallbackRecord{0U, callbackTypeId(name), signature, FunctionBytes{}, 0U,
                                         (localFunction != nullptr) ? *localFunction : FunctionBytes{},
                                         localFunction != nullptr, std::move(handler), 0U,
                                         CallbackRecord::State::Pending});
        std::uint64_t objectId = 0U;
        {
            const thread::LocalMutexGuard lock{mutex_};
            if (closing_)
            {
                fail<TransportError>(LastErrorCode::Closed, "cannot register callback type \"" + std::string{name} +
                                                                "\": the Client is closed");
            }
            declareTypeLocked(typeKey, name);
            const auto registrations = static_cast<std::size_t>(
                std::count_if(records_.begin(), records_.end(), [](const CallbackRecord& record)
                              { return record.state != CallbackRecord::State::Released; }));
            if (registrations >= MaxCallbackObjectCount)
            {
                fail<CallbackError>(LastErrorCode::Exhausted,
                                    "cannot register callback type \"" + std::string{name} +
                                        "\": this Client has MPCABI_MAX_CALLBACK_OBJECT_COUNT = " +
                                        std::to_string(MaxCallbackObjectCount) + " registrations");
            }
            if ((localFunction != nullptr) &&
                std::any_of(records_.begin(), records_.end(),
                            [localFunction](const CallbackRecord& record) {
                                return (record.state != CallbackRecord::State::Released) && record.paired &&
                                       (record.local == *localFunction);
                            }))
            {
                fail<CallbackError>(LastErrorCode::InvalidArgument,
                                    "the local function is paired with another registration of this Client");
            }
            objectId = nextObjectId_;
            ++nextObjectId_;
            created.front().objectId = objectId;
            records_.splice(records_.end(), created);
        }
        setCallbacksReady(*connection_);
        RegistrationReply reply{};
        try
        {
            reply = sendRegistration(name, signature, objectId);
            checkReply(reply, name, signature);
        }
        catch (...)
        {
            // The record goes; its handler is destroyed here, outside the mutex.
            const HandlerBox dropped = take(objectId);
            throw;
        }
        {
            const thread::LocalMutexGuard lock{mutex_};
            const Record record = findLocked(objectId);
            // close() released or destroyed the record meanwhile.
            if ((record != records_.end()) && (record->state == CallbackRecord::State::Pending))
            {
                record->stub = reply.stub;
                record->slot = reply.slot;
                record->state = CallbackRecord::State::Live;
                return Registration{reply.stub, objectId};
            }
        }
        fail<TransportError>(LastErrorCode::Closed,
                             "the Client closed while callback type \"" + std::string{name} + "\" was registered");
    }

    void ClientCore::unregisterCallback(const FunctionBytes& function)
    {
        std::uint64_t objectId = 0U;
        bool closed = false;
        {
            const thread::LocalMutexGuard lock{mutex_};
            const CallbackRecord* const record = findLiveLocked(function);
            objectId = (record != nullptr) ? record->objectId : 0U;
            closed = closing_;
        }
        if ((objectId == 0U) && (!closed))
        {
            fail<CallbackError>(LastErrorCode::InvalidArgument,
                                "the callback pointer to unregister is not registered with this Client");
        }
        static_cast<void>(unregister(objectId));
    }

    bool ClientCore::unregister(const std::uint64_t objectId) noexcept
    {
        ReleaseEntry entry{};
        {
            const thread::LocalMutexGuard lock{mutex_};
            const Record record = findLocked(objectId);
            if ((record == records_.end()) || (record->state != CallbackRecord::State::Live))
            {
                return false;
            }
            record->state = CallbackRecord::State::Releasing;
            entry = ReleaseEntry{ReleaseCallbackKind, 0U, record->typeId, record->slot, objectId};
        }
        try
        {
            postRelease(*connection_, entry);
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
            // Not posted: the server frees the stub when the connection closes.
        }
        // Destroyed after the mutex is released.
        HandlerBox idle;
        std::unique_lock<thread::LocalMutex> lock{mutex_};
        // Only this thread removes a Releasing record.
        const Record record = findLocked(objectId);
        const std::uint32_t here = invocationsHere(*this, objectId);
        callEnded_.wait(lock, [&record, here] { return record->active == here; });
        if (here == 0U)
        {
            idle = std::move(record->handler);
            records_.erase(record);
        }
        else
        {
            record->state = CallbackRecord::State::Released;
        }
        return true;
    }

    void ClientCore::dispatch(IncomingRequest& request)
    {
        const RequestView& view = request.request;
        if (view.kind != MessageKind::CallbackCall)
        {
            throw DispatchFailure{FailureCode::Exception, "a client serves callback calls only"};
        }
        Record record{};
        {
            const thread::LocalMutexGuard lock{mutex_};
            record = findLocked(view.callbackObjectId);
            // Not while Pending either: its registration may still fail, which removes the record at once.
            if ((record == records_.end()) || (record->state != CallbackRecord::State::Live))
            {
                throw DispatchFailure{FailureCode::Released, "the registration of the callback is not in effect"};
            }
            if (record->fingerprint != view.fingerprint)
            {
                const std::string text = "callback type " + std::string{view.callbackTypeName} +
                                         " has the signature fingerprint " + hexText(record->fingerprint) +
                                         ", the caller " + hexText(view.fingerprint);
                throw DispatchFailure{FailureCode::SignatureMismatch, text.c_str()};
            }
            ++record->active;
        }
        // The record, and its handler, stay in place while active is above 0.
        CallbackCall call = CallbackAccess::call(request.arguments, view.pointerCopies, view.pointerCopyCount);
        CallReader reader{request.arguments, this};
        CallWriter writer{request.result, this};
        try
        {
            const InvocationScope invocation{*this, view.callbackObjectId};
            record->handler.run(call, reader, writer);
        }
        catch (...)
        {
            endCall(record);
            throw;
        }
        endCall(record);
    }

    void ClientCore::endCall(const Record& record) noexcept
    {
        // Destroys the handler outside the mutex.
        HandlerBox finished;
        const thread::LocalMutexGuard lock{mutex_};
        --record->active;
        if (record->state == CallbackRecord::State::Releasing)
        {
            callEnded_.notify_all();
        }
        else if ((record->active == 0U) && (record->state == CallbackRecord::State::Released))
        {
            finished = std::move(record->handler);
            records_.erase(record);
        }
    }

    void ClientCore::close() noexcept
    {
        {
            const thread::LocalMutexGuard lock{mutex_};
            closing_ = true;
            for (CallbackRecord& record : records_)
            {
                if (record.state != CallbackRecord::State::Releasing)
                {
                    record.state = CallbackRecord::State::Released;
                }
            }
        }
        // Handlers are user code: each idle one is destroyed outside the mutex, without allocating; one that runs is
        // destroyed by its last call.
        for (;;)
        {
            HandlerBox idle;
            const thread::LocalMutexGuard lock{mutex_};
            const Record record = std::find_if(
                records_.begin(), records_.end(), [](const CallbackRecord& candidate)
                { return (candidate.active == 0U) && (candidate.state != CallbackRecord::State::Releasing); });
            if (record == records_.end())
            {
                break;
            }
            idle = std::move(record->handler);
            records_.erase(record);
        }
        closeConnection(*connection_);
        // Read without the mutex: bindTrampoline() changes pools_ only while closing_ is false.
        for (TrampolinePool* const pool : pools_)
        {
            pool->release(serial_);
        }
        const thread::LocalMutexGuard lock{mutex_};
        boundTrampolines_ = 0U;
    }

    bool ClientCore::isOpen() const noexcept
    {
        {
            const thread::LocalMutexGuard lock{mutex_};
            if (closing_)
            {
                return false;
            }
        }
        return detail::isOpen(*connection_);
    }

    void ClientCore::releaseCurrentThread() noexcept
    {
        releaseCurrentThreadLink(asConnection(*connection_));
    }

    rpc::ClientStats ClientCore::stats() const noexcept
    {
        rpc::ClientStats result{};
        const ClientStats transport = clientStats(*connection_);
        result.callLinks = transport.links - transport.callbackLinks;
        result.callbackLinks = transport.callbackLinks;
        result.stackBytes = negotiatedStackBytes(asConnection(*connection_));
        const thread::LocalMutexGuard lock{mutex_};
        result.boundTrampolines = boundTrampolines_;
        // At most MaxCallbackObjectCount, at most 65535.
        result.registrations =
            static_cast<std::uint32_t>(std::count_if(records_.begin(), records_.end(), [](const CallbackRecord& record)
                                                     { return record.state == CallbackRecord::State::Live; }));
        return result;
    }

    Connection& ClientCore::connection() noexcept
    {
        return asConnection(*connection_);
    }

    std::shared_ptr<ClientCore> connectClient(const char* const endpoint, const ConnectOptions& options,
                                              const TypeRegistration& types)
    {
        try
        {
            const auto dispatcher = std::make_shared<ClientDispatcher>();
            const std::shared_ptr<ClientConnection> connection =
                detail::connect(endpoint, settingsOf(options), dispatcher);
            try
            {
                std::shared_ptr<ClientCore> core = std::make_shared<ClientCore>(connection, types);
                dispatcher->attach(core);
                return core;
            }
            catch (...)
            {
                // The client watcher keeps an unclosed connection alive.
                closeConnection(*connection);
                throw;
            }
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    void closeClient(ClientCore& core) noexcept
    {
        core.close();
    }

    bool isClientOpen(const ClientCore& core) noexcept
    {
        return core.isOpen();
    }

    void releaseClientThread(ClientCore& core) noexcept
    {
        core.releaseCurrentThread();
    }

    rpc::ClientStats clientStats(const ClientCore& core) noexcept
    {
        return core.stats();
    }

    std::size_t bindTrampoline(TrampolinePool& pool, ClientCore* const core, const char* const name,
                               const FunctionBytes& standIn, const std::chrono::milliseconds timeout)
    {
        try
        {
            validateFunctionName(name);
            if (timeout != NoTimeout)
            {
                validateDuration(timeout, ("the timeout of function \"" + std::string{name} + "\"").c_str());
            }
            if (core == nullptr)
            {
                failEmptyClient(name);
            }
            return core->bindTrampoline(pool, name, standIn, timeout);
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    const char* internFunctionName(ClientCore* const core, const char* const name)
    {
        try
        {
            validateFunctionName(name);
            if (core == nullptr)
            {
                failEmptyClient(name);
            }
            return core->internName(name);
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    TrampolineTarget manualTarget(std::shared_ptr<ClientCore> core, const char* const name)
    {
        try
        {
            // Checked before the name, which a ManualFunction keeps in the core.
            if (core == nullptr)
            {
                fail<TransportError>(LastErrorCode::Closed, "the Client of this manual call is empty or gone");
            }
            if (!core->isOpen())
            {
                fail<TransportError>(LastErrorCode::Closed, "the connection of this manual call is closed");
            }
            validateFunctionName(name);
            ClientCore& target = *core;
            return TrampolineTarget{std::move(core), &target.connection(), &target, name, NoTimeout};
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    Registration registerCallback(ClientCore* const core, const char* const name, const void* const typeKey,
                                  const std::uint64_t signature, const FunctionBytes* const localFunction,
                                  HandlerBox handler)
    {
        try
        {
            if ((name == nullptr) || (std::char_traits<char>::length(name) >= MaxCallbackTypeNameBytes))
            {
                fail<CallbackError>(LastErrorCode::InvalidName,
                                    "a callback type name must not be null and must be shorter than "
                                    "MPCABI_MAX_CALLBACK_TYPE_NAME_BYTES = " +
                                        std::to_string(MaxCallbackTypeNameBytes) + " bytes");
            }
            if (core == nullptr)
            {
                fail<TransportError>(LastErrorCode::Closed, "cannot register callback type \"" + std::string{name} +
                                                                "\": the Client is empty, default-constructed or "
                                                                "moved from");
            }
            return core->registerCallback(name, typeKey, signature, localFunction, std::move(handler));
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    void unregisterCallback(ClientCore* const core, const FunctionBytes& callback)
    {
        try
        {
            if (core == nullptr)
            {
                fail<TransportError>(LastErrorCode::Closed,
                                     "cannot unregister a callback: the Client is empty, default-constructed or moved "
                                     "from");
            }
            core->unregisterCallback(callback);
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    void releaseCallback(const std::weak_ptr<ClientCore>& core, const std::uint64_t objectId) noexcept
    {
        if (const std::shared_ptr<ClientCore> pinned = core.lock())
        {
            static_cast<void>(pinned->unregister(objectId));
        }
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
