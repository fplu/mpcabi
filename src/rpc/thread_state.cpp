// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <memory>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/link.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/detail/thread_state.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <utility>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        // Constant-initialized and trivially destructible, so they need no destructor of their own and stay readable
        // while the destructors of other thread_locals run.
        thread_local ThreadState* tState = nullptr;
        thread_local bool tExiting = false;
        thread_local bool tExitHookArmed = false;
        thread_local void* tContextOverride = nullptr;

        /// Closes the calling thread's links, frees its state when the thread exits and marks the thread exiting, so
        /// later calls on it fail instead of creating a state nobody frees. It never joins, locks, waits, allocates
        /// or writes the last error. On Windows it runs under the loader lock, which allows waking words, unmapping
        /// and closing handles.
        class ThreadExitHook final
        {
          public:
            // The store keeps the initialization dynamic: an object whose constructor has no side effect may be
            // initialized early, and its destructor would then run after those of every other thread_local.
            ThreadExitHook() noexcept
            {
                tExitHookArmed = true;
            }

            ~ThreadExitHook() noexcept
            {
                ThreadState* const state = tState;
                // Set first: destructors run below must see no state and an exiting thread.
                tState = nullptr;
                tExiting = true;
                // A fork child inherits the parent's state; freeing it could run link and connection destructors on
                // objects the parent still uses, so the child leaks it.
                if ((state == nullptr) || (state->forkGeneration != currentForkGeneration()))
                {
                    return;
                }
                // The server thread paired with each link ends instead of waiting for requests that will not come.
                for (const RegistryEntry& entry : state->registry)
                {
                    if (const std::shared_ptr<Link> link = entry.link.lock())
                    {
                        link->closeLocal();
                    }
                }
                // A lease that outlives the hook, held by a thread_local destructed later, frees its stacks itself.
                for (CachedStacks& cached : state->stacks)
                {
                    if (cached.leases != 0U)
                    {
                        // NOLINTNEXTLINE(bugprone-unused-return-value): the lease frees the stacks
                        static_cast<void>(cached.stacks.release());
                    }
                }
                delete state;
            }

            ThreadExitHook(const ThreadExitHook&) = delete;
            ThreadExitHook& operator=(const ThreadExitHook&) = delete;
        };

        /// Makes `state` the calling thread's state and arms the exit hook.
        void installThreadState(ThreadState* const state) noexcept
        {
            // A function-local thread_local is constructed when control first reaches it, so the hook's destructor
            // runs before those of the thread_locals this thread constructed earlier, which may still use the state.
            // MSVC constructs namespace-scope thread_locals with dynamic initializers at thread start instead, which
            // would run the hook after all of them.
            static thread_local ThreadExitHook hook{};
            static_cast<void>(hook);
            tState = state;
        }

        std::unique_ptr<ThreadState> makeThreadState(const std::uint64_t ownerSerial, const LibraryRole role)
        {
            auto state = std::make_unique<ThreadState>();
            state->forkGeneration = currentForkGeneration();
            state->dispatchStack.reserve(MaxFrameDepth + 1U);
            state->registry.reserve(4U);
            state->stacks.reserve(4U);
            state->activeCalls = 0U;
            state->libraryOwnerSerial = ownerSerial;
            state->libraryRole = role;
            return state;
        }
    } // namespace

    ThreadState& threadState()
    {
        if (tState != nullptr)
        {
            return *tState;
        }
        if (tExiting)
        {
            fail<RpcError>(mpcabi::detail::LastErrorCode::RuntimeError, "thread is exiting");
        }
        std::unique_ptr<ThreadState> state = makeThreadState(0U, LibraryRole::None);
        ThreadState& created = *state;
        installThreadState(state.release());
        return created;
    }

    ThreadState* threadStateIfAny() noexcept
    {
        return tState;
    }

    bool threadExiting() noexcept
    {
        return tExiting;
    }

    RegistryEntry* findRegistryEntry(ThreadState& state, const std::uint64_t serial) noexcept
    {
        for (RegistryEntry& entry : state.registry)
        {
            if (entry.connectionSerial == serial)
            {
                return &entry;
            }
        }
        return nullptr;
    }

    namespace
    {
        void dropUnleasedStacks(ThreadState& state, const std::uint64_t serial) noexcept
        {
            state.stacks.erase(std::remove_if(state.stacks.begin(), state.stacks.end(),
                                              [serial](const CachedStacks& cached)
                                              { return (cached.connectionSerial == serial) && (cached.leases == 0U); }),
                               state.stacks.end());
        }
    } // namespace

    void pruneRegistry(ThreadState& state) noexcept
    {
        auto kept = state.registry.begin();
        for (auto entry = state.registry.begin(); entry != state.registry.end(); ++entry)
        {
            const std::shared_ptr<Link> link = entry->link.lock();
            if (entry->connection.expired() || (link == nullptr) || link->closed())
            {
                dropUnleasedStacks(state, entry->connectionSerial);
                continue;
            }
            if (kept != entry)
            {
                *kept = std::move(*entry);
            }
            ++kept;
        }
        state.registry.erase(kept, state.registry.end());
    }

    std::shared_ptr<Link> forgetConnection(ThreadState& state, const std::uint64_t serial) noexcept
    {
        std::shared_ptr<Link> link;
        const auto entry =
            std::find_if(state.registry.begin(), state.registry.end(),
                         [serial](const RegistryEntry& item) { return item.connectionSerial == serial; });
        if (entry != state.registry.end())
        {
            link = entry->link.lock();
            state.registry.erase(entry);
        }
        dropUnleasedStacks(state, serial);
        return link;
    }

    std::unique_ptr<ThreadState> makeLibraryThreadState(const std::uint64_t ownerSerial, const LibraryRole role)
    {
        return makeThreadState(ownerSerial, role);
    }

    void adoptThreadState(std::unique_ptr<ThreadState> state) noexcept
    {
        if ((state == nullptr) || tExiting)
        {
            return;
        }
        if (tState != nullptr)
        {
            tState->libraryOwnerSerial = state->libraryOwnerSerial;
            tState->libraryRole = state->libraryRole;
            return;
        }
        installThreadState(state.release());
    }

    void setContextOverride(void* const context) noexcept
    {
        tContextOverride = context;
    }

    void* contextOverride() noexcept
    {
        return tContextOverride;
    }

    std::size_t ThreadStateTestAccess::registryEntryCount() noexcept
    {
        return (tState == nullptr) ? 0U : tState->registry.size();
    }

    std::size_t ThreadStateTestAccess::cachedStackCount() noexcept
    {
        return (tState == nullptr) ? 0U : tState->stacks.size();
    }

    bool ThreadStateTestAccess::exitHookArmed() noexcept
    {
        return tExitHookArmed;
    }

    bool ThreadStateTestAccess::exiting() noexcept
    {
        return tExiting;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
