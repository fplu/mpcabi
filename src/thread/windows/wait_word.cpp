// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Windows has no cross-process futex, so a word sleeps on named events (wait_word.hpp lists them):
//
// - SingleSleeper: a sleeper counts itself in `sleepers`, re-checks the word and waits on the auto-reset event its
//   handle opened at construction; a waker that finds the sleeper sets that event, which stays set until the
//   sleeper takes it. Counting first lets a second sleeper see the first and fail instead of taking its wake.
// - Broadcast: one auto-reset event cannot wake several sleepers without losing wake-ups, so each wake closes a
//   generation and sets a manual-reset event named after it. A sleeper counts itself in `sleepers`, reads the
//   generation g, creates or opens event "<prefix>g", re-checks the generation and the word, and sleeps on it. A
//   waker that finds sleepers takes g = generation++ and sets event g if it exists. A sleeper that holds event g
//   before the increment sleeps on the very object the waker sets. One that creates it after the waker looked for
//   it re-checks the generation after the object namespace ordered both calls, so it sees the increment and
//   returns at once. Later sleepers use the next name, so a set event never needs a reset. Events live only while
//   a sleeper holds them.
//
// In both modes the waker's fence and load of `sleepers` pair with the sleeper's registration: either the waker
// sees the sleeper, or the sleeper sees the caller's change of the word and does not sleep. A kernel call that
// fails breaks the handle (SharedWaitWordRef::broken()), and the wait or wake reports it.

#include "../../os/windows/kernel_object.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mpcabi/detail/static_string.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/liveness.hpp>
#include <mpcabi/thread/peer_wait.hpp>
#include <mpcabi/thread/wait_word.hpp>
#include <string>
#include <utility>
#include <windows.h>

namespace mpcabi::thread
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        using EventName = mpcabi::detail::StaticString<MAX_PATH>;

        /// Room kept after the generation prefix for the decimal generation.
        constexpr std::size_t GenerationDigits = 10U;

        constexpr DWORD MaxFiniteWaitMilliseconds = INFINITE - 1U;

        /// Milliseconds until `deadline`, rounded up so the sleep never ends before it.
        DWORD remainingMilliseconds(const std::chrono::steady_clock::time_point deadline) noexcept
        {
            const auto now = std::chrono::steady_clock::now();
            if (deadline <= now)
            {
                return 0U;
            }
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
            return (remaining >= static_cast<long long>(MaxFiniteWaitMilliseconds)) ? MaxFiniteWaitMilliseconds
                                                                                    : static_cast<DWORD>(remaining);
        }

        /// Owns a kernel object handle.
        class OwnedHandle final
        {
          public:
            explicit OwnedHandle(HANDLE const handle) noexcept : handle_{handle} {}

            ~OwnedHandle() noexcept
            {
                if (handle_ != nullptr)
                {
                    static_cast<void>(::CloseHandle(handle_));
                }
            }

            OwnedHandle(OwnedHandle&& other) noexcept : handle_{other.handle_}
            {
                other.handle_ = nullptr;
            }

            OwnedHandle(const OwnedHandle&) = delete;
            OwnedHandle& operator=(const OwnedHandle&) = delete;
            OwnedHandle& operator=(OwnedHandle&&) = delete;

            HANDLE get() const noexcept
            {
                return handle_;
            }

          private:
            HANDLE handle_;
        };

        /// Name of the event of a word: "<ns>\<objectName>.<kind><role>", or
        /// "Local\mpcabi.<pid>.<word address>.<kind><role>" for a process-local word.
        EventName wordEventName(const SharedWaitWord& word, const char* const objectName, const std::uint32_t role,
                                const char* const kind, const os::ObjectNamespace objectNamespace)
        {
            EventName name{};
            if (objectName != nullptr)
            {
                name.append(os::native::derivedObjectName(objectNamespace, objectName, kind, role).c_str());
            }
            else
            {
                name.append("Local\\mpcabi.");
                name.appendUnsigned(static_cast<std::uint64_t>(::GetCurrentProcessId()));
                name.appendChar('.');
                name.appendUnsigned(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&word)));
                name.appendChar('.');
                name.append(kind);
                name.appendUnsigned(static_cast<std::uint64_t>(role));
            }
            if (name.truncated())
            {
                throw os::Error{"derived kernel object name is too long"};
            }
            return name;
        }

        [[noreturn]] void throwEventError(const char* const operation, const EventName& name, const DWORD error)
        {
            std::string message =
                std::string{operation} + " " + name.c_str() + " failed with error " + std::to_string(error);
            if (error == ERROR_FILE_NOT_FOUND)
            {
                message += " (no creator handle exists, or it uses another WakeMode)";
            }
            else if (error == ERROR_INVALID_HANDLE)
            {
                message += " (the name belongs to another kind of object)";
            }
            throw os::Error{message};
        }

        /// Creates (Creator) or opens (Opener) the event `name` of a word, asking for `rights` only. A creator
        /// refuses an existing object: another process took the name, or a handle of an earlier word of that name, an
        /// opener's included, is still open.
        OwnedHandle createOrOpenEvent(const EventName& name, const WaitWordSide side, const DWORD rights,
                                      const char* const sddl)
        {
            if (side == WaitWordSide::Opener)
            {
                HANDLE const event = ::OpenEventA(rights, FALSE, name.c_str());
                if (event == nullptr)
                {
                    throwEventError("OpenEventA", name, ::GetLastError());
                }
                return OwnedHandle{event};
            }
            os::native::SecurityAttributes security{sddl};
            HANDLE const event = ::CreateEventExA(security.get(), name.c_str(), 0U, rights);
            if (event == nullptr)
            {
                throwEventError("CreateEventExA", name, ::GetLastError());
            }
            OwnedHandle owned{event};
            if (::GetLastError() == ERROR_ALREADY_EXISTS)
            {
                throw os::Error{std::string{"wait word event "} + name.c_str() + " already exists"};
            }
            return owned;
        }

        /// Security of the Broadcast generation events a handle creates: the anchor's DACL, which the creator set,
        /// so that every process creates them alike. A SingleSleeper handle creates no event after construction.
        os::native::SecurityAttributes generationSecurity(const WakeMode mode, HANDLE const anchor)
        {
            if (mode == WakeMode::Broadcast)
            {
                return os::native::SecurityAttributes::copyDacl(anchor);
            }
            return os::native::SecurityAttributes{static_cast<const char*>(nullptr)};
        }
    } // namespace

    /// Kernel objects of one handle.
    struct WaitWordNative final
    {
        WaitWordNative(const WakeMode wakeMode, OwnedHandle&& object, const EventName& objectName)
            : mode{wakeMode}, event{std::move(object)}, prefix{objectName},
              security{generationSecurity(wakeMode, event.get())}
        {
            prefix.appendChar('.');
        }

        /// Name of the Broadcast event of `generation`.
        EventName generationName(const std::uint32_t generation) const noexcept
        {
            EventName name = prefix;
            name.appendUnsigned(generation);
            return name;
        }

        WakeMode mode;

        /// SingleSleeper: the wake event. Broadcast: the anchor.
        OwnedHandle event;

        /// Broadcast: the anchor name and a dot; generation names append the decimal generation.
        EventName prefix;

        /// Broadcast: the DACL of the generation events this handle creates.
        os::native::SecurityAttributes security;
    };

    /// Outcome of one sleep on a word, optionally together with one more kernel object.
    enum class WordSleepResult
    {
        Woken,
        TimedOut,
        Failed,
        ExtraSignaled,
        ExtraAbandoned
    };

    namespace
    {
        /// Waits on `event`, and on `extra` when it is not null, until one is signaled or `deadline` passes.
        WordSleepResult waitForObjects(HANDLE const event, HANDLE const extra, const bool hasDeadline,
                                       const std::chrono::steady_clock::time_point deadline) noexcept
        {
            const HANDLE handles[2] = {event, extra};
            const DWORD count = (extra == nullptr) ? 1U : 2U;
            for (;;)
            {
                const DWORD status = ::WaitForMultipleObjects(count, handles, FALSE,
                                                              hasDeadline ? remainingMilliseconds(deadline) : INFINITE);
                if (status == WAIT_OBJECT_0)
                {
                    return WordSleepResult::Woken;
                }
                if (status == (WAIT_OBJECT_0 + 1U))
                {
                    return WordSleepResult::ExtraSignaled;
                }
                if (status == (WAIT_ABANDONED_0 + 1U))
                {
                    return WordSleepResult::ExtraAbandoned;
                }
                if (status != WAIT_TIMEOUT)
                {
                    return WordSleepResult::Failed;
                }
                // The wait may end a little before the deadline: sleep again until it really passed.
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    return WordSleepResult::TimedOut;
                }
            }
        }

        /// Takes the calling sleeper out of `sleepers`, never below 0. The owner of a word may store 0 there while a
        /// sleeper it could not see still sleeps; a wrapped count would refuse every later sleeper of the word.
        void leaveSleepers(SharedWaitWord& word) noexcept
        {
            std::uint32_t count = word.sleepers.load(std::memory_order_seq_cst);
            while ((count != 0U) &&
                   (!word.sleepers.compare_exchange_weak(count, count - 1U, std::memory_order_seq_cst)))
            {
            }
        }

        WordSleepResult sleepSingle(SharedWaitWord& word, const WaitWordNative& native, const std::uint32_t seen,
                                    const bool hasDeadline, const std::chrono::steady_clock::time_point deadline,
                                    HANDLE const extra) noexcept
        {
            if (word.sleepers.fetch_add(1U, std::memory_order_seq_cst) != 0U)
            {
                // Another thread sleeps on the word. Sleeping too breaks the SingleSleeper contract: the two would
                // share one wake, and the other one could sleep forever.
                leaveSleepers(word);
                return WordSleepResult::Failed;
            }
            WordSleepResult result = WordSleepResult::Woken;
            if (word.value.load(std::memory_order_seq_cst) == seen)
            {
                result = waitForObjects(native.event.get(), extra, hasDeadline, deadline);
            }
            leaveSleepers(word);
            return result;
        }

        WordSleepResult sleepBroadcast(SharedWaitWord& word, WaitWordNative& native, const std::uint32_t seen,
                                       const bool hasDeadline, const std::chrono::steady_clock::time_point deadline,
                                       HANDLE const extra) noexcept
        {
            word.sleepers.fetch_add(1U, std::memory_order_seq_cst);
            const std::uint32_t generation = word.generation.load(std::memory_order_seq_cst);
            const EventName name = native.generationName(generation);
            // Creates the event of this generation, or opens it when another sleeper did, only to wait on it.
            HANDLE const event =
                ::CreateEventExA(native.security.get(), name.c_str(), CREATE_EVENT_MANUAL_RESET, SYNCHRONIZE);
            WordSleepResult result = WordSleepResult::Failed;
            if (event != nullptr)
            {
                result = WordSleepResult::Woken;
                if ((word.generation.load(std::memory_order_seq_cst) == generation) &&
                    (word.value.load(std::memory_order_seq_cst) == seen))
                {
                    result = waitForObjects(event, extra, hasDeadline, deadline);
                }
                static_cast<void>(::CloseHandle(event));
            }
            word.sleepers.fetch_sub(1U, std::memory_order_seq_cst);
            return result;
        }

        /// Pairs with a sleeper's registration in `sleepers`: either this load sees the sleeper, or the sleeper sees
        /// the caller's change of the word and does not sleep.
        bool hasSleepers(const SharedWaitWord& word) noexcept
        {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            return word.sleepers.load(std::memory_order_seq_cst) != 0U;
        }

        bool wakeSingle(const SharedWaitWord& word, const WaitWordNative& native) noexcept
        {
            return (!hasSleepers(word)) || (::SetEvent(native.event.get()) != FALSE);
        }

        bool wakeBroadcast(SharedWaitWord& word, const WaitWordNative& native) noexcept
        {
            if (!hasSleepers(word))
            {
                return true;
            }
            const std::uint32_t generation = word.generation.fetch_add(1U, std::memory_order_seq_cst);
            const EventName name = native.generationName(generation);
            HANDLE const event = ::OpenEventA(EVENT_MODIFY_STATE, FALSE, name.c_str());
            if (event == nullptr)
            {
                // No sleeper holds the event of this generation; one that creates it later sees the new generation.
                return ::GetLastError() == ERROR_FILE_NOT_FOUND;
            }
            const bool set = ::SetEvent(event) != FALSE;
            static_cast<void>(::CloseHandle(event));
            return set;
        }
    } // namespace

    /// Internals shared with waitForDoorbellOrPeer.
    struct SharedWaitWordAccess final
    {
        static WordSleepResult sleep(SharedWaitWordRef& ref, const std::uint32_t seen, const bool hasDeadline,
                                     const std::chrono::steady_clock::time_point deadline, HANDLE const extra) noexcept
        {
            if (ref.broken_.load(std::memory_order_acquire))
            {
                return WordSleepResult::Failed;
            }
            auto& native = *static_cast<WaitWordNative*>(ref.native_);
            const WordSleepResult result = (native.mode == WakeMode::SingleSleeper)
                                               ? sleepSingle(*ref.word_, native, seen, hasDeadline, deadline, extra)
                                               : sleepBroadcast(*ref.word_, native, seen, hasDeadline, deadline, extra);
            if (result == WordSleepResult::Failed)
            {
                ref.broken_.store(true, std::memory_order_release);
            }
            return result;
        }

        static bool wake(SharedWaitWordRef& ref) noexcept
        {
            const auto& native = *static_cast<const WaitWordNative*>(ref.native_);
            const bool woken = (native.mode == WakeMode::SingleSleeper) ? wakeSingle(*ref.word_, native)
                                                                        : wakeBroadcast(*ref.word_, native);
            if (!woken)
            {
                ref.broken_.store(true, std::memory_order_release);
            }
            return woken;
        }
    };

    SharedWaitWordRef::SharedWaitWordRef(SharedWaitWord& word, const char* const objectName, const std::uint32_t role,
                                         const WaitWordSide side, const WakeMode mode, const os::ObjectAccess& access)
        : word_{&word}, native_{nullptr}, broken_{false}
    {
        const bool single = mode == WakeMode::SingleSleeper;
        const EventName name = wordEventName(word, objectName, role, single ? "ws" : "wb", access.objectNamespace);
        if ((!single) && ((name.size() + 1U + GenerationDigits) > os::native::MaxKernelObjectNameLength))
        {
            throw os::Error{"derived kernel object name is too long"};
        }
        // A SingleSleeper handle sleeps on its event and sets it; a Broadcast handle only copies the anchor's DACL.
        OwnedHandle event = createOrOpenEvent(name, side, single ? os::native::EventAccess : READ_CONTROL,
                                              access.windowsSecurityDescriptor);
        native_ = new WaitWordNative{mode, std::move(event), name};
    }

    SharedWaitWordRef::~SharedWaitWordRef() noexcept
    {
        delete static_cast<WaitWordNative*>(native_);
    }

    SharedWaitWordRef::SharedWaitWordRef(SharedWaitWordRef&& other) noexcept
        : word_{other.word_}, native_{other.native_}, broken_{other.broken_.load(std::memory_order_relaxed)}
    {
        other.native_ = nullptr;
    }

    SharedWaitWordRef& SharedWaitWordRef::operator=(SharedWaitWordRef&& other) noexcept
    {
        if (this != &other)
        {
            delete static_cast<WaitWordNative*>(native_);
            word_ = other.word_;
            native_ = other.native_;
            broken_.store(other.broken_.load(std::memory_order_relaxed), std::memory_order_relaxed);
            other.native_ = nullptr;
        }
        return *this;
    }

    WaitResult SharedWaitWordRef::wait(const std::uint32_t seen) noexcept
    {
        const WordSleepResult result =
            SharedWaitWordAccess::sleep(*this, seen, false, std::chrono::steady_clock::time_point::max(), nullptr);
        return (result == WordSleepResult::Failed) ? WaitResult::Failed : WaitResult::Woken;
    }

    WaitResult SharedWaitWordRef::wait(const std::uint32_t seen,
                                       const std::chrono::steady_clock::time_point deadline) noexcept
    {
        switch (SharedWaitWordAccess::sleep(*this, seen, true, deadline, nullptr))
        {
        case WordSleepResult::TimedOut:
            return WaitResult::TimedOut;
        case WordSleepResult::Failed:
            return WaitResult::Failed;
        case WordSleepResult::Woken:
        case WordSleepResult::ExtraSignaled:
        case WordSleepResult::ExtraAbandoned:
            break;
        }
        return WaitResult::Woken;
    }

    bool SharedWaitWordRef::wakeOne() noexcept
    {
        return SharedWaitWordAccess::wake(*this);
    }

    bool SharedWaitWordRef::wakeAll() noexcept
    {
        return SharedWaitWordAccess::wake(*this);
    }

    PeerWaitResult waitForDoorbellOrPeer(SharedWaitWordRef& doorbell, const std::uint32_t seen, os::PeerWatch& peer,
                                         const std::chrono::milliseconds period) noexcept
    {
        static_cast<void>(period);
        HANDLE const peerMutex = static_cast<HANDLE>(peer.waitHandle());
        if (peerMutex == nullptr)
        {
            return PeerWaitResult::PeerDied;
        }
        // A SingleSleeper doorbell sleeps on the event its handle opened at construction: no kernel object is
        // created or opened here.
        switch (
            SharedWaitWordAccess::sleep(doorbell, seen, false, std::chrono::steady_clock::time_point::max(), peerMutex))
        {
        case WordSleepResult::ExtraSignaled:
        case WordSleepResult::ExtraAbandoned:
            // The wait acquired the peer's released or abandoned liveness mutex.
            static_cast<void>(::ReleaseMutex(peerMutex));
            return PeerWaitResult::PeerDied;
        case WordSleepResult::Failed:
            return PeerWaitResult::Failed;
        case WordSleepResult::Woken:
        case WordSleepResult::TimedOut:
            break;
        }
        return PeerWaitResult::Signaled;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::thread
