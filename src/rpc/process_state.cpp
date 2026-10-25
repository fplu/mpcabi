// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <atomic>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <type_traits>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#else
#include <mpcabi/rpc/detail/errors.hpp>
#include <mutex>
#include <pthread.h>
#include <string>
#include <unistd.h>
#endif

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        static_assert(std::atomic<std::uint64_t>::is_always_lock_free, "process state needs lock-free 64-bit atomics");
        static_assert(std::is_trivially_destructible<std::atomic<std::uint64_t>>::value,
                      "process state must outlive every static destructor");

        std::atomic<std::uint64_t> gNextConnectionSerial{1U};

        std::atomic<std::uint64_t> gForkGeneration{0U};

        // Identity cache. A release store of gIdentityKey publishes the three fields, computed for the process id and
        // fork generation the key encodes. Writers store only complete identities, which are equal within a process,
        // so a reader that sees its own key never mixes identities, even while another thread rewrites the fields.
        std::atomic<std::uint64_t> gIdentityKey{0U};
        std::atomic<std::uint64_t> gIdentityProcessId{0U};
        std::atomic<std::uint64_t> gIdentityPidNamespace{0U};
        std::atomic<std::uint64_t> gIdentityStartToken{0U};

        /// Head of the immortal leak list. Boxes are only ever pushed.
        std::atomic<LeakBox*> gLeakHead{nullptr};
        static_assert(std::is_trivially_destructible<std::atomic<LeakBox*>>::value,
                      "the leak list must outlive every static destructor");

#if !defined(_WIN32)
        // Fork registry. The mutex is constant-initialized and never destroyed. It guards the list and the
        // construction, move and destruction of every registered token; nothing else runs under it.
        pthread_mutex_t gForkRegistryMutex = PTHREAD_MUTEX_INITIALIZER;
        ForkNode* gForkRegistryFirst = nullptr;

        class ForkRegistryLock final
        {
          public:
            ForkRegistryLock() noexcept
            {
                static_cast<void>(::pthread_mutex_lock(&gForkRegistryMutex));
            }

            ~ForkRegistryLock() noexcept
            {
                static_cast<void>(::pthread_mutex_unlock(&gForkRegistryMutex));
            }

            ForkRegistryLock(const ForkRegistryLock&) = delete;
            ForkRegistryLock& operator=(const ForkRegistryLock&) = delete;
        };

        /// Links `node` at the front; the registry mutex is held.
        void linkNode(ForkNode& node, mpcabi::os::LivenessToken& token) noexcept
        {
            node.token = &token;
            node.previous = nullptr;
            node.next = gForkRegistryFirst;
            if (gForkRegistryFirst != nullptr)
            {
                gForkRegistryFirst->previous = &node;
            }
            gForkRegistryFirst = &node;
        }

        /// Takes `node` out of the list when it is in it; the registry mutex is held.
        void unlinkNode(ForkNode& node) noexcept
        {
            if (node.token == nullptr)
            {
                return;
            }
            if (node.previous != nullptr)
            {
                node.previous->next = node.next;
            }
            else
            {
                gForkRegistryFirst = node.next;
            }
            if (node.next != nullptr)
            {
                node.next->previous = node.previous;
            }
            node.previous = nullptr;
            node.next = nullptr;
            node.token = nullptr;
        }

        std::once_flag gForkHandlersRegistered;
        static_assert(std::is_trivially_destructible<std::once_flag>::value,
                      "the fork handler flag must outlive every static destructor");

        void lockForkRegistry() noexcept
        {
            static_cast<void>(::pthread_mutex_lock(&gForkRegistryMutex));
        }

        void unlockForkRegistry() noexcept
        {
            static_cast<void>(::pthread_mutex_unlock(&gForkRegistryMutex));
        }

        /// Child handler. A child of a multithreaded process may do little more than this: bump an atomic,
        /// close descriptors and unlock the mutex that the prepare handler took. The parent keeps its liveness locks;
        /// the child's copies of their descriptors would keep them alive after the parent died.
        void enterForkChild() noexcept
        {
            gForkGeneration.fetch_add(1U, std::memory_order_acq_rel);
            for (ForkNode* node = gForkRegistryFirst; node != nullptr; node = node->next)
            {
                node->token->closeInheritedCopy();
            }
            unlockForkRegistry();
        }
#endif

        std::uint64_t currentProcessId() noexcept
        {
#if defined(_WIN32)
            return static_cast<std::uint64_t>(::GetCurrentProcessId());
#else
            return static_cast<std::uint64_t>(::getpid());
#endif
        }

        /// Cache key of a process: never 0, because process ids are not 0 and both fit 32 bits in practice.
        std::uint64_t identityKey(const std::uint64_t processId, const std::uint64_t generation) noexcept
        {
            return (generation << 32U) ^ processId;
        }
    } // namespace

    std::uint64_t nextConnectionSerial() noexcept
    {
        return gNextConnectionSerial.fetch_add(1U, std::memory_order_relaxed);
    }

    mpcabi::os::ProcessIdentity processIdentity() noexcept
    {
        const std::uint64_t key = identityKey(currentProcessId(), currentForkGeneration());
        if (gIdentityKey.load(std::memory_order_acquire) == key)
        {
            return mpcabi::os::ProcessIdentity{gIdentityProcessId.load(std::memory_order_relaxed),
                                               gIdentityPidNamespace.load(std::memory_order_relaxed),
                                               gIdentityStartToken.load(std::memory_order_relaxed)};
        }
        const mpcabi::os::ProcessIdentity identity = mpcabi::os::currentProcessIdentity();
        // A field the OS could not read is 0 (POSIX: /proc unreadable, for example under EMFILE); the next call tries
        // again.
#if defined(_WIN32)
        const bool complete = identity.startToken != 0U;
#else
        const bool complete = (identity.pidNamespace != 0U) && (identity.startToken != 0U);
#endif
        if (complete)
        {
            gIdentityProcessId.store(identity.processId, std::memory_order_relaxed);
            gIdentityPidNamespace.store(identity.pidNamespace, std::memory_order_relaxed);
            gIdentityStartToken.store(identity.startToken, std::memory_order_relaxed);
            gIdentityKey.store(key, std::memory_order_release);
        }
        return identity;
    }

    ProcessRecord processRecord() noexcept
    {
        const mpcabi::os::ProcessIdentity identity = processIdentity();
        return ProcessRecord{identity.processId, identity.pidNamespace, identity.startToken};
    }

    std::uint64_t currentForkGeneration() noexcept
    {
        return gForkGeneration.load(std::memory_order_acquire);
    }

    void registerForkHandlers()
    {
#if !defined(_WIN32)
        std::call_once(gForkHandlersRegistered,
                       []
                       {
                           const int result = ::pthread_atfork(&lockForkRegistry, &unlockForkRegistry, &enterForkChild);
                           if (result != 0)
                           {
                               fail<RpcError>(mpcabi::detail::LastErrorCode::Exhausted,
                                              "cannot register the fork handlers: pthread_atfork failed with error " +
                                                  std::to_string(result));
                           }
                       });
#endif
    }

#if defined(_WIN32)
    ForkGuardedToken::ForkGuardedToken() noexcept : token_{} {}

    ForkGuardedToken::ForkGuardedToken(const mpcabi::os::SharedMemory& object, const std::uint32_t role,
                                       const mpcabi::os::ObjectAccess& access)
        : token_{object, role, access}
    {
    }

    ForkGuardedToken::~ForkGuardedToken() noexcept = default;

    ForkGuardedToken::ForkGuardedToken(ForkGuardedToken&& other) noexcept : token_{std::move(other.token_)} {}

    ForkGuardedToken& ForkGuardedToken::operator=(ForkGuardedToken&& other) noexcept
    {
        token_ = std::move(other.token_);
        return *this;
    }

    void ForkGuardedToken::reset() noexcept
    {
        token_ = mpcabi::os::LivenessToken{};
    }

    std::size_t forkRegistrySize() noexcept
    {
        return 0U;
    }
#else
    ForkGuardedToken::ForkGuardedToken() noexcept : token_{}, node_{nullptr, nullptr, nullptr} {}

    ForkGuardedToken::ForkGuardedToken(const mpcabi::os::SharedMemory& object, const std::uint32_t role,
                                       const mpcabi::os::ObjectAccess& access)
        : token_{}, node_{nullptr, nullptr, nullptr}
    {
        registerForkHandlers();
        const ForkRegistryLock lock{};
        token_ = mpcabi::os::LivenessToken{object, role, access};
        linkNode(node_, token_);
    }

    ForkGuardedToken::~ForkGuardedToken() noexcept
    {
        reset();
    }

    ForkGuardedToken::ForkGuardedToken(ForkGuardedToken&& other) noexcept : token_{}, node_{nullptr, nullptr, nullptr}
    {
        const ForkRegistryLock lock{};
        token_ = std::move(other.token_);
        if (other.node_.token != nullptr)
        {
            unlinkNode(other.node_);
            linkNode(node_, token_);
        }
    }

    ForkGuardedToken& ForkGuardedToken::operator=(ForkGuardedToken&& other) noexcept
    {
        if (this != &other)
        {
            const ForkRegistryLock lock{};
            unlinkNode(node_);
            token_ = std::move(other.token_);
            if (other.node_.token != nullptr)
            {
                unlinkNode(other.node_);
                linkNode(node_, token_);
            }
        }
        return *this;
    }

    void ForkGuardedToken::reset() noexcept
    {
        if ((node_.token == nullptr) && (!token_.valid()))
        {
            return;
        }
        const ForkRegistryLock lock{};
        unlinkNode(node_);
        token_ = mpcabi::os::LivenessToken{};
    }

    std::size_t forkRegistrySize() noexcept
    {
        const ForkRegistryLock lock{};
        std::size_t count = 0U;
        for (const ForkNode* node = gForkRegistryFirst; node != nullptr; node = node->next)
        {
            ++count;
        }
        return count;
    }
#endif

    bool ForkGuardedToken::valid() const noexcept
    {
        return token_.valid();
    }

    void leakForever(LeakBox* const box) noexcept
    {
        if (box == nullptr)
        {
            return;
        }
        LeakBox* head = gLeakHead.load(std::memory_order_relaxed);
        do
        {
            box->next_ = head;
        } while (!gLeakHead.compare_exchange_weak(head, box, std::memory_order_release, std::memory_order_relaxed));
    }

    std::size_t leakedBoxCount() noexcept
    {
        std::size_t count = 0U;
        for (const LeakBox* box = gLeakHead.load(std::memory_order_acquire); box != nullptr; box = box->next_)
        {
            ++count;
        }
        return count;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
