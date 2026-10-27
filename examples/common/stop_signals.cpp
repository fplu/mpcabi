// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "stop_signals.hpp"

#include <system_error>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <pthread.h>
#endif

namespace examples
{
#if defined(_WIN32)
    namespace
    {
        std::mutex gHandlerMutex;
        StopSignals* gStopSignals = nullptr;

        //! [windows-handler]
        // Windows runs it on a thread of its own for each Ctrl+C or Ctrl+Break; TRUE keeps the process alive.
        BOOL WINAPI onConsoleControl(const DWORD event) noexcept
        {
            if ((event != CTRL_C_EVENT) && (event != CTRL_BREAK_EVENT))
            {
                return FALSE;
            }
            const std::lock_guard<std::mutex> lock{gHandlerMutex};
            if (gStopSignals != nullptr)
            {
                gStopSignals->request();
            }
            return TRUE;
        }
        //! [windows-handler]
    } // namespace

    StopSignals::StopSignals()
    {
        const std::lock_guard<std::mutex> lock{gHandlerMutex};
        if (::SetConsoleCtrlHandler(&onConsoleControl, TRUE) == FALSE)
        {
            throw std::system_error{static_cast<int>(::GetLastError()), std::system_category(),
                                    "SetConsoleCtrlHandler"};
        }
        gStopSignals = this;
    }

    StopSignals::~StopSignals()
    {
        static_cast<void>(::SetConsoleCtrlHandler(&onConsoleControl, FALSE));
        // A handler that runs now finishes first.
        const std::lock_guard<std::mutex> lock{gHandlerMutex};
        gStopSignals = nullptr;
    }
#else
    StopSignals::StopSignals()
    {
        //! [posix-waiter]
        sigset_t signals;
        sigemptyset(&signals);
        sigaddset(&signals, SIGINT);
        sigaddset(&signals, SIGTERM);
        // Threads inherit the mask of the thread that starts them, so no later thread gets these signals.
        const int blocked = ::pthread_sigmask(SIG_BLOCK, &signals, nullptr);
        if (blocked != 0)
        {
            throw std::system_error{blocked, std::generic_category(), "pthread_sigmask"};
        }
        // sigwait() takes them outside any signal handler, so request() may lock a mutex and call mpcabi.
        waiter_ = std::thread{[this, signals]
                              {
                                  int number = 0;
                                  while ((::sigwait(&signals, &number) == 0) && !closing_.load())
                                  {
                                      request();
                                  }
                              }};
        //! [posix-waiter]
    }

    StopSignals::~StopSignals()
    {
        closing_.store(true);
        // Wakes the waiter, which then returns: SIGTERM is blocked in every thread, so sigwait() takes it.
        // NOLINTNEXTLINE(bugprone-bad-signal-to-kill-thread)
        static_cast<void>(::pthread_kill(waiter_.native_handle(), SIGTERM));
        waiter_.join();
    }
#endif

    //! [request-and-run]
    void StopSignals::request() noexcept
    {
        const std::lock_guard<std::mutex> lock{mutex_};
        requested_ = true;
        if (server_ != nullptr)
        {
            server_->requestStop();
        }
    }

    void StopSignals::run(mpcabi::rpc::Server& server)
    {
        // Detaches the server however run() ends, so request() never reaches it afterwards.
        struct Attachment final
        {
            StopSignals& owner;

            ~Attachment()
            {
                const std::lock_guard<std::mutex> lock{owner.mutex_};
                owner.server_ = nullptr;
            }
        };
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            server_ = &server;
            if (requested_)
            {
                server.requestStop();
            }
        }
        const Attachment attachment{*this};
        server.run();
    }
    //! [request-and-run]
} // namespace examples
