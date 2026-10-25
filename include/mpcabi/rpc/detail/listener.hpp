// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// The listener "<endpoint>.l": the server side, which starts the object or takes it over and serves its connect slots,
/// and the client side, which claims a slot, requests a connection and waits for the result. Neither starts a thread:
/// the accept thread and connect() drive them step by step.

#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/names.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/detail/shared_layout.hpp>
#include <mpcabi/thread/wait_word.hpp>
#include <optional>
#include <vector>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// How long a starting server treats an existing listener that is unpublished or too small as being created by
    /// another server, before it takes it over or gives up.
    constexpr std::chrono::milliseconds ListenerStartGrace{1000};

    /// Liveness token role of the listener's owner, the accept thread.
    constexpr std::uint32_t ListenerOwnerRole = 0U;

    /// Liveness token role and wait word role of the claimant of listener slot `slotIndex`.
    constexpr std::uint32_t claimantRole(const std::uint32_t slotIndex) noexcept
    {
        return 1U + slotIndex;
    }

    /// Slot `index` of the listener mapped at `listener`.
    MPCABI_API ListenerSlot& listenerSlotAt(void* listener, std::uint32_t index) noexcept;

    /// Whether nobody holds liveness token `role` of `object`. A Windows mutex that cannot be opened counts as free:
    /// its holder is gone, or its DACL refuses this process, and os::Error does not tell which. Reclaiming the slot of
    /// such a live claimant fails its connect, which could not complete anyway (N's peer watch needs the same right),
    /// and leaves the slot usable: the reclaim wakes the claimant, its wait never takes the word's sleeper count below
    /// 0, and its token keeps other claimants off the slot until it is gone. On Windows, never ask on the thread that
    /// may hold the token: a mutex is recursive and would be taken again.
    MPCABI_API bool livenessTokenFree(const mpcabi::os::SharedMemory& object, std::uint32_t role) noexcept;

    /// Slots of one scan of the listener, one bit per slot index.
    struct ListenerScan final
    {
        /// Slots holding Requested.
        std::uint64_t requested;

        /// Slots in any state but Free; their claimant tokens are probed once per probe period.
        std::uint64_t watched;
    };

    /// Server side of the listener, owned by the accept thread.
    ///
    /// The accept thread holds the owner token from start() to teardown(); on Windows it must also be the thread that
    /// calls teardown(). The mapping and the word handles stay until destruction, so that requestServerStop can still
    /// ring the doorbell after teardown. Not thread-safe: one thread drives it.
    class ListenerOwner final
    {
      public:
        /// Starts the listener of `endpoint` on the calling thread, which keeps the owner token. A new object is
        /// created with `access`, preallocated, and initialized after the owner token is taken. An existing object is
        /// taken over in place when its owner token is free: atomic stores only, a new nonce, slots of live claimants
        /// Revoked with their sleeper counts left alone, the others Free. An existing object that is unpublished or too
        /// small counts as being created during ListenerStartGrace. The doorbell and the 64 slot words get Creator
        /// handles under the new nonce before magic is published.
        ///
        /// Holding the token, start() checks the object again, because another server may have used it meanwhile.
        /// On Linux an object that lost its name (the owner tore down after this start opened it, or another server
        /// took over a stalled creator's object and stopped) makes start() begin again with a new grace period. A
        /// created object whose header another server wrote while its creator stalled is taken over in place.
        ///
        /// Throws RpcError InvalidName for an invalid endpoint, and RpcError OsError when the owner of the endpoint is
        /// alive ("in use"), when the object stays unusable past the grace period, when it belongs to another user
        /// (Linux), or when an OS call fails. A creator that lost its object to a takeover while it stalled, or whose
        /// object lost its name, leaks its handle instead of removing the name that another server may use.
        MPCABI_API static std::unique_ptr<ListenerOwner>
        start(const char* endpoint, const mpcabi::os::ObjectAccess& access, std::chrono::milliseconds probePeriod);

        /// Tears the listener down when teardown() did not run. Never joins or waits.
        MPCABI_API ~ListenerOwner() noexcept;

        ListenerOwner(const ListenerOwner&) = delete;
        ListenerOwner& operator=(const ListenerOwner&) = delete;
        ListenerOwner(ListenerOwner&&) = delete;
        ListenerOwner& operator=(ListenerOwner&&) = delete;

        /// Instance nonce of this server; part of every derived name.
        MPCABI_API std::uint64_t nonce() const noexcept;

        /// Whether start() took an existing object over rather than creating one.
        MPCABI_API bool tookOver() const noexcept;

        MPCABI_API ListenerHeader& header() noexcept;
        MPCABI_API ListenerSlot& slot(std::uint32_t index) noexcept;
        MPCABI_API thread::SharedWaitWordRef& doorbell() noexcept;
        MPCABI_API thread::SharedWaitWordRef& slotWord(std::uint32_t index) noexcept;
        MPCABI_API mpcabi::os::SharedMemory& memory() noexcept;

        /// Loads every slot word. Free slots lose their watch; every other value (Claimed, Requested, Creating,
        /// Accepted, Rejected, Cancelled, Revoked or unknown) gets or keeps one. The first watch sets the next probe
        /// time to `now` plus the probe period.
        MPCABI_API ListenerScan scan(std::chrono::steady_clock::time_point now) noexcept;

        /// Moves slot `index` from Requested to Creating when its word still holds `observed`, a Requested word, and
        /// copies the request into `request`. Returns false when the word changed.
        MPCABI_API bool beginServe(std::uint32_t index, std::uint32_t observed, ListenerRequest& request) noexcept;

        /// Writes the result of slot `index`, which beginServe() moved to Creating from `observed`, moves it to
        /// Accepted (reason None) or Rejected, then wakes its claimant. Returns false when the claimant cancelled
        /// first; an accepted connection must then be abandoned.
        MPCABI_API bool finishServe(std::uint32_t index, std::uint32_t observed, ConnectRejectReason reason,
                                    std::uint32_t connectionId) noexcept;

        /// Rejects every Requested slot with `reason`, for a stopping server. Returns how many it rejected.
        MPCABI_API std::uint32_t rejectRequested(ConnectRejectReason reason) noexcept;

        /// Once `now` reached the next probe time, probes the claimant token of every watched slot and reclaims each
        /// slot whose token is free: Revoked, the slot word woken, sleepers reset, then Free with the next sequence.
        /// Returns the next probe time, or time_point::max() when no slot is watched.
        MPCABI_API std::chrono::steady_clock::time_point
        probeAndReclaim(std::chrono::steady_clock::time_point now) noexcept;

        /// The next probe time; time_point::max() when no slot is watched.
        MPCABI_API std::chrono::steady_clock::time_point nextProbe() const noexcept;

        /// Unpublishes the listener at server stop: magic 0, the name removed, the owner token released. Leaves magic
        /// and the name alone when the header holds another nonce: a newer server took the object over (Windows, after
        /// the owning thread exited). Idempotent.
        MPCABI_API void teardown() noexcept;

      private:
        ListenerOwner(const ObjectName& endpoint, mpcabi::os::SharedMemory&& memory, ForkGuardedToken&& ownerToken,
                      std::uint64_t nonce, bool tookOver, std::vector<thread::SharedWaitWordRef>&& words,
                      std::chrono::milliseconds probePeriod) noexcept;

        /// Revoked, a wake, sleepers 0, then Free(s + 1), when the word of slot `index` still holds `observed`.
        bool reclaim(std::uint32_t index, std::uint32_t observed) noexcept;

        // The mapping is declared first, so the word handles go before it.
        mpcabi::os::SharedMemory memory_;
        ObjectName endpoint_;
        ForkGuardedToken ownerToken_;
        std::uint64_t nonce_;
        bool tookOver_;
        bool tornDown_;

        /// Index 0: the doorbell; index 1 + i: slot i. The index is the word's role.
        std::vector<thread::SharedWaitWordRef> words_;

        std::uint64_t watched_;
        std::chrono::steady_clock::time_point nextProbe_;
        std::chrono::milliseconds probePeriod_;
    };

    /// Client side of the listener: steps 2 to 8 of connect() as separate operations. One thread uses it; on Windows
    /// that thread holds the claimant token and must be the one that releases it (finish(), cancel(), a failed step or
    /// the destructor).
    class ListenerClient final
    {
      public:
        /// Steps 2 and 3: opens "<endpoint>.l" with backoff (1, 2, 4 ... 64 ms, never sleeping past `deadline`),
        /// validates a copy of its header and opens the doorbell. Every open or validation failure is retried, because
        /// the server may still be creating or taking over the object; a published header with another protocol version
        /// or ABI marker fails at once with TransportError ProtocolMismatch. At the deadline: TransportError Timeout
        /// with the last failure. RpcError InvalidName for an invalid endpoint.
        ///
        /// The client keeps a copy of `access` for its later claims, which create the claimant mutex with
        /// `access.windowsSecurityDescriptor`: that string must outlive the client.
        MPCABI_API static ListenerClient open(const char* endpoint, std::chrono::steady_clock::time_point deadline,
                                              const mpcabi::os::ObjectAccess& access);

        MPCABI_API ListenerClient(ListenerClient&& other) noexcept;
        ListenerClient& operator=(ListenerClient&&) = delete;
        ListenerClient(const ListenerClient&) = delete;
        ListenerClient& operator=(const ListenerClient&) = delete;

        /// Gives back a slot this client still holds: a claim is undone, a pending request cancelled, an unread result
        /// dropped; then the token is released.
        MPCABI_API ~ListenerClient() noexcept;

        /// Instance nonce of the server, read at open().
        MPCABI_API std::uint64_t nonce() const noexcept;

        std::uint32_t slotIndex() const noexcept;

        /// Whether the client holds a slot (claimed, requested or accepted).
        MPCABI_API bool holdsSlot() const noexcept;

        /// Whether the listener is unpublished or holds another nonce than at open(): its server restarted, or a new
        /// one took it over.
        bool restarted() noexcept;

        ListenerHeader& header() noexcept;
        MPCABI_API mpcabi::os::SharedMemory& memory() noexcept;

        /// Step 4: claims the first Free slot whose claimant token it can take (token first, then the CAS, then a
        /// doorbell ring, so the accept thread watches the slot even if this client dies before requesting).
        /// Returns the slot index. When no slot can be claimed, rings the doorbell, so the accept thread probes the
        /// busy slots, and throws RpcError Exhausted at once; callers may retry.
        MPCABI_API std::uint32_t claim();

        /// Step 5: opens the claimed slot's word, then checks that magic and nonce are unchanged. Returns false after
        /// undoing the claim when they changed (the server restarted: open() again), also when the word could not be
        /// opened. Throws RpcError OsError after undoing the claim when the word cannot be opened and both are
        /// unchanged.
        MPCABI_API bool confirmClaim();

        /// Step 6: writes the request, moves the slot from Claimed to Requested and rings the doorbell. Throws
        /// TransportError Timeout when the slot was revoked under the claim.
        MPCABI_API void request(const ProcessRecord& client, std::uint32_t clientStackBound);

        /// Step 7: waits for the result, classifying the slot word on every wake. Returns when the server accepted,
        /// even past `deadline`; then call finish(). Otherwise the slot is given back and it throws: TransportError
        /// Timeout at the deadline (after a successful cancel) or when the slot word changed under the request; the
        /// mapped exception of a rejection (Stopping is TransportError Closed, StackBound and InvalidRequest or an
        /// unknown reason are TransportError ProtocolMismatch, ConnectionLimit and ThreadStart are RpcError Exhausted,
        /// ObjectCreation is RpcError OsError, HandlerRefused is RpcError RuntimeError); RpcError OsError when the wait
        /// itself failed.
        MPCABI_API void waitForResult(std::chrono::steady_clock::time_point deadline);

        /// Cancels a pending request: Requested or Creating becomes Cancelled, the doorbell rings, the slot is freed
        /// and the token released. Returns false when the server already answered.
        MPCABI_API bool cancel() noexcept;

        /// Step 8: reads the connection id of the accepted request, frees the slot, releases the token and drops the
        /// slot word and the mapping. Returns the connection id.
        MPCABI_API std::uint32_t finish() noexcept;

      private:
        enum class Stage : std::uint8_t
        {
            None,
            Claimed,
            Requested,
            Accepted
        };

        ListenerClient(const ObjectName& endpoint, mpcabi::os::SharedMemory&& memory, std::uint64_t nonce,
                       thread::SharedWaitWordRef&& doorbell, const mpcabi::os::ObjectAccess& access) noexcept;

        ListenerSlot& claimedSlot() noexcept;
        bool ringDoorbell() noexcept;

        /// Releases the token and the slot word after the slot was given back or lost.
        void releaseClaim() noexcept;

        /// Gives back whatever this client holds, as the destructor does.
        void giveBack() noexcept;

        /// Cancelled to Free after a successful cancel, then releaseClaim().
        void finishCancel(std::uint32_t cancelled) noexcept;

        [[noreturn]] void failRejected(std::uint32_t reason) const;

        mpcabi::os::SharedMemory memory_;
        ObjectName endpoint_;
        mpcabi::os::ObjectAccess access_;
        std::uint64_t nonce_;
        std::optional<thread::SharedWaitWordRef> doorbell_;
        std::optional<thread::SharedWaitWordRef> slotWord_;
        ForkGuardedToken token_;
        std::uint32_t slot_;
        std::uint32_t sequence_;
        Stage stage_;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
