// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "client_internal.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <string>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    BoundSlot TrampolinePool::bind(const std::weak_ptr<ClientCore>& core, const std::uint64_t serial,
                                   const char* const name, const FunctionBytes& standIn,
                                   const std::chrono::milliseconds timeout)
    {
        const thread::LocalMutexGuard lock{mutex_};
        for (std::size_t index = 0U; index < slots_.size(); ++index)
        {
            if ((slots_[index].serial == serial) && (slots_[index].name == name))
            {
                if (slots_[index].standIn != standIn)
                {
                    fail<RpcError>(mpcabi::detail::LastErrorCode::InvalidArgument,
                                   "cannot bind function \"" + std::string{name} +
                                       "\" with this stand-in: this Client binds it with this signature and another "
                                       "stand-in or none");
                }
                if (slots_[index].timeout != timeout)
                {
                    fail<RpcError>(mpcabi::detail::LastErrorCode::InvalidArgument,
                                   "cannot bind function \"" + std::string{name} +
                                       "\" with this timeout: this Client binds it with this signature and another "
                                       "timeout or none");
                }
                return BoundSlot{index, false};
            }
        }
        std::size_t index = 0U;
        if (slots_.size() < MaxFunctionCount)
        {
            slots_.emplace_back();
            index = slots_.size() - 1U;
        }
        else if (freeHead_ != NoSlot)
        {
            index = freeHead_;
            freeHead_ = slots_[index].nextFree;
            if (freeHead_ == NoSlot)
            {
                freeTail_ = NoSlot;
            }
        }
        else
        {
            fail<RpcError>(mpcabi::detail::LastErrorCode::Exhausted,
                           "cannot bind function \"" + std::string{name} + "\": all MPCABI_MAX_FUNCTION_COUNT = " +
                               std::to_string(MaxFunctionCount) + " function pointers of its signature are bound");
        }
        Slot& slot = slots_[index];
        slot.core = core;
        slot.serial = serial;
        slot.name = name;
        slot.standIn = standIn;
        slot.timeout = timeout;
        slot.nextFree = NoSlot;
        return BoundSlot{index, true};
    }

    TrampolineTarget TrampolinePool::target(const std::size_t index) noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        if ((index >= slots_.size()) || (slots_[index].serial == 0U))
        {
            return TrampolineTarget{nullptr, nullptr, nullptr, nullptr, NoTimeout};
        }
        return TrampolineTarget{slots_[index].core.lock(), nullptr, nullptr, slots_[index].name, slots_[index].timeout};
    }

    FunctionBytes TrampolinePool::standIn(const std::size_t index) noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        return (index < slots_.size()) ? slots_[index].standIn : FunctionBytes{};
    }

    void TrampolinePool::release(const std::uint64_t serial) noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        for (std::size_t index = 0U; index < slots_.size(); ++index)
        {
            Slot& slot = slots_[index];
            if (slot.serial != serial)
            {
                continue;
            }
            slot.core.reset();
            slot.serial = 0U;
            slot.name = nullptr;
            // Slot indexes fit 32 bits: MaxFunctionCount is at most 65535.
            const auto freed = static_cast<std::uint32_t>(index);
            if (freeTail_ == NoSlot)
            {
                freeHead_ = freed;
            }
            else
            {
                slots_[freeTail_].nextFree = freed;
            }
            freeTail_ = freed;
        }
    }

    TrampolinePool& createTrampolinePool()
    {
        try
        {
            // Never freed: a thunk may run after every Client is gone.
            return *new TrampolinePool{};
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    TrampolineTarget lockTrampoline(TrampolinePool& pool, const std::size_t index)
    {
        try
        {
            TrampolineTarget target = pool.target(index);
            if (target.core == nullptr)
            {
                fail<TransportError>(mpcabi::detail::LastErrorCode::Closed,
                                     "the Client of this function pointer is closed");
            }
            target.connection = &target.core->connection();
            target.context = target.core.get();
            return target;
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    void failTimedOutCall(const TrampolineTarget& target)
    {
        try
        {
            target.core->close();
            fail<TransportError>(mpcabi::detail::LastErrorCode::Timeout,
                                 "the call of " + std::string{target.name} + " got no reply within its timeout of " +
                                     std::to_string(target.timeout.count()) +
                                     " ms; its outcome is unknown and the Client is closed");
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    FunctionBytes trampolineStandIn(TrampolinePool& pool, const std::size_t index) noexcept
    {
        return pool.standIn(index);
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
