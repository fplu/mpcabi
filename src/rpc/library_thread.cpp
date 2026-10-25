// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <cstddef>
#include <limits>
#include <memory>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/library_thread.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/detail/thread_state.hpp>
#include <new>
#include <string>
#include <utility>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <climits>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#endif

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

#if defined(_WIN32)
    struct LibraryThreadEnd final
    {
        LibraryThreadEnd() noexcept = default;

        ~LibraryThreadEnd() noexcept
        {
            if (event != nullptr)
            {
                static_cast<void>(::CloseHandle(event));
            }
        }

        LibraryThreadEnd(const LibraryThreadEnd&) = delete;
        LibraryThreadEnd& operator=(const LibraryThreadEnd&) = delete;

        /// Manual-reset event.
        HANDLE event = nullptr;
    };
#endif

    namespace
    {
        using mpcabi::detail::LastErrorCode;

        /// What a new thread needs; the thread owns it from the moment it starts.
        struct Launch final
        {
            LibraryRole role;
            ThreadOptions options;
            std::function<void()> body;
            std::unique_ptr<ThreadState> state;

            /// currentForkGeneration() when the thread was created.
            std::uint64_t forkGeneration;
#if defined(_WIN32)
            std::shared_ptr<LibraryThreadEnd> end;
#endif
        };

        void nameCurrentThread(const char* const name) noexcept
        {
#if defined(_WIN32)
            // Looked up at run time: SetThreadDescription needs Windows 10 1607 and only KernelBase.dll exports it
            // there, and declaring it would need a newer _WIN32_WINNT.
            using SetThreadDescriptionFunction = HRESULT(WINAPI*)(HANDLE, PCWSTR);
            const HMODULE kernelBase = ::GetModuleHandleA("KernelBase.dll");
            if (kernelBase == nullptr)
            {
                return;
            }
            // Through void (*)(), which Clang's -Wcast-function-type-mismatch accepts as a generic function type.
            const auto setDescription = reinterpret_cast<SetThreadDescriptionFunction>(
                reinterpret_cast<void (*)()>(::GetProcAddress(kernelBase, "SetThreadDescription")));
            if (setDescription == nullptr)
            {
                return;
            }
            wchar_t wide[16] = {};
            for (std::size_t index = 0U; ((index + 1U) < (sizeof(wide) / sizeof(wide[0]))) && (name[index] != '\0');
                 ++index)
            {
                wide[index] = static_cast<wchar_t>(name[index]);
            }
            static_cast<void>(setDescription(::GetCurrentThread(), wide));
#else
            static_cast<void>(::pthread_setname_np(::pthread_self(), name));
#endif
        }

        /// Body of every library thread.
        void runLibraryThread(Launch& launch) noexcept
        {
            adoptThreadState(std::move(launch.state));
            nameCurrentThread(libraryThreadName(launch.role));
            if (launch.options.onStart != nullptr)
            {
                launch.options.onStart(launch.options.user);
            }
            try
            {
                // An onStart that forked returns in the child too, where the body must not run.
                if (launch.forkGeneration == currentForkGeneration())
                {
                    launch.body();
                }
            }
            catch (...) // NOLINT(bugprone-empty-catch): bodies report their own failures
            {
                // An escaped exception must not terminate the process.
            }
            // Captures go before onExit, which may detach the thread from a runtime that their destructors still need.
            launch.body = nullptr;
            if (launch.options.onExit != nullptr)
            {
                launch.options.onExit(launch.options.user);
            }
#if defined(_WIN32)
            // join() waits for this, not for the exit, which takes the loader lock that a joining thread_local
            // destructor holds.
            static_cast<void>(::SetEvent(launch.end->event));
#endif
        }

#if defined(_WIN32)
        unsigned __stdcall startLibraryThread(void* const argument) noexcept
        {
            const std::unique_ptr<Launch> launch{static_cast<Launch*>(argument)};
            runLibraryThread(*launch);
            return 0U;
        }
#else
        void* startLibraryThread(void* const argument) noexcept
        {
            const std::unique_ptr<Launch> launch{static_cast<Launch*>(argument)};
            runLibraryThread(*launch);
            return nullptr;
        }

        /// `requested` raised to PTHREAD_STACK_MIN and rounded up to whole pages.
        std::size_t posixStackBytes(const std::size_t requested) noexcept
        {
            // PTHREAD_STACK_MIN is a sysconf() call returning long on glibc 2.34 and later, a constant before.
            const long minimum = static_cast<long>(PTHREAD_STACK_MIN);
            std::size_t bytes = requested;
            if ((minimum > 0L) && (bytes < static_cast<std::size_t>(minimum)))
            {
                bytes = static_cast<std::size_t>(minimum);
            }
            const long page = ::sysconf(_SC_PAGESIZE);
            if (page > 0L)
            {
                const auto pageBytes = static_cast<std::size_t>(page);
                if (bytes <= (std::numeric_limits<std::size_t>::max() - pageBytes))
                {
                    bytes = ((bytes + pageBytes - 1U) / pageBytes) * pageBytes;
                }
            }
            return bytes;
        }

        /// Destroys a pthread_attr_t on scope exit.
        class ThreadAttributes final
        {
          public:
            ThreadAttributes() noexcept : attributes_{}, valid_{::pthread_attr_init(&attributes_) == 0} {}

            ~ThreadAttributes() noexcept
            {
                if (valid_)
                {
                    static_cast<void>(::pthread_attr_destroy(&attributes_));
                }
            }

            ThreadAttributes(const ThreadAttributes&) = delete;
            ThreadAttributes& operator=(const ThreadAttributes&) = delete;

            bool valid() const noexcept
            {
                return valid_;
            }

            pthread_attr_t* get() noexcept
            {
                return &attributes_;
            }

          private:
            pthread_attr_t attributes_;
            bool valid_;
        };
#endif

        /// Allocates what the new thread needs. An allocation failure is a thread-start failure.
        std::unique_ptr<Launch> makeLaunch(const LibraryRole role, const std::uint64_t ownerSerial,
                                           const ThreadOptions& options, std::function<void()> body)
        {
            registerForkHandlers();
            try
            {
                std::unique_ptr<ThreadState> state = makeLibraryThreadState(ownerSerial, role);
#if defined(_WIN32)
                return std::unique_ptr<Launch>{new Launch{role, options, std::move(body), std::move(state),
                                                          currentForkGeneration(),
                                                          std::make_shared<LibraryThreadEnd>()}};
#else
                return std::unique_ptr<Launch>{
                    new Launch{role, options, std::move(body), std::move(state), currentForkGeneration()}};
#endif
            }
            catch (const std::bad_alloc&)
            {
                fail<RpcError>(LastErrorCode::Exhausted,
                               std::string{"out of memory starting library thread "} + libraryThreadName(role));
            }
        }
    } // namespace

    const char* libraryThreadName(const LibraryRole role) noexcept
    {
        switch (role)
        {
        case LibraryRole::Accept:
            return "mpcabi-acc";
        case LibraryRole::ServerWatcher:
            return "mpcabi-n";
        case LibraryRole::ServerResponder:
            return "mpcabi-s";
        case LibraryRole::ClientWatcher:
            return "mpcabi-m";
        case LibraryRole::ClientResponder:
            return "mpcabi-cb";
        case LibraryRole::None:
            break;
        }
        return "mpcabi";
    }

#if defined(_WIN32)
    LibraryThread::LibraryThread() noexcept
        : handle_{nullptr}, threadId_{0UL}, forkGeneration_{currentForkGeneration()}, joinable_{false}
    {
    }

    LibraryThread::LibraryThread(const LibraryRole role, const std::uint64_t ownerSerial, const ThreadOptions& options,
                                 std::function<void()> body)
        : handle_{nullptr}, threadId_{0UL}, forkGeneration_{currentForkGeneration()}, joinable_{false}
    {
        if (options.stackBytes > std::numeric_limits<unsigned>::max())
        {
            fail<RpcError>(LastErrorCode::InvalidArgument,
                           "ThreadOptions::stackBytes is " + std::to_string(options.stackBytes) +
                               "; Windows thread stacks are limited to " +
                               std::to_string(std::numeric_limits<unsigned>::max()) + " bytes");
        }
        std::unique_ptr<Launch> launch = makeLaunch(role, ownerSerial, options, std::move(body));
        launch->end->event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (launch->end->event == nullptr)
        {
            fail<RpcError>(LastErrorCode::Exhausted, std::string{"cannot start library thread "} +
                                                         libraryThreadName(role) + ": CreateEventW failed with error " +
                                                         std::to_string(::GetLastError()));
        }
        // Taken before the thread starts: it owns the launch from then on.
        std::shared_ptr<LibraryThreadEnd> end = launch->end;
        unsigned threadId = 0U;
        const std::uintptr_t handle =
            ::_beginthreadex(nullptr, static_cast<unsigned>(options.stackBytes), &startLibraryThread, launch.get(),
                             STACK_SIZE_PARAM_IS_A_RESERVATION, &threadId);
        if (handle == 0U)
        {
            fail<RpcError>(LastErrorCode::Exhausted,
                           std::string{"cannot start library thread "} + libraryThreadName(role));
        }
        static_cast<void>(launch.release()); // NOLINT(bugprone-unused-return-value): the thread owns the launch now
        // NOLINTNEXTLINE(performance-no-int-to-ptr): _beginthreadex returns the thread HANDLE as an integer
        handle_ = reinterpret_cast<void*>(handle);
        threadId_ = threadId;
        end_ = std::move(end);
        joinable_ = true;
    }

    LibraryThread::LibraryThread(LibraryThread&& other) noexcept
        : handle_{other.handle_}, threadId_{other.threadId_}, end_{std::move(other.end_)},
          forkGeneration_{other.forkGeneration_}, joinable_{other.joinable_}
    {
        other.handle_ = nullptr;
        other.joinable_ = false;
    }

    LibraryThread& LibraryThread::operator=(LibraryThread&& other) noexcept
    {
        if (this != &other)
        {
            release();
            handle_ = other.handle_;
            threadId_ = other.threadId_;
            end_ = std::move(other.end_);
            forkGeneration_ = other.forkGeneration_;
            joinable_ = other.joinable_;
            other.handle_ = nullptr;
            other.joinable_ = false;
        }
        return *this;
    }

    bool LibraryThread::isCurrentThread() const noexcept
    {
        return joinable_ && (::GetCurrentThreadId() == threadId_);
    }

    void LibraryThread::join()
    {
        if (!joinable_)
        {
            return;
        }
        if (isCurrentThread())
        {
            fail<RpcError>(LastErrorCode::RuntimeError, "a library thread cannot join itself");
        }
        if (::WaitForSingleObject(end_->event, INFINITE) != WAIT_OBJECT_0)
        {
            fail<RpcError>(LastErrorCode::OsError,
                           "waiting for a library thread failed: error " + std::to_string(::GetLastError()));
        }
        release();
    }

    void LibraryThread::release() noexcept
    {
        if (joinable_)
        {
            static_cast<void>(::CloseHandle(handle_));
            handle_ = nullptr;
            end_.reset();
            joinable_ = false;
        }
    }
#else
    LibraryThread::LibraryThread() noexcept : handle_{}, forkGeneration_{currentForkGeneration()}, joinable_{false} {}

    LibraryThread::LibraryThread(const LibraryRole role, const std::uint64_t ownerSerial, const ThreadOptions& options,
                                 std::function<void()> body)
        : handle_{}, forkGeneration_{currentForkGeneration()}, joinable_{false}
    {
        std::unique_ptr<Launch> launch = makeLaunch(role, ownerSerial, options, std::move(body));
        ThreadAttributes attributes{};
        if (!attributes.valid())
        {
            fail<RpcError>(LastErrorCode::Exhausted, std::string{"cannot start library thread "} +
                                                         libraryThreadName(role) + ": pthread_attr_init failed");
        }
        if (options.stackBytes != 0U)
        {
            const std::size_t stackBytes = posixStackBytes(options.stackBytes);
            if (::pthread_attr_setstacksize(attributes.get(), stackBytes) != 0)
            {
                fail<RpcError>(LastErrorCode::Exhausted, std::string{"cannot start library thread "} +
                                                             libraryThreadName(role) + " with a stack of " +
                                                             std::to_string(stackBytes) + " bytes");
            }
        }

        // The new thread inherits the creating thread's mask.
        sigset_t blocked;
        static_cast<void>(::sigfillset(&blocked));
        static_cast<void>(::sigdelset(&blocked, SIGSEGV));
        static_cast<void>(::sigdelset(&blocked, SIGBUS));
        static_cast<void>(::sigdelset(&blocked, SIGFPE));
        static_cast<void>(::sigdelset(&blocked, SIGILL));
        static_cast<void>(::sigdelset(&blocked, SIGTRAP));
        static_cast<void>(::sigdelset(&blocked, SIGSYS));
        sigset_t previous;
        static_cast<void>(::sigemptyset(&previous));
        const bool masked = ::pthread_sigmask(SIG_SETMASK, &blocked, &previous) == 0;
        const int result = ::pthread_create(&handle_, attributes.get(), &startLibraryThread, launch.get());
        if (masked)
        {
            static_cast<void>(::pthread_sigmask(SIG_SETMASK, &previous, nullptr));
        }
        if (result != 0)
        {
            fail<RpcError>(LastErrorCode::Exhausted, std::string{"cannot start library thread "} +
                                                         libraryThreadName(role) + ": pthread_create failed with " +
                                                         std::to_string(result));
        }
        static_cast<void>(launch.release()); // NOLINT(bugprone-unused-return-value): the thread owns the launch now
        joinable_ = true;
    }

    LibraryThread::LibraryThread(LibraryThread&& other) noexcept
        : handle_{other.handle_}, forkGeneration_{other.forkGeneration_}, joinable_{other.joinable_}
    {
        other.joinable_ = false;
    }

    LibraryThread& LibraryThread::operator=(LibraryThread&& other) noexcept
    {
        if (this != &other)
        {
            release();
            handle_ = other.handle_;
            forkGeneration_ = other.forkGeneration_;
            joinable_ = other.joinable_;
            other.joinable_ = false;
        }
        return *this;
    }

    bool LibraryThread::isCurrentThread() const noexcept
    {
        return joinable_ && (::pthread_equal(::pthread_self(), handle_) != 0);
    }

    void LibraryThread::join()
    {
        if (!joinable_)
        {
            return;
        }
        if (forkGeneration_ != currentForkGeneration())
        {
            // A fork child has only the thread that forked; the handle names a thread of the parent.
            joinable_ = false;
            return;
        }
        if (isCurrentThread())
        {
            fail<RpcError>(LastErrorCode::RuntimeError, "a library thread cannot join itself");
        }
        const int result = ::pthread_join(handle_, nullptr);
        if (result != 0)
        {
            fail<RpcError>(LastErrorCode::OsError, "pthread_join failed with " + std::to_string(result));
        }
        joinable_ = false;
    }

    void LibraryThread::release() noexcept
    {
        if (joinable_)
        {
            joinable_ = false;
            if (forkGeneration_ == currentForkGeneration())
            {
                static_cast<void>(::pthread_detach(handle_));
            }
        }
    }
#endif

    LibraryThread::~LibraryThread() noexcept
    {
        release();
    }

    bool LibraryThread::joinable() const noexcept
    {
        return joinable_;
    }

    void LibraryThread::detach() noexcept
    {
        release();
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
