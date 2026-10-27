// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The remote implementation of vector_math.hpp: each function calls the server of server.cpp through the wire API of
// vector_math_wire.hpp.

#include "vector_math.hpp"
#include "vector_math_wire.hpp"

#include <chrono>
#include <cstdint>
#include <exception>
#include <mpcabi/heap.hpp>
#include <mpcabi/rpc.hpp>
#include <stdexcept>
#include <thread>
#include <utility>

namespace vector_math
{
    namespace
    {
        namespace rpc = mpcabi::rpc;

        /// The first exception that a callback threw during the current call of this thread: the handlers of a call
        /// run on the thread that waits in it.
        thread_local std::exception_ptr tCallbackFailure;

        void keepCallbackFailure() noexcept
        {
            if (tCallbackFailure == nullptr)
            {
                tCallbackFailure = std::current_exception();
            }
        }

        void rethrowCallbackFailure()
        {
            if (tCallbackFailure != nullptr)
            {
                std::rethrow_exception(std::exchange(tCallbackFailure, nullptr));
            }
        }

        // Opens heap `name`, trying again for up to 10 s while the server has not created it.
        mpcabi::heap::ClientHeap openHeap(const char* const name)
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
            while (true)
            {
                try
                {
                    return mpcabi::heap::ClientHeap{name};
                }
                catch (const mpcabi::heap::HeapError&)
                {
                    if (std::chrono::steady_clock::now() >= deadline)
                    {
                        throw;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds{100});
                }
            }
        }

        //! [remote-state]
        /// What the remote API holds from initialize() to shutdown(). Members are built in order, so the heap opens
        /// before connect() maps anything, and destroyed in reverse order, so the callback registrations end while the
        /// connection is open.
        struct Remote final
        {
            explicit Remote(const ClientConfig& config);

            mpcabi::heap::ClientHeap heap;
            rpc::Client client;
            OnRange onRange;
            Predicate predicate;
            wire::OpenVector openVector;
            wire::CloseVector closeVector;
            wire::Length length;
            wire::GetAt getAt;
            wire::LoadRange loadRange;
            wire::SumBuffer sumBuffer;
            wire::WriteAt writeAt;
            wire::CopyRangeToBuffer copyRangeToBuffer;
            wire::VisitRangesUntil visitRangesUntil;
            wire::FindFirst findFirst;
            wire::GetMetadata getMetadata;
            wire::CompareRanges compareRanges;
            wire::Stop stop;
            rpc::CallbackGuard<OnRange> onRangeGuard;
            rpc::CallbackGuard<Predicate> predicateGuard;
        };

        /// A plain pointer, so that no static destructor closes the connection.
        Remote* gRemote = nullptr;
        //! [remote-state]

        Remote::Remote(const ClientConfig& config)
            : heap{openHeap(config.heapName)}, client{rpc::connect(config.endpoint)}, onRange{config.onRange},
              predicate{config.predicate}, openVector{client.get<wire::OpenVector>("open_vector")},
              closeVector{client.get<wire::CloseVector>("close_vector")}, length{client.get<wire::Length>("length")},
              getAt{client.get<wire::GetAt>("get_at")}, loadRange{client.get<wire::LoadRange>("load_range")},
              sumBuffer{client.get<wire::SumBuffer>("sum_buffer")}, writeAt{client.get<wire::WriteAt>("write_at")},
              copyRangeToBuffer{client.get<wire::CopyRangeToBuffer>("copy_range_to_buffer")},
              visitRangesUntil{client.get<wire::VisitRangesUntil>("visit_ranges_until")},
              findFirst{client.get<wire::FindFirst>("find_first")},
              getMetadata{client.get<wire::GetMetadata>("get_metadata")},
              compareRanges{client.get<wire::CompareRanges>("compare_ranges")}, stop{client.get<wire::Stop>("stop")}
        {
            //! [register-callbacks]
            // A handler stands for the local function of the config: a call that passes that function sends the
            // stub. The exception of a callback waits on the thread of the call, which rethrows it once it returned.
            if (onRange != nullptr)
            {
                onRangeGuard = client.registerCallbackWithGuard(
                    "vector_math.OnRange", onRange,
                    [this](rpc::CallbackCall& call, const std::uint32_t* const values, const std::size_t count)
                    {
                        try
                        {
                            // The range lies in the server's heap, which this process maps at the same address.
                            return onRange(call.resolve(values, heap), count);
                        }
                        catch (...)
                        {
                            keepCallbackFailure();
                            return 0; // stops the visit
                        }
                    });
            }
            //! [register-callbacks]
            if (predicate != nullptr)
            {
                predicateGuard = client.registerCallbackWithGuard("vector_math.Predicate", predicate,
                                                                  [this](rpc::CallbackCall&, const std::uint32_t value)
                                                                  {
                                                                      try
                                                                      {
                                                                          return predicate(value);
                                                                      }
                                                                      catch (...)
                                                                      {
                                                                          keepCallbackFailure();
                                                                          return 1; // stops the search
                                                                      }
                                                                  });
            }
        }

        Remote& remote()
        {
            if (gRemote == nullptr)
            {
                throw std::runtime_error{"vector remote API is not initialized"};
            }
            return *gRemote;
        }

        //! [check]
        /// Throws what the engine threw on the server, or the RpcError of a call that failed.
        void check(const wire::Status status)
        {
            switch (status)
            {
            case wire::Status::Ok:
                return;
            case wire::Status::OutOfRange:
                throw std::out_of_range{"vector range is out of bounds"};
            case wire::Status::InvalidArgument:
                throw std::invalid_argument{"invalid vector argument or file"};
            case wire::Status::CallFailed:
                // FailureValue<Status> says that the call failed; the last error of this thread says why.
                throw rpc::RpcError{mpcabi::lastErrorCode(), mpcabi::lastErrorMessage()};
            default:
                throw std::runtime_error{"the vector server failed"};
            }
        }
        //! [check]

        //! [handles]
        // A VectorFile holds the server's id in its bits, as a Windows HANDLE holds a number; nothing dereferences it.
        VectorFile handle(const wire::FileId id) noexcept
        {
            return reinterpret_cast<VectorFile>(static_cast<std::uintptr_t>(id)); // NOLINT(performance-no-int-to-ptr)
        }

        wire::FileId id(const VectorFile file) noexcept
        {
            return reinterpret_cast<std::uintptr_t>(file);
        }
        //! [handles]

        /// The values of a call, checked as the local engine checks them.
        wire::In<std::uint32_t> input(const std::uint32_t* const values, const std::size_t count)
        {
            if ((values == nullptr) && (count != 0U))
            {
                throw std::invalid_argument{"buffer is null"};
            }
            return wire::In<std::uint32_t>{values, count};
        }

        /// Only the callbacks that initialize() registered have a stub on the server.
        template <typename T>
        void requireRegistered(const T callback, const T registered)
        {
            if (callback == nullptr)
            {
                throw std::invalid_argument{"the callback is null"};
            }
            if (callback != registered)
            {
                throw std::invalid_argument{"the callback was not registered by initialize()"};
            }
        }
    } // namespace

    //! [initialize]
    void initialize(const ClientConfig& config)
    {
        if ((config.endpoint == nullptr) || (config.heapName == nullptr))
        {
            throw std::invalid_argument{"remote vector config is incomplete"};
        }
        shutdown();
        gRemote = new Remote{config};
    }

    void shutdown() noexcept
    {
        // The guards wait for their handlers' calls on other threads, then the Client waits for its threads.
        delete gRemote;
        gRemote = nullptr;
    }
    //! [initialize]

    void request_server_shutdown() noexcept
    {
        if (gRemote != nullptr)
        {
            static_cast<void>(gRemote->stop());
        }
    }

    VectorFile open_vector(const char* const path)
    {
        Remote& state = remote();
        if (path == nullptr)
        {
            throw std::invalid_argument{"vector path is null"};
        }
        wire::FileId file = 0U;
        check(state.openVector(wire::Text{path}, {&file, 1U}));
        return handle(file);
    }

    //! [close-vector]
    void close_vector(const VectorFile file) noexcept
    {
        if (gRemote != nullptr)
        {
            // A noexcept pointer: a failed call returns CallFailed instead of throwing.
            static_cast<void>(gRemote->closeVector(id(file)));
        }
    }
    //! [close-vector]

    std::size_t length(const VectorFile file)
    {
        std::size_t result = 0U;
        check(remote().length(id(file), {&result, 1U}));
        return result;
    }

    std::uint32_t get_at(const VectorFile file, const std::size_t index)
    {
        std::uint32_t value = 0U;
        check(remote().getAt(id(file), index, {&value, 1U}));
        return value;
    }

    //! [heap-range]
    const std::uint32_t* load_range(const VectorFile file, const std::size_t offset, const std::size_t count)
    {
        Remote& state = remote();
        const std::uint32_t* range = nullptr;
        check(state.loadRange(id(file), offset, count, {&range, 1U}));
        // The server allocated the range in its heap, which this process maps at the same address.
        // heap() returns the SharedHeap that ClientHeap wraps, which has contains().
        if ((range != nullptr) && !state.heap.heap().contains(range))
        {
            throw std::runtime_error{"the server returned a range outside its heap"};
        }
        return range;
    }

    void free_range(const std::uint32_t* const values) noexcept
    {
        if (gRemote != nullptr)
        {
            // Any process that maps the heap may free its blocks. free takes a non-const pointer, as std::free does.
            gRemote->heap.free(const_cast<std::uint32_t*>(values));
        }
    }
    //! [heap-range]

    //! [pass-buffers]
    std::uint64_t sum_buffer(const std::uint32_t* const values, const std::size_t count)
    {
        Remote& state = remote();
        std::uint64_t sum = 0U;
        check(state.sumBuffer(input(values, count), {&sum, 1U}));
        return sum;
    }

    std::size_t copy_range_to_buffer(const VectorFile file, const std::size_t offset, std::uint32_t* const values,
                                     const std::size_t count)
    {
        Remote& state = remote();
        if ((values == nullptr) && (count != 0U))
        {
            throw std::invalid_argument{"buffer is null"};
        }
        check(state.copyRangeToBuffer(id(file), offset, {values, count}));
        return count;
    }
    //! [pass-buffers]

    void write_at(const VectorFile file, const std::size_t offset, const std::uint32_t* const values,
                  const std::size_t count)
    {
        Remote& state = remote();
        check(state.writeAt(id(file), offset, input(values, count)));
    }

    //! [visit]
    std::size_t visit_ranges_until(const VectorFile file, const std::size_t chunkSize, const OnRange visitor)
    {
        Remote& state = remote();
        requireRegistered(visitor, state.onRange);
        std::size_t visited = 0U;
        tCallbackFailure = nullptr;
        const wire::Status status = state.visitRangesUntil(id(file), chunkSize, visitor, {&visited, 1U});
        rethrowCallbackFailure();
        check(status);
        return visited;
    }
    //! [visit]

    std::size_t find_first(const VectorFile file, const Predicate predicate)
    {
        Remote& state = remote();
        requireRegistered(predicate, state.predicate);
        std::size_t index = 0U;
        tCallbackFailure = nullptr;
        const wire::Status status = state.findFirst(id(file), predicate, {&index, 1U});
        rethrowCallbackFailure();
        check(status);
        return index;
    }

    VectorMetadata get_metadata(const VectorFile file)
    {
        VectorMetadata metadata{};
        check(remote().getMetadata(id(file), {&metadata, 1U}));
        return metadata;
    }

    int compare_ranges(const VectorFile left, const std::size_t leftOffset, const VectorFile right,
                       const std::size_t rightOffset, const std::size_t count)
    {
        int order = 0;
        check(remote().compareRanges(id(left), leftOffset, id(right), rightOffset, count, {&order, 1U}));
        return order;
    }
} // namespace vector_math
