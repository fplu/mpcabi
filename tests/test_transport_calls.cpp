// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Calls on links: values and copy-back, remote failures, the pairing of client and server threads, thread exit and
// short-lived threads, link and responder limits, CPU and latency guards, names and permissions, the detail API of
// the dispatching thread, and the per-thread state of a thread that connects, calls and closes. Then nested requests,
// callback links of server threads, and the stop and close rules with calls and callbacks in flight.

#include "support/transport_harness.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/connection.hpp>
#include <mpcabi/rpc/detail/library_thread.hpp>
#include <mpcabi/rpc/detail/link.hpp>
#include <mpcabi/rpc/detail/names.hpp>
#include <mpcabi/rpc/detail/settings.hpp>
#include <mpcabi/rpc/detail/shared_layout.hpp>
#include <mpcabi/rpc/detail/stack.hpp>
#include <mpcabi/rpc/detail/test_hooks.hpp>
#include <mpcabi/rpc/detail/thread_state.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#endif

namespace
{
    namespace rd = mpcabi::rpc::detail;
    using Clock = std::chrono::steady_clock;
    using mpcabi::detail::LastErrorCode;
    using mpcabi::test::ClientHolder;
    using mpcabi::test::connectClient;
    using mpcabi::test::ConnectionSlot;
    using mpcabi::test::expectFailure;
    using mpcabi::test::expectNothingThrown;
    using mpcabi::test::expectWithin;
    using mpcabi::test::Gate;
    using mpcabi::test::invoke;
    using mpcabi::test::invokeCallback;
    using mpcabi::test::OpenOnExit;
    using mpcabi::test::TestClientHandler;
    using mpcabi::test::TestServer;
    using mpcabi::test::TestServerHandler;
    using mpcabi::test::ThrewNothing;
    using mpcabi::test::ThrewRemoteError;
    using mpcabi::test::ThrewRpcError;
    using mpcabi::test::ThrewTransportError;
    using mpcabi::test::Thrown;
    using mpcabi::test::thrownBy;
    using mpcabi::test::waitUntil;
    using rd::ThreadStateTestAccess;

    /// Bound of every wait for an asynchronous effect; generous, because other builds load the machine.
    constexpr std::chrono::seconds Patience{5};

    /// What a server thread reports about itself.
    struct ServerThreadReport final
    {
        /// Process-unique number of the thread, never reused.
        std::uint64_t thread;

        /// Requests the thread served so far, counted in a thread_local.
        std::uint32_t served;
        std::uint32_t reserved;
    };

    /// What a server function sees of the detail API while it runs.
    struct DispatchReport final
    {
        std::uint32_t currentConnectionId;

        /// The connection id the test handler's context holds.
        std::uint32_t contextConnectionId;

        std::uint32_t infoConnectionId;

        /// 1 when currentDispatchConnection() is the connection of the request.
        std::uint32_t dispatchConnectionMatches;

        /// 1 when currentArguments() is the request's argument stack.
        std::uint32_t argumentsMatch;
    };

    std::atomic<std::uint64_t> gNextThreadNumber{1U};

    /// Process-unique number of the calling thread, given on first use and never reused.
    std::uint64_t threadNumber()
    {
        thread_local const std::uint64_t number = gNextThreadNumber.fetch_add(1U);
        return number;
    }

    using In = mpcabi::rpc::CallReader;
    using Out = mpcabi::rpc::CallWriter;

    /// A handler with the test functions of this file:
    /// - "noop"; "add": two ints, their sum; "sleep": an int of milliseconds;
    /// - "thread": the ServerThreadReport of the serving thread;
    /// - "fail", "throwInt", "mismatch": throw a std::exception, an int, a SignatureMismatch DispatchFailure;
    /// - "notBound", "released": throw a NotBound and a Released DispatchFailure;
    /// - "double": doubles in place the int32 array that a RemoteStackAddress argument names;
    /// - "bigResult": writes more than any stack holds; "dispatch": the DispatchReport of the request.
    std::shared_ptr<TestServerHandler> makeHandler()
    {
        auto handler = std::make_shared<TestServerHandler>();
        handler->bind("noop", [](rd::IncomingRequest&, In&, Out&) {});
        handler->bind("add",
                      [](rd::IncomingRequest&, In& in, Out& out)
                      {
                          const int left = in.read<int>();
                          const int right = in.read<int>();
                          out.write(left + right);
                      });
        handler->bind("sleep", [](rd::IncomingRequest&, In& in, Out&)
                      { std::this_thread::sleep_for(std::chrono::milliseconds{in.read<int>()}); });
        handler->bind("thread",
                      [](rd::IncomingRequest&, In&, Out& out)
                      {
                          thread_local std::uint32_t served = 0U;
                          ++served;
                          out.write(ServerThreadReport{threadNumber(), served, 0U});
                      });
        handler->bind("fail",
                      [](rd::IncomingRequest&, In&, Out&) { throw std::runtime_error{"boom from the handler"}; });
        handler->bind("throwInt", [](rd::IncomingRequest&, In&, Out&) { throw 42; });
        handler->bind("mismatch", [](rd::IncomingRequest&, In&, Out&)
                      { throw rd::DispatchFailure{rd::FailureCode::SignatureMismatch, "fingerprint 7 is not 9"}; });
        handler->bind("notBound", [](rd::IncomingRequest&, In&, Out&)
                      { throw rd::DispatchFailure{rd::FailureCode::NotBound, "nothing is bound here"}; });
        handler->bind("released", [](rd::IncomingRequest&, In&, Out&)
                      { throw rd::DispatchFailure{rd::FailureCode::Released, "the registration is gone"}; });
        handler->bind("double",
                      [](rd::IncomingRequest&, In& in, Out&)
                      {
                          const auto address = in.read<mpcabi::rpc::RemoteStackAddress<std::int32_t>>();
                          std::int32_t* const values = in.pointer(address);
                          for (std::size_t index = 0U; index < address.count(); ++index)
                          {
                              values[index] *= 2;
                          }
                      });
        handler->bind("bigResult",
                      [](rd::IncomingRequest& request, In&, Out& out)
                      {
                          const std::vector<std::uint8_t> big(request.result.capacity() + 1U, 7U);
                          static_cast<void>(out.pushArray(big.data(), big.size()));
                      });
        handler->bind("dispatch",
                      [](rd::IncomingRequest& request, In&, Out& out)
                      {
                          const auto* const context = static_cast<const std::uint32_t*>(rd::currentContext());
                          out.write(DispatchReport{rd::currentConnectionId(), (context != nullptr) ? *context : 0U,
                                                   request.connection.connectionId,
                                                   (rd::currentDispatchConnection() == &request.core) ? 1U : 0U,
                                                   (rd::currentArguments() == &request.arguments) ? 1U : 0U});
                      });
        return handler;
    }

    /// A server with makeHandler() on a new endpoint whose name starts with `prefix`.
    struct CallServer final
    {
        explicit CallServer(const char* const prefix, const rd::ServerSettings& settings = rd::ServerSettings{})
            : endpoint{mpcabi::test::uniqueEndpoint(prefix)}, server{endpoint, settings, makeHandler()}
        {
        }

        std::string endpoint;
        TestServer server;
    };

    std::string milliseconds(const Clock::duration duration)
    {
        return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
    }

    /// Fails the test, naming `what` and the time it took, unless `elapsed` is below `bound`.
    void expectFaster(const Clock::duration elapsed, const Clock::duration bound, const std::string& what)
    {
        if (elapsed >= bound)
        {
            throw std::runtime_error{what + " took " + milliseconds(elapsed) + " ms, not under " + milliseconds(bound) +
                                     " ms"};
        }
    }

    /// Fails the test, naming `what` and both values, unless `value` is at most `bound`.
    void expectAtMost(const std::uint64_t value, const std::uint64_t bound, const std::string& what)
    {
        if (value > bound)
        {
            throw std::runtime_error{what + " is " + std::to_string(value) + ", more than " + std::to_string(bound)};
        }
    }

#if defined(_WIN32)
    std::chrono::microseconds microsecondsOf(const FILETIME& time) noexcept
    {
        ULARGE_INTEGER value{};
        value.LowPart = time.dwLowDateTime;
        value.HighPart = time.dwHighDateTime;
        // FILETIME counts 100 ns units.
        return std::chrono::microseconds{static_cast<std::chrono::microseconds::rep>(value.QuadPart / 10U)};
    }

    /// CPU time the calling thread used, kernel and user.
    std::chrono::microseconds threadCpuTime() noexcept
    {
        FILETIME creation{};
        FILETIME exit{};
        FILETIME kernel{};
        FILETIME user{};
        static_cast<void>(::GetThreadTimes(::GetCurrentThread(), &creation, &exit, &kernel, &user));
        return microsecondsOf(kernel) + microsecondsOf(user);
    }

    /// CPU time the whole process used, kernel and user.
    std::chrono::microseconds processCpuTime() noexcept
    {
        FILETIME creation{};
        FILETIME exit{};
        FILETIME kernel{};
        FILETIME user{};
        static_cast<void>(::GetProcessTimes(::GetCurrentProcess(), &creation, &exit, &kernel, &user));
        return microsecondsOf(kernel) + microsecondsOf(user);
    }
#else
    std::chrono::microseconds cpuTime(const clockid_t clock) noexcept
    {
        timespec time{};
        static_cast<void>(::clock_gettime(clock, &time));
        return std::chrono::seconds{time.tv_sec} +
               std::chrono::microseconds{static_cast<std::chrono::microseconds::rep>(time.tv_nsec / 1000L)};
    }

    /// CPU time the calling thread used, kernel and user.
    std::chrono::microseconds threadCpuTime() noexcept
    {
        return cpuTime(CLOCK_THREAD_CPUTIME_ID);
    }

    /// CPU time the whole process used, kernel and user.
    std::chrono::microseconds processCpuTime() noexcept
    {
        return cpuTime(CLOCK_PROCESS_CPUTIME_ID);
    }

    /// Names in /dev/shm that start with "<endpoint>.": the endpoint's listener and its connections' objects.
    std::size_t sharedObjectsOf(const std::string& endpoint)
    {
        const std::string prefix = endpoint + ".";
        std::size_t count = 0U;
        DIR* const directory = ::opendir("/dev/shm");
        if (directory == nullptr)
        {
            return 0U;
        }
        while (const dirent* const entry = ::readdir(directory))
        {
            if (std::strncmp(entry->d_name, prefix.c_str(), prefix.size()) == 0)
            {
                ++count;
            }
        }
        static_cast<void>(::closedir(directory));
        return count;
    }

    /// Permission bits of /dev/shm/<name>; 0 when stat fails.
    std::uint32_t sharedObjectMode(const char* const name) noexcept
    {
        char path[512] = {};
        static_cast<void>(std::snprintf(path, sizeof(path), "/dev/shm/%s", name));
        struct stat status
        {
        };
        return (::stat(path, &status) == 0) ? static_cast<std::uint32_t>(status.st_mode & 0777U) : 0U;
    }

    std::atomic<std::uint32_t> gControlBlockMode{0U};
    std::atomic<std::uint32_t> gLinkMode{0U};

    /// controlBlockCreated hook: records the permission bits of the control block's descriptor.
    void recordControlBlockMode(mpcabi::os::SharedMemory& controlBlock) noexcept
    {
        struct stat status
        {
        };
        if (::fstat(static_cast<int>(controlBlock.nativeDescriptor()), &status) == 0)
        {
            gControlBlockMode.store(static_cast<std::uint32_t>(status.st_mode & 0777U));
        }
    }

    /// linkCreated hook: records the permission bits of the link, which keeps no descriptor.
    void recordLinkMode(mpcabi::os::SharedMemory& link) noexcept
    {
        gLinkMode.store(sharedObjectMode(link.name()));
    }
#endif

    /// The connection whose own link closeLinkOfNextRequest() closes once.
    std::atomic<rd::Connection*> gLinkToClose{nullptr};

    /// messageWritten hook: closes the sending thread's own link of gLinkToClose after the next request is written
    /// and before it is published, as a close on another thread can.
    void closeLinkOfNextRequest(rd::MessageHeader& header) noexcept
    {
        if (header.kind != static_cast<std::uint32_t>(rd::MessageKind::FunctionCall))
        {
            return;
        }
        rd::Connection* const connection = gLinkToClose.exchange(nullptr);
        const std::shared_ptr<rd::Link> link =
            (connection != nullptr) ? rd::LinkTestAccess::threadLink(*connection) : nullptr;
        if (link != nullptr)
        {
            rd::LinkTestAccess::close(*link);
        }
    }

    /// Sets a flag when destroyed, so threads that wait for it return even when a check fails first.
    class SetOnExit final
    {
      public:
        explicit SetOnExit(std::atomic<bool>& flag) noexcept : flag_{flag} {}

        ~SetOnExit() noexcept
        {
            flag_.store(true);
        }

        SetOnExit(const SetOnExit&) = delete;
        SetOnExit& operator=(const SetOnExit&) = delete;

      private:
        std::atomic<bool>& flag_;
    };

    /// A failure the server's watcher recorded in onConnect.
    struct WatcherCall final
    {
        Thrown thrown{ThrewNothing, -1, std::string{}};
        Clock::duration took{};
    };

    /// What the thread_local LateCloser saw.
    struct LateCloseReport final
    {
        std::atomic<int> closes{0};
        std::atomic<bool> afterTheExitHook{false};
        std::atomic<int> stateAfterClose{-1};
    };

    LateCloseReport gLateClose;

    /// A thread_local that closes and drops its connection when the thread ends, after the transport's exit hook
    /// ran, as an application's thread_local owner of a connection does.
    class LateCloser final
    {
      public:
        // Reading the exiting flag keeps the initialization dynamic, so the closer is constructed where it is
        // declared, before the thread's transport state and its exit hook.
        LateCloser() noexcept : constructedExiting_{ThreadStateTestAccess::exiting()} {}

        ~LateCloser() noexcept
        {
            if (connection == nullptr)
            {
                return;
            }
            gLateClose.afterTheExitHook.store(ThreadStateTestAccess::exiting() && (!constructedExiting_));
            rd::closeConnection(*connection);
            gLateClose.stateAfterClose.store(static_cast<int>(rd::asConnection(*connection).state()));
            connection.reset();
            gLateClose.closes.fetch_add(1);
        }

        LateCloser(const LateCloser&) = delete;
        LateCloser& operator=(const LateCloser&) = delete;

        std::shared_ptr<rd::ClientConnection> connection;

      private:
        bool constructedExiting_;
    };

    /// What the thread_local LateReleaser saw.
    struct LateReleaseReport final
    {
        std::atomic<int> releases{0};
        std::atomic<bool> afterTheExitHook{false};
    };

    LateReleaseReport gLateRelease;

    /// A thread_local that releases its server when the thread ends, after the transport's exit hook ran, as an
    /// application's thread_local owner of a server does.
    class LateReleaser final
    {
      public:
        // Dynamic initialization for the reason given in LateCloser.
        LateReleaser() noexcept : constructedExiting_{ThreadStateTestAccess::exiting()} {}

        ~LateReleaser() noexcept
        {
            if (server == nullptr)
            {
                return;
            }
            gLateRelease.afterTheExitHook.store(ThreadStateTestAccess::exiting() && (!constructedExiting_));
            rd::releaseServer(std::move(server));
            gLateRelease.releases.fetch_add(1);
        }

        LateReleaser(const LateReleaser&) = delete;
        LateReleaser& operator=(const LateReleaser&) = delete;

        std::shared_ptr<rd::ServerCore> server;

      private:
        bool constructedExiting_;
    };

    /// The server that stopServerBeforeTheLinkIsOpened() stops, once.
    std::atomic<rd::ServerCore*> gServerToStop{nullptr};

    /// A beforeCallLinkOpened hook: stops gServerToStop and waits until it released its connections, whose links are
    /// gone then.
    void stopServerBeforeTheLinkIsOpened() noexcept
    {
        rd::ServerCore* const server = gServerToStop.exchange(nullptr);
        if (server != nullptr)
        {
            rd::requestServerStop(*server);
            static_cast<void>(waitUntil([server] { return rd::serverStats(*server).connections == 0U; }, Patience));
        }
    }

    /// Where a request ran, as its handler saw it.
    struct DispatchSite final
    {
        /// threadNumber() of the dispatching thread.
        std::uint64_t thread;

        std::uint32_t depth;
        std::uint32_t currentConnectionId;

        /// 1 when currentDispatchConnection() is the connection of the request.
        std::uint32_t dispatchConnectionMatches;

        std::uint32_t reserved;
    };

    DispatchSite siteOf(const rd::IncomingRequest& request)
    {
        return DispatchSite{threadNumber(), request.request.depth, rd::currentConnectionId(),
                            (rd::currentDispatchConnection() == &request.core) ? 1U : 0U, 0U};
    }

    /// What "pingPong" reports: the server thread that ran it, and where the call of the client's callback back into
    /// the server ran.
    struct PingPong final
    {
        std::uint64_t outer;
        DispatchSite inner;
    };

    /// What the local MPCABI_MAX_FRAME_DEPTH refused in DepthIsLimitedAndNamesTheOption, and how deep requests went.
    struct DepthProbe final
    {
        std::mutex mutex;
        Thrown refused{ThrewNothing, -1, std::string{}};
        std::atomic<std::uint32_t> deepest{0U};
    };

    /// "bounce" of both sides of DepthIsLimitedAndNamesTheOption: answers a request by sending the peer a request of
    /// `kind` one level deeper. The first refusal of the local depth limit is recorded; every failure travels back up.
    void bounce(DepthProbe& probe, rd::IncomingRequest& request, Out& out, const rd::MessageKind kind)
    {
        std::uint32_t deepest = probe.deepest.load();
        while ((deepest < request.request.depth) &&
               (!probe.deepest.compare_exchange_weak(deepest, request.request.depth)))
        {
        }
        const Thrown thrown = thrownBy(
            [&request, &out, kind] { out.write(mpcabi::test::callAs<std::uint32_t>(request.core, kind, "bounce")); });
        if (thrown.kind == ThrewRpcError)
        {
            const std::lock_guard<std::mutex> lock{probe.mutex};
            if (probe.refused.kind == ThrewNothing)
            {
                probe.refused = thrown;
            }
        }
        if (thrown.kind != ThrewNothing)
        {
            throw std::runtime_error{thrown.message};
        }
    }

    /// makeHandler() plus "keep", which puts the server side of the calling client's connection into `slot`.
    std::shared_ptr<TestServerHandler> makeKeepingHandler(ConnectionSlot& slot)
    {
        std::shared_ptr<TestServerHandler> handler = makeHandler();
        handler->bind("keep", [&slot](rd::IncomingRequest& request, In&, Out&) { slot.keep(request.core); });
        return handler;
    }

    /// A client handler with "where", which reports its DispatchSite, and "block", which waits at `gate`.
    std::shared_ptr<TestClientHandler> makeClientHandler(const std::shared_ptr<Gate>& gate = nullptr)
    {
        auto handler = std::make_shared<TestClientHandler>();
        handler->bind("where", [](rd::IncomingRequest& request, In&, Out& out) { out.write(siteOf(request)); });
        if (gate != nullptr)
        {
            handler->bind("block", [gate](rd::IncomingRequest&, In&, Out&) { static_cast<void>(gate->pass()); });
        }
        return handler;
    }

    /// A ServerCore that a server function may take and release; whatever it still holds at the end is released.
    class CoreSlot final
    {
      public:
        ~CoreSlot() noexcept
        {
            rd::releaseServer(take());
        }

        void put(std::shared_ptr<rd::ServerCore> core)
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            core_ = std::move(core);
        }

        std::shared_ptr<rd::ServerCore> take() noexcept
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return std::move(core_);
        }

      private:
        std::mutex mutex_;
        std::shared_ptr<rd::ServerCore> core_;
    };

    /// A flag that a server function raises and the test waits for.
    class Signal final
    {
      public:
        void raise()
        {
            {
                const std::lock_guard<std::mutex> lock{mutex_};
                raised_ = true;
            }
            changed_.notify_all();
        }

        /// Waits at most `timeout` for the flag. Returns whether it was raised.
        bool wait(const std::chrono::milliseconds timeout)
        {
            std::unique_lock<std::mutex> lock{mutex_};
            return changed_.wait_for(lock, timeout, [this] { return raised_; });
        }

      private:
        std::mutex mutex_;
        std::condition_variable changed_;
        bool raised_ = false;
    };

    /// beforeResponderStart hook state of ThreadStartFailureRejectsTheLinkRequest: the next start of each role is
    /// refused while its flag is set.
    std::atomic<bool> gRefuseServerResponder{false};
    std::atomic<bool> gRefuseClientResponder{false};

    bool refuseFlaggedStarts(const rd::LibraryRole role) noexcept
    {
        if (role == rd::LibraryRole::ServerResponder)
        {
            return !gRefuseServerResponder.exchange(false);
        }
        if (role == rd::LibraryRole::ClientResponder)
        {
            return !gRefuseClientResponder.exchange(false);
        }
        return true;
    }

    /// linkCreated hook state of CallbackLinkThatFailsValidationIsRejected.
    std::atomic<bool> gCorruptCallbackLinks{false};

    /// linkCreated hook: while gCorruptCallbackLinks is set, gives each new callback link the wrong request index, so
    /// the callback thread that opens it refuses it.
    void corruptCallbackLink(mpcabi::os::SharedMemory& link) noexcept
    {
        const char* const name = link.name();
        const char* const last = std::strrchr(name, '.');
        if ((!gCorruptCallbackLinks.load()) || (last == nullptr) || (last[1] != 'b'))
        {
            return;
        }
        static_cast<rd::LinkHeader*>(link.data())->fields.requestIndex += 1U;
    }

    /// ThreadOptions::onStart of StopRefusesATopLevelRequestThatArrivesAfterIt: while gHoldResponderStarts is set,
    /// holds each server thread S_T at its start (10 s at most). Other library threads start at once.
    std::atomic<bool> gHoldResponderStarts{false};
    std::atomic<int> gHeldResponderStarts{0};

    void holdResponderStart(void*) noexcept
    {
        const rd::ThreadState* const state = rd::threadStateIfAny();
        if ((state == nullptr) || (state->libraryRole != rd::LibraryRole::ServerResponder))
        {
            return;
        }
        gHeldResponderStarts.fetch_add(1);
        const Clock::time_point limit = Clock::now() + std::chrono::seconds{10};
        while (gHoldResponderStarts.load() && (Clock::now() < limit))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }

    /// A second mapping of the last link created while gWatchCreatedLinks is set, taken in the linkCreated hook so
    /// that a test reads its mailbox words.
    std::atomic<bool> gWatchCreatedLinks{false};
    std::mutex gWatchedLinkMutex;
    mpcabi::os::SharedMemory gWatchedLink;

    void watchCreatedLink(mpcabi::os::SharedMemory& link) noexcept
    {
        if (!gWatchCreatedLinks.load())
        {
            return;
        }
        try
        {
            mpcabi::os::SharedMemoryOptions options{};
            options.preallocate = false;
            mpcabi::os::SharedMemory mapping = mpcabi::os::SharedMemory::openExisting(link.name(), options);
            const std::lock_guard<std::mutex> lock{gWatchedLinkMutex};
            gWatchedLink = std::move(mapping);
        }
        catch (...) // NOLINT(bugprone-empty-catch): the test then finds no mapping and fails
        {
        }
    }

    /// The state word of mailbox 0 (toResponder) of the watched link; 0 without a mapping.
    std::uint32_t watchedRequestMailbox()
    {
        const std::lock_guard<std::mutex> lock{gWatchedLinkMutex};
        if (!gWatchedLink.valid())
        {
            return 0U;
        }
        const auto* const base = static_cast<const unsigned char*>(gWatchedLink.data());
        return reinterpret_cast<const rd::WordLine*>(base + sizeof(rd::LinkHeader))->word.value.load();
    }

    /// Ends the hold of server thread starts and the watch of created links, and drops the watched mapping, when
    /// destroyed.
    class EndHoldAndWatch final
    {
      public:
        EndHoldAndWatch() noexcept = default;

        ~EndHoldAndWatch() noexcept
        {
            gHoldResponderStarts.store(false);
            gWatchCreatedLinks.store(false);
            const std::lock_guard<std::mutex> lock{gWatchedLinkMutex};
            gWatchedLink = mpcabi::os::SharedMemory{};
        }

        EndHoldAndWatch(const EndHoldAndWatch&) = delete;
        EndHoldAndWatch& operator=(const EndHoldAndWatch&) = delete;
    };
} // namespace

TEST(TransportCalls, CallsAndReturnsValues)
{
    CallServer server{"clvalues"};
    ClientHolder client{connectClient(server.endpoint)};
    EXPECT_EQ(invoke<int>(*client, "add", 2, 40), 42);
    EXPECT_EQ(invoke<int>(*client, "add", -5, 3), -2);
    invoke<void>(*client, "noop");
    EXPECT_EQ(server.server.handler().dispatches.load(), 3);
    // One link and one server thread serve all the calls of this thread.
    EXPECT_EQ(server.server.stats().callLinks, 1U);
    EXPECT_EQ(server.server.stats().responderThreads, 1U);
    EXPECT_EQ(rd::clientStats(*client).links, 1U);
    const ServerThreadReport first = invoke<ServerThreadReport>(*client, "thread");
    const ServerThreadReport second = invoke<ServerThreadReport>(*client, "thread");
    EXPECT_EQ(second.thread, first.thread);
    EXPECT_EQ(second.served, first.served + 1U);
    // An unknown function fails on the server, and the link goes on serving.
    expectFailure(thrownBy([&client] { invoke<void>(*client, "missing"); }), ThrewRemoteError, LastErrorCode::Remote,
                  {"call of missing failed on the peer", "no test function is bound to missing"},
                  "an unknown function");
    EXPECT_EQ(invoke<int>(*client, "add", 1, 1), 2);
    mpcabi::detail::clearLastError();
}

TEST(TransportCalls, CopiesArgumentsBackWhenAsked)
{
    CallServer server{"clcopyback"};
    ClientHolder client{connectClient(server.endpoint)};
    rd::Connection& connection = rd::asConnection(*client);
    for (const bool copyBack : {true, false})
    {
        std::array<std::int32_t, 4U> values{{1, 2, 3, 4}};
        rd::CallStacksLease lease = rd::acquireCallStacks(connection);
        rd::CallStacks& stacks = lease.stacks();
        mpcabi::rpc::CallWriter writer{stacks.arguments, nullptr};
        const mpcabi::rpc::RemoteStackAddress<std::int32_t> address = writer.pushArray(values.data(), values.size());
        writer.write(address);
        writer.copyBackOnReturn(values.data(), address);
        const rd::RequestHead head{rd::MessageKind::FunctionCall,      "double", nullptr, 0U, 0U, nullptr, 0U,
                                   copyBack ? rd::MessageCopyBack : 0U};
        rd::call(connection, head, stacks.arguments, stacks);
        if (copyBack)
        {
            // The reply carried the arguments as the server function left them.
            EXPECT_EQ(stacks.returnedArguments.used(), stacks.arguments.used());
            writer.applyCopyBacks(stacks.returnedArguments);
            EXPECT_TRUE((values == std::array<std::int32_t, 4U>{{2, 4, 6, 8}}));
        }
        else
        {
            EXPECT_EQ(stacks.returnedArguments.used(), 0U);
            EXPECT_TRUE((values == std::array<std::int32_t, 4U>{{1, 2, 3, 4}}));
        }
    }
}

TEST(TransportCalls, FailureCarriesTheRemoteMessage)
{
    CallServer server{"clfailure"};
    ClientHolder client{connectClient(server.endpoint)};
    const ServerThreadReport before = invoke<ServerThreadReport>(*client, "thread");
    mpcabi::detail::clearLastError();
    expectFailure(thrownBy([&client] { invoke<void>(*client, "fail"); }), ThrewRemoteError, LastErrorCode::Remote,
                  {"call of fail failed on the peer: boom from the handler"}, "a handler that throws");
    EXPECT_EQ(static_cast<int>(mpcabi::detail::lastErrorCode()), static_cast<int>(LastErrorCode::Remote));
    expectFailure(thrownBy([&client] { invoke<void>(*client, "throwInt"); }), ThrewRemoteError, LastErrorCode::Remote,
                  {"call of throwInt failed on the peer", "not a std::exception"}, "a handler that throws an int");
    // A failure reply is a reply: the same link and server thread go on.
    const ServerThreadReport after = invoke<ServerThreadReport>(*client, "thread");
    EXPECT_EQ(after.thread, before.thread);
    EXPECT_EQ(server.server.stats().callLinks, 1U);
    mpcabi::detail::clearLastError();
}

TEST(TransportCalls, SignatureMismatchFailureRaisesRpcError)
{
    CallServer server{"clmismatch"};
    ClientHolder client{connectClient(server.endpoint)};
    const Thrown thrown = thrownBy([&client] { invoke<void>(*client, "mismatch"); });
    // An RpcError, not a RemoteError: the request was refused, not run.
    expectFailure(thrown, ThrewRpcError, LastErrorCode::ProtocolMismatch,
                  {"the peer refused the call of mismatch for a signature mismatch: fingerprint 7 is not 9"},
                  "a signature mismatch");
    EXPECT_EQ(static_cast<int>(mpcabi::detail::lastErrorCode()), static_cast<int>(LastErrorCode::ProtocolMismatch));
    EXPECT_EQ(invoke<int>(*client, "add", 3, 4), 7);
    mpcabi::detail::clearLastError();
}

TEST(TransportCalls, NotBoundAndReleasedFailuresRaiseTheirErrors)
{
    CallServer server{"clrefused"};
    ClientHolder client{connectClient(server.endpoint)};
    expectFailure(thrownBy([&client] { invoke<void>(*client, "notBound"); }), ThrewRpcError, LastErrorCode::InvalidName,
                  {"the peer refused the call of notBound: nothing is bound here"}, "a function that is not bound");
    expectFailure(thrownBy([&client] { invoke<void>(*client, "released"); }), ThrewTransportError,
                  LastErrorCode::Closed, {"the peer refused the call of released: the registration is gone"},
                  "a released callback");
    // Both are failure replies, which leave the link in step.
    EXPECT_EQ(invoke<int>(*client, "add", 3, 4), 7);
    EXPECT_EQ(server.server.stats().callLinks, 1U);
    mpcabi::detail::clearLastError();
}

TEST(TransportCalls, StackOverflowIsReportedBeforeSending)
{
    rd::ServerSettings settings{};
    settings.stackBytes = 1024U;
    CallServer server{"cloverflow", settings};
    ClientHolder client{connectClient(server.endpoint)};
    rd::Connection& connection = rd::asConnection(*client);
    EXPECT_EQ(rd::negotiatedStackBytes(connection), 1024U);

    // Arguments beyond the negotiated stack fail while they are written: nothing is sent, no link is made.
    const std::array<std::uint8_t, 2048U> big{};
    expectFailure(thrownBy([&connection, &big] { invoke<void>(connection, "noop", big); }), ThrewRpcError,
                  LastErrorCode::Exhausted, {"stack overflow"}, "arguments larger than the stack");
    // Stacks of another size are refused before routing.
    {
        rd::CallStacksLease lease = rd::acquireCallStacks(connection);
        mpcabi::rpc::detail::SharedStack other{512U};
        rd::CallStacks otherReply{512U};
        const rd::RequestHead head{rd::MessageKind::FunctionCall, "noop", nullptr, 0U, 0U, nullptr, 0U, 0U};
        expectFailure(
            thrownBy([&connection, &head, &other, &lease] { rd::call(connection, head, other, lease.stacks()); }),
            ThrewRpcError, LastErrorCode::InvalidArgument, {"the argument stack holds 512 bytes"},
            "an argument stack of another size");
        expectFailure(thrownBy([&connection, &head, &otherReply, &lease]
                               { rd::call(connection, head, lease.stacks().arguments, otherReply); }),
                      ThrewRpcError, LastErrorCode::InvalidArgument, {"the reply stacks do not hold the 1024 bytes"},
                      "reply stacks of another size");
    }
    // So is a function name that does not fit its wire field.
    const std::string longName(mpcabi::rpc::MaxFunctionNameBytes, 'n');
    expectFailure(thrownBy([&connection, &longName] { invoke<void>(connection, longName.c_str()); }), ThrewRpcError,
                  LastErrorCode::InvalidArgument, {"MPCABI_MAX_FUNCTION_NAME_BYTES"}, "a function name too long");
    EXPECT_EQ(server.server.handler().dispatches.load(), 0);
    EXPECT_EQ(server.server.stats().callLinks, 0U);

    // A result beyond the stack fails on the server, before its reply is sent: the client gets the failure.
    expectFailure(thrownBy([&connection] { invoke<void>(connection, "bigResult"); }), ThrewRemoteError,
                  LastErrorCode::Remote, {"stack overflow"}, "a result larger than the stack");
    EXPECT_EQ(invoke<int>(connection, "add", 5, 6), 11);
    mpcabi::detail::clearLastError();
}

TEST(TransportCalls, EachClientThreadGetsItsOwnServerThread)
{
    constexpr std::size_t threadCount = 8U;
    constexpr std::uint32_t callCount = 20U;
    CallServer server{"clpairing"};
    ClientHolder client{connectClient(server.endpoint)};
    rd::ClientConnection& connection = *client;
    std::array<std::uint64_t, threadCount> serverThreads{};
    {
        mpcabi::test::ThreadGroup group;
        mpcabi::test::StartBarrier barrier{threadCount};
        for (std::size_t worker = 0U; worker < threadCount; ++worker)
        {
            group.spawn(
                [&connection, &serverThreads, &barrier, &group, worker]
                {
                    barrier.arriveAndWait();
                    for (std::uint32_t call = 1U; call <= callCount; ++call)
                    {
                        const ServerThreadReport report = invoke<ServerThreadReport>(connection, "thread");
                        if (call == 1U)
                        {
                            serverThreads[worker] = report.thread;
                        }
                        group.check(report.thread == serverThreads[worker],
                                    "a client thread's calls ran on another server thread");
                        // The server thread's thread_local counts this client thread's calls only.
                        group.check(report.served == call, "the server thread served calls of other threads");
                    }
                });
        }
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    std::sort(serverThreads.begin(), serverThreads.end());
    EXPECT_TRUE(std::adjacent_find(serverThreads.begin(), serverThreads.end()) == serverThreads.end());
    EXPECT_TRUE(serverThreads[0] != 0U);
    EXPECT_TRUE(server.server.stats().peakResponderThreads >= 2U);
}

TEST(TransportCalls, ThreadExitClosesTheLinkAndTheServerThreadExits)
{
    CallServer server{"clexit"};
    ClientHolder client{connectClient(server.endpoint)};
    rd::ClientConnection& connection = *client;
    {
        mpcabi::test::ThreadGroup group;
        group.spawn([&connection, &group]
                    { group.check(invoke<int>(connection, "add", 1, 2) == 3, "the call of the short-lived thread"); });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    // The thread's exit closed its link; the server thread saw it, ended and was reaped.
    expectWithin([&server] { return server.server.stats().responderThreads == 0U; }, std::chrono::seconds{1},
                 "the server thread of the ended client thread ending");
    EXPECT_EQ(server.server.stats().callLinks, 0U);
    EXPECT_EQ(rd::clientStats(connection).links, 0U);
    // The connection goes on serving other threads.
    EXPECT_EQ(invoke<int>(connection, "add", 2, 2), 4);
}

TEST(TransportCalls, ShortLivedClientThreadsKeepTheServerThreadCountBounded)
{
    constexpr int batchCount = 6;
    constexpr int batchSize = 5;
    CallServer server{"clshort"};
    ClientHolder client{connectClient(server.endpoint)};
    rd::ClientConnection& connection = *client;
    for (int batch = 0; batch < batchCount; ++batch)
    {
        expectWithin([&server] { return server.server.stats().responderThreads <= 5U; }, std::chrono::seconds{2},
                     "the server threads of the earlier batch ending");
        mpcabi::test::ThreadGroup group;
        for (int worker = 0; worker < batchSize; ++worker)
        {
            group.spawn([&connection, &group]
                        { group.check(invoke<int>(connection, "add", 20, 22) == 42, "a short-lived thread's call"); });
        }
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    expectAtMost(server.server.stats().peakResponderThreads, 10U, "the peak count of server threads");
    expectWithin([&server] { return server.server.stats().responderThreads == 0U; }, std::chrono::seconds{1},
                 "every server thread ending");
}

TEST(TransportCalls, LinkLimitNamesTheOption)
{
    rd::ServerSettings settings{};
    settings.maxLinksPerConnection = 2U;
    CallServer server{"cllinks", settings};
    ClientHolder client{connectClient(server.endpoint)};
    rd::ClientConnection& connection = *client;
    std::atomic<int> linked{0};
    std::atomic<bool> release{false};
    Thrown third{ThrewNothing, -1, std::string{}};
    {
        mpcabi::test::ThreadGroup group;
        const SetOnExit releaseOnExit{release};
        for (int worker = 0; worker < 2; ++worker)
        {
            group.spawn(
                [&connection, &linked, &release, &group]
                {
                    group.check(invoke<int>(connection, "add", 1, 1) == 2, "a call of a thread holding a link");
                    linked.fetch_add(1);
                    // The thread keeps its link until the third thread tried.
                    static_cast<void>(waitUntil([&release] { return release.load(); }, Patience));
                });
        }
        expectWithin([&linked] { return linked.load() == 2; }, Patience, "two threads holding links");
        // This thread's first call needs a third link.
        third = thrownBy([&connection] { invoke<void>(connection, "noop"); });
        release.store(true);
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    expectFailure(third, ThrewRpcError, LastErrorCode::Exhausted,
                  {"link limit reached: maxLinksPerConnection = 2 (ServerOptions::maxLinksPerConnection)"},
                  "a third link");
    // Once the two threads ended, their request slots are free again.
    expectWithin([&server] { return server.server.stats().callLinks == 0U; }, Patience, "the two links closing");
    EXPECT_EQ(invoke<int>(connection, "add", 3, 3), 6);
    mpcabi::detail::clearLastError();
}

TEST(TransportCalls, ResponderLimitNamesTheOption)
{
    rd::ServerSettings settings{};
    settings.maxResponderThreads = 1U;
    CallServer server{"clresponders", settings};
    ClientHolder client{connectClient(server.endpoint)};
    rd::ClientConnection& connection = *client;
    std::atomic<bool> linked{false};
    std::atomic<bool> release{false};
    Thrown second{ThrewNothing, -1, std::string{}};
    {
        mpcabi::test::ThreadGroup group;
        const SetOnExit releaseOnExit{release};
        group.spawn(
            [&connection, &linked, &release, &group]
            {
                group.check(invoke<int>(connection, "add", 1, 1) == 2, "the call of the thread holding the link");
                linked.store(true);
                static_cast<void>(waitUntil([&release] { return release.load(); }, Patience));
            });
        expectWithin([&linked] { return linked.load(); }, Patience, "the first thread holding its link");
        second = thrownBy([&connection] { invoke<void>(connection, "noop"); });
        release.store(true);
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    expectFailure(second, ThrewRpcError, LastErrorCode::Exhausted, {"ServerOptions::maxResponderThreads"},
                  "a second server thread");
    EXPECT_EQ(server.server.stats().peakResponderThreads, 1U);
    expectWithin([&server] { return server.server.stats().responderThreads == 0U; }, Patience,
                 "the first server thread ending");
    EXPECT_EQ(invoke<int>(connection, "add", 4, 4), 8);
    mpcabi::detail::clearLastError();
}

TEST(TransportCalls, NoopCallsAreFastAndBlockedCallsCostNoCpu)
{
    CallServer server{"clcost"};
    ClientHolder client{connectClient(server.endpoint)};
    rd::ClientConnection& connection = *client;
    // The first call creates the link.
    invoke<void>(connection, "noop");

    const Clock::time_point start = Clock::now();
    for (int call = 0; call < 2000; ++call)
    {
        invoke<void>(connection, "noop");
    }
    expectFaster(Clock::now() - start, std::chrono::seconds{2}, "2000 noop calls");

    // The caller sleeps in the kernel while the server works.
    const std::chrono::microseconds threadBefore = threadCpuTime();
    const Clock::time_point blockedAt = Clock::now();
    invoke<void>(connection, "sleep", 500);
    const Clock::duration blocked = Clock::now() - blockedAt;
    const std::chrono::microseconds threadCost = threadCpuTime() - threadBefore;
    EXPECT_TRUE(blocked >= std::chrono::milliseconds{490});
    expectAtMost(static_cast<std::uint64_t>(threadCost.count()), 20000U,
                 "the CPU time in microseconds of a call blocked 500 ms in the server");

    // An idle connected pair sleeps too: the server thread, both watchers and the accept thread.
    const std::chrono::microseconds processBefore = processCpuTime();
    std::this_thread::sleep_for(std::chrono::seconds{1});
    const std::chrono::microseconds processCost = processCpuTime() - processBefore;
    expectAtMost(static_cast<std::uint64_t>(processCost.count()), 50000U,
                 "the CPU time in microseconds of an idle connected pair over 1 s");
}

TEST(TransportCalls, StackSizeDoesNotChangeTheCostOfASmallCall)
{
    // Only used bytes are copied, so a small call costs about the same with the largest stacks: copying even 1 MiB of
    // a stack would add some 100 us to each call, 20 ms to a batch, while the wider spread of the largest stacks in
    // memory costs a few microseconds a call on some virtual machines, such as the Windows runners of GitHub.
    rd::ServerSettings small{};
    small.stackBytes = rd::DefaultLinkStackBytes;
    rd::ServerSettings large{};
    large.stackBytes = mpcabi::rpc::MaxStackBytes & ~std::size_t{63U};
    CallServer smallServer{"clsmallstack", small};
    CallServer largeServer{"cllargestack", large};
    ClientHolder smallClient{connectClient(smallServer.endpoint)};
    ClientHolder largeClient{connectClient(largeServer.endpoint)};
    EXPECT_EQ(rd::negotiatedStackBytes(rd::asConnection(*largeClient)), mpcabi::rpc::MaxStackBytes & ~std::size_t{63U});
    invoke<void>(*smallClient, "noop");
    invoke<void>(*largeClient, "noop");

    const auto batch = [](rd::ClientConnection& connection)
    {
        const Clock::time_point start = Clock::now();
        for (int call = 0; call < 200; ++call)
        {
            invoke<void>(connection, "noop");
        }
        return Clock::now() - start;
    };
    const auto inMicroseconds = [](const Clock::duration duration)
    { return std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(duration).count()); };
    // A load burst on a busy machine can slow the batches of one side, while a cost that grows with the stack size
    // shows in every attempt; so the measurement is repeated up to three times, half a second apart so that one burst
    // does not span them, before the test fails.
    std::string measured;
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        if (attempt != 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{500});
        }
        Clock::duration smallBest = Clock::duration::max();
        Clock::duration largeBest = Clock::duration::max();
        // Batches alternate, so a load that comes and goes hits both sizes alike.
        for (int round = 0; round < 3; ++round)
        {
            smallBest = std::min(smallBest, batch(*smallClient));
            largeBest = std::min(largeBest, batch(*largeClient));
        }
        const double ratio = static_cast<double>(largeBest.count()) / static_cast<double>(smallBest.count());
        if ((ratio < 1.5) || ((largeBest - smallBest) < std::chrono::milliseconds{20}))
        {
            return;
        }
        measured += " " + inMicroseconds(largeBest) + " us against " + inMicroseconds(smallBest) + " us;";
    }
    throw std::runtime_error{"200 noop calls with the largest stacks against 64 KiB stacks, best batch of each of "
                             "three attempts:" +
                             measured};
}

TEST(TransportCalls, LinkAndControlBlockNamesAreUnlinkedAfterAttach)
{
#if defined(_WIN32)
    std::cout << "Windows removes a section name with its last handle; the names are counted on Linux only\n";
#else
    CallServer server{"clunlink"};
    ClientHolder client{connectClient(server.endpoint)};
    EXPECT_EQ(invoke<int>(*client, "add", 1, 2), 3);
    // Once attached, the control block and the link need no name: only the listener keeps one.
    expectWithin([&server] { return sharedObjectsOf(server.endpoint) == 1U; }, Patience,
                 "removing the names of the control block and the link");
    EXPECT_TRUE(sharedObjectMode((server.endpoint + ".l").c_str()) != 0U);
#endif
}

TEST(TransportCalls, MaximumLengthEndpointCalls)
{
    // The longest valid endpoint, so the link and its kernel objects have their longest names.
    std::string endpoint = mpcabi::test::uniqueEndpoint("cllong");
    endpoint.resize(mpcabi::os::MaxObjectNameBytes - 1U, 'e');
    TestServer server{endpoint, rd::ServerSettings{}, makeHandler()};
    ClientHolder client{connectClient(endpoint)};
    EXPECT_EQ(invoke<int>(*client, "add", 20, 22), 42);
    const std::shared_ptr<rd::Link> link = rd::LinkTestAccess::threadLink(rd::asConnection(*client));
    EXPECT_TRUE(link != nullptr);
    // "<endpoint>.<nonce>.c1"
    EXPECT_EQ(link->name().size(), endpoint.size() + 1U + rd::NonceHexDigits + 3U);
}

TEST(TransportCalls, RestrictedAccessStillConnectsAndCalls)
{
    rd::ServerSettings serverSettings{};
    rd::ConnectSettings connectSettings{};
#if defined(_WIN32)
    // OWNER RIGHTS gets SYNCHRONIZE, EVENT_MODIFY_STATE or FILE_MAP_WRITE, and FILE_MAP_READ; nobody else anything.
    constexpr const char* restricted = "D:P(A;;0x00100006;;;OW)";
    serverSettings.access.windowsSecurityDescriptor = restricted;
    connectSettings.access.windowsSecurityDescriptor = restricted;
#else
    serverSettings.access.posixMode = 0600U;
    gControlBlockMode.store(0U);
    gLinkMode.store(0U);
    const mpcabi::test::ScopedTestHook<rd::TestHooks::ControlBlockCreated> controlBlockHook{
        rd::TestHooks::controlBlockCreated, &recordControlBlockMode};
    const mpcabi::test::ScopedTestHook<rd::TestHooks::LinkCreated> linkHook{rd::TestHooks::linkCreated,
                                                                            &recordLinkMode};
#endif
    CallServer server{"clrestricted", serverSettings};
    ClientHolder client{connectClient(server.endpoint, connectSettings)};
    EXPECT_EQ(invoke<int>(*client, "add", 30, 12), 42);
    EXPECT_EQ(invoke<int>(*client, "add", 1, -1), 0);
#if !defined(_WIN32)
    EXPECT_EQ(sharedObjectMode((server.endpoint + ".l").c_str()), 0600U);
    EXPECT_EQ(gControlBlockMode.load(), 0600U);
    EXPECT_EQ(gLinkMode.load(), 0600U);
#endif
}

TEST(TransportCalls, CurrentConnectionIdMatchesTheConnection)
{
    CallServer server{"clcurrent"};
    ClientHolder first{connectClient(server.endpoint)};
    ClientHolder second{connectClient(server.endpoint)};
    for (ClientHolder* const client : {&first, &second})
    {
        const std::uint32_t id = rd::asConnection(**client).connectionId();
        const DispatchReport report = invoke<DispatchReport>(**client, "dispatch");
        EXPECT_EQ(report.currentConnectionId, id);
        EXPECT_EQ(report.contextConnectionId, id);
        EXPECT_EQ(report.infoConnectionId, id);
        EXPECT_EQ(report.dispatchConnectionMatches, 1U);
        EXPECT_EQ(report.argumentsMatch, 1U);
    }
    EXPECT_TRUE(rd::asConnection(*first).connectionId() != rd::asConnection(*second).connectionId());
    // Outside a dispatch the calling thread has none of it.
    EXPECT_EQ(rd::currentConnectionId(), 0U);
    EXPECT_TRUE(rd::currentDispatchConnection() == nullptr);
    EXPECT_TRUE(rd::currentArguments() == nullptr);
    EXPECT_TRUE(rd::currentContext() == rd::contextOverride());
}

TEST(TransportCalls, ReleasingTheThreadLinkStartsAFreshServerThread)
{
    CallServer server{"clrelease"};
    ClientHolder client{connectClient(server.endpoint)};
    rd::Connection& connection = rd::asConnection(*client);
    const ServerThreadReport first = invoke<ServerThreadReport>(connection, "thread");
    EXPECT_TRUE(rd::LinkTestAccess::threadLink(connection) != nullptr);
    const std::size_t entries = ThreadStateTestAccess::registryEntryCount();

    rd::releaseCurrentThreadLink(connection);
    EXPECT_TRUE(rd::LinkTestAccess::threadLink(connection) == nullptr);
    EXPECT_EQ(ThreadStateTestAccess::registryEntryCount(), entries - 1U);
    EXPECT_EQ(rd::clientStats(*client).links, 0U);
    // The server thread of the released link ends and is reaped.
    expectWithin([&server] { return server.server.stats().responderThreads == 0U; }, Patience,
                 "the server thread of the released link ending");

    const ServerThreadReport second = invoke<ServerThreadReport>(connection, "thread");
    EXPECT_TRUE(second.thread != first.thread);
    EXPECT_EQ(second.served, 1U);
    EXPECT_EQ(server.server.stats().responderThreads, 1U);
}

TEST(TransportCalls, ClosedThreadLinkIsReplacedBeforeSending)
{
    CallServer server{"clreplace"};
    ClientHolder client{connectClient(server.endpoint)};
    rd::Connection& connection = rd::asConnection(*client);
    const ServerThreadReport first = invoke<ServerThreadReport>(connection, "thread");
    {
        const std::shared_ptr<rd::Link> link = rd::LinkTestAccess::threadLink(connection);
        EXPECT_TRUE(link != nullptr);
        rd::LinkTestAccess::close(*link);
        EXPECT_TRUE(link->closed());
    }
    // Nothing was sent on the closed link, so the next call goes on a new link and a new server thread.
    const ServerThreadReport second = invoke<ServerThreadReport>(connection, "thread");
    EXPECT_TRUE(second.thread != first.thread);
    EXPECT_EQ(second.served, 1U);
    expectWithin([&server]
                 { return (server.server.stats().responderThreads == 1U) && (server.server.stats().callLinks == 1U); },
                 Patience, "reaping the server thread of the closed link");
    EXPECT_EQ(rd::clientStats(*client).links, 1U);
}

TEST(TransportCalls, OwnLinkClosedWhileSendingIsReplaced)
{
    CallServer server{"clsendclosed"};
    ClientHolder client{connectClient(server.endpoint)};
    rd::Connection& connection = rd::asConnection(*client);
    const ServerThreadReport first = invoke<ServerThreadReport>(connection, "thread");
    {
        const mpcabi::test::ScopedTestHook<rd::TestHooks::MessageWritten> hook{rd::TestHooks::messageWritten,
                                                                               &closeLinkOfNextRequest};
        gLinkToClose.store(&connection);
        // The link closed before FULL was set, so the server got nothing: the request goes again on a new link.
        const ServerThreadReport second = invoke<ServerThreadReport>(connection, "thread");
        EXPECT_TRUE(gLinkToClose.load() == nullptr);
        EXPECT_TRUE(second.thread != first.thread);
        EXPECT_EQ(second.served, 1U);
    }
    EXPECT_EQ(rd::clientStats(*client).links, 1U);
}

TEST(TransportCalls, CallFromAWatcherHookIsRefused)
{
    // The watcher N of the second connection calls on the first one from onConnect. N relays link outcomes, so a
    // call there would wait for itself; it is refused at once.
    const std::string endpoint = mpcabi::test::uniqueEndpoint("clwatcher");
    std::atomic<rd::ClientConnection*> target{nullptr};
    WatcherCall attempt{};
    const std::shared_ptr<TestServerHandler> handler = makeHandler();
    handler->onConnectAction = [&target, &attempt](const rd::ConnectionInfo&)
    {
        rd::ClientConnection* const other = target.load();
        if (other == nullptr)
        {
            return;
        }
        rd::Connection& connection = rd::asConnection(*other);
        rd::CallStacks stacks{rd::negotiatedStackBytes(connection)};
        const rd::RequestHead head{rd::MessageKind::FunctionCall, "noop", nullptr, 0U, 0U, nullptr, 0U, 0U};
        const Clock::time_point start = Clock::now();
        attempt.thrown =
            thrownBy([&connection, &head, &stacks] { rd::call(connection, head, stacks.arguments, stacks); });
        attempt.took = Clock::now() - start;
    };
    TestServer server{endpoint, rd::ServerSettings{}, handler};
    ClientHolder first{connectClient(endpoint)};
    expectWithin([handler] { return handler->connects.load() == 1; }, Patience, "onConnect of the first client");
    target.store(first.get());
    ClientHolder second{connectClient(endpoint)};
    // onConnect counts the connection after the action, so the attempt is complete once the count is 2.
    expectWithin([handler] { return handler->connects.load() == 2; }, Patience, "onConnect of the second client");
    expectFailure(attempt.thrown, ThrewRpcError, LastErrorCode::RuntimeError, {"watcher threads cannot make calls"},
                  "a call from onConnect");
    expectFaster(attempt.took, std::chrono::seconds{1}, "refusing the call of the watcher");
    // Both connections work.
    EXPECT_EQ(invoke<int>(*first, "add", 1, 2), 3);
    EXPECT_EQ(invoke<int>(*second, "add", 3, 4), 7);
    EXPECT_EQ(handler->dispatches.load(), 2);
}

TEST(TransportLifecycle, CloseRacingFirstCallsFailsThemAtOnce)
{
    constexpr std::size_t threadCount = 4U;
    CallServer server{"lcrace"};
    rd::ConnectSettings settings{};
    settings.handshakeTimeout = std::chrono::seconds{5};
    ClientHolder client{connectClient(server.endpoint, settings)};
    rd::ClientConnection& connection = *client;
    std::array<Thrown, threadCount> outcomes{};
    std::array<std::atomic<Clock::rep>, threadCount> took{};
    bool stalled = false;
    {
        mpcabi::test::ThreadGroup group;
        // The server's watcher stalls in the first responder start, so no link request is answered.
        mpcabi::test::ResponderStall stall;
        mpcabi::test::StartBarrier barrier{threadCount + 1U};
        for (std::size_t worker = 0U; worker < threadCount; ++worker)
        {
            group.spawn(
                [&connection, &outcomes, &took, &barrier, worker]
                {
                    barrier.arriveAndWait();
                    const Clock::time_point start = Clock::now();
                    outcomes[worker] = thrownBy([&connection] { invoke<void>(connection, "noop"); });
                    took[worker].store((Clock::now() - start).count());
                });
        }
        barrier.arriveAndWait();
        stalled = stall.waitStalled();
        // The first calls wait for their links or have not reserved one yet.
        rd::closeConnection(connection);
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_TRUE(stalled);
    for (std::size_t worker = 0U; worker < threadCount; ++worker)
    {
        expectFailure(outcomes[worker], ThrewTransportError, LastErrorCode::Closed, {}, "a call racing the close");
        expectFaster(Clock::duration{took[worker].load()}, std::chrono::seconds{1}, "a call racing the close");
    }
    // The server closes its side, including the link it created for the stalled request.
    expectWithin([&server] { return server.server.stats().connections == 0U; }, Patience,
                 "the server closing the connection");
    EXPECT_EQ(server.server.stats().responderThreads, 0U);
    mpcabi::detail::clearLastError();
}

TEST(TransportLifecycle, FirstCallWhoseLinkWasReapedFailsWithClosed)
{
    // A stop or close can end the server thread of a new link, and its watcher free the request slot, before the
    // client thread reads Done. The test writes that Free word itself while the watcher stalls after its claim.
    CallServer server{"lcreaped"};
    ClientHolder client{connectClient(server.endpoint)};
    rd::ClientConnection& connection = *client;
    Thrown outcome{};
    bool stalled = false;
    std::uint32_t claimed = 0U;
    {
        mpcabi::test::ThreadGroup group;
        mpcabi::test::ResponderStall stall;
        group.spawn([&connection, &outcome]
                    { outcome = thrownBy([&connection] { invoke<void>(connection, "noop"); }); });
        stalled = stall.waitStalled();
        std::atomic<std::uint32_t>& word = connection.controlBlock().requestSlot(rd::LinkKind::Call, 0U).state;
        claimed = word.load();
        word.store(rd::requestSlotWord(rd::slotSequence(claimed), rd::RequestState::Free));
        connection.notifyRelay();
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_TRUE(stalled);
    EXPECT_EQ(rd::slotState(claimed), static_cast<std::uint32_t>(rd::RequestState::Claimed));
    expectFailure(outcome, ThrewTransportError, LastErrorCode::Closed, {"closed while this thread created"},
                  "a first call whose link was reaped");
    mpcabi::detail::clearLastError();
}

TEST(TransportLifecycle, FirstCallWhoseLinkWasRemovedBeforeItWasOpenedFailsWithClosed)
{
    // The client thread read Done; before it opens the link, a stop ends the link's server thread and the server
    // removes the link.
    CallServer server{"lremoved"};
    ClientHolder client{connectClient(server.endpoint)};
    gServerToStop.store(&server.server.core());
    Thrown outcome{};
    {
        const mpcabi::test::ScopedTestHook<rd::TestHooks::BeforeCallLinkOpened> hook{
            rd::TestHooks::beforeCallLinkOpened, &stopServerBeforeTheLinkIsOpened};
        outcome = thrownBy([&client] { invoke<void>(*client, "noop"); });
    }
    EXPECT_TRUE(gServerToStop.exchange(nullptr) == nullptr);
    EXPECT_EQ(server.server.stats().connections, 0U);
    expectFailure(outcome, ThrewTransportError, LastErrorCode::Closed, {"before this thread attached it"},
                  "a first call whose link was removed");
    mpcabi::detail::clearLastError();
}

TEST(TransportState, OneThreadConnectingRepeatedlyKeepsItsCachesSmall)
{
    CallServer server{"strepeat"};
    std::size_t mostEntries = 0U;
    std::size_t mostStacks = 0U;
    {
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [&server, &group, &mostEntries, &mostStacks]
            {
                for (int round = 0; round < 20; ++round)
                {
                    const std::shared_ptr<rd::ClientConnection> connection = connectClient(server.endpoint);
                    group.check(invoke<int>(*connection, "add", round, 1) == (round + 1), "a call of a round");
                    mostEntries = std::max(mostEntries, ThreadStateTestAccess::registryEntryCount());
                    mostStacks = std::max(mostStacks, ThreadStateTestAccess::cachedStackCount());
                    rd::closeConnection(*connection);
                    mostEntries = std::max(mostEntries, ThreadStateTestAccess::registryEntryCount());
                    mostStacks = std::max(mostStacks, ThreadStateTestAccess::cachedStackCount());
                }
                // close() dropped the thread's entry and stacks of each connection.
                group.check(ThreadStateTestAccess::registryEntryCount() == 0U, "registry entries after the rounds");
                group.check(ThreadStateTestAccess::cachedStackCount() == 0U, "cached stacks after the rounds");
            });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    expectAtMost(mostEntries, 2U, "the registry entries of the thread");
    expectAtMost(mostStacks, 2U, "the cached stack sets of the thread");
    expectWithin([&server] { return server.server.stats().connections == 0U; }, Patience,
                 "the server releasing the connections");
}

TEST(TransportState, CloseFromALateThreadLocalDestructorWorks)
{
    CallServer server{"stlate"};
    gLateClose.closes.store(0);
    gLateClose.afterTheExitHook.store(false);
    gLateClose.stateAfterClose.store(-1);
    {
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [&server, &group]
            {
                // Constructed before the thread's transport state, so destroyed after the exit hook.
                static thread_local LateCloser closer{};
                closer.connection = connectClient(server.endpoint);
                group.check(invoke<int>(*closer.connection, "add", 2, 3) == 5, "the call of the thread");
                group.check(ThreadStateTestAccess::exitHookArmed(), "the call armed the exit hook");
            });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_EQ(gLateClose.closes.load(), 1);
    EXPECT_TRUE(gLateClose.afterTheExitHook.load());
    EXPECT_EQ(gLateClose.stateAfterClose.load(), static_cast<int>(rd::ConnectionState::Closed));
    // The server sees the close and releases its side.
    expectWithin([&server] { return server.server.stats().connections == 0U; }, Patience,
                 "the server releasing the connection");
    EXPECT_EQ(server.server.stats().responderThreads, 0U);
}

TEST(TransportState, ReleaseFromALateThreadLocalDestructorWorks)
{
    // The release runs under the Windows loader lock, which the accept thread needs to end.
    const std::string endpoint = mpcabi::test::uniqueEndpoint("strelease");
    gLateRelease.releases.store(0);
    gLateRelease.afterTheExitHook.store(false);
    std::shared_ptr<rd::ServerCore> kept;
    {
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [&endpoint, &kept, &group]
            {
                // Constructed before the thread's transport state, so destroyed after the exit hook.
                static thread_local LateReleaser releaser{};
                releaser.server = rd::startServer(endpoint.c_str(), rd::ServerSettings{}, makeHandler());
                kept = releaser.server;
                ClientHolder client{connectClient(endpoint)};
                group.check(invoke<int>(*client, "add", 2, 3) == 5, "the call of the thread");
                group.check(ThreadStateTestAccess::exitHookArmed(), "the call armed the exit hook");
            });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_EQ(gLateRelease.releases.load(), 1);
    EXPECT_TRUE(gLateRelease.afterTheExitHook.load());
    EXPECT_TRUE(kept != nullptr);
    expectNothingThrown(thrownBy([&kept] { rd::joinServer(*kept); }), "joining the released server");
}

TEST(TransportNesting, NestedRequestRunsOnTheWaitingThread)
{
    // The server function calls the client back on the link of the call it serves: the client thread waiting for the
    // reply runs the callback. A call the callback makes runs on the server thread that waits in turn.
    const std::shared_ptr<TestServerHandler> handler = makeHandler();
    handler->bind("callBack", [](rd::IncomingRequest& request, In&, Out& out)
                  { out.write(invokeCallback<DispatchSite>(request.core, "where")); });
    handler->bind("pingPong",
                  [](rd::IncomingRequest& request, In&, Out& out)
                  {
                      const std::uint64_t outer = threadNumber();
                      out.write(PingPong{outer, invokeCallback<DispatchSite>(request.core, "callServer")});
                  });
    handler->bind("site", [](rd::IncomingRequest& request, In&, Out& out) { out.write(siteOf(request)); });
    const std::string endpoint = mpcabi::test::uniqueEndpoint("nsnested");
    TestServer server{endpoint, rd::ServerSettings{}, handler};
    const std::shared_ptr<TestClientHandler> clientHandler = makeClientHandler();
    clientHandler->bind("callServer", [](rd::IncomingRequest& request, In&, Out& out)
                        { out.write(invoke<DispatchSite>(request.core, "site")); });
    ClientHolder client{connectClient(endpoint, rd::ConnectSettings{}, clientHandler)};
    rd::Connection& connection = rd::asConnection(*client);

    const std::uint64_t self = threadNumber();
    for (int round = 0; round < 3; ++round)
    {
        const DispatchSite site = invoke<DispatchSite>(connection, "callBack");
        EXPECT_EQ(site.thread, self);
        EXPECT_EQ(site.depth, 2U);
        EXPECT_EQ(site.currentConnectionId, 0U);
        EXPECT_EQ(site.dispatchConnectionMatches, 1U);
    }
    const PingPong pingPong = invoke<PingPong>(connection, "pingPong");
    EXPECT_EQ(pingPong.inner.thread, pingPong.outer);
    EXPECT_EQ(pingPong.inner.depth, 3U);
    EXPECT_EQ(pingPong.inner.currentConnectionId, connection.connectionId());
    EXPECT_EQ(pingPong.inner.dispatchConnectionMatches, 1U);
    // Everything went on the thread's call link: no callback link, no callback thread.
    EXPECT_EQ(server.stats().callLinks, 1U);
    EXPECT_EQ(server.stats().callbackLinks, 0U);
    EXPECT_EQ(rd::clientStats(*client).links, 1U);
    EXPECT_EQ(rd::clientStats(*client).responderThreads, 0U);
    EXPECT_EQ(clientHandler->dispatches.load(), 4);
    EXPECT_TRUE(rd::currentDispatchConnection() == nullptr);
}

TEST(TransportNesting, DepthIsLimitedAndNamesTheOption)
{
    // Each side answers a request by calling the other one level deeper, until MPCABI_MAX_FRAME_DEPTH stops it. Each
    // level keeps frames on one of the two threads, so both get large stacks; small link stacks keep the stack sets
    // that every level caches small.
    mpcabi::rpc::ThreadOptions threads{};
    threads.stackBytes = std::size_t{64U} * 1024U * mpcabi::rpc::MaxFrameDepth;
    DepthProbe probe;
    const std::shared_ptr<TestServerHandler> handler = makeHandler();
    handler->bind("bounce", [&probe](rd::IncomingRequest& request, In&, Out& out)
                  { bounce(probe, request, out, rd::MessageKind::CallbackCall); });
    rd::ServerSettings settings{};
    settings.stackBytes = 1024U;
    settings.threadOptions = threads;
    const std::string endpoint = mpcabi::test::uniqueEndpoint("nsdepth");
    TestServer server{endpoint, settings, handler};
    const std::shared_ptr<TestClientHandler> clientHandler = makeClientHandler();
    clientHandler->bind("bounce", [&probe](rd::IncomingRequest& request, In&, Out& out)
                        { bounce(probe, request, out, rd::MessageKind::FunctionCall); });
    ClientHolder client{connectClient(endpoint, rd::ConnectSettings{}, clientHandler)};
    rd::ClientConnection& connection = *client;

    Thrown outermost{ThrewNothing, -1, std::string{}};
    {
        rd::LibraryThread caller{
            rd::LibraryRole::None, 0U, threads, [&connection, &outermost] {
                outermost = thrownBy([&connection] { static_cast<void>(invoke<std::uint32_t>(connection, "bounce")); });
            }};
        caller.join();
    }
    // The request one level beyond the limit was refused before it was sent, naming the option.
    EXPECT_EQ(probe.deepest.load(), static_cast<std::uint32_t>(mpcabi::rpc::MaxFrameDepth));
    expectFailure(probe.refused, ThrewRpcError, LastErrorCode::Exhausted,
                  {"a request at depth " + std::to_string(mpcabi::rpc::MaxFrameDepth + 1U) +
                   " exceeds MPCABI_MAX_FRAME_DEPTH = " + std::to_string(mpcabi::rpc::MaxFrameDepth)},
                  "the request beyond the depth limit");
    // Every level failed in turn, up to the outermost call.
    expectFailure(outermost, ThrewRemoteError, LastErrorCode::Remote, {"call of bounce failed on the peer"},
                  "the outermost call");
    // The connection goes on serving.
    EXPECT_EQ(invoke<int>(connection, "add", 1, 2), 3);
    mpcabi::detail::clearLastError();
}

TEST(TransportNesting, CrossConnectionNestingUsesTheOuterLink)
{
    // Server A calls the client back; the callback calls server B; B calls the client back; that callback calls A.
    // The call to A goes on the link of the outer call, where A's server thread waits, not on a new link.
    std::atomic<rd::ClientConnection*> toA{nullptr};
    std::atomic<rd::ClientConnection*> toB{nullptr};
    const std::shared_ptr<TestServerHandler> handlerA = makeHandler();
    handlerA->bind("outer", [](rd::IncomingRequest& request, In&, Out& out)
                   { out.write(invokeCallback<ServerThreadReport>(request.core, "callB")); });
    const std::shared_ptr<TestServerHandler> handlerB = makeHandler();
    handlerB->bind("middle", [](rd::IncomingRequest& request, In&, Out& out)
                   { out.write(invokeCallback<ServerThreadReport>(request.core, "callA")); });
    const std::string endpointA = mpcabi::test::uniqueEndpoint("nscrossa");
    const std::string endpointB = mpcabi::test::uniqueEndpoint("nscrossb");
    TestServer serverA{endpointA, rd::ServerSettings{}, handlerA};
    TestServer serverB{endpointB, rd::ServerSettings{}, handlerB};
    const std::shared_ptr<TestClientHandler> clientHandlerA = makeClientHandler();
    clientHandlerA->bind("callB", [&toB](rd::IncomingRequest&, In&, Out& out)
                         { out.write(invoke<ServerThreadReport>(*toB.load(), "middle")); });
    const std::shared_ptr<TestClientHandler> clientHandlerB = makeClientHandler();
    clientHandlerB->bind("callA", [&toA](rd::IncomingRequest&, In&, Out& out)
                         { out.write(invoke<ServerThreadReport>(*toA.load(), "thread")); });
    ClientHolder clientA{connectClient(endpointA, rd::ConnectSettings{}, clientHandlerA)};
    ClientHolder clientB{connectClient(endpointB, rd::ConnectSettings{}, clientHandlerB)};
    toA.store(clientA.get());
    toB.store(clientB.get());

    const ServerThreadReport direct = invoke<ServerThreadReport>(*clientA, "thread");
    const ServerThreadReport inner = invoke<ServerThreadReport>(*clientA, "outer");
    EXPECT_EQ(inner.thread, direct.thread);
    EXPECT_EQ(inner.served, direct.served + 1U);
    // One call link to each server and no callback link.
    EXPECT_EQ(serverA.stats().callLinks, 1U);
    EXPECT_EQ(serverA.stats().peakResponderThreads, 1U);
    EXPECT_EQ(serverB.stats().callLinks, 1U);
    EXPECT_EQ(serverA.stats().callbackLinks + serverB.stats().callbackLinks, 0U);
    EXPECT_EQ(rd::clientStats(*clientA).links, 1U);
    EXPECT_EQ(rd::clientStats(*clientB).links, 1U);
}

TEST(TransportCallbacks, RequestFromAServerThreadRunsOnADedicatedClientThread)
{
    constexpr std::size_t serverThreadCount = 2U;
    constexpr int callCount = 4;
    ConnectionSlot slot;
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cbdedicated");
    TestServer server{endpoint, rd::ServerSettings{}, makeKeepingHandler(slot)};
    const std::shared_ptr<TestClientHandler> clientHandler = makeClientHandler();
    ClientHolder client{connectClient(endpoint, rd::ConnectSettings{}, clientHandler)};
    rd::setCallbacksReady(*client);
    invoke<void>(*client, "keep");
    const std::shared_ptr<rd::Connection> connection = slot.get();
    EXPECT_TRUE(connection != nullptr);

    const std::uint64_t clientThread = threadNumber();
    std::array<std::uint64_t, serverThreadCount> serverThreads{};
    std::array<std::uint64_t, serverThreadCount> callbackThreads{};
    const auto gate = std::make_shared<Gate>();
    bool arrived = false;
    rd::ClientStats during{};
    std::uint32_t callbackLinksDuring = 0U;
    {
        mpcabi::test::ThreadGroup group;
        const OpenOnExit openOnExit{*gate};
        for (std::size_t worker = 0U; worker < serverThreadCount; ++worker)
        {
            group.spawn(
                [&connection, &serverThreads, &callbackThreads, &group, gate, worker]
                {
                    serverThreads[worker] = threadNumber();
                    for (int call = 0; call < callCount; ++call)
                    {
                        const DispatchSite site = invokeCallback<DispatchSite>(*connection, "where");
                        if (call == 0)
                        {
                            callbackThreads[worker] = site.thread;
                        }
                        group.check(site.thread == callbackThreads[worker],
                                    "a server thread's callbacks ran on another client thread");
                        group.check(site.depth == 1U, "a callback that is not a top-level request");
                        group.check((site.currentConnectionId == 0U) && (site.dispatchConnectionMatches == 1U),
                                    "the detail API on the callback thread");
                    }
                    // The thread keeps its callback link until the test looked at the counts.
                    static_cast<void>(gate->pass());
                });
        }
        arrived = gate->waitForArrivals(static_cast<int>(serverThreadCount), Patience);
        during = rd::clientStats(*client);
        callbackLinksDuring = server.stats().callbackLinks;
        gate->open();
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_TRUE(arrived);
    // One callback thread per server thread, each with its link; plus this thread's call link and the watcher.
    EXPECT_EQ(during.responderThreads, 2U);
    EXPECT_EQ(during.libraryThreads, 3U);
    EXPECT_EQ(during.links, 3U);
    EXPECT_EQ(callbackLinksDuring, 2U);
    EXPECT_TRUE(callbackThreads[0] != callbackThreads[1]);
    for (const std::uint64_t callbackThread : callbackThreads)
    {
        EXPECT_TRUE(callbackThread != 0U);
        EXPECT_TRUE(callbackThread != clientThread);
        EXPECT_TRUE((callbackThread != serverThreads[0]) && (callbackThread != serverThreads[1]));
    }
    EXPECT_EQ(clientHandler->dispatches.load(), static_cast<int>(serverThreadCount) * callCount);
    // The server threads ended: their links closed, and the callback threads ended and were joined.
    expectWithin([&client] { return rd::clientStats(*client).responderThreads == 0U; }, Patience,
                 "the callback threads ending");
    expectWithin([&server] { return server.stats().callbackLinks == 0U; }, Patience,
                 "the server's callback links closing");
}

TEST(TransportCallbacks, FailsAtOnceWhenTheClientHasNoCallbacks)
{
    ConnectionSlot slot;
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cbnone");
    TestServer server{endpoint, rd::ServerSettings{}, makeKeepingHandler(slot)};
    ClientHolder client{connectClient(endpoint, rd::ConnectSettings{}, makeClientHandler())};
    invoke<void>(*client, "keep");
    const std::shared_ptr<rd::Connection> connection = slot.get();

    Thrown refused{ThrewNothing, -1, std::string{}};
    std::atomic<Clock::rep> took{0};
    {
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [&connection, &refused, &took]
            {
                const Clock::time_point start = Clock::now();
                refused = thrownBy([&connection] { invokeCallback<DispatchSite>(*connection, "where"); });
                took.store((Clock::now() - start).count());
            });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    expectFailure(refused, ThrewRpcError, LastErrorCode::RuntimeError, {"the client registered no callbacks"},
                  "a callback before the client registered any");
    expectFaster(Clock::duration{took.load()}, std::chrono::seconds{1}, "refusing the callback");
    EXPECT_EQ(server.stats().callbackLinks, 0U);
    EXPECT_EQ(rd::clientStats(*client).responderThreads, 0U);

    // Once the client registered callbacks, a server thread calls it.
    rd::setCallbacksReady(*client);
    DispatchSite site{};
    {
        mpcabi::test::ThreadGroup group;
        group.spawn([&connection, &site] { site = invokeCallback<DispatchSite>(*connection, "where"); });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_EQ(site.depth, 1U);
    mpcabi::detail::clearLastError();
}

TEST(TransportCallbacks, ServerThreadExitClosesItsCallbackLinkAndTheClientThreadExits)
{
    ConnectionSlot slot;
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cbexit");
    TestServer server{endpoint, rd::ServerSettings{}, makeKeepingHandler(slot)};
    ClientHolder client{connectClient(endpoint, rd::ConnectSettings{}, makeClientHandler())};
    rd::setCallbacksReady(*client);
    invoke<void>(*client, "keep");
    const std::shared_ptr<rd::Connection> connection = slot.get();

    const auto gate = std::make_shared<Gate>();
    bool arrived = false;
    rd::ClientStats during{};
    std::uint32_t callbackLinksDuring = 0U;
    {
        mpcabi::test::ThreadGroup group;
        const OpenOnExit openOnExit{*gate};
        group.spawn(
            [&connection, &group, gate]
            {
                group.check(invokeCallback<DispatchSite>(*connection, "where").depth == 1U,
                            "the callback of the server thread");
                static_cast<void>(gate->pass());
            });
        arrived = gate->waitForArrivals(1, Patience);
        during = rd::clientStats(*client);
        callbackLinksDuring = server.stats().callbackLinks;
        gate->open();
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_TRUE(arrived);
    EXPECT_EQ(during.responderThreads, 1U);
    EXPECT_EQ(during.links, 2U);
    EXPECT_EQ(callbackLinksDuring, 1U);
    // The server thread's exit closed its link: the callback thread ended, was joined and dropped its side.
    expectWithin(
        [&client]
        {
            const rd::ClientStats stats = rd::clientStats(*client);
            return (stats.responderThreads == 0U) && (stats.libraryThreads == 1U) && (stats.links == 1U);
        },
        Patience, "the callback thread ending");
    expectWithin([&server] { return server.stats().callbackLinks == 0U; }, Patience,
                 "the server's callback link closing");

    // The next server thread gets a callback thread of its own.
    DispatchSite site{};
    {
        mpcabi::test::ThreadGroup group;
        group.spawn([&connection, &site] { site = invokeCallback<DispatchSite>(*connection, "where"); });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_EQ(site.depth, 1U);
}

TEST(TransportCallbacks, ClientCloseClosesIdleCallbackThreads)
{
    ConnectionSlot slot;
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cbclose");
    TestServer server{endpoint, rd::ServerSettings{}, makeKeepingHandler(slot)};
    ClientHolder client{connectClient(endpoint, rd::ConnectSettings{}, makeClientHandler())};
    rd::setCallbacksReady(*client);
    invoke<void>(*client, "keep");
    const std::shared_ptr<rd::Connection> connection = slot.get();

    const auto gate = std::make_shared<Gate>();
    Thrown afterClose{ThrewNothing, -1, std::string{}};
    bool arrived = false;
    bool dropped = false;
    rd::ClientStats beforeClose{};
    rd::ClientStats closed{};
    {
        mpcabi::test::ThreadGroup group;
        const OpenOnExit openOnExit{*gate};
        group.spawn(
            [&connection, &group, &afterClose, gate]
            {
                group.check(invokeCallback<DispatchSite>(*connection, "where").depth == 1U,
                            "the callback of the server thread");
                // The thread and its link stay while the client closes.
                static_cast<void>(gate->pass());
                afterClose = thrownBy([&connection] { invokeCallback<DispatchSite>(*connection, "where"); });
            });
        arrived = gate->waitForArrivals(1, Patience);
        beforeClose = rd::clientStats(*client);
        rd::closeConnection(*client);
        closed = rd::clientStats(*client);
        // The server drops the connection before the server thread calls again.
        dropped = waitUntil([&server] { return server.stats().connections == 0U; }, Patience);
        gate->open();
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_TRUE(arrived);
    EXPECT_TRUE(dropped);
    EXPECT_EQ(beforeClose.responderThreads, 1U);
    // close() closed the idle callback thread's link and joined the thread before it returned.
    EXPECT_EQ(closed.responderThreads, 0U);
    EXPECT_EQ(closed.libraryThreads, 0U);
    EXPECT_EQ(closed.links, 0U);
    expectFailure(afterClose, ThrewTransportError, LastErrorCode::Closed, {}, "a callback after the client closed");
    mpcabi::detail::clearLastError();
}

TEST(TransportCallbacks, ThreadStartFailureRejectsTheLinkRequest)
{
    ConnectionSlot slot;
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cbstart");
    gRefuseServerResponder.store(false);
    gRefuseClientResponder.store(false);
    const mpcabi::test::ScopedTestHook<rd::TestHooks::BeforeResponderStart> hook{rd::TestHooks::beforeResponderStart,
                                                                                 &refuseFlaggedStarts};
    TestServer server{endpoint, rd::ServerSettings{}, makeKeepingHandler(slot)};
    ClientHolder client{connectClient(endpoint, rd::ConnectSettings{}, makeClientHandler())};
    rd::setCallbacksReady(*client);

    // The server cannot start the thread of this thread's first call link; the next call gets one.
    gRefuseServerResponder.store(true);
    expectFailure(thrownBy([&client] { invoke<void>(*client, "keep"); }), ThrewRpcError, LastErrorCode::Exhausted,
                  {"could not start the responder thread of a call link"}, "a call whose server thread cannot start");
    EXPECT_FALSE(gRefuseServerResponder.load());
    invoke<void>(*client, "keep");
    const std::shared_ptr<rd::Connection> connection = slot.get();

    // The client cannot start the callback thread of a server thread's first callback link; the next one gets one.
    gRefuseClientResponder.store(true);
    Thrown refused{ThrewNothing, -1, std::string{}};
    DispatchSite site{};
    {
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [&connection, &refused, &site]
            {
                refused = thrownBy([&connection] { invokeCallback<DispatchSite>(*connection, "where"); });
                site = invokeCallback<DispatchSite>(*connection, "where");
            });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    expectFailure(refused, ThrewRpcError, LastErrorCode::Exhausted,
                  {"could not start the responder thread of a callback link"},
                  "a callback whose client thread cannot start");
    EXPECT_FALSE(gRefuseClientResponder.load());
    EXPECT_EQ(site.depth, 1U);
    // Nothing of the refused requests is left behind.
    expectWithin([&client] { return rd::clientStats(*client).responderThreads == 0U; }, Patience,
                 "the callback thread ending");
    EXPECT_EQ(server.stats().responderThreads, 1U);
    mpcabi::detail::clearLastError();
}

TEST(TransportCallbacks, CallbackLinkThatFailsValidationIsRejected)
{
    // The callback thread validates the link the server announced and refuses one that does not match the
    // request: the server thread gets the refusal, and its next callback works.
    ConnectionSlot slot;
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cbinvalid");
    gCorruptCallbackLinks.store(false);
    const mpcabi::test::ScopedTestHook<rd::TestHooks::LinkCreated> hook{rd::TestHooks::linkCreated,
                                                                        &corruptCallbackLink};
    TestServer server{endpoint, rd::ServerSettings{}, makeKeepingHandler(slot)};
    ClientHolder client{connectClient(endpoint, rd::ConnectSettings{}, makeClientHandler())};
    rd::setCallbacksReady(*client);
    invoke<void>(*client, "keep");
    const std::shared_ptr<rd::Connection> connection = slot.get();

    Thrown refused{ThrewNothing, -1, std::string{}};
    DispatchSite site{};
    {
        mpcabi::test::ThreadGroup group;
        group.spawn(
            [&connection, &refused, &site]
            {
                gCorruptCallbackLinks.store(true);
                refused = thrownBy([&connection] { invokeCallback<DispatchSite>(*connection, "where"); });
                gCorruptCallbackLinks.store(false);
                site = invokeCallback<DispatchSite>(*connection, "where");
            });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    gCorruptCallbackLinks.store(false);
    expectFailure(refused, ThrewTransportError, LastErrorCode::ProtocolMismatch,
                  {"the peer refused a callback link request as invalid"}, "a callback link that fails validation");
    EXPECT_EQ(site.depth, 1U);
    mpcabi::detail::clearLastError();
}

TEST(TransportCallbacks, CallbackLinkNotSetUpInTimeFreesItsSlot)
{
    // The client's watcher takes a server thread's callback-link request up, then stalls before it starts the
    // callback thread: the server thread gives the link up at its handshake timeout. With one link per direction the
    // next callback needs the request slot, which the client frees once it finds the request given up.
    ConnectionSlot slot;
    rd::ServerSettings settings{};
    settings.handshakeTimeout = std::chrono::milliseconds{200};
    settings.maxLinksPerConnection = 1U;
    const std::string endpoint = mpcabi::test::uniqueEndpoint("cbtimeout");
    TestServer server{endpoint, settings, makeKeepingHandler(slot)};
    ClientHolder client{connectClient(endpoint, rd::ConnectSettings{}, makeClientHandler())};
    rd::setCallbacksReady(*client);
    invoke<void>(*client, "keep");
    const std::shared_ptr<rd::Connection> connection = slot.get();

    Thrown timedOut{ThrewNothing, -1, std::string{}};
    bool stalled = false;
    {
        mpcabi::test::ThreadGroup group;
        const mpcabi::test::ResponderStall stall;
        group.spawn([&connection, &timedOut]
                    { timedOut = thrownBy([&connection] { invokeCallback<DispatchSite>(*connection, "where"); }); });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
        stalled = stall.waitStalled();
    }
    EXPECT_TRUE(stalled);
    expectFailure(timedOut, ThrewTransportError, LastErrorCode::Timeout, {"ServerOptions::handshakeTimeout"},
                  "a callback whose link is not set up in time");
    const std::atomic<std::uint32_t>& word = connection->controlBlock().requestSlot(rd::LinkKind::Callback, 0U).state;
    expectWithin([&word] { return rd::slotState(word.load()) == static_cast<std::uint32_t>(rd::RequestState::Free); },
                 Patience, "the client freeing the request slot");
    DispatchSite site{};
    {
        mpcabi::test::ThreadGroup group;
        group.spawn([&connection, &site] { site = invokeCallback<DispatchSite>(*connection, "where"); });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_EQ(site.depth, 1U);
    mpcabi::detail::clearLastError();
}

TEST(TransportLifecycle, StopDrainDeliversEveryReply)
{
    // A stop that comes while a call runs lets the call finish, delivers its reply, then closes.
    for (int iteration = 0; iteration < 5; ++iteration)
    {
        const auto entered = std::make_shared<Signal>();
        const std::shared_ptr<TestServerHandler> handler = makeHandler();
        handler->bind("slow",
                      [entered](rd::IncomingRequest&, In& in, Out& out)
                      {
                          const int value = in.read<int>();
                          entered->raise();
                          std::this_thread::sleep_for(std::chrono::milliseconds{20});
                          out.write(value * 2);
                      });
        const std::string endpoint = mpcabi::test::uniqueEndpoint("lcdrain");
        TestServer server{endpoint, rd::ServerSettings{}, handler};
        ClientHolder client{connectClient(endpoint)};
        rd::ClientConnection& connection = *client;
        int result = -1;
        Thrown thrown{ThrewNothing, -1, std::string{}};
        bool raised = false;
        {
            mpcabi::test::ThreadGroup group;
            group.spawn(
                [&connection, &result, &thrown, iteration] {
                    thrown = thrownBy([&connection, &result, iteration]
                                      { result = invoke<int>(connection, "slow", iteration); });
                });
            raised = entered->wait(Patience);
            rd::requestServerStop(server.core());
            group.joinAll();
            mpcabi::test::expectNoWorkerFailure(group);
        }
        EXPECT_TRUE(raised);
        expectNothingThrown(thrown, "the call during the stop");
        EXPECT_EQ(result, iteration * 2);
        expectNothingThrown(thrownBy([&server] { rd::joinServer(server.core()); }), "joining the stopped server");
        EXPECT_EQ(server.stats().connections, 0U);
        EXPECT_EQ(handler->disconnects.load(), 1);
        expectWithin([&connection] { return !rd::isOpen(connection); }, Patience, "the client seeing the stop");
    }
}

TEST(TransportLifecycle, RequestStopFromAServerFunction)
{
    std::atomic<rd::ServerCore*> core{nullptr};
    std::atomic<Clock::rep> took{-1};
    const std::shared_ptr<TestServerHandler> handler = makeHandler();
    handler->bind("stop",
                  [&core, &took](rd::IncomingRequest&, In&, Out& out)
                  {
                      const Clock::time_point start = Clock::now();
                      rd::requestServerStop(*core.load());
                      took.store((Clock::now() - start).count());
                      out.write(7);
                  });
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcstopfn");
    TestServer server{endpoint, rd::ServerSettings{}, handler};
    core.store(&server.core());
    ClientHolder client{connectClient(endpoint)};

    // The stop never blocks, and the reply of the function that asked for it is delivered.
    EXPECT_EQ(invoke<int>(*client, "stop"), 7);
    expectFaster(Clock::duration{took.load()}, std::chrono::seconds{1}, "requestServerStop in a server function");
    expectNothingThrown(thrownBy([&server] { rd::joinServer(server.core()); }), "joining the stopped server");
    expectWithin([&client] { return !rd::isOpen(*client); }, Patience, "the client seeing the stop");
    expectFailure(thrownBy([&client] { invoke<int>(*client, "add", 1, 1); }), ThrewTransportError,
                  LastErrorCode::Closed, {}, "a call after the stop");
    mpcabi::detail::clearLastError();
}

TEST(TransportLifecycle, CloseFromAnotherThreadFailsABlockedCall)
{
    const auto gate = std::make_shared<Gate>();
    const std::shared_ptr<TestServerHandler> handler = makeHandler();
    handler->bind("block", [gate](rd::IncomingRequest&, In&, Out&) { static_cast<void>(gate->pass()); });
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcblocked");
    TestServer server{endpoint, rd::ServerSettings{}, handler};
    ClientHolder client{connectClient(endpoint)};
    rd::ClientConnection& connection = *client;

    Thrown blocked{ThrewNothing, -1, std::string{}};
    std::atomic<Clock::rep> returnedAt{0};
    Clock::time_point closedAt{};
    bool arrived = false;
    {
        mpcabi::test::ThreadGroup group;
        const OpenOnExit openOnExit{*gate};
        group.spawn(
            [&connection, &blocked, &returnedAt]
            {
                blocked = thrownBy([&connection] { invoke<void>(connection, "block"); });
                returnedAt.store(Clock::now().time_since_epoch().count());
            });
        arrived = gate->waitForArrivals(1, Patience);
        closedAt = Clock::now();
        rd::closeConnection(connection);
        // The call fails while the server function still blocks.
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_TRUE(arrived);
    expectFailure(blocked, ThrewTransportError, LastErrorCode::Closed, {"outcome is unknown"},
                  "the call blocked during the close");
    expectFaster(Clock::time_point{Clock::duration{returnedAt.load()}} - closedAt, std::chrono::seconds{1},
                 "failing the blocked call");
    // Once the server function returned, the server dropped the connection.
    expectWithin([&server] { return server.stats().connections == 0U; }, Patience,
                 "the server releasing the connection");
    EXPECT_EQ(server.stats().responderThreads, 0U);
    mpcabi::detail::clearLastError();
}

TEST(TransportLifecycle, CloseInsideACallbackHandlerDoesNotDeadlock)
{
    ConnectionSlot slot;
    const std::shared_ptr<TestServerHandler> handler = makeKeepingHandler(slot);
    handler->bind("callCloser",
                  [](rd::IncomingRequest& request, In&, Out&) { invokeCallback<void>(request.core, "closeSelf"); });
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcclosein");
    TestServer server{endpoint, rd::ServerSettings{}, handler};
    // Each client's "closeSelf" closes the client's own connection.
    std::atomic<rd::ClientConnection*> onCallbackThread{nullptr};
    std::atomic<rd::ClientConnection*> onCallingThread{nullptr};
    const std::shared_ptr<TestClientHandler> callbackThreadHandler = makeClientHandler();
    callbackThreadHandler->bind("closeSelf", [&onCallbackThread](rd::IncomingRequest&, In&, Out&)
                                { rd::closeConnection(*onCallbackThread.load()); });
    const std::shared_ptr<TestClientHandler> callingThreadHandler = makeClientHandler();
    callingThreadHandler->bind("closeSelf", [&onCallingThread](rd::IncomingRequest&, In&, Out&)
                               { rd::closeConnection(*onCallingThread.load()); });
    ClientHolder viaCallbackThread{connectClient(endpoint, rd::ConnectSettings{}, callbackThreadHandler)};
    ClientHolder viaCallingThread{connectClient(endpoint, rd::ConnectSettings{}, callingThreadHandler)};
    onCallbackThread.store(viaCallbackThread.get());
    onCallingThread.store(viaCallingThread.get());

    // On a callback thread: the close stops and joins the watcher, lets the calling callback thread end on its own,
    // and the server thread waiting for the callback sees the connection closed.
    rd::setCallbacksReady(*viaCallbackThread);
    invoke<void>(*viaCallbackThread, "keep");
    const std::shared_ptr<rd::Connection> connection = slot.get();
    Thrown onCallback{ThrewNothing, -1, std::string{}};
    {
        mpcabi::test::ThreadGroup group;
        group.spawn([&connection, &onCallback]
                    { onCallback = thrownBy([&connection] { invokeCallback<void>(*connection, "closeSelf"); }); });
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    expectFailure(onCallback, ThrewTransportError, LastErrorCode::Closed, {"outcome is unknown"},
                  "a callback whose handler closed the connection");
    // The wait of the server thread ends when the close closes the links, before the close itself ends.
    rd::Connection& closedOnCallbackThread = rd::asConnection(*viaCallbackThread);
    expectWithin([&closedOnCallbackThread] { return closedOnCallbackThread.state() == rd::ConnectionState::Closed; },
                 Patience, "the close on the callback thread ending");
    EXPECT_EQ(rd::clientStats(*viaCallbackThread).libraryThreads, 0U);

    // On the calling thread, in a nested dispatch: the outer call ends with the connection.
    expectFailure(thrownBy([&viaCallingThread] { invoke<void>(*viaCallingThread, "callCloser"); }), ThrewTransportError,
                  LastErrorCode::Closed, {"outcome is unknown"}, "a call whose nested callback closed the connection");
    EXPECT_EQ(static_cast<int>(rd::asConnection(*viaCallingThread).state()),
              static_cast<int>(rd::ConnectionState::Closed));
    expectWithin([&server] { return server.stats().connections == 0U; }, Patience,
                 "the server releasing both connections");
    mpcabi::detail::clearLastError();
}

TEST(TransportLifecycle, RunOnAServerThreadThrows)
{
    // Joining the server on one of its own threads would wait for that thread itself; it is refused.
    std::atomic<rd::ServerCore*> core{nullptr};
    Thrown onServerThread{ThrewNothing, -1, std::string{}};
    Thrown onWatcher{ThrewNothing, -1, std::string{}};
    // The reply orders the read of onServerThread after the handler; ThreadSanitizer sees that order through this
    // flag only, as client and server map the link at two addresses.
    std::atomic<bool> joined{false};
    const std::shared_ptr<TestServerHandler> handler = makeHandler();
    handler->bind("join",
                  [&core, &onServerThread, &joined](rd::IncomingRequest&, In&, Out&)
                  {
                      onServerThread = thrownBy([&core] { rd::joinServer(*core.load()); });
                      joined.store(true);
                  });
    handler->onConnectAction = [&core, &onWatcher](const rd::ConnectionInfo&)
    { onWatcher = thrownBy([&core] { rd::joinServer(*core.load()); }); };
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcrun");
    TestServer server{endpoint, rd::ServerSettings{}, handler};
    core.store(&server.core());
    ClientHolder client{connectClient(endpoint)};
    expectWithin([&handler] { return handler->connects.load() == 1; }, Patience, "onConnect");
    invoke<void>(*client, "join");

    EXPECT_TRUE(joined.load());
    expectFailure(onServerThread, ThrewRpcError, LastErrorCode::RuntimeError,
                  {"run() called on a thread of this server"}, "joining on a server thread");
    expectFailure(onWatcher, ThrewRpcError, LastErrorCode::RuntimeError, {"run() called on a thread of this server"},
                  "joining on the connection's watcher");
    // Nothing stopped.
    EXPECT_EQ(invoke<int>(*client, "add", 2, 2), 4);
    mpcabi::detail::clearLastError();
}

TEST(TransportLifecycle, DestroyingTheServerFromAServerFunctionDetaches)
{
    // A server function drops the last reference to the server: the release stops the server and detaches the accept
    // thread instead of joining the thread it runs on, the call still gets its reply, and the server goes once its
    // accept thread returns.
    CoreSlot slot;
    const std::shared_ptr<TestServerHandler> handler = makeHandler();
    handler->bind("release",
                  [&slot](rd::IncomingRequest&, In&, Out& out)
                  {
                      rd::releaseServer(slot.take());
                      out.write(11);
                  });
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcdestroy");
    std::weak_ptr<rd::ServerCore> watch;
    {
        std::shared_ptr<rd::ServerCore> core = rd::startServer(endpoint.c_str(), rd::ServerSettings{}, handler);
        watch = core;
        slot.put(std::move(core));
    }
    ClientHolder client{connectClient(endpoint)};
    EXPECT_EQ(invoke<int>(*client, "release"), 11);
    expectWithin([&client] { return !rd::isOpen(*client); }, Patience, "the client seeing the stop");
    expectWithin([&watch] { return watch.expired(); }, Patience, "the server going with its accept thread");
    EXPECT_EQ(handler->disconnects.load(), 1);

    // The endpoint is free again.
    TestServer second{endpoint};
    ClientHolder again{connectClient(endpoint)};
    EXPECT_TRUE(rd::isOpen(*again));
}

TEST(TransportLifecycle, JoinServerWaitsForADetachedAcceptThread)
{
    // A server function releases a copy of the server, which detaches the accept thread. A join on another thread
    // still returns only once the server stopped and its accept thread ended.
    CoreSlot slot;
    const auto released = std::make_shared<Signal>();
    const std::shared_ptr<TestServerHandler> handler = makeHandler();
    handler->bind("release",
                  [&slot, released](rd::IncomingRequest&, In&, Out& out)
                  {
                      rd::releaseServer(slot.take());
                      released->raise();
                      // The connection, and so the accept thread, stays while this call runs.
                      std::this_thread::sleep_for(std::chrono::milliseconds{100});
                      out.write(5);
                  });
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcdetached");
    const std::shared_ptr<rd::ServerCore> core = rd::startServer(endpoint.c_str(), rd::ServerSettings{}, handler);
    const mpcabi::test::ServerHolder holder{core};
    slot.put(core);
    ClientHolder client{connectClient(endpoint)};

    int result = -1;
    bool raised = false;
    Thrown joined{ThrewNothing, -1, std::string{}};
    std::uint32_t connectionsAtJoin = 1U;
    int disconnectsAtJoin = 0;
    {
        mpcabi::test::ThreadGroup group;
        group.spawn([&client, &result] { result = invoke<int>(*client, "release"); });
        raised = released->wait(Patience);
        if (!raised)
        {
            // Otherwise the join below would wait for a server nobody stops.
            rd::requestServerStop(*core);
        }
        joined = thrownBy([&core] { rd::joinServer(*core); });
        connectionsAtJoin = rd::serverStats(*core).connections;
        disconnectsAtJoin = handler->disconnects.load();
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_TRUE(raised);
    expectNothingThrown(joined, "joining the server whose accept thread was detached");
    EXPECT_EQ(connectionsAtJoin, 0U);
    EXPECT_EQ(disconnectsAtJoin, 1);
    EXPECT_EQ(result, 5);
}

TEST(TransportLifecycle, StopWhileAServerThreadWaitsForACallback)
{
    // A server thread waits for a callback whose handler blocks. The server stops and closes the connection, which
    // ends that wait; neither waits for the client's handler.
    ConnectionSlot slot;
    const auto gate = std::make_shared<Gate>();
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lccbstop");
    TestServer server{endpoint, rd::ServerSettings{}, makeKeepingHandler(slot)};
    ClientHolder client{connectClient(endpoint, rd::ConnectSettings{}, makeClientHandler(gate))};
    rd::setCallbacksReady(*client);
    invoke<void>(*client, "keep");
    const std::shared_ptr<rd::Connection> connection = slot.get();

    Thrown waiting{ThrewNothing, -1, std::string{}};
    Thrown joined{ThrewNothing, -1, std::string{}};
    bool arrived = false;
    {
        mpcabi::test::ThreadGroup group;
        const OpenOnExit openOnExit{*gate};
        group.spawn([&connection, &waiting]
                    { waiting = thrownBy([&connection] { invokeCallback<void>(*connection, "block"); }); });
        arrived = gate->waitForArrivals(1, Patience);
        rd::requestServerStop(server.core());
        // Both return while the client's handler still blocks at the gate.
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
        joined = thrownBy([&server] { rd::joinServer(server.core()); });
    }
    EXPECT_TRUE(arrived);
    expectFailure(waiting, ThrewTransportError, LastErrorCode::Closed, {}, "the callback during the stop");
    expectNothingThrown(joined, "joining the stopped server");
    expectWithin([&client] { return !rd::isOpen(*client); }, Patience, "the client seeing the stop");
    mpcabi::detail::clearLastError();
}

TEST(TransportLifecycle, StopRefusesATopLevelRequestThatArrivesAfterIt)
{
    // The server thread of a new link is held at its start, so the first request already waits in the mailbox when
    // the stop sets STOPPING there. The server thread finds both and refuses the request without dispatching it (plan
    // 7.8): the client gets TransportError Closed, and the server stops.
    rd::ServerSettings settings{};
    settings.threadOptions.onStart = &holdResponderStart;
    const mpcabi::test::ScopedTestHook<rd::TestHooks::LinkCreated> hook{rd::TestHooks::linkCreated, &watchCreatedLink};
    CallServer server{"lcrefused", settings};
    ClientHolder client{connectClient(server.endpoint)};
    rd::ClientConnection& connection = *client;
    gHeldResponderStarts.store(0);
    gWatchCreatedLinks.store(true);
    gHoldResponderStarts.store(true);

    Thrown refused{ThrewNothing, -1, std::string{}};
    bool held = false;
    bool requested = false;
    bool stopping = false;
    {
        mpcabi::test::ThreadGroup group;
        const EndHoldAndWatch endOnExit{};
        group.spawn(
            [&connection, &refused]
            { refused = thrownBy([&connection] { static_cast<void>(invoke<int>(connection, "add", 1, 2)); }); });
        held = waitUntil([] { return gHeldResponderStarts.load() == 1; }, Patience);
        requested = waitUntil([] { return (watchedRequestMailbox() & rd::MailboxFull) != 0U; }, Patience);
        rd::requestServerStop(server.server.core());
        stopping = waitUntil([] { return (watchedRequestMailbox() & rd::MailboxStopping) != 0U; }, Patience);
        gHoldResponderStarts.store(false);
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_TRUE(held);
    EXPECT_TRUE(requested);
    EXPECT_TRUE(stopping);
    expectFailure(refused, ThrewTransportError, LastErrorCode::Closed,
                  {"the call of add was refused: the server is stopping"}, "a request that arrived after the stop");
    EXPECT_EQ(server.server.handler().dispatches.load(), 0);
    expectNothingThrown(thrownBy([&server] { rd::joinServer(server.server.core()); }), "joining the stopped server");
    mpcabi::detail::clearLastError();
}

TEST(TransportLifecycle, StopLetsADispatchGoOnWithNestedRequests)
{
    // The server function waits until the stop has set STOPPING on its link, then calls the client back, whose
    // callback calls the server once more: that request goes on the mailbox that carries STOPPING. Nested traffic of a
    // dispatch is served all the same, the function's reply is delivered, and the server stops.
    const auto entered = std::make_shared<Signal>();
    const std::shared_ptr<TestServerHandler> handler = makeHandler();
    handler->bind("site", [](rd::IncomingRequest& request, In&, Out& out) { out.write(siteOf(request)); });
    handler->bind("nestAfterStop",
                  [entered](rd::IncomingRequest& request, In&, Out& out)
                  {
                      entered->raise();
                      if (!waitUntil([] { return (watchedRequestMailbox() & rd::MailboxStopping) != 0U; }, Patience))
                      {
                          throw std::runtime_error{"the stop did not reach the link"};
                      }
                      const std::uint64_t outer = threadNumber();
                      out.write(PingPong{outer, invokeCallback<DispatchSite>(request.core, "callServer")});
                  });
    const std::shared_ptr<TestClientHandler> clientHandler = makeClientHandler();
    clientHandler->bind("callServer", [](rd::IncomingRequest& request, In&, Out& out)
                        { out.write(invoke<DispatchSite>(request.core, "site")); });
    const mpcabi::test::ScopedTestHook<rd::TestHooks::LinkCreated> hook{rd::TestHooks::linkCreated, &watchCreatedLink};
    const std::string endpoint = mpcabi::test::uniqueEndpoint("lcstopnest");
    TestServer server{endpoint, rd::ServerSettings{}, handler};
    ClientHolder client{connectClient(endpoint, rd::ConnectSettings{}, clientHandler)};
    rd::ClientConnection& connection = *client;
    gWatchCreatedLinks.store(true);

    PingPong pingPong{};
    Thrown thrown{ThrewNothing, -1, std::string{}};
    bool raised = false;
    {
        mpcabi::test::ThreadGroup group;
        const EndHoldAndWatch endOnExit{};
        group.spawn(
            [&connection, &pingPong, &thrown] {
                thrown =
                    thrownBy([&connection, &pingPong] { pingPong = invoke<PingPong>(connection, "nestAfterStop"); });
            });
        raised = entered->wait(Patience);
        rd::requestServerStop(server.core());
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_TRUE(raised);
    expectNothingThrown(thrown, "the call whose function went on with nested requests after the stop");
    // The request at depth 3 ran on the server thread that waited for the callback.
    EXPECT_EQ(pingPong.inner.thread, pingPong.outer);
    EXPECT_EQ(pingPong.inner.depth, 3U);
    expectNothingThrown(thrownBy([&server] { rd::joinServer(server.core()); }), "joining the stopped server");
    EXPECT_EQ(server.stats().connections, 0U);
    EXPECT_EQ(clientHandler->dispatches.load(), 1);
}
