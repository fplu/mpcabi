// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "callback_internal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/rpc/detail/connection.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/fingerprint.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <string>
#include <utility>
#include <vector>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        using mpcabi::detail::LastErrorCode;

        /// The tables that Servers bound in this process (the stub-name registry); never freed.
        struct StubRegistry final
        {
            thread::LocalMutex mutex;
            std::vector<StubTable*> tables;
        };

        StubRegistry& stubRegistry()
        {
            static StubRegistry& registry = *new StubRegistry{};
            return registry;
        }

        /// How messages name a CopyCString list.
        std::string copyText(const std::uint64_t copyMask)
        {
            if (copyMask == 0U)
            {
                return "no CopyCString";
            }
            std::string text{"CopyCString<"};
            for (unsigned int parameter = 0U; parameter < 64U; ++parameter)
            {
                if (((copyMask >> parameter) & 1U) != 0U)
                {
                    text += (text.back() == '<') ? "" : ", ";
                    text += std::to_string(parameter);
                }
            }
            return text + ">";
        }

        [[noreturn]] void failConflict(const std::string& message)
        {
            fail<CallbackError>(LastErrorCode::InvalidArgument, message);
        }

        /// The sets of one table that a Server binds: the first gives the name, the largest the stubs.
        struct Binding final
        {
            StubTable* table;
            const StubSetRecord* first;
            const StubSetRecord* largest;
        };

        /// Adds `set` to `bindings`, or checks it against the binding of its table. Throws CallbackError
        /// InvalidArgument for a conflict.
        void addBinding(std::vector<Binding>& bindings, const StubSetRecord& set)
        {
            StubTable& table = set.table();
            for (Binding& binding : bindings)
            {
                const std::string& name = binding.first->name;
                if (binding.table == &table)
                {
                    if (set.name != name)
                    {
                        failConflict("callback type \"" + set.name +
                                     "\" cannot be bound: a set of this Server binds its "
                                     "C++ type as \"" +
                                     name + "\"");
                    }
                    if (set.copyMask != binding.first->copyMask)
                    {
                        failConflict("callback type \"" + name + "\" cannot be bound with " + copyText(set.copyMask) +
                                     ": a set of this Server binds it with " + copyText(binding.first->copyMask));
                    }
                    if (set.count > binding.largest->count)
                    {
                        binding.largest = &set;
                    }
                    return;
                }
                if (set.name == name)
                {
                    failConflict("callback type name \"" + name +
                                 "\" belongs to two C++ types in the sets of this "
                                 "Server");
                }
                if (callbackTypeId(set.name.c_str()) == callbackTypeId(name.c_str()))
                {
                    failConflict("callback type names \"" + set.name + "\" and \"" + name + "\" have one type id");
                }
            }
            bindings.push_back(Binding{&table, &set, &set});
        }
    } // namespace

    std::string hexText(const std::uint64_t value)
    {
        static constexpr char Digits[] = "0123456789abcdef";
        std::string text{"0x"};
        for (unsigned int shift = 64U; shift > 0U;)
        {
            shift -= 4U;
            text.push_back(Digits[(value >> shift) & 0xFU]);
        }
        return text;
    }

    StubTable::StubTable(const void* const typeKey)
        : typeKey_{typeKey}, binders_{0U}, bound_{false}, name_{}, typeId_{0U}, fingerprint_{0U}, copyMask_{0U},
          mutex_{}, capacity_{0U}, stubs_(MaxCallbackSlotCount), entries_{}, freeHead_{NoEntry}, freeTail_{NoEntry}
    {
        entries_.reserve(MaxCallbackSlotCount);
    }

    const void* StubTable::typeKey() const noexcept
    {
        return typeKey_;
    }

    bool StubTable::bound() const noexcept
    {
        return bound_;
    }

    const std::string& StubTable::name() const noexcept
    {
        return name_;
    }

    std::uint64_t StubTable::typeId() const noexcept
    {
        return typeId_;
    }

    std::uint64_t StubTable::fingerprint() const noexcept
    {
        return fingerprint_;
    }

    std::uint64_t StubTable::copyMask() const noexcept
    {
        return copyMask_;
    }

    void StubTable::bind(std::string&& name, const StubSetRecord& largest) noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        ++binders_;
        if (!bound_)
        {
            name_ = std::move(name);
            typeId_ = callbackTypeId(name_.c_str());
            fingerprint_ = largest.fingerprint;
            copyMask_ = largest.copyMask;
            bound_ = true;
        }
        if (largest.count > capacity_)
        {
            largest.writeStubs(stubs_.data());
            // CallbackStubSet<T, N> keeps N at most MaxCallbackSlotCount, at most 4096.
            capacity_ = static_cast<std::uint32_t>(largest.count);
        }
    }

    bool StubTable::unbind() noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        --binders_;
        if (binders_ != 0U)
        {
            return false;
        }
        // Only Servers that failed to start bound the table, so no registration took an entry.
        bound_ = false;
        name_.clear();
        typeId_ = 0U;
        fingerprint_ = 0U;
        copyMask_ = 0U;
        capacity_ = 0U;
        return true;
    }

    TakenStub StubTable::take(Connection& connection, CallContext* const context, const std::uint64_t objectId) noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        std::uint32_t index = NoEntry;
        if (entries_.size() < capacity_)
        {
            // Within the reserved room: no allocation.
            entries_.emplace_back();
            index = static_cast<std::uint32_t>(entries_.size() - 1U);
        }
        else if (freeHead_ != NoEntry)
        {
            index = freeHead_;
            freeHead_ = entries_[index].nextFree;
            if (freeHead_ == NoEntry)
            {
                freeTail_ = NoEntry;
            }
        }
        else
        {
            return TakenStub{false, 0U, capacity_, FunctionBytes{}};
        }
        Entry& entry = entries_[index];
        entry.connection = connection.weak_from_this();
        entry.context = context;
        entry.serial = connection.serial();
        entry.objectId = objectId;
        entry.state = EntryState::Live;
        entry.nextFree = NoEntry;
        return TakenStub{true, index, capacity_, stubs_[index]};
    }

    StubTarget StubTable::target(const std::size_t index) noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        StubTarget result{nullptr, nullptr, name_.c_str(), 0U, copyMask_};
        if ((index < entries_.size()) && (entries_[index].state == EntryState::Live))
        {
            result.connection = entries_[index].connection.lock();
            result.context = entries_[index].context;
            result.objectId = entries_[index].objectId;
        }
        return result;
    }

    void StubTable::release(const std::uint32_t index, const std::uint64_t serial,
                            const std::uint64_t objectId) noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        if (index < entries_.size())
        {
            Entry& entry = entries_[index];
            if ((entry.state == EntryState::Live) && (entry.serial == serial) && (entry.objectId == objectId))
            {
                entry.state = EntryState::Dead;
            }
        }
    }

    void StubTable::free(const std::uint32_t index) noexcept
    {
        const thread::LocalMutexGuard lock{mutex_};
        if ((index >= entries_.size()) || (entries_[index].state != EntryState::Dead))
        {
            return;
        }
        entries_[index] = Entry{};
        if (freeTail_ == NoEntry)
        {
            freeHead_ = index;
        }
        else
        {
            entries_[freeTail_].nextFree = index;
        }
        freeTail_ = index;
    }

    std::vector<StubTable*> bindStubSets(const CallbackStubs& stubs, const TypeRegistration& types)
    {
        std::vector<Binding> bindings;
        for (const StubSetRecord& set : CallbackAccess::sets(stubs))
        {
            addBinding(bindings, set);
        }
        for (const StubSetRecord& set : CallbackAccess::sets(types))
        {
            addBinding(bindings, set);
        }
        for (const CallbackAccess::TypeName& declared : CallbackAccess::names(types))
        {
            for (const Binding& binding : bindings)
            {
                const std::string& name = binding.first->name;
                if ((binding.table->typeKey() == declared.type) && (name != declared.name))
                {
                    failConflict("callback type \"" + name +
                                 "\" cannot be bound: the FunctionCollection declares its "
                                 "C++ type as \"" +
                                 declared.name + "\"");
                }
                if ((binding.table->typeKey() != declared.type) && (name == declared.name))
                {
                    failConflict("callback type name \"" + name +
                                 "\" belongs to another C++ type in the FunctionCollection");
                }
            }
        }
        // Allocated before the bindings change, so that they all change or none.
        std::vector<std::string> names;
        names.reserve(bindings.size());
        for (const Binding& binding : bindings)
        {
            names.push_back(binding.first->name);
        }
        std::vector<StubTable*> tables;
        tables.reserve(bindings.size());

        StubRegistry& registry = stubRegistry();
        const thread::LocalMutexGuard lock{registry.mutex};
        std::size_t added = 0U;
        for (const Binding& binding : bindings)
        {
            const StubTable& table = *binding.table;
            const std::string& name = binding.first->name;
            if (table.bound())
            {
                if (table.name() != name)
                {
                    failConflict("callback type \"" + name +
                                 "\" cannot be bound: an earlier Server bound its C++ type as \"" + table.name() +
                                 "\"");
                }
                if (table.copyMask() != binding.first->copyMask)
                {
                    failConflict("callback type \"" + name + "\" cannot be bound with " +
                                 copyText(binding.first->copyMask) + ": an earlier Server bound it with " +
                                 copyText(table.copyMask()));
                }
                continue;
            }
            for (const StubTable* const other : registry.tables)
            {
                if (other->name() == name)
                {
                    failConflict("callback type name \"" + name +
                                 "\" cannot be bound: an earlier Server bound it to another C++ type, or in another "
                                 "module");
                }
                if (other->typeId() == callbackTypeId(name.c_str()))
                {
                    failConflict("callback type names \"" + name + "\" and \"" + other->name() + "\" have one type id");
                }
            }
            ++added;
        }
        if ((registry.tables.size() + added) > MaxCallbackTypeCount)
        {
            fail<CallbackError>(LastErrorCode::Exhausted,
                                "cannot bind " + std::to_string(added) +
                                    " more callback types: MPCABI_MAX_CALLBACK_TYPE_COUNT = " +
                                    std::to_string(MaxCallbackTypeCount) + " are bound in this process");
        }
        registry.tables.reserve(registry.tables.size() + added);
        for (std::size_t index = 0U; index < bindings.size(); ++index)
        {
            StubTable& table = *bindings[index].table;
            if (!table.bound())
            {
                registry.tables.push_back(&table);
            }
            table.bind(std::move(names[index]), *bindings[index].largest);
            tables.push_back(&table);
        }
        return tables;
    }

    void unbindStubSets(const std::vector<StubTable*>& tables) noexcept
    {
        StubRegistry& registry = stubRegistry();
        const thread::LocalMutexGuard lock{registry.mutex};
        for (StubTable* const table : tables)
        {
            if (table->unbind())
            {
                registry.tables.erase(std::remove(registry.tables.begin(), registry.tables.end(), table),
                                      registry.tables.end());
            }
        }
    }

    StubTable& createStubTable(const void* const typeKey)
    {
        try
        {
            // Never freed: a server function may keep a stub and call it after every Server is gone.
            return *new StubTable{typeKey};
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    StubTarget lockStub(StubTable& table, const std::size_t index)
    {
        try
        {
            StubTarget target = table.target(index);
            if (target.connection == nullptr)
            {
                fail<TransportError>(LastErrorCode::Closed, std::string{"the callback of type \""} + target.wireName +
                                                                "\" is released: the connection of its "
                                                                "registration closed");
            }
            return target;
        }
        catch (...)
        {
            rethrowAsRpcError();
        }
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
