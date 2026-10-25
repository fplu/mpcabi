// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Per-process state of the transport: connection serials, the identity of this process, its fork generation, the fork
/// registry of liveness tokens and the immortal leak list. It lives in constant-initialized, trivially destructible
/// globals, so it stays usable until the process ends.

#pragma once

#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/os/liveness.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc/detail/api.hpp>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Returns a serial that is unique in this process and never reused, starting at 1. It keys the per-thread link
    /// registry; ServerCore objects take theirs from the same counter. Thread-safe.
    MPCABI_API std::uint64_t nextConnectionSerial() noexcept;

    /// Returns the identity of this process (os::currentProcessIdentity()), cached once every field was read and
    /// computed again when the process id or the fork generation changes. Thread-safe.
    MPCABI_API mpcabi::os::ProcessIdentity processIdentity() noexcept;

    /// processIdentity() as the shared objects record it.
    MPCABI_API ProcessRecord processRecord() noexcept;

    /// Returns the fork generation of this process. Objects record it when they are created; one whose generation
    /// differs from the current one was inherited through fork. It starts at 0, and only the fork child handler
    /// changes it. Thread-safe and async-signal-safe.
    MPCABI_API std::uint64_t currentForkGeneration() noexcept;

    /// Registers the transport's pthread_atfork handlers once per process. The first liveness token and the first
    /// library thread call it, so the child of a fork in any hook gets a new generation. Does nothing on Windows.
    /// Throws RpcError Exhausted when pthread_atfork fails.
    MPCABI_API void registerForkHandlers();

    /// Entry of the fork registry: an intrusive doubly linked list of the live tokens of the process (POSIX).
    struct ForkNode final
    {
        ForkNode* previous;
        ForkNode* next;

        /// The registered token; null while the node is not in the list.
        mpcabi::os::LivenessToken* token;
    };

    /// An os::LivenessToken that the fork registry knows. Every liveness token of the transport is one.
    ///
    /// POSIX: the token is constructed, moved and destroyed under the registry mutex, and linked into the registry
    /// while it is held. The pthread_atfork prepare handler (registerForkHandlers()) takes that mutex, so a fork never
    /// copies a half-built token into the child, and the child handler finds every inherited token in the list to make
    /// it inert with LivenessToken::closeInheritedCopy(). Registration allocates nothing and has no cap. Windows: a
    /// plain wrapper.
    ///
    /// The rules of os::LivenessToken apply: on Windows the thread that takes the token keeps it and destroys it.
    class ForkGuardedToken final
    {
      public:
        MPCABI_API ForkGuardedToken() noexcept;

        /// Takes liveness token `role` of `object`. Throws os::Error when another owner holds it or the OS call fails,
        /// and RpcError Exhausted when the fork handlers cannot be registered.
        MPCABI_API ForkGuardedToken(const mpcabi::os::SharedMemory& object, std::uint32_t role,
                                    const mpcabi::os::ObjectAccess& access = {});

        MPCABI_API ~ForkGuardedToken() noexcept;

        ForkGuardedToken(const ForkGuardedToken&) = delete;
        ForkGuardedToken& operator=(const ForkGuardedToken&) = delete;
        MPCABI_API ForkGuardedToken(ForkGuardedToken&& other) noexcept;

        /// Releases the token this object held, then takes `other`'s.
        MPCABI_API ForkGuardedToken& operator=(ForkGuardedToken&& other) noexcept;

        MPCABI_API bool valid() const noexcept;

        /// Releases the token now; the object is empty afterwards.
        MPCABI_API void reset() noexcept;

      private:
        mpcabi::os::LivenessToken token_;

#if !defined(_WIN32)
        ForkNode node_;
#endif
    };

    /// Tokens in the fork registry; always 0 on Windows. For tests.
    MPCABI_API std::size_t forkRegistrySize() noexcept;

    class LeakBox;

    /// Links `box` into the immortal leak list: it is never destroyed or freed, and the list hangs off a global, so
    /// LeakSanitizer sees it as reachable. A null `box` is ignored. Thread-safe; it neither locks nor allocates.
    MPCABI_API void leakForever(LeakBox* box) noexcept;

    /// Boxes in the leak list. For tests.
    MPCABI_API std::size_t leakedBoxCount() noexcept;

    /// Heap box of an object that must never be destroyed, for example the handle of a listener whose name another
    /// server now uses, or fork-child leftovers.
    class LeakBox
    {
      public:
        LeakBox() noexcept = default;
        LeakBox(const LeakBox&) = delete;
        LeakBox& operator=(const LeakBox&) = delete;

      protected:
        ~LeakBox() = default;

      private:
        friend MPCABI_API void leakForever(LeakBox* box) noexcept;
        friend MPCABI_API std::size_t leakedBoxCount() noexcept;

        LeakBox* next_ = nullptr;
    };

    /// A LeakBox holding a `TValue`. Allocate the box before its value is needed, so that leaking it later cannot fail
    /// for want of memory; delete it normally when it is not leaked.
    template <typename TValue>
    class LeakBoxOf final : public LeakBox
    {
      public:
        TValue value{};
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
