// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The code of docs/sharp-bits.md, one test per section. A trap that would crash or hang compiles in a function that no
// test calls.

#include "../support/heap_fault_backend.hpp"
#include "../support/transport_harness.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <gtest/gtest.h>
#include <map>
#include <memory>
#include <mpcabi/heap.hpp>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace
{
    namespace rpc = mpcabi::rpc;

    using Clock = std::chrono::steady_clock;

    /// What a call threw: whether it threw an RpcError, its code and its text.
    struct Failure final
    {
        bool thrown = false;
        mpcabi::LastErrorCode code = mpcabi::LastErrorCode::None;
        std::string text;
    };

    template <typename TCall>
    Failure failureOf(const TCall& call)
    {
        Failure failure{};
        try
        {
            call();
        }
        catch (const rpc::RpcError& error)
        {
            failure = Failure{true, error.code(), error.what()};
        }
        return failure;
    }

    bool endsWith(const std::string& text, const char* const end)
    {
        const std::size_t length = std::strlen(end);
        return (text.size() >= length) && (text.compare(text.size() - length, length, end) == 0);
    }

    std::string uniqueName(const char* const prefix)
    {
        return mpcabi::test::uniqueEndpoint(prefix);
    }

    int add(const int left, const int right)
    {
        return left + right;
    }

    int subtract(const int left, const int right)
    {
        return left - right;
    }

    // 1. Pointers and C strings are not copied.
    namespace cstring
    {
        // Never called: in two processes, the server reads its own memory at the client's address.
        [[maybe_unused]] std::size_t trap(rpc::Client& client)
        {
            //! [c-string-trap]
            // The server binds std::size_t length(const char* text) { return std::strlen(text); }.
            const auto length = client.get<std::size_t (*)(const char*)>("length");
            return length("hello");
            //! [c-string-trap]
        }

        //! [c-string-server]
        // The string lies in the data of the call; currentCString() checks that it ends there.
        std::size_t length(const rpc::RemoteStackAddress<char> text)
        {
            return std::strlen(rpc::currentCString(text));
        }
        //! [c-string-server]
    } // namespace cstring

    // 2. A pointer means the same in both processes only inside the shared heap.
    namespace heap_pointer
    {
        mpcabi::heap::ServerHeap* gHeap = nullptr;

        // Never called: in two processes, the client reads its own memory at the server's address.
        [[maybe_unused]] void trap(rpc::Client& client)
        {
            //! [pointer-trap]
            // The server binds const char* name() { return "server"; }, which returns an address in the server.
            const char* const name = client.get<const char* (*)()>("name")();
            std::puts(name);
            //! [pointer-trap]
        }

        //! [pointer-server]
        // The string lies in the heap, at the same address in every process that maps the heap.
        char* name()
        {
            char* const text = static_cast<char*>(gHeap->malloc(sizeof "server"));
            if (text != nullptr)
            {
                std::memcpy(text, "server", sizeof "server");
            }
            return text;
        }
        //! [pointer-server]
    } // namespace heap_pointer

    // 3. mpcabi does not check what you receive.
    namespace handles
    {
        struct Session final
        {
            int uses = 0;
        };

        namespace trap
        {
            //! [handle-trap]
            // Whatever pointer a client sends reaches delete: one that it made up, or one that it closed already.
            void close_session(Session* const session)
            {
                delete session;
            }
            //! [handle-trap]
        } // namespace trap

        //! [handle-fix]
        // Sessions by id, each with the connection that opened it. Ids start at 1 and are never reused.
        std::mutex gMutex;
        std::map<std::uint64_t, std::pair<rpc::ConnectionId, std::unique_ptr<Session>>> gSessions;
        std::uint64_t gNextId = 1U;

        std::uint64_t open_session()
        {
            const std::lock_guard<std::mutex> lock{gMutex};
            gSessions.emplace(gNextId, std::make_pair(rpc::currentConnection(), std::make_unique<Session>()));
            return gNextId++;
        }

        // False for an id that this server never gave the calling connection, or that it closed.
        bool close_session(const std::uint64_t id)
        {
            const std::lock_guard<std::mutex> lock{gMutex};
            const auto found = gSessions.find(id);
            if ((found == gSessions.end()) || (found->second.first != rpc::currentConnection()))
            {
                return false;
            }
            gSessions.erase(found);
            return true;
        }
        //! [handle-fix]
    } // namespace handles

    // 4 and 5. A call waits without a timeout; a TransportError during a call leaves the outcome unknown.
    namespace waiting
    {
        mpcabi::test::Gate* gGate = nullptr;
        std::atomic<int> gJobsDone{0};

        // Waits at the gate, so that a call of it stays in progress until the test opens the gate.
        void job()
        {
            static_cast<void>(gGate->pass());
            ++gJobsDone;
        }

        // Never called: it waits for as long as job() runs in the server.
        [[maybe_unused]] void trap(rpc::Client& client)
        {
            //! [wait-trap]
            // Returns once job() returned in the server, however long that takes.
            client.get<void (*)()>("job")();
            //! [wait-trap]
        }

        // Never called: it can count a deposit twice.
        [[maybe_unused]] void retryTrap(rpc::Client& client, const char* const endpoint)
        {
            //! [unknown-trap]
            try
            {
                client.get<long long (*)(long long)>("deposit")(100);
            }
            catch (const rpc::TransportError&)
            {
                // The first deposit may have happened: this one can count it twice.
                client = rpc::connect(endpoint);
                client.get<long long (*)(long long)>("deposit")(100);
            }
            //! [unknown-trap]
        }

        //! [unknown-fix]
        // The client numbers each request and repeats a failed one with its number; the server applies a number once.
        std::mutex gMutex;
        std::set<std::uint64_t> gApplied;
        long long gBalance = 0;

        long long deposit(const std::uint64_t request, const long long amount)
        {
            const std::lock_guard<std::mutex> lock{gMutex};
            if (gApplied.insert(request).second)
            {
                gBalance += amount;
            }
            return gBalance;
        }
        //! [unknown-fix]
    } // namespace waiting

    // 6. Exception types do not cross processes.
    namespace exceptions
    {
        int at(const std::size_t index)
        {
            if (index >= 3U)
            {
                throw std::out_of_range{"index " + std::to_string(index) + " is out of range"};
            }
            return static_cast<int>(index) * 10;
        }

        //! [exception-fix]
        // The server catches the exception and returns a status, from which the client can throw it again.
        struct Found final
        {
            std::int32_t status; // 0: found, 1: out of range
            std::int32_t value;
        };

        Found find(const std::size_t index) noexcept
        {
            try
            {
                return Found{0, at(index)};
            }
            catch (const std::out_of_range&)
            {
                return Found{1, 0};
            }
        }
        //! [exception-fix]
    } // namespace exceptions

    // 7. Only the shape of a signature is checked.
    std::uint32_t half(const std::uint32_t value)
    {
        return value / 2U;
    }

    //! [shape-header]
    // In a header that the server and the client include.
    using Half = std::uint32_t (*)(std::uint32_t);
    //! [shape-header]

    // 9. One client's calls run on several server threads at once.
    namespace server_threads
    {
        namespace trap
        {
            //! [threads-trap]
            // Two client threads that call add_one() at once race on gTotal.
            int gTotal = 0;

            int add_one()
            {
                return ++gTotal;
            }
            //! [threads-trap]
        } // namespace trap

        //! [threads-fix]
        std::atomic<int> gTotal{0};

        int add_one()
        {
            return ++gTotal;
        }

        // Counts the calls of one client thread, which has a server thread of its own.
        int calls_of_this_thread()
        {
            thread_local int calls = 0;
            return ++calls;
        }
        //! [threads-fix]
    } // namespace server_threads

    // 10. Callbacks run on other threads.
    namespace callback_threads
    {
        using Tick = void (*)(int);

        std::mutex gMutex;
        Tick gKept = nullptr;

        // Calls the client back while the client waits in this call.
        void tick_now(const Tick tick)
        {
            tick(1);
        }

        // Keeps the pointer for a later call from any thread of the server.
        void keep(const Tick tick)
        {
            const std::lock_guard<std::mutex> lock{gMutex};
            gKept = tick;
        }

        // Never called: the handler and this thread can use `seen` at once.
        [[maybe_unused]] void trap(rpc::Client& client)
        {
            //! [callback-threads-trap]
            // When the server calls the handler later, it runs on another thread, while this one reads `seen`.
            std::vector<int> seen;
            const rpc::CallbackGuard<Tick> tick = client.registerCallbackWithGuard<Tick>(
                "Tick", [&seen](rpc::CallbackCall&, const int number) { seen.push_back(number); });
            client.get<void (*)(Tick)>("keep")(tick.get());
            std::printf("%zu\n", seen.size());
            //! [callback-threads-trap]
        }
    } // namespace callback_threads

    // 11. Kept pointers can reach another connection.
    namespace reuse
    {
        using Event = void (*)(long);

        std::mutex gMutex;
        Event gKept = nullptr;

        void keep(const Event event)
        {
            const std::lock_guard<std::mutex> lock{gMutex};
            gKept = event;
        }

        //! [reuse-fix]
        // Forgets a pointer that a hook reports, which a later registration may get.
        void forget(const rpc::ReleasedCallback& released)
        {
            const std::lock_guard<std::mutex> lock{gMutex};
            if (released.is(gKept))
            {
                gKept = nullptr;
            }
        }

        rpc::ServerOptions serverOptions()
        {
            rpc::ServerOptions options{};
            options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<Event, 1>{"Event"}};
            options.onCallbackReleased = [](rpc::ConnectionId, const rpc::ReleasedCallback& released)
            { forget(released); };
            options.onDisconnect =
                [](rpc::ConnectionId, const rpc::ReleasedCallback* const released, const std::size_t count)
            {
                for (std::size_t index = 0U; index < count; ++index)
                {
                    forget(released[index]);
                }
            };
            return options;
        }
        //! [reuse-fix]
    } // namespace reuse

    // 12. Nested calls through two clients of one server can deadlock.
    namespace reentry
    {
        using Notify = void (*)(short);

        // Never called: it deadlocks.
        [[maybe_unused]] void trap(rpc::Client& client, const char* const endpoint)
        {
            //! [reentry-trap]
            // The handler calls lookup() through a second Client, so on another server thread, which waits for the
            // lock that update() holds while update() waits for the handler.
            rpc::Client second = rpc::connect(endpoint);
            const auto lookup = second.get<int (*)()>("lookup");
            const rpc::CallbackGuard<Notify> notify = client.registerCallbackWithGuard<Notify>(
                "Notify", [lookup](rpc::CallbackCall&, short) { static_cast<void>(lookup()); });
            client.get<void (*)(Notify)>("update")(notify.get());
            //! [reentry-trap]
        }

        //! [reentry-server]
        // The server runs its functions one at a time.
        std::recursive_mutex gLock;

        int lookup()
        {
            const std::lock_guard<std::recursive_mutex> lock{gLock};
            return 42;
        }

        // Calls the client back while it holds gLock.
        void update(const Notify notify)
        {
            const std::lock_guard<std::recursive_mutex> lock{gLock};
            notify(1);
        }
        //! [reentry-server]
    } // namespace reentry

    // 15. Open a heap before you connect.
    namespace heap_order
    {
        // Never called: the open may find the heap's range taken.
        [[maybe_unused]] void trap(const char* const heapName, const char* const endpoint)
        {
            //! [heap-order-trap]
            rpc::Client client = rpc::connect(endpoint);
            const mpcabi::heap::ClientHeap heap{heapName}; // can throw HeapError (OsError)
            //! [heap-order-trap]
        }

        // Never called: it needs the owner in another process.
        [[maybe_unused]] rpc::Client fix(const char* const heapName, const char* const endpoint)
        {
            //! [heap-order-fix]
            // The heap's range is reserved before connect() maps anything.
            const mpcabi::heap::ClientHeap heap{heapName};
            rpc::Client client = rpc::connect(endpoint);
            //! [heap-order-fix]
            return client;
        }
    } // namespace heap_order

    // 16. Closing waits for the handlers that run.
    namespace handler_lock
    {
        using Progress = void (*)(unsigned);

        Progress gKept = nullptr;

        void keep(const Progress progress)
        {
            gKept = progress;
        }

        // Never called: it deadlocks while a handler that takes stateMutex runs.
        [[maybe_unused]] void trap(rpc::Client& client, std::mutex& stateMutex)
        {
            //! [handler-lock-trap]
            // A running handler waits for stateMutex, and close() waits for the handler.
            const std::lock_guard<std::mutex> lock{stateMutex};
            client.close();
            //! [handler-lock-trap]
        }
    } // namespace handler_lock

    // 18. Heap malloc returns null.
    namespace heap_null
    {
        // Never called: memcpy writes through a null pointer once malloc fails.
        [[maybe_unused]] void trap(mpcabi::heap::ClientHeap& heap, const char* const data, const std::size_t size)
        {
            //! [malloc-trap]
            char* const block = static_cast<char*>(heap.malloc(size));
            std::memcpy(block, data, size);
            //! [malloc-trap]
        }
    } // namespace heap_null
} // namespace

TEST(DocSharpBits, PushedCStringTravelsWithTheCall)
{
    const std::string endpoint = uniqueName("dsb_cstring");
    rpc::FunctionCollection functions;
    functions.bind("length", &cstring::length);
    const rpc::Server server{endpoint.c_str(), functions};
    rpc::Client client = rpc::connect(endpoint.c_str());
    //! [c-string-fix]
    // pushCString() copies the string into the call.
    const auto length = client.getManual<std::size_t (*)(const char*)>(
        "length",
        [](rpc::ManualCall<std::size_t>& call, const char* const text) { return call.invoke(call.pushCString(text)); });
    //! [c-string-fix]
    EXPECT_EQ(length("hello"), 5U);
}

TEST(DocSharpBits, HeapPointerReachesTheClient)
{
    if (mpcabi::test::skipWithoutFaultBackend("DocSharpBits.HeapPointerReachesTheClient"))
    {
        return;
    }
    const std::string heapName = uniqueName("dsb_heap");
    mpcabi::heap::ServerHeap heap{heapName.c_str(), 262144U, 65536U, 4U};
    heap_pointer::gHeap = &heap;
    const std::string endpoint = uniqueName("dsb_pointer");
    rpc::FunctionCollection functions;
    functions.bind("name", &heap_pointer::name);
    const rpc::Server server{endpoint.c_str(), functions};
    rpc::Client client = rpc::connect(endpoint.c_str());
    char* const name = client.get<char* (*)()>("name")();
    // A peer checks the pointer in the same way, against its ClientHeap of the same heap.
    const bool inHeap = heap.heap().contains(name);
    const bool equal = inHeap && (std::strcmp(name, "server") == 0);
    heap.free(name);
    EXPECT_TRUE(inHeap);
    EXPECT_TRUE(equal);
}

TEST(DocSharpBits, HandleTableRefusesUnknownClosedAndForeignIds)
{
    const std::string endpoint = uniqueName("dsb_handles");
    rpc::FunctionCollection functions;
    functions.bind("open_session", &handles::open_session);
    functions.bind("close_session", &handles::close_session);
    // Bound so that it compiles as a server function; no test calls it.
    functions.bind("close_session_unchecked", &handles::trap::close_session);
    const rpc::Server server{endpoint.c_str(), functions};
    rpc::Client client = rpc::connect(endpoint.c_str());
    rpc::Client other = rpc::connect(endpoint.c_str());
    const auto openSession = client.get<std::uint64_t (*)()>("open_session");
    const auto closeSession = client.get<bool (*)(std::uint64_t)>("close_session");
    const auto closeFromOther = other.get<bool (*)(std::uint64_t)>("close_session");
    const std::uint64_t id = openSession();
    EXPECT_FALSE(closeSession(id + 1000U));
    EXPECT_FALSE(closeFromOther(id));
    EXPECT_TRUE(closeSession(id));
    EXPECT_FALSE(closeSession(id));
}

TEST(DocSharpBits, CloseEndsACallInProgress)
{
    mpcabi::test::Gate gate;
    waiting::gGate = &gate;
    const std::string endpoint = uniqueName("dsb_wait");
    rpc::FunctionCollection functions;
    functions.bind("job", &waiting::job);
    const rpc::Server server{endpoint.c_str(), functions};
    rpc::Client client = rpc::connect(endpoint.c_str());
    const auto job = client.get<void (*)()>("job");
    Failure failure{};
    {
        mpcabi::test::ThreadGroup group;
        const mpcabi::test::OpenOnExit openGate{gate};
        group.spawn(
            [&client, &gate]
            {
                static_cast<void>(gate.waitForArrivals(1, std::chrono::seconds{10}));
                //! [wait-fix]
                // Another thread gives up on the call: close() makes it fail at once.
                client.close();
                //! [wait-fix]
            });
        failure = failureOf([job] { job(); });
    }
    EXPECT_TRUE(failure.thrown);
    EXPECT_TRUE(failure.code == mpcabi::LastErrorCode::Closed);
    EXPECT_TRUE(failure.text == "the connection closed during the call of job; its outcome is unknown");
    mpcabi::clearLastError();
}

TEST(DocSharpBits, CallThatFailedDuringItsRunMayHaveRun)
{
    mpcabi::test::Gate gate;
    waiting::gGate = &gate;
    waiting::gJobsDone = 0;
    const std::string endpoint = uniqueName("dsb_unknown");
    rpc::FunctionCollection functions;
    functions.bind("job", &waiting::job);
    functions.bind("deposit", &waiting::deposit);
    rpc::Server server{endpoint.c_str(), functions};
    Failure failure{};
    {
        rpc::Client client = rpc::connect(endpoint.c_str());
        const auto job = client.get<void (*)()>("job");
        mpcabi::test::ThreadGroup group;
        const mpcabi::test::OpenOnExit openGate{gate};
        group.spawn(
            [&client, &gate]
            {
                static_cast<void>(gate.waitForArrivals(1, std::chrono::seconds{10}));
                client.close();
            });
        failure = failureOf([job] { job(); });
    }
    rpc::Client client = rpc::connect(endpoint.c_str());
    const auto deposit = client.get<long long (*)(std::uint64_t, long long)>("deposit");
    const long long first = deposit(7U, 100);
    const long long repeated = deposit(7U, 100);
    client.close();
    server.requestStop();
    server.run();
    // The caller got a TransportError, yet job() ran to its end in the server.
    EXPECT_TRUE(failure.code == mpcabi::LastErrorCode::Closed);
    EXPECT_EQ(waiting::gJobsDone.load(), 1);
    EXPECT_EQ(first, 100);
    EXPECT_EQ(repeated, 100);
    mpcabi::clearLastError();
}

TEST(DocSharpBits, ServerExceptionArrivesAsRemoteError)
{
    const std::string endpoint = uniqueName("dsb_exception");
    rpc::FunctionCollection functions;
    functions.bind("at", &exceptions::at);
    functions.bind("find", &exceptions::find);
    const rpc::Server server{endpoint.c_str(), functions};
    rpc::Client client = rpc::connect(endpoint.c_str());
    const auto at = client.get<int (*)(std::size_t)>("at");
    Failure failure{};
    try
    {
        //! [exception-trap]
        try
        {
            at(7);
        }
        catch (const std::out_of_range& error)
        {
            std::fprintf(stderr, "%s\n", error.what()); // never runs: the client gets rpc::RemoteError
        }
        //! [exception-trap]
    }
    catch (const rpc::RemoteError& error)
    {
        failure = Failure{true, error.code(), error.what()};
    }
    const exceptions::Found found = client.get<exceptions::Found (*)(std::size_t)>("find")(7U);
    EXPECT_TRUE(failure.code == mpcabi::LastErrorCode::Remote);
    EXPECT_TRUE(failure.text == "the call of at failed on the peer: index 7 is out of range");
    EXPECT_EQ(found.status, 1);
    mpcabi::clearLastError();
}

TEST(DocSharpBits, SignatureFingerprintIgnoresSignedness)
{
    const std::string endpoint = uniqueName("dsb_shape");
    rpc::FunctionCollection functions;
    //! [shape-fix]
    // Compiles only when half() has the type Half.
    functions.bind("half", static_cast<Half>(&half));
    //! [shape-fix]
    const rpc::Server server{endpoint.c_str(), functions};
    rpc::Client client = rpc::connect(endpoint.c_str());
    EXPECT_EQ(client.get<Half>("half")(10U), 5U);
    //! [shape-trap]
    // Signed on the client, unsigned on the server: the server accepts the call.
    const auto signedHalf = client.get<std::int32_t (*)(std::int32_t)>("half");
    const std::int32_t result = signedHalf(-2); // 2147483647: the server read 4294967294
    //! [shape-trap]
    EXPECT_EQ(result, 2147483647);
}

TEST(DocSharpBits, BindAfterTheServerStartedIsNotServed)
{
    const std::string name = uniqueName("dsb_bind");
    const char* const endpoint = name.c_str();
    //! [bind-trap]
    rpc::FunctionCollection functions;
    functions.bind("add", &add);
    const rpc::Server server{endpoint, functions};
    functions.bind("subtract", &subtract); // the Server serves its copy, without subtract
    //! [bind-trap]
    rpc::Client client = rpc::connect(endpoint);
    const auto remoteSubtract = client.get<int (*)(int, int)>("subtract");
    const Failure failure = failureOf([remoteSubtract] { static_cast<void>(remoteSubtract(5, 3)); });
    EXPECT_TRUE(failure.code == mpcabi::LastErrorCode::InvalidName);
    EXPECT_TRUE(failure.text == "the peer refused the call of subtract: no function of this name is bound");
    EXPECT_EQ(client.get<int (*)(int, int)>("add")(2, 3), 5);
    mpcabi::clearLastError();
}

TEST(DocSharpBits, EachClientThreadHasAServerThreadOfItsOwn)
{
    const std::string endpoint = uniqueName("dsb_threads");
    rpc::FunctionCollection functions;
    functions.bind("add_one", &server_threads::add_one);
    functions.bind("calls_of_this_thread", &server_threads::calls_of_this_thread);
    // Bound so that it compiles as a server function; no test calls it.
    functions.bind("add_one_unsynchronized", &server_threads::trap::add_one);
    const rpc::Server server{endpoint.c_str(), functions};
    rpc::Client client = rpc::connect(endpoint.c_str());
    const auto addOne = client.get<int (*)()>("add_one");
    const auto callsOfThisThread = client.get<int (*)()>("calls_of_this_thread");
    std::vector<int> counts(4U, 0);
    {
        mpcabi::test::ThreadGroup group;
        for (std::size_t index = 0U; index < 2U; ++index)
        {
            group.spawn(
                [&counts, addOne, callsOfThisThread, index]
                {
                    static_cast<void>(addOne());
                    counts[index * 2U] = callsOfThisThread();
                    counts[(index * 2U) + 1U] = callsOfThisThread();
                });
        }
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_EQ(server_threads::gTotal.load(), 2);
    EXPECT_TRUE(counts == (std::vector<int>{1, 2, 1, 2}));
}

TEST(DocSharpBits, HandlerRunsOnTheWaitingThreadOrOnAThreadOfTheClient)
{
    using callback_threads::Tick;
    const std::string endpoint = uniqueName("dsb_cbthreads");
    rpc::ServerOptions options{};
    options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<Tick, 1>{"Tick"}};
    rpc::FunctionCollection functions;
    functions.bind("tick_now", &callback_threads::tick_now);
    functions.bind("keep", &callback_threads::keep);
    const rpc::Server server{endpoint.c_str(), functions, options};
    rpc::Client client = rpc::connect(endpoint.c_str());
    //! [callback-threads-fix]
    // The handler takes a lock, since it may run on another thread than this one.
    std::mutex seenMutex;
    std::map<int, std::thread::id> seen;
    const auto handler = [&seenMutex, &seen](rpc::CallbackCall&, const int number)
    {
        const std::lock_guard<std::mutex> lock{seenMutex};
        seen[number] = std::this_thread::get_id();
    };
    const rpc::CallbackGuard<Tick> tick = client.registerCallbackWithGuard<Tick>("Tick", handler);
    client.get<void (*)(Tick)>("tick_now")(tick.get()); // the handler runs on this thread
    client.get<void (*)(Tick)>("keep")(tick.get());
    //! [callback-threads-fix]
    // A thread of the server calls the kept pointer, so the handler runs on a thread of the Client.
    std::thread firing{[] { callback_threads::gKept(2); }};
    firing.join();
    const std::lock_guard<std::mutex> lock{seenMutex};
    EXPECT_TRUE(seen[1] == std::this_thread::get_id());
    EXPECT_TRUE((seen[2] != std::thread::id{}) && (seen[2] != std::this_thread::get_id()));
}

TEST(DocSharpBits, ReleasedStubReachesTheNextRegistration)
{
    using reuse::Event;
    const std::string endpoint = uniqueName("dsb_reuse");
    rpc::FunctionCollection functions;
    functions.bind("keep", &reuse::keep);
    const rpc::Server server{endpoint.c_str(), functions, reuse::serverOptions()};
    rpc::Client first = rpc::connect(endpoint.c_str());
    rpc::Client second = rpc::connect(endpoint.c_str());
    Event stale = nullptr;
    {
        const rpc::CallbackGuard<Event> event =
            first.registerCallbackWithGuard<Event>("Event", [](rpc::CallbackCall&, long) {});
        stale = event.get();
        first.get<void (*)(Event)>("keep")(stale);
    }
    // The guard released the stub, which the server frees once onCallbackReleased returned.
    std::atomic<long> secondGot{0};
    std::unique_ptr<rpc::CallbackGuard<Event>> event;
    const bool registered = mpcabi::test::waitUntil(
        [&second, &secondGot, &event]
        {
            try
            {
                event = std::make_unique<rpc::CallbackGuard<Event>>(second.registerCallbackWithGuard<Event>(
                    "Event", [&secondGot](rpc::CallbackCall&, const long value) { secondGot = value; }));
            }
            catch (const rpc::CallbackError&)
            {
                return false;
            }
            return true;
        },
        std::chrono::seconds{10});
    ASSERT_EQ(registered, true);
    // The set has one stub, so the second client got the pointer that the first one released.
    EXPECT_TRUE(event->get() == stale);
    {
        const std::lock_guard<std::mutex> lock{reuse::gMutex};
        EXPECT_TRUE(reuse::gKept == nullptr);
    }
    // A pointer kept past its release calls whoever registered next.
    stale(5);
    EXPECT_EQ(secondGot.load(), 5L);
    mpcabi::clearLastError();
}

TEST(DocSharpBits, HandlerCallsTheServerThroughTheSameClient)
{
    using reentry::Notify;
    const std::string endpoint = uniqueName("dsb_reentry");
    rpc::ServerOptions options{};
    options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<Notify, 1>{"Notify"}};
    rpc::FunctionCollection functions;
    functions.bind("lookup", &reentry::lookup);
    functions.bind("update", &reentry::update);
    const rpc::Server server{endpoint.c_str(), functions, options};
    rpc::Client client = rpc::connect(endpoint.c_str());
    int found = 0;
    //! [reentry-fix]
    // Through the same Client, lookup() runs on the server thread that waits in update() and holds the lock.
    const auto lookup = client.get<int (*)()>("lookup");
    const rpc::CallbackGuard<Notify> notify = client.registerCallbackWithGuard<Notify>(
        "Notify", [lookup, &found](rpc::CallbackCall&, short) { found = lookup(); });
    client.get<void (*)(Notify)>("update")(notify.get());
    //! [reentry-fix]
    EXPECT_EQ(found, 42);
}

TEST(DocSharpBits, NoexceptPointerReturnsAValueAndSetsTheLastError)
{
    const std::string endpoint = uniqueName("dsb_noexcept");
    const rpc::Server server{endpoint.c_str(), rpc::FunctionCollection{}};
    rpc::Client client = rpc::connect(endpoint.c_str());
    //! [noexcept-trap]
    // The server binds no value_at: the call fails and returns 0, as a call that succeeds may.
    const auto valueAt = client.get<int (*)(int) noexcept>("value_at");
    const int value = valueAt(5);
    //! [noexcept-trap]
    EXPECT_EQ(value, 0);
    //! [noexcept-fix]
    mpcabi::clearLastError(); // a call that succeeds leaves the last error as it was
    const int checked = valueAt(5);
    if (mpcabi::lastErrorCode() != mpcabi::LastErrorCode::None)
    {
        std::fprintf(stderr, "value_at failed: %s\n", mpcabi::lastErrorMessage());
    }
    //! [noexcept-fix]
    EXPECT_EQ(checked, 0);
    EXPECT_TRUE(mpcabi::lastErrorCode() == mpcabi::LastErrorCode::InvalidName);
    mpcabi::clearLastError();
}

TEST(DocSharpBits, LinkLimitHoldsUntilAThreadReleasesItsLink)
{
    const std::string endpoint = uniqueName("dsb_links");
    rpc::FunctionCollection functions;
    functions.bind("add", &add);
    rpc::ServerOptions options{};
    options.maxLinksPerConnection = 1U;
    const rpc::Server server{endpoint.c_str(), functions, options};
    rpc::Client client = rpc::connect(endpoint.c_str());
    const auto remoteAdd = client.get<int (*)(int, int)>("add");
    EXPECT_EQ(remoteAdd(1, 2), 3); // this thread holds the connection's only link
    Failure refused{};
    bool admitted = false;
    {
        mpcabi::test::Gate released;
        mpcabi::test::ThreadGroup group;
        const mpcabi::test::OpenOnExit openGate{released};
        group.spawn(
            [&refused, &admitted, &released, remoteAdd]
            {
                refused = failureOf([remoteAdd] { static_cast<void>(remoteAdd(3, 4)); });
                static_cast<void>(released.pass());
                // The server frees the released link once its server thread ended.
                const Clock::time_point deadline = Clock::now() + std::chrono::seconds{10};
                while (!admitted && (Clock::now() < deadline))
                {
                    admitted = !failureOf([remoteAdd] { static_cast<void>(remoteAdd(3, 4)); }).thrown;
                    if (!admitted)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds{5});
                    }
                }
            });
        EXPECT_TRUE(released.waitForArrivals(1, std::chrono::seconds{10}));
        //! [links-fix]
        // This thread makes no more calls: its link and its server thread end.
        client.releaseCurrentThread();
        //! [links-fix]
        released.open();
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_TRUE(refused.code == mpcabi::LastErrorCode::Exhausted);
    EXPECT_TRUE(refused.text == "link limit reached: maxLinksPerConnection = 1 (ServerOptions::maxLinksPerConnection)");
    EXPECT_TRUE(admitted);
    mpcabi::clearLastError();
}

TEST(DocSharpBits, HeapWindowInUseFailsTheOpen)
{
    if (mpcabi::test::skipWithoutFaultBackend("DocSharpBits.HeapWindowInUseFailsTheOpen"))
    {
        return;
    }
    const std::string heapName = uniqueName("dsb_window");
    // The owner's window takes the heap's range in this process, as a connection's mapping can in a peer.
    const mpcabi::heap::ServerHeap owner{heapName.c_str(), 262144U, 65536U, 4U};
    Failure failure{};
    try
    {
        const mpcabi::heap::ClientHeap heap{heapName.c_str()};
    }
    catch (const mpcabi::heap::HeapError& error)
    {
        failure = Failure{true, error.code(), error.what()};
    }
    EXPECT_TRUE(failure.code == mpcabi::LastErrorCode::OsError);
    EXPECT_TRUE(failure.text.rfind("shared heap window at ", 0U) == 0U);
}

TEST(DocSharpBits, CloseWaitsForARunningHandler)
{
    using handler_lock::Progress;
    const std::string endpoint = uniqueName("dsb_handlerlock");
    rpc::ServerOptions options{};
    options.callbackStubs = rpc::CallbackStubs{rpc::CallbackStubSet<Progress, 1>{"Progress"}};
    rpc::FunctionCollection functions;
    functions.bind("keep", &handler_lock::keep);
    const rpc::Server server{endpoint.c_str(), functions, options};
    rpc::Client client = rpc::connect(endpoint.c_str());
    mpcabi::test::Gate running;
    std::atomic<bool> handlerReturned{false};
    bool returnedFirst = false;
    {
        const Progress progress =
            client.registerCallback<Progress>("Progress",
                                              [&running, &handlerReturned](rpc::CallbackCall&, unsigned)
                                              {
                                                  static_cast<void>(running.pass());
                                                  handlerReturned = true;
                                              });
        client.get<void (*)(Progress)>("keep")(progress);
        mpcabi::test::ThreadGroup group;
        const mpcabi::test::OpenOnExit openGate{running};
        // A thread of the server calls the kept pointer: the handler runs on a thread of the Client and waits.
        group.spawn([] { handler_lock::gKept(1U); });
        EXPECT_TRUE(running.waitForArrivals(1, std::chrono::seconds{10}));
        group.spawn(
            [&client, &handlerReturned, &returnedFirst]
            {
                client.close(); // returns once the running handler returned
                returnedFirst = handlerReturned.load();
            });
        running.open();
        group.joinAll();
        mpcabi::test::expectNoWorkerFailure(group);
    }
    EXPECT_TRUE(returnedFirst);
    mpcabi::clearLastError();
}

TEST(DocSharpBits, ForkedChildCannotUseTheConnection)
{
#if !defined(_WIN32)
    const std::string endpoint = uniqueName("dsb_fork");
    rpc::FunctionCollection functions;
    functions.bind("add", &add);
    const rpc::Server server{endpoint.c_str(), functions};
    rpc::Client client = rpc::connect(endpoint.c_str());
    const auto remoteAdd = client.get<int (*)(int, int)>("add");
    EXPECT_EQ(remoteAdd(1, 2), 3);
    std::fflush(nullptr);
    const pid_t child = ::fork();
    if (child == 0)
    {
        // The child's call fails at once, without touching the parent's connection.
        const Failure failure = failureOf([remoteAdd] { static_cast<void>(remoteAdd(1, 2)); });
        const bool expected =
            (failure.code == mpcabi::LastErrorCode::Closed) &&
            (failure.text == "the connection was created before fork; it is not usable in this process");
        ::_exit(expected ? 0 : 1);
    }
    ASSERT_EQ(child > 0, true);
    int status = -1;
    const Clock::time_point deadline = Clock::now() + std::chrono::seconds{10};
    pid_t reaped = ::waitpid(child, &status, WNOHANG);
    while ((reaped == 0) && (Clock::now() < deadline))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
        reaped = ::waitpid(child, &status, WNOHANG);
    }
    if (reaped == 0)
    {
        static_cast<void>(::kill(child, SIGKILL));
        static_cast<void>(::waitpid(child, &status, 0));
    }
    EXPECT_TRUE(WIFEXITED(status) && (WEXITSTATUS(status) == 0));
    EXPECT_EQ(remoteAdd(1, 2), 3);
#endif
}

TEST(DocSharpBits, MallocReturnsNullAndSaysWhy)
{
    if (mpcabi::test::skipWithoutFaultBackend("DocSharpBits.MallocReturnsNullAndSaysWhy"))
    {
        return;
    }
    const std::string heapName = uniqueName("dsb_malloc");
    mpcabi::heap::ServerHeap heap{heapName.c_str(), 262144U, 65536U, 4U};
    const std::size_t size = heap.heap().maxAllocationBytes() + 1U;
    //! [malloc-fix]
    // One allocation fits in one segment; past that, or once the heap is full, malloc returns null.
    char* const block = static_cast<char*>(heap.malloc(size));
    if (block == nullptr)
    {
        std::fprintf(stderr, "%s\n", mpcabi::lastErrorMessage());
    }
    //! [malloc-fix]
    EXPECT_TRUE(block == nullptr);
    EXPECT_TRUE(mpcabi::lastErrorCode() == mpcabi::LastErrorCode::InvalidArgument);
    EXPECT_TRUE(endsWith(mpcabi::lastErrorMessage(),
                         ": an allocation takes 1 to maxAllocationBytes() bytes, which a larger segmentBytes raises"));
    mpcabi::clearLastError();
}

TEST(DocSharpBits, RefreshMapsTheSegmentsAddedSince)
{
    if (mpcabi::test::skipWithoutFaultBackend("DocSharpBits.RefreshMapsTheSegmentsAddedSince"))
    {
        return;
    }
    const std::string heapName = uniqueName("dsb_refresh");
    mpcabi::heap::ServerHeap heap{heapName.c_str(), 262144U, 65536U, 4U};
    mpcabi::clearLastError();
    //! [refresh-fix]
    // Maps the segments that the owner added since this process mapped the heap.
    if (!heap.refresh())
    {
        std::fprintf(stderr, "%s\n", mpcabi::lastErrorMessage());
    }
    //! [refresh-fix]
    EXPECT_TRUE(mpcabi::lastErrorCode() == mpcabi::LastErrorCode::None);
}
