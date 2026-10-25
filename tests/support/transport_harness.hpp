// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Helpers of the transport tests: unique endpoint names, bounded polling, worker threads that report failures instead
// of calling EXPECT, captured failures, scoped test hooks, stalled listener starts, accepts and responder starts,
// listener mappings, stale listener objects, threads that hold claimant and other liveness tokens, servers and
// clients whose handlers map request names to test functions, typed calls and callbacks, servers and clients that
// release themselves, a connect by hand, gates, kept server connections, the stack size of the calling thread, and
// what the transport peer program and its tests share.

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/os/liveness.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/connection.hpp>
#include <mpcabi/rpc/detail/library_thread.hpp>
#include <mpcabi/rpc/detail/listener.hpp>
#include <mpcabi/rpc/detail/names.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/detail/settings.hpp>
#include <mpcabi/rpc/detail/shared_layout.hpp>
#include <mpcabi/rpc/detail/test_hooks.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <mpcabi/thread/wait_word.hpp>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace mpcabi::test
{

    /// Endpoint name unique to this process and call: "<prefix>_<pid>_<counter>_<clock>". With a `prefix` of at most 60
    /// characters from [A-Za-z0-9._-], the result has at most 92 characters.
    inline std::string uniqueEndpoint(const char* const prefix)
    {
        static std::atomic<std::uint32_t> counter{0U};
        const auto clock = static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count());
        return std::string{prefix} + "_" + std::to_string(mpcabi::os::currentProcessIdentity().processId) + "_" +
               std::to_string(counter.fetch_add(1U) + 1U) + "_" + std::to_string(clock % 1000000000ULL);
    }

    /// Polls `predicate` every 5 ms until it returns true or `timeout` passes. Returns its last result.
    template <typename TPredicate>
    bool waitUntil(const TPredicate& predicate, const std::chrono::milliseconds timeout)
    {
        const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + timeout;
        while (!predicate())
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                return predicate();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        return true;
    }

    /// Fails the test, naming `what`, unless `predicate` turns true within `timeout`.
    template <typename TPredicate>
    void expectWithin(const TPredicate& predicate, const std::chrono::milliseconds timeout, const std::string& what)
    {
        if (!waitUntil(predicate, timeout))
        {
            throw std::runtime_error{what + " did not happen within " + std::to_string(timeout.count()) + " ms"};
        }
    }

    /// Stack reserved for the calling thread, in bytes; 0 when the OS cannot tell.
    inline std::size_t currentThreadStackBytes() noexcept
    {
#if defined(_WIN32)
        using GetCurrentThreadStackLimitsFunction = VOID(WINAPI*)(PULONG_PTR, PULONG_PTR);
        const HMODULE kernelBase = ::GetModuleHandleA("KernelBase.dll");
        if (kernelBase == nullptr)
        {
            return 0U;
        }
        // Through void (*)(), which Clang's -Wcast-function-type-mismatch accepts as a generic function type.
        const auto getLimits = reinterpret_cast<GetCurrentThreadStackLimitsFunction>(
            reinterpret_cast<void (*)()>(::GetProcAddress(kernelBase, "GetCurrentThreadStackLimits")));
        if (getLimits == nullptr)
        {
            return 0U;
        }
        ULONG_PTR low = 0U;
        ULONG_PTR high = 0U;
        getLimits(&low, &high);
        return static_cast<std::size_t>(high - low);
#else
        pthread_attr_t attributes;
        if (::pthread_getattr_np(::pthread_self(), &attributes) != 0)
        {
            return 0U;
        }
        std::size_t bytes = 0U;
        const int result = ::pthread_attr_getstacksize(&attributes, &bytes);
        static_cast<void>(::pthread_attr_destroy(&attributes));
        return (result == 0) ? bytes : 0U;
#endif
    }

    /// Worker threads of one test. A failed EXPECT throws, and an exception that leaves a thread terminates the test
    /// binary, so workers never call EXPECT: they report through check() or fail(), and an exception that escapes a
    /// worker is recorded the same way. The destructor joins every worker; call joinAll() before asserting.
    class ThreadGroup final
    {
      public:
        ThreadGroup() = default;

        ~ThreadGroup() noexcept
        {
            joinAll();
        }

        ThreadGroup(const ThreadGroup&) = delete;
        ThreadGroup& operator=(const ThreadGroup&) = delete;

        /// Runs `body` on a new thread. Call it from the thread that owns the group.
        template <typename TBody>
        void spawn(const TBody& body)
        {
            threads_.emplace_back(
                [this, body]() mutable
                {
                    try
                    {
                        body();
                    }
                    catch (const std::exception& exception)
                    {
                        fail(std::string{"worker threw: "} + exception.what());
                    }
                    catch (...)
                    {
                        fail("worker threw an exception that is not a std::exception");
                    }
                });
        }

        /// Records a failure when `condition` is false. Thread-safe.
        void check(const bool condition, const char* const what)
        {
            if (!condition)
            {
                fail(what);
            }
        }

        /// Records a failure and keeps the text of the first one. Thread-safe.
        void fail(const std::string& text)
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            ++failures_;
            if (firstFailure_.empty())
            {
                firstFailure_ = text;
            }
        }

        /// Joins every worker started so far.
        void joinAll() noexcept
        {
            for (std::thread& thread : threads_)
            {
                if (thread.joinable())
                {
                    thread.join();
                }
            }
            threads_.clear();
        }

        std::size_t failureCount() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return failures_;
        }

        std::string firstFailure() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return firstFailure_;
        }

      private:
        mutable std::mutex mutex_;
        std::vector<std::thread> threads_;
        std::size_t failures_ = 0U;
        std::string firstFailure_;
    };

    /// Fails the test with the first recorded text when a worker of `group` failed. Call it after joinAll().
    inline void expectNoWorkerFailure(const ThreadGroup& group)
    {
        if (group.failureCount() != 0U)
        {
            throw std::runtime_error{std::to_string(group.failureCount()) +
                                     " worker failure(s), first: " + group.firstFailure()};
        }
    }

    /// What an action threw.
    struct Thrown final
    {
        /// One of the Threw... values.
        int kind;
        int code;
        std::string message;
    };

    constexpr int ThrewNothing = 0;
    constexpr int ThrewRpcError = 1;
    constexpr int ThrewTransportError = 2;
    constexpr int ThrewRemoteError = 3;
    constexpr int ThrewOtherException = 4;

    /// Runs `action` and reports what it threw, by the most derived of the rpc error classes.
    template <typename TAction>
    Thrown thrownBy(TAction action)
    {
        // The result is set in the handlers: no statement may follow a call that always throws (MSVC C4702).
        Thrown result{ThrewNothing, -1, std::string{}};
        try
        {
            action();
        }
        catch (const mpcabi::rpc::TransportError& error)
        {
            result = Thrown{ThrewTransportError, static_cast<int>(error.code()), error.what()};
        }
        catch (const mpcabi::rpc::RemoteError& error)
        {
            result = Thrown{ThrewRemoteError, static_cast<int>(error.code()), error.what()};
        }
        catch (const mpcabi::rpc::RpcError& error)
        {
            result = Thrown{ThrewRpcError, static_cast<int>(error.code()), error.what()};
        }
        catch (const std::exception& error)
        {
            result = Thrown{ThrewOtherException, -1, error.what()};
        }
        return result;
    }

    /// Fails the test, naming `what` and the outcome, unless `thrown` has the kind and code and its message contains
    /// every one of `parts`.
    inline void expectFailure(const Thrown& thrown, const int kind, const mpcabi::detail::LastErrorCode code,
                              const std::vector<std::string>& parts, const std::string& what)
    {
        bool matches = (thrown.kind == kind) && (thrown.code == static_cast<int>(code));
        for (const std::string& part : parts)
        {
            matches = matches && (thrown.message.find(part) != std::string::npos);
        }
        if (!matches)
        {
            throw std::runtime_error{what + ": got kind " + std::to_string(thrown.kind) + ", code " +
                                     std::to_string(thrown.code) + ", message \"" + thrown.message + "\""};
        }
    }

    /// Fails the test, naming `what` and the exception, when `thrown` holds one.
    inline void expectNothingThrown(const Thrown& thrown, const std::string& what)
    {
        if (thrown.kind != ThrewNothing)
        {
            throw std::runtime_error{what + ": threw kind " + std::to_string(thrown.kind) + ", code " +
                                     std::to_string(thrown.code) + ", message \"" + thrown.message + "\""};
        }
    }

    /// Sets one of the transport's TestHooks for its lifetime and restores the previous value when destroyed, so a
    /// failing test leaves no hook behind for the next one.
    template <typename THook>
    class ScopedTestHook final
    {
      public:
        ScopedTestHook(std::atomic<THook>& hook, const THook value) noexcept
            : hook_{hook}, previous_{hook.exchange(value)}
        {
        }

        ~ScopedTestHook() noexcept
        {
            hook_.store(previous_);
        }

        ScopedTestHook(const ScopedTestHook&) = delete;
        ScopedTestHook& operator=(const ScopedTestHook&) = delete;

      private:
        std::atomic<THook>& hook_;
        THook previous_;
    };

    /// State of stallListenerStartOnce: 0 armed, 1 a start is stalled, 2 released.
    inline std::atomic<int> gListenerStall{0};

    /// A listener start hook: stalls the first start that reaches it until the test releases it (10 s at most), and
    /// lets every later start pass.
    inline void stallListenerStartOnce(const char*) noexcept
    {
        int armed = 0;
        if (!gListenerStall.compare_exchange_strong(armed, 1))
        {
            return;
        }
        const std::chrono::steady_clock::time_point limit = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while ((gListenerStall.load() != 2) && (std::chrono::steady_clock::now() < limit))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }

    /// Arms stallListenerStartOnce, and releases the stalled start at the latest when destroyed, so that a failed
    /// check never leaves a start stalled. Declare it after the threads it may stall, so it goes first.
    class ListenerStall final
    {
      public:
        ListenerStall() noexcept
        {
            gListenerStall.store(0);
        }

        ~ListenerStall() noexcept
        {
            release();
        }

        ListenerStall(const ListenerStall&) = delete;
        ListenerStall& operator=(const ListenerStall&) = delete;

        /// Waits at most 5 s until a start is stalled. Returns whether one is.
        bool waitStalled() const
        {
            return waitUntil([] { return gListenerStall.load() == 1; }, std::chrono::seconds{5});
        }

        void release() noexcept
        {
            gListenerStall.store(2);
        }
    };

    /// State of AcceptStall: 0 armed, 1 an accept is stalled, 2 released.
    inline std::atomic<int> gAcceptStall{2};

    /// A beforeAcceptPublished hook: while AcceptStall is armed, stalls the first accept that reaches it until the test
    /// releases it (10 s at most), and lets every later accept pass.
    inline void stallAcceptOnce(std::uint32_t) noexcept
    {
        int armed = 0;
        if (!gAcceptStall.compare_exchange_strong(armed, 1))
        {
            return;
        }
        const std::chrono::steady_clock::time_point limit = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while ((gAcceptStall.load() != 2) && (std::chrono::steady_clock::now() < limit))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }

    /// Stalls the first accept on the accept thread once its connection exists and its watcher N runs, before
    /// Accepted is published (TestHooks::beforeAcceptPublished), and releases it at the latest when destroyed. Declare
    /// it after the server and the threads it may stall, so it goes first.
    class AcceptStall final
    {
      public:
        AcceptStall() noexcept : hook_{mpcabi::rpc::detail::TestHooks::beforeAcceptPublished, &stallAcceptOnce}
        {
            gAcceptStall.store(0);
        }

        ~AcceptStall() noexcept
        {
            release();
        }

        AcceptStall(const AcceptStall&) = delete;
        AcceptStall& operator=(const AcceptStall&) = delete;

        /// Waits at most 5 s until an accept is stalled. Returns whether one is.
        bool waitStalled() const
        {
            return waitUntil([] { return gAcceptStall.load() == 1; }, std::chrono::seconds{5});
        }

        void release() noexcept
        {
            gAcceptStall.store(2);
        }

      private:
        ScopedTestHook<mpcabi::rpc::detail::TestHooks::BeforeAcceptPublished> hook_;
    };

    /// State of ResponderStall: 0 armed, 1 a responder start is stalled, 2 released.
    inline std::atomic<int> gResponderStall{2};

    /// A beforeResponderStart hook: while ResponderStall is armed, stalls the first responder start that reaches it
    /// until the test releases it (10 s at most), and lets every start pass.
    inline bool stallResponderStartOnce(mpcabi::rpc::detail::LibraryRole) noexcept
    {
        int armed = 0;
        if (gResponderStall.compare_exchange_strong(armed, 1))
        {
            const std::chrono::steady_clock::time_point limit =
                std::chrono::steady_clock::now() + std::chrono::seconds{10};
            while ((gResponderStall.load() != 2) && (std::chrono::steady_clock::now() < limit))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
        }
        return true;
    }

    /// Stalls the watcher of a connection in the first responder start (TestHooks::beforeResponderStart), so the
    /// link request it claimed and the ones after it wait, and releases it at the latest when destroyed. Declare it
    /// after the server and the threads it may stall, so it goes first.
    class ResponderStall final
    {
      public:
        ResponderStall() noexcept
            : hook_{mpcabi::rpc::detail::TestHooks::beforeResponderStart, &stallResponderStartOnce}
        {
            gResponderStall.store(0);
        }

        ~ResponderStall() noexcept
        {
            release();
        }

        ResponderStall(const ResponderStall&) = delete;
        ResponderStall& operator=(const ResponderStall&) = delete;

        /// Waits at most 5 s until a responder start is stalled. Returns whether one is.
        bool waitStalled() const
        {
            return waitUntil([] { return gResponderStall.load() == 1; }, std::chrono::seconds{5});
        }

        void release() noexcept
        {
            gResponderStall.store(2);
        }

      private:
        ScopedTestHook<mpcabi::rpc::detail::TestHooks::BeforeResponderStart> hook_;
    };

    /// Maps the listener of `endpoint` as a client does, keeping the descriptor that claimant tokens lock (Linux).
    inline mpcabi::os::SharedMemory mapListener(const std::string& endpoint)
    {
        mpcabi::os::SharedMemoryOptions options{};
        options.preallocate = false;
        options.keepDescriptor = true;
        return mpcabi::os::SharedMemory::openExisting(mpcabi::rpc::detail::listenerObjectName(endpoint.c_str()).c_str(),
                                                      options);
    }

    /// The indexes of every listener slot.
    inline std::vector<std::uint32_t> everyListenerSlot()
    {
        std::vector<std::uint32_t> slots(mpcabi::rpc::detail::ListenerSlotCount);
        for (std::uint32_t slot = 0U; slot < mpcabi::rpc::detail::ListenerSlotCount; ++slot)
        {
            slots[slot] = slot;
        }
        return slots;
    }

    /// Slots of the listener that `listener` maps whose word holds `state`.
    inline std::uint32_t listenerSlotsIn(mpcabi::os::SharedMemory& listener,
                                         const mpcabi::rpc::detail::ListenerSlotState state)
    {
        namespace rd = mpcabi::rpc::detail;
        std::uint32_t count = 0U;
        for (std::uint32_t index = 0U; index < rd::ListenerSlotCount; ++index)
        {
            const std::uint32_t word = rd::listenerSlotAt(listener.data(), index).word.value.load();
            if (rd::slotState(word) == static_cast<std::uint32_t>(state))
            {
                ++count;
            }
        }
        return count;
    }

    /// Creates "<endpoint>.l" as a server of an earlier incarnation left it: published with `nonce`, every slot Free
    /// with the sequence of that nonce, and nobody holding its liveness tokens. The handle owns the name and keeps its
    /// descriptor; declare it before any server of the endpoint, so that it is destroyed last.
    inline mpcabi::os::SharedMemory createStaleListener(const std::string& endpoint, const std::uint64_t nonce,
                                                        const std::uint32_t posixMode = 0600U)
    {
        namespace rd = mpcabi::rpc::detail;
        mpcabi::os::SharedMemoryOptions options{};
        options.keepDescriptor = true;
        options.access.posixMode = posixMode;
        mpcabi::os::SharedMemory memory = mpcabi::os::SharedMemory::createNew(
            rd::listenerObjectName(endpoint.c_str()).c_str(), rd::ListenerBytes, options);
        auto& header = *static_cast<rd::ListenerHeader*>(memory.data());
        const rd::ObjectFields object{static_cast<std::uint32_t>(rd::ObjectKind::Listener),
                                      mpcabi::ProtocolVersion,
                                      rd::TransportAbiMarker,
                                      static_cast<std::uint32_t>(sizeof(rd::ListenerHeader)),
                                      rd::ListenerBytes,
                                      nonce,
                                      0U,
                                      0U,
                                      0U};
        std::memcpy(&header.object.fields, &object, sizeof(object));
        const rd::ListenerFields fields{
            rd::ListenerSlotCount, static_cast<std::uint32_t>(sizeof(rd::ListenerHeader)), rd::processRecord(), {}};
        std::memcpy(&header.fields, &fields, sizeof(fields));
        mpcabi::thread::initializeSharedWaitWord(header.doorbell.word, 0U);
        const auto sequence = static_cast<std::uint32_t>(nonce & rd::SlotSequenceMask);
        for (std::uint32_t index = 0U; index < rd::ListenerSlotCount; ++index)
        {
            mpcabi::thread::initializeSharedWaitWord(rd::listenerSlotAt(memory.data(), index).word,
                                                     rd::listenerSlotWord(sequence, rd::ListenerSlotState::Free));
        }
        header.object.magic.store(rd::ObjectMagic, std::memory_order_release);
        return memory;
    }

    /// A thread that holds listener claimant tokens and claims their slots as connecting clients do, until release().
    /// A Windows mutex is recursive: on the thread that probes or claims, a token held there would be taken again, so
    /// another party's tokens live on their own thread.
    class ClaimantHelper final
    {
      public:
        /// Takes the claimant token of each slot in `slots` on a new thread and, with `claim`, moves each of those
        /// slots from Free to Claimed. Returns once that is done; held() tells how many tokens it took. `listener` is
        /// any handle of the listener that keeps its descriptor, and must outlive the helper.
        ClaimantHelper(mpcabi::os::SharedMemory& listener, std::vector<std::uint32_t> slots, const bool claim)
            : listener_{listener}, slots_{std::move(slots)}, claim_{claim}
        {
            thread_ = std::thread{[this] { run(); }};
            std::unique_lock<std::mutex> lock{mutex_};
            changed_.wait(lock, [this] { return ready_; });
        }

        ~ClaimantHelper() noexcept
        {
            release();
        }

        ClaimantHelper(const ClaimantHelper&) = delete;
        ClaimantHelper& operator=(const ClaimantHelper&) = delete;

        std::size_t held() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return held_;
        }

        /// Releases every token on the helper thread, as a claimant that exits or dies does, and joins it. The slot
        /// words stay as they are.
        void release() noexcept
        {
            {
                const std::lock_guard<std::mutex> lock{mutex_};
                released_ = true;
            }
            changed_.notify_all();
            if (thread_.joinable())
            {
                thread_.join();
            }
        }

      private:
        void run() noexcept
        {
            namespace rd = mpcabi::rpc::detail;
            std::vector<rd::ForkGuardedToken> tokens;
            try
            {
                tokens.reserve(slots_.size());
                for (const std::uint32_t index : slots_)
                {
                    try
                    {
                        tokens.emplace_back(listener_, rd::claimantRole(index));
                    }
                    catch (const std::exception&)
                    {
                        continue;
                    }
                    if (claim_)
                    {
                        std::atomic<std::uint32_t>& word = rd::listenerSlotAt(listener_.data(), index).word.value;
                        std::uint32_t observed = word.load();
                        if (rd::slotState(observed) == static_cast<std::uint32_t>(rd::ListenerSlotState::Free))
                        {
                            static_cast<void>(word.compare_exchange_strong(
                                observed, rd::listenerSlotWord(rd::nextSlotSequence(rd::slotSequence(observed)),
                                                               rd::ListenerSlotState::Claimed)));
                        }
                    }
                }
            }
            catch (...) // NOLINT(bugprone-empty-catch): held_ tells how many tokens were taken
            {
            }
            {
                const std::lock_guard<std::mutex> lock{mutex_};
                held_ = tokens.size();
                ready_ = true;
            }
            changed_.notify_all();
            std::unique_lock<std::mutex> lock{mutex_};
            changed_.wait(lock, [this] { return released_; });
            lock.unlock();
            // The tokens are destroyed here, on the thread that took them.
        }

        mpcabi::os::SharedMemory& listener_;
        std::vector<std::uint32_t> slots_;
        bool claim_;
        mutable std::mutex mutex_;
        std::condition_variable changed_;
        bool ready_ = false;
        bool released_ = false;
        std::size_t held_ = 0U;
        std::thread thread_;
    };

    /// A thread that holds one liveness token of an object until release(), as the peer process that owns it does.
    /// On Windows the mutex belongs to the thread that took it, and on a thread that probes it a held token would be
    /// taken again, so another party's token lives on its own thread.
    class TokenHolder final
    {
      public:
        /// Takes token `role` of `object` on a new thread and returns once it holds it or failed; held() tells which.
        /// `object` keeps its descriptor (Linux) and outlives the holder.
        TokenHolder(const mpcabi::os::SharedMemory& object, const std::uint32_t role) : object_{object}, role_{role}
        {
            thread_ = std::thread{[this] { run(); }};
            std::unique_lock<std::mutex> lock{mutex_};
            changed_.wait(lock, [this] { return ready_; });
        }

        ~TokenHolder() noexcept
        {
            release();
        }

        TokenHolder(const TokenHolder&) = delete;
        TokenHolder& operator=(const TokenHolder&) = delete;

        bool held() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return held_;
        }

        /// Releases the token on its thread, as a peer that exits or dies does, and joins the thread.
        void release() noexcept
        {
            {
                const std::lock_guard<std::mutex> lock{mutex_};
                released_ = true;
            }
            changed_.notify_all();
            if (thread_.joinable())
            {
                thread_.join();
            }
        }

      private:
        void run() noexcept
        {
            mpcabi::rpc::detail::ForkGuardedToken token{};
            try
            {
                token = mpcabi::rpc::detail::ForkGuardedToken{object_, role_};
            }
            catch (...) // NOLINT(bugprone-empty-catch): held_ tells whether the token was taken
            {
            }
            {
                const std::lock_guard<std::mutex> lock{mutex_};
                held_ = token.valid();
                ready_ = true;
            }
            changed_.notify_all();
            std::unique_lock<std::mutex> lock{mutex_};
            changed_.wait(lock, [this] { return released_; });
            lock.unlock();
            token.reset();
        }

        const mpcabi::os::SharedMemory& object_;
        std::uint32_t role_;
        mutable std::mutex mutex_;
        std::condition_variable changed_;
        bool ready_ = false;
        bool released_ = false;
        bool held_ = false;
        std::thread thread_;
    };

    /// A test function of TestServerHandler: reads its arguments from `in` and writes its result to `out`, which
    /// read and write the request's stacks; `request` is the dispatch.
    using TestFunction = std::function<void(mpcabi::rpc::detail::IncomingRequest& request, mpcabi::rpc::CallReader& in,
                                            mpcabi::rpc::CallWriter& out)>;

    /// Server handler of the transport tests: counts what the transport reports, can refuse connections, and runs
    /// the test function bound to a request's function name. Its contexts hold the connection id.
    class TestServerHandler final : public mpcabi::rpc::detail::ServerHandler
    {
      public:
        /// Binds `name` to `function`. Bind every function before the server starts: dispatches read the table
        /// without a lock.
        void bind(const std::string& name, TestFunction function)
        {
            functions_[name] = std::move(function);
        }

        std::shared_ptr<void> makeConnectionContext(const mpcabi::rpc::detail::ConnectionInfo& connection) override
        {
            if (refuse.load())
            {
                throw std::runtime_error{"the test handler refuses connections"};
            }
            contexts.fetch_add(1);
            return std::make_shared<std::uint32_t>(connection.connectionId);
        }

        void onConnect(const mpcabi::rpc::detail::ConnectionInfo& connection) noexcept override
        {
            lastConnectionId.store(connection.connectionId);
            lastPeerProcessId.store(connection.peer.processId);
            const auto* const context = static_cast<const std::uint32_t*>(connection.context);
            contextMatched.store((context != nullptr) && (*context == connection.connectionId));
            if (onConnectAction)
            {
                try
                {
                    onConnectAction(connection);
                }
                catch (...) // NOLINT(bugprone-empty-catch): the action records what it needs; a hook must not throw
                {
                }
            }
            connects.fetch_add(1);
        }

        void onDisconnect(const mpcabi::rpc::detail::ConnectionInfo&) noexcept override
        {
            disconnects.fetch_add(1);
        }

        void onRelease(const mpcabi::rpc::detail::ConnectionInfo& connection,
                       const mpcabi::rpc::detail::ReleaseEntry& entry) noexcept override
        {
            if (onReleaseAction)
            {
                try
                {
                    onReleaseAction(connection, entry);
                }
                catch (...) // NOLINT(bugprone-empty-catch): the action records what it needs; a hook must not throw
                {
                }
            }
            releases.fetch_add(1);
        }

        /// Runs the bound test function; an unbound name throws, which the client gets as RemoteError.
        void dispatch(mpcabi::rpc::detail::IncomingRequest& request) override
        {
            dispatches.fetch_add(1);
            const auto found = functions_.find(request.request.functionName);
            if (found == functions_.end())
            {
                throw std::runtime_error{std::string{"no test function is bound to "} + request.request.functionName};
            }
            mpcabi::rpc::CallReader in{request.arguments, nullptr};
            mpcabi::rpc::CallWriter out{request.result, nullptr};
            found->second(request, in, out);
        }

        /// Runs in onConnect on the connection's watcher, when set before the server starts.
        std::function<void(const mpcabi::rpc::detail::ConnectionInfo&)> onConnectAction;

        /// Runs in onRelease on the connection's watcher, when set before the server starts.
        std::function<void(const mpcabi::rpc::detail::ConnectionInfo&, const mpcabi::rpc::detail::ReleaseEntry&)>
            onReleaseAction;

        /// makeConnectionContext throws while set.
        std::atomic<bool> refuse{false};

        /// Requests the handler received.
        std::atomic<int> dispatches{0};

        std::atomic<int> contexts{0};
        std::atomic<int> connects{0};
        std::atomic<int> disconnects{0};
        std::atomic<int> releases{0};
        std::atomic<std::uint32_t> lastConnectionId{0U};
        std::atomic<std::uint64_t> lastPeerProcessId{0U};

        /// Whether onConnect saw the context that makeConnectionContext made for its connection.
        std::atomic<bool> contextMatched{false};

      private:
        /// Keyed for lookups by const char* that allocate nothing.
        std::map<std::string, TestFunction, std::less<>> functions_;
    };

    /// Client handler of the transport tests: runs the test function bound to the name of a server request, the
    /// callback type name of a CallbackCall or the function name of a FunctionCall.
    class TestClientHandler final : public mpcabi::rpc::detail::ClientHandler
    {
      public:
        /// Binds `name` to `function`. Bind every function before the client connects: dispatches read the table
        /// without a lock.
        void bind(const std::string& name, TestFunction function)
        {
            functions_[name] = std::move(function);
        }

        /// Runs the bound test function; an unbound name throws, which the server gets as RemoteError.
        void dispatch(mpcabi::rpc::detail::IncomingRequest& request) override
        {
            dispatches.fetch_add(1);
            const char* const name = (request.request.kind == mpcabi::rpc::detail::MessageKind::CallbackCall)
                                         ? request.request.callbackTypeName
                                         : request.request.functionName;
            const auto found = functions_.find(name);
            if (found == functions_.end())
            {
                throw std::runtime_error{std::string{"no client test function is bound to "} + name};
            }
            mpcabi::rpc::CallReader in{request.arguments, nullptr};
            mpcabi::rpc::CallWriter out{request.result, nullptr};
            found->second(request, in, out);
        }

        /// Requests the handler received.
        std::atomic<int> dispatches{0};

      private:
        /// Keyed for lookups by const char* that allocate nothing.
        std::map<std::string, TestFunction, std::less<>> functions_;
    };

    /// Owns a running server and releases it (stop, then join) when destroyed, so that a failing check never leaves
    /// its threads running. Start servers that must not run at once from different threads: each start runs on its
    /// own accept thread anyway.
    class ServerHolder final
    {
      public:
        ServerHolder() noexcept = default;

        explicit ServerHolder(std::shared_ptr<mpcabi::rpc::detail::ServerCore> core) noexcept : core_{std::move(core)}
        {
        }

        ~ServerHolder() noexcept
        {
            release();
        }

        ServerHolder(const ServerHolder&) = delete;
        ServerHolder& operator=(const ServerHolder&) = delete;

        /// Releases the server held before, then holds `core`.
        void reset(std::shared_ptr<mpcabi::rpc::detail::ServerCore> core) noexcept
        {
            release();
            core_ = std::move(core);
        }

        mpcabi::rpc::detail::ServerCore* get() const noexcept
        {
            return core_.get();
        }

        void release() noexcept
        {
            mpcabi::rpc::detail::releaseServer(std::move(core_));
            core_.reset();
        }

      private:
        std::shared_ptr<mpcabi::rpc::detail::ServerCore> core_;
    };

    /// Asks a server to stop when destroyed. Declare it after the workers that wait for the stop, so that a failing
    /// check lets them return before their group joins them.
    class StopServerOnExit final
    {
      public:
        explicit StopServerOnExit(mpcabi::rpc::detail::ServerCore& server) noexcept : server_{server} {}

        ~StopServerOnExit() noexcept
        {
            mpcabi::rpc::detail::requestServerStop(server_);
        }

        StopServerOnExit(const StopServerOnExit&) = delete;
        StopServerOnExit& operator=(const StopServerOnExit&) = delete;

      private:
        mpcabi::rpc::detail::ServerCore& server_;
    };

    /// A server with a TestServerHandler, started for one test on `endpoint` and released when destroyed.
    class TestServer final
    {
      public:
        explicit TestServer(const std::string& endpoint,
                            const mpcabi::rpc::detail::ServerSettings& settings = mpcabi::rpc::detail::ServerSettings{})
            : TestServer{endpoint, settings, std::make_shared<TestServerHandler>()}
        {
        }

        /// A server with `handler`, whose functions are bound already.
        TestServer(const std::string& endpoint, const mpcabi::rpc::detail::ServerSettings& settings,
                   std::shared_ptr<TestServerHandler> handler)
            : handler_{std::move(handler)},
              holder_{mpcabi::rpc::detail::startServer(endpoint.c_str(), settings, handler_)}
        {
        }

        mpcabi::rpc::detail::ServerCore& core() const noexcept
        {
            return *holder_.get();
        }

        TestServerHandler& handler() const noexcept
        {
            return *handler_;
        }

        mpcabi::rpc::detail::ServerStats stats() const noexcept
        {
            return mpcabi::rpc::detail::serverStats(core());
        }

        /// Stops and joins the server now.
        void release() noexcept
        {
            holder_.release();
        }

      private:
        std::shared_ptr<TestServerHandler> handler_;
        ServerHolder holder_;
    };

    /// Owns a client connection and closes it when destroyed, so that a failing check never leaves its watcher
    /// running.
    class ClientHolder final
    {
      public:
        ClientHolder() noexcept = default;

        explicit ClientHolder(std::shared_ptr<mpcabi::rpc::detail::ClientConnection> connection) noexcept
            : connection_{std::move(connection)}
        {
        }

        ~ClientHolder() noexcept
        {
            close();
        }

        ClientHolder(const ClientHolder&) = delete;
        ClientHolder& operator=(const ClientHolder&) = delete;

        /// Closes the connection held before, then holds `connection`.
        void reset(std::shared_ptr<mpcabi::rpc::detail::ClientConnection> connection) noexcept
        {
            close();
            connection_ = std::move(connection);
        }

        mpcabi::rpc::detail::ClientConnection* get() const noexcept
        {
            return connection_.get();
        }

        mpcabi::rpc::detail::ClientConnection& operator*() const noexcept
        {
            return *connection_;
        }

        void close() noexcept
        {
            if (connection_ != nullptr)
            {
                mpcabi::rpc::detail::closeConnection(*connection_);
            }
        }

      private:
        std::shared_ptr<mpcabi::rpc::detail::ClientConnection> connection_;
    };

    /// Connects with a TestClientHandler.
    inline std::shared_ptr<mpcabi::rpc::detail::ClientConnection>
    connectClient(const std::string& endpoint,
                  const mpcabi::rpc::detail::ConnectSettings& settings = mpcabi::rpc::detail::ConnectSettings{})
    {
        return mpcabi::rpc::detail::connect(endpoint.c_str(), settings, std::make_shared<TestClientHandler>());
    }

    /// Connects with `handler`, whose functions are bound already.
    inline std::shared_ptr<mpcabi::rpc::detail::ClientConnection>
    connectClient(const std::string& endpoint, const mpcabi::rpc::detail::ConnectSettings& settings,
                  std::shared_ptr<TestClientHandler> handler)
    {
        return mpcabi::rpc::detail::connect(endpoint.c_str(), settings, std::move(handler));
    }

    /// Connects, retrying every 50 ms while every listener slot is busy (RpcError Exhausted), until `timeout`.
    /// Rethrows any other failure, and the last Exhausted once the time is up.
    inline std::shared_ptr<mpcabi::rpc::detail::ClientConnection>
    connectWithRetry(const std::string& endpoint, const mpcabi::rpc::detail::ConnectSettings& settings,
                     const std::chrono::milliseconds timeout)
    {
        const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + timeout;
        for (;;)
        {
            try
            {
                return connectClient(endpoint, settings);
            }
            catch (const mpcabi::rpc::RpcError& error)
            {
                if ((error.code() != mpcabi::detail::LastErrorCode::Exhausted) ||
                    (std::chrono::steady_clock::now() >= deadline))
                {
                    throw;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
    }

    /// What the listener of a server answered a connect.
    struct AcceptedConnect final
    {
        std::uint64_t nonce;
        std::uint32_t connectionId;
    };

    /// Connect steps 2 to 8 by hand: claims a listener slot of `endpoint`, requests a connection and returns what the
    /// accept thread answered. Nothing opens the control block.
    inline AcceptedConnect acceptThroughTheListener(const std::string& endpoint)
    {
        namespace rd = mpcabi::rpc::detail;
        const std::chrono::steady_clock::time_point deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds{5};
        rd::ListenerClient listener = rd::ListenerClient::open(endpoint.c_str(), deadline, mpcabi::os::ObjectAccess{});
        static_cast<void>(listener.claim());
        if (!listener.confirmClaim())
        {
            throw std::runtime_error{"the listener of " + endpoint + " restarted under the claim"};
        }
        listener.request(rd::processRecord(), static_cast<std::uint32_t>(mpcabi::rpc::MaxStackBytes));
        listener.waitForResult(deadline);
        const std::uint64_t nonce = listener.nonce();
        return AcceptedConnect{nonce, listener.finish()};
    }

    /// Sends a request of `kind` for the test function `name` on `connection` from the calling thread: writes
    /// `arguments` in order into the thread's leased stacks, sends the request and reads a TResult from the reply
    /// (nothing for void). A CallbackCall names the function in its callback type name.
    template <typename TResult, typename... TArguments>
    TResult callAs(mpcabi::rpc::detail::Connection& connection, const mpcabi::rpc::detail::MessageKind kind,
                   const char* const name, const TArguments&... arguments)
    {
        namespace rd = mpcabi::rpc::detail;
        rd::CallStacksLease lease = rd::acquireCallStacks(connection);
        rd::CallStacks& stacks = lease.stacks();
        mpcabi::rpc::CallWriter writer{stacks.arguments, nullptr};
        (writer.write(arguments), ...);
        static_cast<void>(writer);
        const bool callback = kind == rd::MessageKind::CallbackCall;
        const rd::RequestHead head{kind, callback ? nullptr : name, callback ? name : nullptr, 0U, 0U, nullptr, 0U, 0U};
        rd::call(connection, head, stacks.arguments, stacks);
        if constexpr (std::is_void<TResult>::value)
        {
            return;
        }
        else
        {
            mpcabi::rpc::CallReader reader{stacks.result, nullptr};
            return reader.read<TResult>();
        }
    }

    /// Calls the test function `name` on `connection` from the calling thread (a FunctionCall).
    template <typename TResult, typename... TArguments>
    TResult invoke(mpcabi::rpc::detail::Connection& connection, const char* const name, const TArguments&... arguments)
    {
        return callAs<TResult>(connection, mpcabi::rpc::detail::MessageKind::FunctionCall, name, arguments...);
    }

    /// Calls the client's test function `name` on the server connection `connection` from the calling thread (a
    /// CallbackCall): nested when the thread serves a request of that connection, else on the thread's callback link.
    template <typename TResult, typename... TArguments>
    TResult invokeCallback(mpcabi::rpc::detail::Connection& connection, const char* const name,
                           const TArguments&... arguments)
    {
        return callAs<TResult>(connection, mpcabi::rpc::detail::MessageKind::CallbackCall, name, arguments...);
    }

    /// invoke() on a client connection.
    template <typename TResult, typename... TArguments>
    TResult invoke(mpcabi::rpc::detail::ClientConnection& connection, const char* const name,
                   const TArguments&... arguments)
    {
        return invoke<TResult>(mpcabi::rpc::detail::asConnection(connection), name, arguments...);
    }

    /// Lets `count` threads start an action together: each calls arriveAndWait(), which returns once all arrived.
    class StartBarrier final
    {
      public:
        explicit StartBarrier(const std::size_t count) noexcept : count_{count} {}

        StartBarrier(const StartBarrier&) = delete;
        StartBarrier& operator=(const StartBarrier&) = delete;

        /// Waits at most 10 s for the others, so a thread that never arrives cannot hang the test.
        void arriveAndWait()
        {
            std::unique_lock<std::mutex> lock{mutex_};
            ++arrived_;
            changed_.notify_all();
            static_cast<void>(changed_.wait_for(lock, std::chrono::seconds{10}, [this] { return arrived_ >= count_; }));
        }

      private:
        std::mutex mutex_;
        std::condition_variable changed_;
        std::size_t count_;
        std::size_t arrived_ = 0U;
    };

    /// Where test functions and hooks wait until the test opens it, 10 s at most, so a failing check never leaves a
    /// library thread blocked for good.
    class Gate final
    {
      public:
        /// Counts the caller as arrived and waits until the gate opens. Returns whether it opened within 10 s.
        bool pass()
        {
            std::unique_lock<std::mutex> lock{mutex_};
            ++arrived_;
            changed_.notify_all();
            return changed_.wait_for(lock, std::chrono::seconds{10}, [this] { return opened_; });
        }

        /// Waits at most `timeout` until `count` callers arrived. Returns whether they did.
        bool waitForArrivals(const int count, const std::chrono::milliseconds timeout)
        {
            std::unique_lock<std::mutex> lock{mutex_};
            return changed_.wait_for(lock, timeout, [this, count] { return arrived_ >= count; });
        }

        void open()
        {
            {
                const std::lock_guard<std::mutex> lock{mutex_};
                opened_ = true;
            }
            changed_.notify_all();
        }

      private:
        std::mutex mutex_;
        std::condition_variable changed_;
        int arrived_ = 0;
        bool opened_ = false;
    };

    /// Opens a gate when destroyed. Declare it after the servers, clients and threads that wait at the gate, so that
    /// it goes first.
    class OpenOnExit final
    {
      public:
        explicit OpenOnExit(Gate& gate) noexcept : gate_{gate} {}

        ~OpenOnExit() noexcept
        {
            gate_.open();
        }

        OpenOnExit(const OpenOnExit&) = delete;
        OpenOnExit& operator=(const OpenOnExit&) = delete;

      private:
        Gate& gate_;
    };

    /// The server side of a connection, kept by a server function so that other server threads call the client
    /// later, as the callback stubs do.
    class ConnectionSlot final
    {
      public:
        void keep(mpcabi::rpc::detail::Connection& connection)
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            connection_ = connection.shared_from_this();
        }

        std::shared_ptr<mpcabi::rpc::detail::Connection> get() const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return connection_;
        }

      private:
        mutable std::mutex mutex_;
        std::shared_ptr<mpcabi::rpc::detail::Connection> connection_;
    };

    /// Exit code of the transport peer's mode client-claim-all-and-die.
    constexpr int ClaimantDiedExitCode = 66;

    /// Exit code of the transport peer's mode client-call-and-die.
    constexpr int CallerDiedExitCode = 67;

    /// What the server function "stats" of the transport peer returns.
    struct PeerServerStats final
    {
        std::uint32_t connections;
        std::uint32_t responderThreads;
    };

} // namespace mpcabi::test
