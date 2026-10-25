// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Peer program of mpcabi_transport_multiprocess_tests, on the detail API and the harness handlers. Modes:
// - server <endpoint> <livenessMs>: serves the functions of makeServerHandler() until one of them stops the server;
// - client-basic <endpoint>: connects, retrying for 3 s while every listener slot is busy, then calls add;
// - client-claim-all-and-die <endpoint>: claims every listener slot, holding the claimant tokens, then dies;
// - client-call-and-die <endpoint>: dies while a call of sleepMs(300) runs in the server;
// - client-fork <endpoint> (Linux): forks while connected and serving; the child must get errors, and the parent
//   keep its link and its server;
// - hook-fork <endpoint> (Linux): hooks of M, the accept thread and N fork; each child must end on its own;
// - thread-local-owners: closes a connection and releases a server from a thread_local destructor, which on Windows
//   holds the loader lock.
// Exit code 0 means success, Failed a failure printed on stderr, BadArguments an unknown mode; the modes that die
// exit with their own codes.

#include "support/sanitizer.hpp"
#include "support/transport_harness.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <future>
#include <memory>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/os/shared_memory.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/listener.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/detail/settings.hpp>
#include <mpcabi/rpc/detail/thread_state.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <cerrno>
#include <csignal>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace
{
    namespace rd = mpcabi::rpc::detail;
    using Clock = std::chrono::steady_clock;
    using In = mpcabi::rpc::CallReader;
    using Out = mpcabi::rpc::CallWriter;
    using mpcabi::test::invoke;
    using mpcabi::test::TestClientHandler;
    using mpcabi::test::TestServerHandler;

    constexpr int Failed = 2;
    constexpr int BadArguments = 3;

    /// The server whose functions "stats" and "shutdown" act on.
    std::atomic<rd::ServerCore*> gServer{nullptr};

    std::atomic<std::uint64_t> gNextThreadNumber{1U};

    /// Process-unique number of the calling thread, given on first use.
    std::uint64_t threadNumber()
    {
        thread_local const std::uint64_t number = gNextThreadNumber.fetch_add(1U);
        return number;
    }

    void report(const std::string& text) noexcept
    {
        std::fprintf(stderr, "transport peer: %s\n", text.c_str());
        std::fflush(stderr);
    }

    rd::ServerCore& server()
    {
        rd::ServerCore* const core = gServer.load();
        if (core == nullptr)
        {
            throw std::runtime_error{"the server is still starting"};
        }
        return *core;
    }

    /// The server's functions:
    /// - "add": two ints, their sum; "sleepMs": sleeps an int of milliseconds; "threadId": threadNumber();
    /// - "stats": the PeerServerStats of the server; "shutdown": requestServerStop() from inside the function;
    /// - "fireCallbackFromAServerThread": a server thread calls the client's "callback" with 41, then lives on
    ///   until the process ends, holding its callback link.
    std::shared_ptr<TestServerHandler> makeServerHandler()
    {
        auto handler = std::make_shared<TestServerHandler>();
        handler->bind("add",
                      [](rd::IncomingRequest&, In& in, Out& out)
                      {
                          const int left = in.read<int>();
                          const int right = in.read<int>();
                          out.write(left + right);
                      });
        handler->bind("sleepMs", [](rd::IncomingRequest&, In& in, Out&)
                      { std::this_thread::sleep_for(std::chrono::milliseconds{in.read<int>()}); });
        handler->bind("threadId", [](rd::IncomingRequest&, In&, Out& out) { out.write(threadNumber()); });
        handler->bind("stats",
                      [](rd::IncomingRequest&, In&, Out& out)
                      {
                          const rd::ServerStats stats = rd::serverStats(server());
                          out.write(mpcabi::test::PeerServerStats{stats.connections, stats.responderThreads});
                      });
        handler->bind("shutdown", [](rd::IncomingRequest&, In&, Out&) { rd::requestServerStop(server()); });
        handler->bind("fireCallbackFromAServerThread",
                      [](rd::IncomingRequest& request, In&, Out&)
                      {
                          const std::shared_ptr<rd::Connection> connection = request.core.shared_from_this();
                          std::thread{
                              [connection]
                              {
                                  try
                                  {
                                      static_cast<void>(mpcabi::test::invokeCallback<int>(*connection, "callback", 41));
                                  }
                                  catch (const std::exception& error)
                                  {
                                      report(std::string{"the server thread's callback failed: "} + error.what());
                                  }
                                  std::promise<void> never;
                                  never.get_future().wait();
                              }}
                              .detach();
                      });
        return handler;
    }

    /// A client handler whose "callback" returns its int plus 1.
    std::shared_ptr<TestClientHandler> makeClientHandler()
    {
        auto handler = std::make_shared<TestClientHandler>();
        handler->bind("callback", [](rd::IncomingRequest&, In& in, Out& out) { out.write(in.read<int>() + 1); });
        return handler;
    }

    int runServer(const char* const endpoint, const int livenessMs)
    {
        rd::ServerSettings settings{};
        settings.livenessPeriod = std::chrono::milliseconds{livenessMs};
        std::shared_ptr<rd::ServerCore> core = rd::startServer(endpoint, settings, makeServerHandler());
        gServer.store(core.get());
        rd::joinServer(*core);
        gServer.store(nullptr);
        rd::releaseServer(std::move(core));
        return 0;
    }

    int runClientBasic(const char* const endpoint)
    {
        const mpcabi::test::ClientHolder client{
            mpcabi::test::connectWithRetry(endpoint, rd::ConnectSettings{}, std::chrono::seconds{3})};
        if (invoke<int>(*client, "add", 2, 3) != 5)
        {
            report("add(2, 3) is not 5");
            return Failed;
        }
        return 0;
    }

    int runClaimAllAndDie(const char* const endpoint)
    {
        const Clock::time_point deadline = Clock::now() + std::chrono::seconds{5};
        std::vector<rd::ListenerClient> claims;
        claims.reserve(rd::ListenerSlotCount);
        for (std::uint32_t slot = 0U; slot < rd::ListenerSlotCount; ++slot)
        {
            claims.push_back(rd::ListenerClient::open(endpoint, deadline, mpcabi::os::ObjectAccess{}));
            static_cast<void>(claims.back().claim());
        }
        // No destructor runs: the claims die with the process.
        std::_Exit(mpcabi::test::ClaimantDiedExitCode);
    }

    int runCallAndDie(const char* const endpoint)
    {
        const std::shared_ptr<rd::ClientConnection> client =
            mpcabi::test::connectWithRetry(endpoint, rd::ConnectSettings{}, std::chrono::seconds{3});
        std::atomic<bool> calling{false};
        std::thread{[&client, &calling]
                    {
                        try
                        {
                            // The first call creates the thread's link, so the next one reaches the server at once.
                            static_cast<void>(invoke<int>(*client, "add", 1, 2));
                            calling.store(true);
                            invoke<void>(*client, "sleepMs", 300);
                        }
                        catch (const std::exception& error)
                        {
                            report(error.what());
                        }
                    }}
            .detach();
        if (!mpcabi::test::waitUntil([&calling] { return calling.load(); }, std::chrono::seconds{5}))
        {
            report("the calling thread got no link");
            std::_Exit(Failed);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        std::_Exit(mpcabi::test::CallerDiedExitCode);
    }

#if !defined(_WIN32)
    /// Ends the forked child: LeakSanitizer must not judge what the parent's threads hold there.
    [[noreturn]] void endChild(const int code) noexcept
    {
#if defined(MPCABI_TEST_SANITIZER_BUILD)
        ::_exit(code);
#else
        std::exit(code);
#endif
    }

    /// The exit code of `child`, or -1 when it did not exit normally within 10 s; it is killed then.
    int reapChild(const pid_t child) noexcept
    {
        const Clock::time_point deadline = Clock::now() + std::chrono::seconds{10};
        int status = 0;
        for (;;)
        {
            const pid_t result = ::waitpid(child, &status, WNOHANG);
            if (result == child)
            {
                return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            }
            if ((result < 0) && (errno != EINTR))
            {
                return -1;
            }
            if (Clock::now() >= deadline)
            {
                static_cast<void>(::kill(child, SIGKILL));
                static_cast<void>(::waitpid(child, &status, 0));
                return -1;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
    }

    bool failsClosed(const mpcabi::test::Thrown& thrown) noexcept
    {
        return (thrown.kind == mpcabi::test::ThrewTransportError) &&
               (thrown.code == static_cast<int>(mpcabi::detail::LastErrorCode::Closed));
    }

    /// The forked child: the parent's connection and server fail at once, the token it inherited is inert, and the
    /// registry mutex is unlocked.
    [[noreturn]] void runForkChild(std::shared_ptr<rd::ClientConnection>& client,
                                   std::shared_ptr<rd::ServerCore>& server, rd::ForkGuardedToken& probe) noexcept
    {
        int code = 0;
        if (!failsClosed(
                mpcabi::test::thrownBy([&client] { static_cast<void>(invoke<std::uint64_t>(*client, "threadId")); })))
        {
            code = 10;
        }
        // The parent's thread in joinServer() does not exist here, and nothing would wake this one.
        if (!failsClosed(mpcabi::test::thrownBy([&server] { rd::joinServer(*server); })))
        {
            code = 11;
        }
        if (probe.valid())
        {
            code = 12;
        }
        // Takes the registry mutex, which the child handler must have unlocked.
        probe.reset();
        rd::closeConnection(*client);
        client.reset();
        rd::releaseServer(std::move(server));
        endChild(code);
    }

    int runClientFork(const char* const endpoint)
    {
        mpcabi::os::SharedMemoryOptions options{};
        options.keepDescriptor = true;
        const mpcabi::os::SharedMemory probeObject =
            mpcabi::os::SharedMemory::createNew((std::string{endpoint} + ".fp").c_str(), 4096U, options);
        // A liveness token of this process, which the child handler must close in the child only.
        rd::ForkGuardedToken probe{probeObject, 0U};
        // A server of this process whose run() waits on another thread, as a server's main thread does.
        std::shared_ptr<rd::ServerCore> server = rd::startServer(mpcabi::test::uniqueEndpoint("tmpforkserver").c_str(),
                                                                 rd::ServerSettings{}, makeServerHandler());
        const mpcabi::test::ServerHolder heldServer{server};
        mpcabi::test::ThreadGroup group;
        std::atomic<bool> joining{false};
        group.spawn(
            [&server, &joining]
            {
                joining.store(true);
                rd::joinServer(*server);
            });
        const mpcabi::test::StopServerOnExit stop{*server};
        std::shared_ptr<rd::ClientConnection> client =
            mpcabi::test::connectWithRetry(endpoint, rd::ConnectSettings{}, std::chrono::seconds{3});
        const mpcabi::test::ClientHolder heldClient{client};
        const auto before = invoke<std::uint64_t>(*client, "threadId");
        const std::uint32_t links = rd::clientStats(*client).links;
        if (!mpcabi::test::waitUntil([&joining] { return joining.load(); }, std::chrono::seconds{5}))
        {
            report("the joining thread did not start");
            return Failed;
        }
        std::fflush(nullptr);
        const pid_t child = ::fork();
        if (child < 0)
        {
            report("fork failed");
            return Failed;
        }
        if (child == 0)
        {
            runForkChild(client, server, probe);
        }
        const int childCode = reapChild(child);
        if (childCode != 0)
        {
            report("the forked child ended with " + std::to_string(childCode));
            return Failed;
        }
        // The child closed nothing of the parent's: the next call runs on the same link and server thread.
        if ((invoke<std::uint64_t>(*client, "threadId") != before) || (rd::clientStats(*client).links != links))
        {
            report("the parent's call after the fork did not run on its link");
            return Failed;
        }
        if (!probe.valid())
        {
            report("the parent lost its liveness token");
            return Failed;
        }
        return 0;
    }

    /// The hook of runHookForks() that forks next.
    enum class ForkingHook
    {
        None,
        OnStart,
        Context,
        Connect,
        Release,
        Disconnect
    };

    std::atomic<ForkingHook> gForkingHook{ForkingHook::None};

    /// reapChild() of the child the armed hook made, -1 when fork failed; -2 until then.
    std::atomic<int> gHookChildCode{-2};

    std::atomic<bool> gInHookChild{false};

    /// Forks once `hook` is armed. The child returns into the library, which must end the thread without touching
    /// the parent's objects; the parent's thread waits here until the child exits, killing it after 10 s.
    void forkIfArmed(const ForkingHook hook) noexcept
    {
        ForkingHook armed = hook;
        if (!gForkingHook.compare_exchange_strong(armed, ForkingHook::None))
        {
            return;
        }
        std::fflush(nullptr);
        const pid_t child = ::fork();
        if (child == 0)
        {
            gInHookChild.store(true);
            return;
        }
        gHookChildCode.store((child > 0) ? reapChild(child) : -1);
    }

    void forkInOnStart(void*) noexcept
    {
        forkIfArmed(ForkingHook::OnStart);
    }

    /// ThreadOptions::onExit: the library is done with the thread, so the child ends here.
    void endHookChild(void*) noexcept
    {
        if (gInHookChild.load())
        {
            ::_exit(0);
        }
    }

    /// makeServerHandler()'s functions, with hooks that fork once armed.
    class ForkingServerHandler final : public rd::ServerHandler
    {
      public:
        std::shared_ptr<void> makeConnectionContext(const rd::ConnectionInfo&) override
        {
            forkIfArmed(ForkingHook::Context);
            return nullptr;
        }

        void onConnect(const rd::ConnectionInfo&) noexcept override
        {
            forkIfArmed(ForkingHook::Connect);
        }

        void onDisconnect(const rd::ConnectionInfo&) noexcept override
        {
            forkIfArmed(ForkingHook::Disconnect);
        }

        void onRelease(const rd::ConnectionInfo&, const rd::ReleaseEntry&) noexcept override
        {
            forkIfArmed(ForkingHook::Release);
        }

        void dispatch(rd::IncomingRequest& request) override
        {
            functions_->dispatch(request);
        }

      private:
        std::shared_ptr<TestServerHandler> functions_ = makeServerHandler();
    };

    /// A hook of M (onStart), of the accept thread and of N forks in turn. The connection is used only once the child
    /// ended: a child whose thread went on would wait for it until its parent kills it. Then the parent's threads must
    /// still serve.
    int runHookForks(const char* const endpoint)
    {
        rd::ServerSettings serverSettings{};
        serverSettings.threadOptions.onExit = &endHookChild;
        const mpcabi::test::ServerHolder heldServer{
            rd::startServer(endpoint, serverSettings, std::make_shared<ForkingServerHandler>())};
        rd::ConnectSettings settings{};
        settings.threadOptions.onStart = &forkInOnStart;
        settings.threadOptions.onExit = &endHookChild;
        for (const ForkingHook hook : {ForkingHook::OnStart, ForkingHook::Context, ForkingHook::Connect,
                                       ForkingHook::Release, ForkingHook::Disconnect})
        {
            const std::string name = std::to_string(static_cast<int>(hook));
            gHookChildCode.store(-2);
            gForkingHook.store(hook);
            mpcabi::test::ClientHolder client{rd::connect(endpoint, settings, nullptr)};
            if (hook == ForkingHook::Release)
            {
                rd::postRelease(*client, rd::ReleaseEntry{});
            }
            if (hook == ForkingHook::Disconnect)
            {
                client.close();
            }
            if (!mpcabi::test::waitUntil([] { return gHookChildCode.load() != -2; }, std::chrono::seconds{15}))
            {
                report("hook " + name + " did not fork");
                return Failed;
            }
            if (gHookChildCode.load() != 0)
            {
                report("the child of hook " + name + " ended with " + std::to_string(gHookChildCode.load()));
                return Failed;
            }
            if ((hook != ForkingHook::Disconnect) && (invoke<int>(*client, "add", 2, 3) != 5))
            {
                report("add(2, 3) is not 5 after hook " + name + " forked");
                return Failed;
            }
        }
        const mpcabi::test::ClientHolder client{rd::connect(endpoint, rd::ConnectSettings{}, nullptr)};
        if (invoke<int>(*client, "add", 2, 3) != 5)
        {
            report("add(2, 3) is not 5 on a connection after the forks");
            return Failed;
        }
        return 0;
    }
#endif

    /// A server and a connection owned by a thread_local that the thread constructs after its transport state: the
    /// destructor closes and releases them before the transport's exit hook, or after it with mpcabi as a
    /// Windows DLL (rpc/detail/thread_state.hpp).
    struct ThreadLocalOwners final
    {
        // Calling into the library keeps the initialization dynamic, so the owners are constructed where they are
        // declared, after the transport state.
        ThreadLocalOwners() noexcept
        {
            static_cast<void>(rd::threadExiting());
        }

        ThreadLocalOwners(const ThreadLocalOwners&) = delete;
        ThreadLocalOwners& operator=(const ThreadLocalOwners&) = delete;

        mpcabi::test::ServerHolder server;

        /// Closed before the server is released.
        mpcabi::test::ClientHolder client;
    };

    int runThreadLocalOwners()
    {
        const std::string endpoint = mpcabi::test::uniqueEndpoint("tmpowners");
        std::atomic<bool> served{false};
        std::thread worker{
            [&endpoint, &served]
            {
                try
                {
                    static_cast<void>(rd::threadState());
                    static thread_local ThreadLocalOwners owners{};
                    owners.server.reset(rd::startServer(endpoint.c_str(), rd::ServerSettings{}, makeServerHandler()));
                    const std::shared_ptr<TestClientHandler> handler = makeClientHandler();
                    owners.client.reset(rd::connect(endpoint.c_str(), rd::ConnectSettings{}, handler));
                    rd::setCallbacksReady(*owners.client);
                    // The close then waits for a watcher and a callback thread, the release for the accept thread,
                    // a watcher and a server thread.
                    const bool added = invoke<int>(*owners.client, "add", 2, 3) == 5;
                    invoke<void>(*owners.client, "fireCallbackFromAServerThread");
                    served.store(added && mpcabi::test::waitUntil(
                                              [&handler] {
                                                  return (handler->dispatches.load() == 1) &&
                                                         (rd::clientStats(*owners.client).responderThreads == 1U);
                                              },
                                              std::chrono::seconds{5}));
                }
                catch (const std::exception& error)
                {
                    report(error.what());
                }
            }};
        worker.join();
        if (!served.load())
        {
            report("the thread served nothing");
            return Failed;
        }
        return 0;
    }

    int runMode(const std::vector<std::string>& arguments)
    {
        const std::string& mode = arguments[0];
        if ((mode == "server") && (arguments.size() == 3U))
        {
            return runServer(arguments[1].c_str(), std::stoi(arguments[2]));
        }
        if ((mode == "client-basic") && (arguments.size() == 2U))
        {
            return runClientBasic(arguments[1].c_str());
        }
        if ((mode == "client-claim-all-and-die") && (arguments.size() == 2U))
        {
            return runClaimAllAndDie(arguments[1].c_str());
        }
        if ((mode == "client-call-and-die") && (arguments.size() == 2U))
        {
            return runCallAndDie(arguments[1].c_str());
        }
#if !defined(_WIN32)
        if ((mode == "client-fork") && (arguments.size() == 2U))
        {
            return runClientFork(arguments[1].c_str());
        }
        if ((mode == "hook-fork") && (arguments.size() == 2U))
        {
            return runHookForks(arguments[1].c_str());
        }
#endif
        if ((mode == "thread-local-owners") && (arguments.size() == 1U))
        {
            return runThreadLocalOwners();
        }
        report("unknown mode " + mode);
        return BadArguments;
    }
} // namespace

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        return BadArguments;
    }
    try
    {
        return runMode(std::vector<std::string>(argv + 1, argv + argc));
    }
    catch (const std::exception& error)
    {
        report(error.what());
        return Failed;
    }
}
