// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#pragma once

#include <atomic>
#include <mpcabi/rpc.hpp>
#include <mutex>
#include <thread>

namespace examples
{
    /// Stops a Server when request() runs: from a server function, on Ctrl+C, or on POSIX on SIGTERM. Build one per
    /// process first thing in main(), before anything starts a thread: on POSIX it blocks SIGINT and SIGTERM, so every
    /// later thread, those of mpcabi included, inherits the mask, and a thread of its own takes them with sigwait().
    /// On Windows a console control handler takes Ctrl+C and Ctrl+Break. No signal handler calls mpcabi.
    class StopSignals final
    {
      public:
        /// \throws std::system_error when the signals cannot be blocked or the handler cannot be installed
        StopSignals();

        /// POSIX: the signals stay blocked, so one that arrives while the process exits does not kill it.
        ~StopSignals();

        StopSignals(const StopSignals&) = delete;
        StopSignals& operator=(const StopSignals&) = delete;

        /// Asks the server of run() to stop; before run(), the server stops as soon as run() starts. Thread-safe.
        void request() noexcept;

        /// Runs `server` as Server::run() does; meanwhile request() stops it.
        void run(mpcabi::rpc::Server& server);

      private:
        std::mutex mutex_;
        mpcabi::rpc::Server* server_ = nullptr;
        bool requested_ = false;
#if !defined(_WIN32)
        std::atomic<bool> closing_{false};
        std::thread waiter_;
#endif
    };
} // namespace examples
