// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/liveness.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/listener.hpp>
#include <mpcabi/rpc/detail/test_hooks.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        using mpcabi::detail::LastErrorCode;
        using Clock = std::chrono::steady_clock;

        constexpr auto ListenerHeaderBytes = static_cast<std::uint32_t>(sizeof(ListenerHeader));

        /// Role of the doorbell among the listener's wait words; slot i uses claimantRole(i).
        constexpr std::uint32_t DoorbellRole = 0U;

        /// Longest sleep between two attempts to open or create a listener.
        constexpr std::chrono::milliseconds MaxBackoff{64};

        constexpr auto SlotFree = static_cast<std::uint32_t>(ListenerSlotState::Free);
        constexpr auto SlotClaimed = static_cast<std::uint32_t>(ListenerSlotState::Claimed);
        constexpr auto SlotRequested = static_cast<std::uint32_t>(ListenerSlotState::Requested);
        constexpr auto SlotCreating = static_cast<std::uint32_t>(ListenerSlotState::Creating);
        constexpr auto SlotAccepted = static_cast<std::uint32_t>(ListenerSlotState::Accepted);
        constexpr auto SlotRejected = static_cast<std::uint32_t>(ListenerSlotState::Rejected);
        constexpr auto SlotCancelled = static_cast<std::uint32_t>(ListenerSlotState::Cancelled);

        std::string text(const std::uint64_t value)
        {
            return std::to_string(value);
        }

        /// Owner and claimant tokens lock bytes of the listener, so every handle keeps its descriptor (Linux).
        mpcabi::os::SharedMemoryOptions listenerOptions(const mpcabi::os::ObjectAccess& access) noexcept
        {
            mpcabi::os::SharedMemoryOptions options{};
            options.access = access;
            options.preallocate = true;
            options.keepDescriptor = true;
            return options;
        }

        /// Every slot of an incarnation starts as Free with the low 24 bits of its nonce as sequence.
        std::uint32_t freshSlotWord(const std::uint64_t nonce) noexcept
        {
            return listenerSlotWord(static_cast<std::uint32_t>(nonce & SlotSequenceMask), ListenerSlotState::Free);
        }

        /// Sleeps for `backoff`, never past `deadline`, then doubles `backoff` up to MaxBackoff.
        void backOff(std::chrono::milliseconds& backoff, const Clock::time_point deadline)
        {
            const Clock::time_point now = Clock::now();
            if (now < deadline)
            {
                std::this_thread::sleep_for(std::min<Clock::duration>(backoff, deadline - now));
            }
            backoff = std::min(backoff * 2, MaxBackoff);
        }

        [[noreturn]] void failInUse(const ObjectName& endpoint)
        {
            fail<RpcError>(LastErrorCode::OsError,
                           std::string{"endpoint "} + endpoint.c_str() + " is in use by a live server");
        }

        /// Writes the header fields of an incarnation with `nonce`; magic is 0 meanwhile.
        void writeFields(ListenerHeader& header, const std::uint64_t nonce) noexcept
        {
            const ObjectFields object{static_cast<std::uint32_t>(ObjectKind::Listener),
                                      ProtocolVersion,
                                      TransportAbiMarker,
                                      ListenerHeaderBytes,
                                      ListenerBytes,
                                      nonce,
                                      0U,
                                      0U,
                                      0U};
            std::memcpy(&header.object.fields, &object, sizeof(object));
            const ListenerFields fields{ListenerSlotCount, ListenerHeaderBytes, processRecord(), {}};
            std::memcpy(&header.fields, &fields, sizeof(fields));
        }

        /// Creator handles of the doorbell and the slot words, named after the incarnation's nonce. Index i is role i.
        std::vector<thread::SharedWaitWordRef> creatorWords(mpcabi::os::SharedMemory& memory,
                                                            const ObjectName& endpoint, const std::uint64_t nonce,
                                                            const mpcabi::os::ObjectAccess& access)
        {
            const ObjectName name = listenerWordName(endpoint.c_str(), nonce);
            auto& header = *static_cast<ListenerHeader*>(memory.data());
            std::vector<thread::SharedWaitWordRef> words;
            words.reserve(1U + ListenerSlotCount);
            words.emplace_back(header.doorbell.word, name.c_str(), DoorbellRole, thread::WaitWordSide::Creator,
                               thread::WakeMode::SingleSleeper, access);
            for (std::uint32_t index = 0U; index < ListenerSlotCount; ++index)
            {
                words.emplace_back(listenerSlotAt(memory.data(), index).word, name.c_str(), claimantRole(index),
                                   thread::WaitWordSide::Creator, thread::WakeMode::SingleSleeper, access);
            }
            return words;
        }

        /// A started listener, unpublished, before it becomes a ListenerOwner.
        struct StartedListener final
        {
            mpcabi::os::SharedMemory memory;
            ForkGuardedToken ownerToken;
            std::uint64_t nonce;
            bool tookOver;
            std::vector<thread::SharedWaitWordRef> words;
        };

        /// Whether the object of `memory` lost its name, so that no client can open it any more: Linux, a server's
        /// teardown unlinked it. A Windows section keeps its name while any handle is open. An fstat failure counts as
        /// named.
        bool unlinked(const mpcabi::os::SharedMemory& memory) noexcept
        {
#if !defined(_WIN32)
            struct stat status
            {
            };
            return (::fstat(static_cast<int>(memory.nativeDescriptor()), &status) == 0) && (status.st_nlink == 0U);
#else
            static_cast<void>(memory);
            return false;
#endif
        }

        /// Whether nothing was written into the header of a listener this thread created: magic, kind and nonce are
        /// still 0.
        bool headerUnwritten(const ListenerHeader& header) noexcept
        {
            ObjectFields object{};
            std::memcpy(&object, &header.object.fields, sizeof(object));
            return (header.object.magic.load(std::memory_order_acquire) == 0U) && (object.kind == 0U) &&
                   (object.nonce == 0U);
        }

        /// Takes over a listener whose owner token this thread holds. Earlier clients
        /// may still map the object and claimants of the earlier incarnation may still sleep on slot words, so every
        /// change is an atomic store and no word is initialized again.
        StartedListener takeOver(const ObjectName& endpoint, mpcabi::os::SharedMemory&& memory,
                                 ForkGuardedToken&& ownerToken, const mpcabi::os::ObjectAccess& access)
        {
#if !defined(_WIN32)
            // This server's permissions apply from now on.
            if (::fchmod(static_cast<int>(memory.nativeDescriptor()), static_cast<mode_t>(access.posixMode & 07777U)) !=
                0)
            {
                mpcabi::os::throwSystemError("fchmod listener");
            }
#endif
            auto& header = *static_cast<ListenerHeader*>(memory.data());
            header.object.magic.store(0U, std::memory_order_seq_cst);
            std::uint64_t previous = 0U;
            std::memcpy(&previous, &header.object.fields.nonce, sizeof(previous));
            const std::uint64_t nonce = makeNonce(previous);
            writeFields(header, nonce);
            // Only the dead accept thread slept on the doorbell.
            header.doorbell.word.value.fetch_add(1U, std::memory_order_acq_rel);
            header.doorbell.word.sleepers.store(0U, std::memory_order_seq_cst);
            std::uint64_t revoked = 0U;
            for (std::uint32_t index = 0U; index < ListenerSlotCount; ++index)
            {
                thread::SharedWaitWord& word = listenerSlotAt(memory.data(), index).word;
                if (livenessTokenFree(memory, claimantRole(index)))
                {
                    // Nobody sleeps on the word of a free token, except on Windows a live claimant whose mutex refuses
                    // this process. That one sleeps on the earlier incarnation's event, fails at its deadline and
                    // takes itself out of the count without going below 0, so the count may be reset.
                    word.sleepers.store(0U, std::memory_order_seq_cst);
                    word.value.store(freshSlotWord(nonce), std::memory_order_release);
                    continue;
                }
                // A live claimant of the earlier incarnation may sleep on the word and be counted: leave the count. It
                // fails at its next check and gives the slot back by releasing its token.
                std::uint32_t observed = word.value.load(std::memory_order_acquire);
                while (!word.value.compare_exchange_weak(
                    observed, listenerSlotWord(slotSequence(observed), ListenerSlotState::Revoked),
                    std::memory_order_acq_rel))
                {
                }
                revoked |= std::uint64_t{1U} << index;
            }
            std::vector<thread::SharedWaitWordRef> words = creatorWords(memory, endpoint, nonce, access);
            for (std::uint32_t index = 0U; index < ListenerSlotCount; ++index)
            {
                // Wakes a revoked claimant on Linux. On Windows it sleeps on the earlier incarnation's event, out of
                // reach, and fails at its own deadline.
                if ((revoked & (std::uint64_t{1U} << index)) != 0U)
                {
                    static_cast<void>(words[claimantRole(index)].wakeOne());
                }
            }
            return StartedListener{std::move(memory), std::move(ownerToken), nonce, true, std::move(words)};
        }

        /// Initializes a listener this thread created, once it took the owner token. `box` holds the creating
        /// handle until then, so that the handle can be leaked without allocating. Returns nothing when the object
        /// lost its name meanwhile; the caller starts over.
        std::optional<StartedListener> startCreated(const ObjectName& endpoint,
                                                    std::unique_ptr<LeakBoxOf<mpcabi::os::SharedMemory>> box,
                                                    const mpcabi::os::ObjectAccess& access)
        {
            const TestHooks::AfterListenerCreated hook =
                TestHooks::afterListenerCreated.load(std::memory_order_acquire);
            if (hook != nullptr)
            {
                hook(endpoint.c_str());
            }
            ForkGuardedToken ownerToken{};
            try
            {
                ownerToken = ForkGuardedToken{box->value, ListenerOwnerRole, access};
            }
            catch (const mpcabi::os::Error&)
            {
                // Another server took the object over while this thread stalled past the grace period. Destroying the
                // creating handle would remove the name that server now uses.
                leakForever(box.release());
                failInUse(endpoint);
            }
            // A free token does not prove that this thread was quick: another server may have taken the object over
            // while it stalled, and stopped or died since.
            if (unlinked(box->value))
            {
                // That server's teardown removed the name (Linux), so no client can open this object. Destroying the
                // creating handle would remove the name again, and another server may have created an object there.
                ownerToken.reset();
                leakForever(box.release());
                return std::nullopt;
            }
            mpcabi::os::SharedMemory memory = std::move(box->value);
            auto& header = *static_cast<ListenerHeader*>(memory.data());
            if (!headerUnwritten(header))
            {
                // That server is gone and the object still has its name: its clients may still map it, so it is taken
                // over in place like any existing listener.
                return takeOver(endpoint, std::move(memory), std::move(ownerToken), access);
            }
            const std::uint64_t nonce = makeNonce(0U);
            writeFields(header, nonce);
            // The object is fresh and unpublished: nobody touches a word before magic.
            thread::initializeSharedWaitWord(header.doorbell.word, 0U);
            for (std::uint32_t index = 0U; index < ListenerSlotCount; ++index)
            {
                thread::initializeSharedWaitWord(listenerSlotAt(memory.data(), index).word, freshSlotWord(nonce));
            }
            std::vector<thread::SharedWaitWordRef> words = creatorWords(memory, endpoint, nonce, access);
            return StartedListener{std::move(memory), std::move(ownerToken), nonce, false, std::move(words)};
        }

        /// Takes over an existing listener once its owner token is free. Returns nothing when the object lost its name
        /// before this thread got the token; the caller starts over.
        std::optional<StartedListener> startExisting(const ObjectName& endpoint, const ObjectName& name,
                                                     mpcabi::os::SharedMemory&& existing,
                                                     const mpcabi::os::ObjectAccess& access)
        {
#if !defined(_WIN32)
            struct stat status
            {
            };
            if (::fstat(static_cast<int>(existing.nativeDescriptor()), &status) != 0)
            {
                mpcabi::os::throwSystemError("fstat listener");
            }
            if (status.st_uid != ::geteuid())
            {
                fail<RpcError>(LastErrorCode::OsError,
                               std::string{"endpoint object "} + name.c_str() + " belongs to another user; remove it");
            }
#else
            static_cast<void>(name);
#endif
            const TestHooks::BeforeListenerTakeover hook =
                TestHooks::beforeListenerTakeover.load(std::memory_order_acquire);
            if (hook != nullptr)
            {
                hook(endpoint.c_str());
            }
            ForkGuardedToken ownerToken{};
            try
            {
                ownerToken = ForkGuardedToken{existing, ListenerOwnerRole, access};
            }
            catch (const mpcabi::os::Error&)
            {
                failInUse(endpoint);
            }
            if (unlinked(existing))
            {
                // The owner tore down between this thread's open and its token, and its teardown removed the name
                // (Linux): no client can open this object any more. An opened handle never removes the name.
                return std::nullopt;
            }
            return takeOver(endpoint, std::move(existing), std::move(ownerToken), access);
        }

        /// One attempt to start the listener, with its own grace period. Returns nothing when the object whose
        /// owner token this thread took had lost its name; the caller starts over.
        std::optional<StartedListener> tryStartListener(const ObjectName& endpoint, const ObjectName& name,
                                                        const mpcabi::os::ObjectAccess& access)
        {
            const Clock::time_point deadline = Clock::now() + ListenerStartGrace;
            std::chrono::milliseconds backoff{1};
            for (;;)
            {
                std::string failure;
                std::string refusal;
                auto box = std::make_unique<LeakBoxOf<mpcabi::os::SharedMemory>>();
                try
                {
                    box->value =
                        mpcabi::os::SharedMemory::createNew(name.c_str(), ListenerBytes, listenerOptions(access));
                }
                catch (const mpcabi::os::Error& error)
                {
                    failure = std::string{"creating it failed: "} + error.what();
                    if (error.kind() == mpcabi::os::ErrorKind::AccessDenied)
                    {
                        refusal = error.what();
                    }
                }
                if (box->value.valid())
                {
                    return startCreated(endpoint, std::move(box), access);
                }

                mpcabi::os::SharedMemory existing{};
                try
                {
                    existing = mpcabi::os::SharedMemory::openExisting(name.c_str(), listenerOptions(access));
                }
                catch (const mpcabi::os::Error& error)
                {
                    // Nothing holds the name and this process may not create it: waiting cannot help.
                    if (!refusal.empty() && (error.kind() == mpcabi::os::ErrorKind::NotFound))
                    {
                        fail<RpcError>(LastErrorCode::OsError,
                                       std::string{"cannot create endpoint object "} + name.c_str() + ": " + refusal);
                    }
                    failure += std::string{"; opening it failed: "} + error.what();
                }
                // An open failure, a short object or an unpublished one is being created or taken over by another
                // server: wait for it during the grace period.
                const bool pastGrace = Clock::now() >= deadline;
                if (existing.valid())
                {
                    const auto& header = *static_cast<const ListenerHeader*>(existing.data());
                    if (existing.size() < ListenerBytes)
                    {
                        failure = "it has " + text(existing.size()) + " bytes, fewer than the " + text(ListenerBytes) +
                                  " of a listener";
                    }
                    else if (pastGrace || (header.object.magic.load(std::memory_order_acquire) != 0U))
                    {
                        return startExisting(endpoint, name, std::move(existing), access);
                    }
                }
                if (pastGrace)
                {
                    fail<RpcError>(LastErrorCode::OsError, std::string{"endpoint object "} + name.c_str() +
                                                               " is unusable; remove it if no server is running (" +
                                                               failure + ")");
                }
                backOff(backoff, deadline);
            }
        }

        /// Starts the listener, up to publishing its magic.
        StartedListener startListener(const ObjectName& endpoint, const mpcabi::os::ObjectAccess& access)
        {
            const ObjectName name = listenerObjectName(endpoint.c_str());
            for (;;)
            {
                // Each new attempt follows another server's teardown that removed the name under this one.
                std::optional<StartedListener> started = tryStartListener(endpoint, name, access);
                if (started.has_value())
                {
                    return std::move(*started);
                }
            }
        }

        enum class HeaderCheck
        {
            Valid,
            Retry,
            Mismatch
        };

        /// Validates a copy of a listener header. Another protocol version or data model is a Mismatch;
        /// any other failure is retried, because the server may be creating or taking over the object.
        HeaderCheck checkHeader(const mpcabi::os::SharedMemory& memory, std::uint64_t& nonce, std::string& failure)
        {
            const auto& header = *static_cast<const ListenerHeader*>(memory.data());
            if (header.object.magic.load(std::memory_order_acquire) != ObjectMagic)
            {
                failure = "the listener is not published";
                return HeaderCheck::Retry;
            }
            ObjectFields object{};
            std::memcpy(&object, &header.object.fields, sizeof(object));
            ListenerFields fields{};
            std::memcpy(&fields, &header.fields, sizeof(fields));
            if (object.protocolVersion != ProtocolVersion)
            {
                failure =
                    "protocol version: server " + text(object.protocolVersion) + ", client " + text(ProtocolVersion);
                return HeaderCheck::Mismatch;
            }
            if (object.abiMarker != TransportAbiMarker)
            {
                failure = "the data model of the server differs from this client's (ABI marker: server " +
                          text(object.abiMarker) + ", client " + text(TransportAbiMarker) + ")";
                return HeaderCheck::Mismatch;
            }
            const auto retry = [&failure](std::string reason) -> HeaderCheck
            {
                failure = std::move(reason);
                return HeaderCheck::Retry;
            };
            if (object.kind != static_cast<std::uint32_t>(ObjectKind::Listener))
            {
                return retry("object kind " + text(object.kind) + " is not a listener");
            }
            if (object.headerBytes != ListenerHeaderBytes)
            {
                return retry("listener headerBytes is " + text(object.headerBytes) + ", not " +
                             text(ListenerHeaderBytes));
            }
            if (object.totalBytes != ListenerBytes)
            {
                return retry("listener totalBytes is " + text(object.totalBytes) + ", not " + text(ListenerBytes));
            }
            if (object.totalBytes > memory.size())
            {
                return retry("listener totalBytes " + text(object.totalBytes) + " exceeds the " + text(memory.size()) +
                             " bytes mapped");
            }
            if (fields.slotCount != ListenerSlotCount)
            {
                return retry("listener slotCount is " + text(fields.slotCount) + ", not " + text(ListenerSlotCount));
            }
            if (fields.slotsOffset != ListenerHeaderBytes)
            {
                return retry("listener slotsOffset is " + text(fields.slotsOffset) + ", not " +
                             text(ListenerHeaderBytes));
            }
            if (object.nonce == 0U)
            {
                return retry("listener nonce is 0");
            }
            nonce = object.nonce;
            return HeaderCheck::Valid;
        }
    } // namespace

    ListenerSlot& listenerSlotAt(void* const listener, const std::uint32_t index) noexcept
    {
        return *reinterpret_cast<ListenerSlot*>(static_cast<unsigned char*>(listener) + sizeof(ListenerHeader) +
                                                (std::size_t{index} * sizeof(ListenerSlot)));
    }

    bool livenessTokenFree(const mpcabi::os::SharedMemory& object, const std::uint32_t role) noexcept
    {
        try
        {
            mpcabi::os::PeerWatch watch{object, role};
            return !watch.isAlive();
        }
        catch (...)
        {
            return true;
        }
    }

    // ---------------------------------------------------------------------------------------------------------------
    // ListenerOwner

    std::unique_ptr<ListenerOwner> ListenerOwner::start(const char* const endpoint,
                                                        const mpcabi::os::ObjectAccess& access,
                                                        const std::chrono::milliseconds probePeriod)
    {
        validateEndpoint(endpoint);
        ObjectName endpointName{};
        static_cast<void>(endpointName.append(endpoint));
        try
        {
            StartedListener started = startListener(endpointName, access);
            std::unique_ptr<ListenerOwner> owner{
                new ListenerOwner{endpointName, std::move(started.memory), std::move(started.ownerToken), started.nonce,
                                  started.tookOver, std::move(started.words), probePeriod}};
            owner->header().object.magic.store(ObjectMagic, std::memory_order_release);
            return owner;
        }
        catch (const mpcabi::os::Error& error)
        {
            fail<RpcError>(LastErrorCode::OsError,
                           std::string{"cannot start the listener of endpoint "} + endpoint + ": " + error.what());
        }
    }

    ListenerOwner::ListenerOwner(const ObjectName& endpoint, mpcabi::os::SharedMemory&& memory,
                                 ForkGuardedToken&& ownerToken, const std::uint64_t nonce, const bool tookOver,
                                 std::vector<thread::SharedWaitWordRef>&& words,
                                 const std::chrono::milliseconds probePeriod) noexcept
        : memory_{std::move(memory)}, endpoint_{endpoint}, ownerToken_{std::move(ownerToken)}, nonce_{nonce},
          tookOver_{tookOver}, tornDown_{false}, words_{std::move(words)}, watched_{0U},
          nextProbe_{Clock::time_point::max()}, probePeriod_{probePeriod}
    {
    }

    ListenerOwner::~ListenerOwner() noexcept
    {
        teardown();
    }

    std::uint64_t ListenerOwner::nonce() const noexcept
    {
        return nonce_;
    }

    bool ListenerOwner::tookOver() const noexcept
    {
        return tookOver_;
    }

    ListenerHeader& ListenerOwner::header() noexcept
    {
        return *static_cast<ListenerHeader*>(memory_.data());
    }

    ListenerSlot& ListenerOwner::slot(const std::uint32_t index) noexcept
    {
        return listenerSlotAt(memory_.data(), index);
    }

    thread::SharedWaitWordRef& ListenerOwner::doorbell() noexcept
    {
        return words_[DoorbellRole];
    }

    thread::SharedWaitWordRef& ListenerOwner::slotWord(const std::uint32_t index) noexcept
    {
        return words_[claimantRole(index)];
    }

    mpcabi::os::SharedMemory& ListenerOwner::memory() noexcept
    {
        return memory_;
    }

    ListenerScan ListenerOwner::scan(const Clock::time_point now) noexcept
    {
        ListenerScan result{0U, 0U};
        for (std::uint32_t index = 0U; index < ListenerSlotCount; ++index)
        {
            const std::uint32_t word = slot(index).word.value.load(std::memory_order_acquire);
            const std::uint32_t state = slotState(word);
            if (state == SlotFree)
            {
                continue;
            }
            const std::uint64_t bit = std::uint64_t{1U} << index;
            result.watched |= bit;
            if (state == SlotRequested)
            {
                result.requested |= bit;
            }
        }
        watched_ = result.watched;
        if (watched_ == 0U)
        {
            nextProbe_ = Clock::time_point::max();
        }
        else if (nextProbe_ == Clock::time_point::max())
        {
            nextProbe_ = now + probePeriod_;
        }
        return result;
    }

    bool ListenerOwner::beginServe(const std::uint32_t index, const std::uint32_t observed,
                                   ListenerRequest& request) noexcept
    {
        if (slotState(observed) != SlotRequested)
        {
            return false;
        }
        ListenerSlot& target = slot(index);
        std::uint32_t expected = observed;
        if (!target.word.value.compare_exchange_strong(
                expected, listenerSlotWord(slotSequence(observed), ListenerSlotState::Creating),
                std::memory_order_acq_rel))
        {
            return false;
        }
        std::memcpy(&request, &target.request, sizeof(request));
        return true;
    }

    bool ListenerOwner::finishServe(const std::uint32_t index, const std::uint32_t observed,
                                    const ConnectRejectReason reason, const std::uint32_t connectionId) noexcept
    {
        ListenerSlot& target = slot(index);
        const ListenerResult result{connectionId, static_cast<std::uint32_t>(reason), 0U};
        std::memcpy(&target.result, &result, sizeof(result));
        const std::uint32_t sequence = slotSequence(observed);
        std::uint32_t creating = listenerSlotWord(sequence, ListenerSlotState::Creating);
        const ListenerSlotState outcome =
            (reason == ConnectRejectReason::None) ? ListenerSlotState::Accepted : ListenerSlotState::Rejected;
        const bool published = target.word.value.compare_exchange_strong(creating, listenerSlotWord(sequence, outcome),
                                                                         std::memory_order_acq_rel);
        // A failed wake leaves the claimant to its deadline.
        static_cast<void>(slotWord(index).wakeOne());
        return published;
    }

    std::uint32_t ListenerOwner::rejectRequested(const ConnectRejectReason reason) noexcept
    {
        std::uint32_t rejected = 0U;
        for (std::uint32_t index = 0U; index < ListenerSlotCount; ++index)
        {
            const std::uint32_t observed = slot(index).word.value.load(std::memory_order_acquire);
            ListenerRequest ignored{};
            if (beginServe(index, observed, ignored))
            {
                static_cast<void>(finishServe(index, observed, reason, 0U));
                ++rejected;
            }
        }
        return rejected;
    }

    Clock::time_point ListenerOwner::probeAndReclaim(const Clock::time_point now) noexcept
    {
        if ((watched_ == 0U) || (now < nextProbe_))
        {
            return nextProbe_;
        }
        for (std::uint32_t index = 0U; index < ListenerSlotCount; ++index)
        {
            const std::uint64_t bit = std::uint64_t{1U} << index;
            if ((watched_ & bit) == 0U)
            {
                continue;
            }
            const std::uint32_t observed = slot(index).word.value.load(std::memory_order_acquire);
            if (slotState(observed) == SlotFree)
            {
                watched_ &= ~bit;
                continue;
            }
            // The claimant takes its token before it claims and releases it after its last wait, so a free token
            // means nobody uses the slot or sleeps on its word (on Windows, see livenessTokenFree).
            if (livenessTokenFree(memory_, claimantRole(index)) && reclaim(index, observed))
            {
                watched_ &= ~bit;
            }
        }
        nextProbe_ = (watched_ == 0U) ? Clock::time_point::max() : (now + probePeriod_);
        return nextProbe_;
    }

    Clock::time_point ListenerOwner::nextProbe() const noexcept
    {
        return nextProbe_;
    }

    bool ListenerOwner::reclaim(const std::uint32_t index, const std::uint32_t observed) noexcept
    {
        thread::SharedWaitWord& word = slot(index).word;
        const std::uint32_t sequence = slotSequence(observed);
        std::uint32_t expected = observed;
        if (!word.value.compare_exchange_strong(expected, listenerSlotWord(sequence, ListenerSlotState::Revoked),
                                                std::memory_order_acq_rel))
        {
            return false;
        }
        // On Windows a live claimant whose mutex refuses this process looks free and may sleep here. The wake reaches
        // it only while it is still counted, so it comes before the reset; the claimant then fails at once, and its
        // wait never takes the count below 0. A failed wake leaves it to its deadline.
        static_cast<void>(slotWord(index).wakeOne());
        // On Windows a claimant that died asleep is still counted and would make the next sleeper fail.
        word.sleepers.store(0U, std::memory_order_seq_cst);
        word.value.store(listenerSlotWord(nextSlotSequence(sequence), ListenerSlotState::Free),
                         std::memory_order_release);
        return true;
    }

    void ListenerOwner::teardown() noexcept
    {
        if (tornDown_)
        {
            return;
        }
        tornDown_ = true;
        std::uint64_t nonce = 0U;
        std::memcpy(&nonce, &header().object.fields.nonce, sizeof(nonce));
        // Another nonce means that a newer server took the object over, so magic and the name are its own. That needs
        // a free owner token while this one exists: on Windows, a teardown on another thread after the owning thread
        // exited and abandoned the mutex.
        if (nonce == nonce_)
        {
            header().object.magic.store(0U, std::memory_order_release);
            // A creating handle removes its own name; a takeover handle does not own the name and removes it too.
            memory_.unlinkName();
        }
        ownerToken_.reset();
    }

    // ---------------------------------------------------------------------------------------------------------------
    // ListenerClient

    ListenerClient ListenerClient::open(const char* const endpoint, const Clock::time_point deadline,
                                        const mpcabi::os::ObjectAccess& access)
    {
        const ObjectName name = listenerObjectName(endpoint);
        ObjectName endpointName{};
        static_cast<void>(endpointName.append(endpoint));
        mpcabi::os::SharedMemoryOptions options = listenerOptions(access);
        options.preallocate = false;
        std::chrono::milliseconds backoff{1};
        std::string failure;
        for (;;)
        {
            // Every open or validation failure is retried until the deadline: the server may be creating the object,
            // applying its mode or taking it over.
            try
            {
                mpcabi::os::SharedMemory memory =
                    mpcabi::os::SharedMemory::openExisting(name.c_str(), ListenerBytes, options);
                std::uint64_t nonce = 0U;
                const HeaderCheck check = checkHeader(memory, nonce, failure);
                if (check == HeaderCheck::Mismatch)
                {
                    fail<TransportError>(LastErrorCode::ProtocolMismatch,
                                         std::string{"listener "} + name.c_str() + ": " + failure);
                }
                if (check == HeaderCheck::Valid)
                {
                    auto& header = *static_cast<ListenerHeader*>(memory.data());
                    thread::SharedWaitWordRef doorbell{
                        header.doorbell.word,         listenerWordName(endpoint, nonce).c_str(), DoorbellRole,
                        thread::WaitWordSide::Opener, thread::WakeMode::SingleSleeper,           access};
                    return ListenerClient{endpointName, std::move(memory), nonce, std::move(doorbell), access};
                }
            }
            catch (const mpcabi::os::Error& error)
            {
                failure = error.what();
            }
            if (Clock::now() >= deadline)
            {
                fail<TransportError>(LastErrorCode::Timeout, std::string{"no listener of endpoint "} + endpoint +
                                                                 " answered within the handshake timeout: " + failure);
            }
            backOff(backoff, deadline);
        }
    }

    ListenerClient::ListenerClient(const ObjectName& endpoint, mpcabi::os::SharedMemory&& memory,
                                   const std::uint64_t nonce, thread::SharedWaitWordRef&& doorbell,
                                   const mpcabi::os::ObjectAccess& access) noexcept
        : memory_{std::move(memory)}, endpoint_{endpoint}, access_{access}, nonce_{nonce},
          doorbell_{std::move(doorbell)}, slotWord_{}, token_{}, slot_{0U}, sequence_{0U}, stage_{Stage::None}
    {
    }

    ListenerClient::ListenerClient(ListenerClient&& other) noexcept
        : memory_{std::move(other.memory_)}, endpoint_{other.endpoint_}, access_{other.access_}, nonce_{other.nonce_},
          doorbell_{std::move(other.doorbell_)}, slotWord_{std::move(other.slotWord_)}, token_{std::move(other.token_)},
          slot_{other.slot_}, sequence_{other.sequence_}, stage_{other.stage_}
    {
        other.doorbell_.reset();
        other.slotWord_.reset();
        other.stage_ = Stage::None;
    }

    ListenerClient::~ListenerClient() noexcept
    {
        giveBack();
    }

    std::uint64_t ListenerClient::nonce() const noexcept
    {
        return nonce_;
    }

    std::uint32_t ListenerClient::slotIndex() const noexcept
    {
        return slot_;
    }

    bool ListenerClient::holdsSlot() const noexcept
    {
        return stage_ != Stage::None;
    }

    bool ListenerClient::restarted() noexcept
    {
        const bool published = header().object.magic.load(std::memory_order_acquire) == ObjectMagic;
        std::uint64_t nonce = 0U;
        std::memcpy(&nonce, &header().object.fields.nonce, sizeof(nonce));
        return (!published) || (nonce != nonce_);
    }

    ListenerHeader& ListenerClient::header() noexcept
    {
        return *static_cast<ListenerHeader*>(memory_.data());
    }

    mpcabi::os::SharedMemory& ListenerClient::memory() noexcept
    {
        return memory_;
    }

    ListenerSlot& ListenerClient::claimedSlot() noexcept
    {
        return listenerSlotAt(memory_.data(), slot_);
    }

    bool ListenerClient::ringDoorbell() noexcept
    {
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access): set until the accept, which follows the last ring
        thread::SharedWaitWordRef& doorbell = *doorbell_;
        doorbell.value().fetch_add(1U, std::memory_order_acq_rel);
        return doorbell.wakeOne();
    }

    std::uint32_t ListenerClient::claim()
    {
        if (stage_ != Stage::None)
        {
            fail<RpcError>(LastErrorCode::RuntimeError, "this connect already holds a listener slot");
        }
        for (std::uint32_t index = 0U; index < ListenerSlotCount; ++index)
        {
            ListenerSlot& slot = listenerSlotAt(memory_.data(), index);
            std::uint32_t observed = slot.word.value.load(std::memory_order_acquire);
            if (slotState(observed) != SlotFree)
            {
                continue;
            }
            // The token comes first, so the accept thread never sees a claim whose token is free.
            ForkGuardedToken token{};
            try
            {
                token = ForkGuardedToken{memory_, claimantRole(index), access_};
            }
            catch (const mpcabi::os::Error&)
            {
                continue;
            }
            const std::uint32_t sequence = nextSlotSequence(slotSequence(observed));
            if (!slot.word.value.compare_exchange_strong(
                    observed, listenerSlotWord(sequence, ListenerSlotState::Claimed), std::memory_order_acq_rel))
            {
                continue;
            }
            token_ = std::move(token);
            slot_ = index;
            sequence_ = sequence;
            stage_ = Stage::Claimed;
            // The accept thread watches the slot from now on, even if this client dies before requesting.
            if (!ringDoorbell())
            {
                giveBack();
                fail<RpcError>(LastErrorCode::OsError,
                               std::string{"ringing the listener of endpoint "} + endpoint_.c_str() + " failed");
            }
            return index;
        }
        // The accept thread probes the busy slots when it wakes, so slots of dead claimants come back.
        static_cast<void>(ringDoorbell());
        fail<RpcError>(LastErrorCode::Exhausted, "all " + text(ListenerSlotCount) + " listener slots of endpoint " +
                                                     endpoint_.c_str() + " are busy; retry");
    }

    bool ListenerClient::confirmClaim()
    {
        if (stage_ != Stage::Claimed)
        {
            fail<RpcError>(LastErrorCode::RuntimeError, "no claimed listener slot to confirm");
        }
        ListenerSlot& slot = claimedSlot();
        bool opened = false;
        std::string openFailure;
        try
        {
            slotWord_.emplace(slot.word, listenerWordName(endpoint_.c_str(), nonce_).c_str(), claimantRole(slot_),
                              thread::WaitWordSide::Opener, thread::WakeMode::SingleSleeper, access_);
            opened = true;
        }
        catch (const mpcabi::os::Error& error)
        {
            openFailure = error.what();
        }
        // Checked whether or not the word opened: on Windows the events of the nonce read at open() are usually gone
        // once another server took over, and the connect then starts over instead of failing.
        if (restarted())
        {
            giveBack();
            return false;
        }
        if (!opened)
        {
            giveBack();
            fail<RpcError>(LastErrorCode::OsError, std::string{"cannot open the listener slot word of endpoint "} +
                                                       endpoint_.c_str() + ": " + openFailure);
        }
        return true;
    }

    void ListenerClient::request(const ProcessRecord& client, const std::uint32_t clientStackBound)
    {
        if ((stage_ != Stage::Claimed) || (!slotWord_.has_value()))
        {
            fail<RpcError>(LastErrorCode::RuntimeError, "no confirmed listener claim to request on");
        }
        ListenerSlot& slot = claimedSlot();
        const ListenerRequest request{client, clientStackBound, 0U};
        std::memcpy(&slot.request, &request, sizeof(request));
        std::uint32_t claimed = listenerSlotWord(sequence_, ListenerSlotState::Claimed);
        if (!slot.word.value.compare_exchange_strong(claimed, listenerSlotWord(sequence_, ListenerSlotState::Requested),
                                                     std::memory_order_acq_rel))
        {
            // A takeover revoked the claim: the word is not this client's any more, so it is left alone.
            releaseClaim();
            fail<TransportError>(LastErrorCode::Timeout, std::string{"the listener slot of endpoint "} +
                                                             endpoint_.c_str() + " was reclaimed while connecting");
        }
        stage_ = Stage::Requested;
        if (!ringDoorbell())
        {
            giveBack();
            fail<RpcError>(LastErrorCode::OsError,
                           std::string{"ringing the listener of endpoint "} + endpoint_.c_str() + " failed");
        }
    }

    void ListenerClient::waitForResult(const Clock::time_point deadline)
    {
        if ((stage_ != Stage::Requested) || (!slotWord_.has_value()))
        {
            fail<RpcError>(LastErrorCode::RuntimeError, "no pending connect request to wait for");
        }
        ListenerSlot& slot = claimedSlot();
        bool waitFailed = false;
        for (;;)
        {
            const std::uint32_t seen = slot.word.value.load(std::memory_order_acquire);
            const bool mine = slotSequence(seen) == sequence_;
            const std::uint32_t state = slotState(seen);
            if (mine && ((state == SlotRequested) || (state == SlotCreating)))
            {
                if (waitFailed || (Clock::now() >= deadline))
                {
                    std::uint32_t expected = seen;
                    const std::uint32_t cancelled = listenerSlotWord(sequence_, ListenerSlotState::Cancelled);
                    if (slot.word.value.compare_exchange_strong(expected, cancelled, std::memory_order_acq_rel))
                    {
                        finishCancel(cancelled);
                        if (waitFailed)
                        {
                            fail<RpcError>(LastErrorCode::OsError, std::string{"waiting on the listener of endpoint "} +
                                                                       endpoint_.c_str() + " failed");
                        }
                        fail<TransportError>(LastErrorCode::Timeout,
                                             std::string{"the server of endpoint "} + endpoint_.c_str() +
                                                 " did not answer the connect request within the handshake timeout");
                    }
                    // The server answered meanwhile: classify again.
                    continue;
                }
                if (slotWord_->wait(seen, deadline) == thread::WaitResult::Failed)
                {
                    // A broken word is treated like the deadline: cancel, unless the server answered.
                    waitFailed = true;
                }
                continue;
            }
            if (mine && (state == SlotAccepted))
            {
                stage_ = Stage::Accepted;
                return;
            }
            if (mine && (state == SlotRejected))
            {
                ListenerResult result{};
                std::memcpy(&result, &slot.result, sizeof(result));
                std::uint32_t expected = seen;
                static_cast<void>(slot.word.value.compare_exchange_strong(
                    expected, listenerSlotWord(sequence_, ListenerSlotState::Free), std::memory_order_acq_rel));
                releaseClaim();
                failRejected(result.rejectReason);
            }
            // Free, Claimed, Cancelled, Revoked, another sequence or an unknown state: the slot is no longer this
            // client's. The word is left alone and never retried.
            releaseClaim();
            fail<TransportError>(LastErrorCode::Timeout, std::string{"the listener slot of endpoint "} +
                                                             endpoint_.c_str() + " was reclaimed while connecting");
        }
    }

    bool ListenerClient::cancel() noexcept
    {
        if (stage_ != Stage::Requested)
        {
            return false;
        }
        ListenerSlot& slot = claimedSlot();
        const std::uint32_t cancelled = listenerSlotWord(sequence_, ListenerSlotState::Cancelled);
        for (;;)
        {
            std::uint32_t seen = slot.word.value.load(std::memory_order_acquire);
            const std::uint32_t state = slotState(seen);
            if ((slotSequence(seen) != sequence_) || ((state != SlotRequested) && (state != SlotCreating)))
            {
                return false;
            }
            if (slot.word.value.compare_exchange_strong(seen, cancelled, std::memory_order_acq_rel))
            {
                finishCancel(cancelled);
                return true;
            }
        }
    }

    std::uint32_t ListenerClient::finish() noexcept
    {
        if (stage_ != Stage::Accepted)
        {
            return 0U;
        }
        ListenerSlot& slot = claimedSlot();
        ListenerResult result{};
        std::memcpy(&result, &slot.result, sizeof(result));
        std::uint32_t accepted = listenerSlotWord(sequence_, ListenerSlotState::Accepted);
        static_cast<void>(slot.word.value.compare_exchange_strong(
            accepted, listenerSlotWord(sequence_, ListenerSlotState::Free), std::memory_order_acq_rel));
        releaseClaim();
        doorbell_.reset();
        memory_ = mpcabi::os::SharedMemory{};
        return result.connectionId;
    }

    void ListenerClient::finishCancel(std::uint32_t cancelled) noexcept
    {
        static_cast<void>(ringDoorbell());
        static_cast<void>(claimedSlot().word.value.compare_exchange_strong(
            cancelled, listenerSlotWord(sequence_, ListenerSlotState::Free), std::memory_order_acq_rel));
        releaseClaim();
    }

    void ListenerClient::releaseClaim() noexcept
    {
        // The token goes last: it says that nobody sleeps on the slot word any more.
        slotWord_.reset();
        token_.reset();
        stage_ = Stage::None;
    }

    void ListenerClient::giveBack() noexcept
    {
        if (stage_ == Stage::None)
        {
            return;
        }
        ListenerSlot& slot = claimedSlot();
        for (;;)
        {
            std::uint32_t seen = slot.word.value.load(std::memory_order_acquire);
            if (slotSequence(seen) != sequence_)
            {
                break;
            }
            const std::uint32_t state = slotState(seen);
            if ((state == SlotRequested) || (state == SlotCreating))
            {
                if (slot.word.value.compare_exchange_strong(
                        seen, listenerSlotWord(sequence_, ListenerSlotState::Cancelled), std::memory_order_acq_rel))
                {
                    static_cast<void>(ringDoorbell());
                }
                continue;
            }
            if ((state == SlotClaimed) || (state == SlotAccepted) || (state == SlotRejected) ||
                (state == SlotCancelled))
            {
                if (slot.word.value.compare_exchange_strong(seen, listenerSlotWord(sequence_, ListenerSlotState::Free),
                                                            std::memory_order_acq_rel))
                {
                    break;
                }
                continue;
            }
            // Free, Revoked or unknown: not this client's to change.
            break;
        }
        releaseClaim();
    }

    void ListenerClient::failRejected(const std::uint32_t reason) const
    {
        const std::string server = std::string{"the server of endpoint "} + endpoint_.c_str();
        switch (static_cast<ConnectRejectReason>(reason))
        {
        case ConnectRejectReason::Stopping:
            fail<TransportError>(LastErrorCode::Closed, server + " is stopping");
        case ConnectRejectReason::StackBound:
            fail<TransportError>(LastErrorCode::ProtocolMismatch,
                                 server + " uses a stack size above this client's MPCABI_MAX_STACK_BYTES (" +
                                     text(MaxStackBytes) + ")");
        case ConnectRejectReason::ConnectionLimit:
            fail<RpcError>(LastErrorCode::Exhausted, server + " has no connection ids left");
        case ConnectRejectReason::ThreadStart:
            fail<RpcError>(LastErrorCode::Exhausted, server + " could not start the thread of the connection");
        case ConnectRejectReason::ObjectCreation:
            fail<RpcError>(LastErrorCode::OsError, server + " could not create the control block of the connection");
        case ConnectRejectReason::HandlerRefused:
            fail<RpcError>(LastErrorCode::RuntimeError, server + " refused the connection");
        case ConnectRejectReason::InvalidRequest:
            fail<TransportError>(LastErrorCode::ProtocolMismatch, server + " found the connect request invalid");
        default:
            break;
        }
        fail<TransportError>(LastErrorCode::ProtocolMismatch,
                             server + " sent the unknown reject reason " + text(reason));
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
