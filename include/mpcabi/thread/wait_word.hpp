// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Futex-style sleeping on a 32-bit word in shared memory, across threads and processes.

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/os/name.hpp>

namespace mpcabi::thread
{
    MPCABI_BEGIN_NAMESPACE

    /// A 32-bit word in shared memory that threads of any process can sleep on until it changes.
    ///
    /// The owner of the containing object gives `value` a meaning, changes it with atomic operations, then wakes the
    /// sleepers through a SharedWaitWordRef. Linux sleeps on `value` with a futex and leaves `generation` and
    /// `sleepers` at zero.
    ///
    /// Eventcount use, where producers publish entries elsewhere and bump `value` after each one:
    /// \code
    /// for (;;)
    /// {
    ///     const std::uint32_t seen = ref.value().load(std::memory_order_acquire);
    ///     if (scanAndProcessEntries())
    ///     {
    ///         continue;
    ///     }
    ///     // Returns at once when a producer bumped value after the load.
    ///     if (ref.wait(seen) == WaitResult::Failed)
    ///     {
    ///         break; // the handle is broken: give up on the word
    ///     }
    /// }
    /// // Producer: publish the entry, then
    /// ref.value().fetch_add(1U, std::memory_order_acq_rel);
    /// const bool woken = ref.wakeAll(); // false: the handle is broken
    /// \endcode
    struct SharedWaitWord final
    {
        /// The waited word.
        std::atomic<std::uint32_t> value;

        /// Windows, WakeMode::Broadcast: number of wakes that found sleepers; names the event of the next wake.
        std::atomic<std::uint32_t> generation;

        /// Windows: threads currently sleeping or about to sleep, so wakes without sleepers skip the kernel.
        /// WakeMode::SingleSleeper also refuses a second sleeper with it.
        std::atomic<std::uint32_t> sleepers;

        std::atomic<std::uint32_t> reserved;
    };

    static_assert(std::atomic<std::uint32_t>::is_always_lock_free, "shared wait words need lock-free 32-bit atomics");
    static_assert((sizeof(std::atomic<std::uint32_t>) == 4U) && (alignof(std::atomic<std::uint32_t>) == 4U),
                  "a futex word must be a plain aligned 32-bit integer");
    static_assert(sizeof(SharedWaitWord) == 16U, "SharedWaitWord is part of shared layouts");

    /// Constructs `word` holding `initialValue` in freshly mapped shared memory. Only the creator of the containing
    /// object calls it, before the object is published to other processes.
    MPCABI_API void initializeSharedWaitWord(SharedWaitWord& word, std::uint32_t initialValue) noexcept;

    /// Whether a SharedWaitWordRef creates the Windows kernel objects of its word or opens those of the creator.
    enum class WaitWordSide : std::uint8_t
    {
        /// The process that initialized the object holding the word, before it publishes the object. Creates the
        /// kernel objects with its ObjectAccess security and fails when one of their names is taken.
        Creator,

        /// Every other process (or thread), once the creator's handle exists. Opens the creator's kernel objects and
        /// fails when they are missing.
        Opener
    };

    /// How many threads may sleep on a word at once. Every handle of a word passes the same mode. Linux sleeps on the
    /// word itself with a futex in both modes; Windows uses different kernel objects (see SharedWaitWordRef).
    enum class WakeMode : std::uint8_t
    {
        /// Any number of sleepers.
        Broadcast,

        /// At most one thread sleeps on the word at any time, counting every process, and a sleeper starts only after
        /// the previous sleeper's wait returned, as on a word that only its receiving thread waits on. Windows
        /// refuses a second concurrent sleeper (its wait returns Failed); Linux does not check.
        SingleSleeper
    };

    /// Outcome of SharedWaitWordRef::wait().
    enum class WaitResult : std::uint8_t
    {
        /// A wake arrived, the word no longer held `seen`, or the wait ended spuriously: re-check the word.
        Woken,

        /// The deadline passed.
        TimedOut,

        /// The handle is broken (SharedWaitWordRef::broken()) and did not sleep. Stop waiting on it: every later
        /// wait returns Failed at once.
        Failed
    };

    /// Process-local handle used to sleep on and wake a SharedWaitWord.
    ///
    /// Callers change `value` before waking; a wake that precedes the change can be missed by a sleeper that loaded
    /// the old value. Waits may return spuriously, so callers re-check their condition in a loop. Thread-safe: any
    /// number of threads may wait and wake through one handle, as many at once as the word's WakeMode allows.
    ///
    /// Windows kernel objects. Their names derive from `objectName` and `role` in `access.objectNamespace`, written
    /// `<ns>\<objectName>` below; a word with a null `objectName` uses `Local\mpcabi.<pid>.<word address>` instead.
    ///
    /// - SingleSleeper: one auto-reset event `<ns>\<objectName>.ws<role>`. The creator creates it, every other handle
    ///   opens it, and each handle keeps it until destroyed; waits and wakes only use that handle. A wake that finds
    ///   the sleeper sets the event. A set the sleeper does not consume, because it saw the change before waiting,
    ///   timed out, or left waitForDoorbellOrPeer() on the peer mutex, ends its next sleep at once, as a spurious
    ///   return.
    /// - Broadcast: an anchor event `<ns>\<objectName>.wb<role>` that the creator creates and every other handle
    ///   opens and keeps. It is never set and carries the creator's DACL; the only name it holds is its own. Each
    ///   wake that finds sleepers ends generation g by advancing `generation`, and sets the manual-reset event
    ///   `<ns>\<objectName>.wb<role>.<g>` if it exists. The first sleeper of a generation creates that event with
    ///   the anchor's DACL, later sleepers open it, and it disappears with its last sleeper, so every sleep and every
    ///   wake that finds sleepers creates or opens an event.
    ///
    /// Windows keeps an object, and its name, while any handle to it is open in any process: an opener's handle
    /// keeps the names of a word taken as long as the creator's does, for example in a client of a server that
    /// died. `objectName` is only the key the names derive from, so a process that takes such a word over can pass
    /// another valid shared object name, such as the old one qualified with a fresh nonce.
    ///
    /// Security: the creator creates the objects with `access.windowsSecurityDescriptor` (null: the default DACL of
    /// its token); openers ignore it. A handle asks only for SYNCHRONIZE and EVENT_MODIFY_STATE on the events it
    /// sleeps on and sets, and a Broadcast opener for READ_CONTROL on the anchor, so a DACL that grants these rights
    /// (GR|GW|GX covers them) to every account that opens the objects is enough. Any process may create a Broadcast
    /// generation event, so for a Broadcast word that includes the creator's account.
    ///
    /// Taken names: the names are predictable, and an account that can create objects in the namespace can take
    /// one first. A taken SingleSleeper event or Broadcast anchor name makes the creator's constructor throw. A
    /// taken name of a later Broadcast generation fails the sleeps and wakes of that generation when it names
    /// another kind of object or an event that refuses them the rights above. An event that grants them is used as
    /// is: its creator can swallow that generation's wake, so its sleepers return only at their deadline (a wait
    /// without one never returns), or make their sleeps return at once. A SingleSleeper word creates no object
    /// after its constructor, so its creator's DACL alone decides who can use it: prefer SingleSleeper wherever
    /// accounts you do not trust can create objects in the namespace.
    ///
    /// Failures: the constructor throws os::Error. Afterwards a kernel call that fails, or (Windows) a second sleeper
    /// on a SingleSleeper word, breaks the handle: that wait returns WaitResult::Failed or that wake returns false. A
    /// caller stops on Failed and treats the word as lost, for example by closing the link that uses it. On Windows, a
    /// process that dies while sleeping on a SingleSleeper word leaves itself counted in `sleepers`, so the word
    /// refuses later sleepers until it is initialized again or its owner stores 0 into `sleepers`. A sleeper still
    /// counted when that 0 is stored takes itself out without going below 0, and wakes skip it until its wait returns.
    /// The owner must keep a second sleeper off the word until then: the first one's exit would take the second out of
    /// the count, and wakes would miss it.
    ///
    /// Linux ignores `objectName`, `role`, the side, the mode and `access`: the futex needs no kernel object.
    class SharedWaitWordRef final
    {
      public:
        /// `objectName` and `role` identify the word across processes: every process passes the same `objectName`
        /// (usually the name of the shared object that holds the word), the same role number and the same `mode`. The
        /// first handle of each word is the WaitWordSide::Creator, every later one an Opener. A null `objectName`
        /// limits the word to the threads of this process; its first handle is still the creator. Windows creates or
        /// opens the event (SingleSleeper) or the anchor (Broadcast) here, once. Throws os::Error when a name does not
        /// fit or the SDDL is invalid, when a creator finds a name taken (by another process, or by any handle still
        /// open on an earlier word with the same `objectName` and `role`, opener handles included), and when an opener
        /// finds the objects missing (no handle of the word is open, or the word uses the other mode) or is denied
        /// access.
        MPCABI_API SharedWaitWordRef(SharedWaitWord& word, const char* objectName, std::uint32_t role,
                                     WaitWordSide side, WakeMode mode = WakeMode::Broadcast,
                                     const os::ObjectAccess& access = {});

        // NOLINTNEXTLINE(performance-trivially-destructible): Windows frees the native state here
        MPCABI_API ~SharedWaitWordRef() noexcept;

        SharedWaitWordRef(const SharedWaitWordRef&) = delete;
        SharedWaitWordRef& operator=(const SharedWaitWordRef&) = delete;
        MPCABI_API SharedWaitWordRef(SharedWaitWordRef&& other) noexcept;
        MPCABI_API SharedWaitWordRef& operator=(SharedWaitWordRef&& other) noexcept;

        /// The waited word.
        MPCABI_API std::atomic<std::uint32_t>& value() noexcept;

        /// Sleeps while the word holds `seen`. Never returns TimedOut.
        [[nodiscard]] MPCABI_API WaitResult wait(std::uint32_t seen) noexcept;

        /// Sleeps while the word holds `seen`, until the monotonic `deadline`.
        [[nodiscard]] MPCABI_API WaitResult wait(std::uint32_t seen,
                                                 std::chrono::steady_clock::time_point deadline) noexcept;

        /// Wakes at least one sleeper; only correct when any sleeper can act on the change. Windows wakes all of them
        /// (Broadcast) or the only one (SingleSleeper). Returns false when the wake failed (the handle is then
        /// broken), true otherwise, also when nobody slept.
        [[nodiscard]] MPCABI_API bool wakeOne() noexcept;

        /// Wakes every sleeper. Returns false when the wake failed (the handle is then broken).
        [[nodiscard]] MPCABI_API bool wakeAll() noexcept;

        /// True once a wait or a wake through this handle failed. wait() then returns Failed without sleeping.
        /// Wakes still try, so a side that publishes a last change, such as a close flag, can still wake its peer.
        MPCABI_API bool broken() const noexcept;

      private:
        friend struct SharedWaitWordAccess;

        SharedWaitWord* word_;

        /// Windows: the mode, the event handle and the Broadcast generation names. Unused on Linux.
        void* native_;

        /// Set by the first failed wait or wake.
        std::atomic<bool> broken_;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::thread
