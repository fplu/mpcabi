// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The server of the remote vector_math: runs the engine for its clients until one calls stop, or the process gets
// Ctrl+C or SIGTERM. Usage: mpcabi_vector_math_remote_server [<endpoint> <heap>].

#include "stop_signals.hpp"
#include "vector_math_engine.hpp"
#include "vector_math_wire.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <map>
#include <memory>
#include <mpcabi/heap.hpp>
#include <mpcabi/rpc.hpp>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace
{
    namespace engine = vector_math::engine;
    namespace rpc = mpcabi::rpc;
    namespace wire = vector_math::wire;

    constexpr std::size_t HeapReservedBytes = 1U << 20U;
    constexpr std::size_t HeapSegmentBytes = 64U << 10U;
    constexpr std::size_t HeapMaxSegments = 16U;

    /// Stubs of each callback type: registrations at once, within MPCABI_MAX_CALLBACK_SLOT_COUNT.
    constexpr std::size_t StubsPerType = (std::min)(rpc::MaxCallbackSlotCount, std::size_t{4U});

    //! [file-table]
    /// The open files of every client by id. A file belongs to the connection that opened it: any other id fails as
    /// std::invalid_argument, the error of the local API for a null file.
    class FileTable final
    {
      public:
        wire::FileId add(const vector_math::VectorFile file)
        {
            // From here on the table owns the file: the last reference closes it.
            std::shared_ptr<vector_math::VectorFileOpaque> owned{file, &engine::close_vector};
            const std::lock_guard<std::mutex> lock{mutex_};
            const wire::FileId id = next_++;
            files_.emplace(id, Entry{std::move(owned), rpc::currentConnection()});
            return id;
        }

        /// The file `id` of the calling connection, which stays open until this reference goes.
        std::shared_ptr<vector_math::VectorFileOpaque> get(const wire::FileId id) const
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            return find(id)->second.file;
        }

        void close(const wire::FileId id)
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            files_.erase(find(id));
        }

        /// Closes the files of `connection` and returns how many it had.
        std::size_t closeAll(const rpc::ConnectionId connection)
        {
            const std::lock_guard<std::mutex> lock{mutex_};
            std::size_t closed = 0U;
            for (auto entry = files_.begin(); entry != files_.end();)
            {
                if (entry->second.owner == connection)
                {
                    entry = files_.erase(entry);
                    ++closed;
                }
                else
                {
                    ++entry;
                }
            }
            return closed;
        }

      private:
        struct Entry final
        {
            std::shared_ptr<vector_math::VectorFileOpaque> file;
            rpc::ConnectionId owner;
        };

        std::map<wire::FileId, Entry>::const_iterator find(const wire::FileId id) const
        {
            const auto entry = files_.find(id);
            if ((entry == files_.end()) || (entry->second.owner != rpc::currentConnection()))
            {
                throw std::invalid_argument{"the connection has no open file with this id"};
            }
            return entry;
        }

        mutable std::mutex mutex_;
        std::map<wire::FileId, Entry> files_;
        wire::FileId next_ = 1U;
    };
    //! [file-table]

    // Set by main() before the Server starts.
    FileTable* gFiles = nullptr;
    examples::StopSignals* gStopSignals = nullptr;

    //! [statuses]
    /// Runs `body` and returns its status: the exceptions of the engine stop here, as statuses that cross the process
    /// boundary.
    template <typename TBody>
    wire::Status guarded(const TBody& body) noexcept
    {
        try
        {
            body();
            return wire::Status::Ok;
        }
        catch (const std::out_of_range&)
        {
            return wire::Status::OutOfRange;
        }
        catch (const std::invalid_argument&)
        {
            return wire::Status::InvalidArgument;
        }
        catch (...)
        {
            return wire::Status::Failed;
        }
    }

    /// guarded() that stores what `body` returns in `result`, the room the client made for one value.
    template <typename T, typename TBody>
    wire::Status guarded(const wire::Out<T> result, const TBody& body) noexcept
    {
        return guarded(
            [&]
            {
                if (result.count != 1U)
                {
                    throw std::invalid_argument{"the call has no room for one result"};
                }
                *result.data = body();
            });
    }

    wire::Status get_at(const wire::FileId file, const std::size_t index, const wire::Out<std::uint32_t> value)
    {
        return guarded(value, [&] { return engine::get_at(gFiles->get(file).get(), index); });
    }
    //! [statuses]

    wire::Status open_vector(const wire::Text path, const wire::Out<wire::FileId> file)
    {
        return guarded(file, [&] { return gFiles->add(engine::open_vector(path.data)); });
    }

    wire::Status close_vector(const wire::FileId file)
    {
        return guarded([&] { gFiles->close(file); });
    }

    wire::Status length(const wire::FileId file, const wire::Out<std::size_t> result)
    {
        return guarded(result, [&] { return engine::length(gFiles->get(file).get()); });
    }

    // The engine allocates the range in the shared heap (engine::initialize_server()); the client frees it there.
    wire::Status load_range(const wire::FileId file, const std::size_t offset, const std::size_t count,
                            const wire::Out<const std::uint32_t*> range)
    {
        return guarded(range, [&] { return engine::load_range(gFiles->get(file).get(), offset, count); });
    }

    wire::Status sum_buffer(const wire::In<std::uint32_t> values, const wire::Out<std::uint64_t> sum)
    {
        return guarded(sum, [&] { return engine::sum_buffer(values.data, values.count); });
    }

    wire::Status write_at(const wire::FileId file, const std::size_t offset, const wire::In<std::uint32_t> values)
    {
        return guarded([&] { engine::write_at(gFiles->get(file).get(), offset, values.data, values.count); });
    }

    wire::Status copy_range_to_buffer(const wire::FileId file, const std::size_t offset,
                                      const wire::Out<std::uint32_t> values)
    {
        return guarded([&]
                       { engine::copy_range_to_buffer(gFiles->get(file).get(), offset, values.data, values.count); });
    }

    wire::Status visit_ranges_until(const wire::FileId file, const std::size_t chunkSize,
                                    const vector_math::OnRange visitor, const wire::Out<std::size_t> visited)
    {
        return guarded(visited,
                       [&] { return engine::visit_ranges_until(gFiles->get(file).get(), chunkSize, visitor); });
    }

    wire::Status find_first(const wire::FileId file, const vector_math::Predicate predicate,
                            const wire::Out<std::size_t> index)
    {
        return guarded(index, [&] { return engine::find_first(gFiles->get(file).get(), predicate); });
    }

    wire::Status get_metadata(const wire::FileId file, const wire::Out<vector_math::VectorMetadata> metadata)
    {
        return guarded(metadata, [&] { return engine::get_metadata(gFiles->get(file).get()); });
    }

    wire::Status compare_ranges(const wire::FileId left, const std::size_t leftOffset, const wire::FileId right,
                                const std::size_t rightOffset, const std::size_t count, const wire::Out<int> order)
    {
        return guarded(order,
                       [&] {
                           return engine::compare_ranges(gFiles->get(left).get(), leftOffset, gFiles->get(right).get(),
                                                         rightOffset, count);
                       });
    }

    //! [stop]
    // Calls in progress, this one included, finish and get their replies.
    wire::Status stop()
    {
        gStopSignals->request();
        return wire::Status::Ok;
    }
    //! [stop]

    rpc::FunctionCollection makeFunctions()
    {
        rpc::FunctionCollection functions;
        functions.bind("open_vector", &open_vector);
        functions.bind("close_vector", &close_vector);
        functions.bind("length", &length);
        functions.bind("get_at", &get_at);
        functions.bind("load_range", &load_range);
        functions.bind("sum_buffer", &sum_buffer);
        functions.bind("write_at", &write_at);
        functions.bind("copy_range_to_buffer", &copy_range_to_buffer);
        functions.bind("visit_ranges_until", &visit_ranges_until);
        functions.bind("find_first", &find_first);
        functions.bind("get_metadata", &get_metadata);
        functions.bind("compare_ranges", &compare_ranges);
        functions.bind("stop", &stop);
        return functions;
    }

    rpc::ServerOptions makeOptions(FileTable& files)
    {
        rpc::ServerOptions options{};
        options.callbackStubs =
            rpc::CallbackStubs{rpc::CallbackStubSet<vector_math::OnRange, StubsPerType>{"vector_math.OnRange"},
                               rpc::CallbackStubSet<vector_math::Predicate, StubsPerType>{"vector_math.Predicate"}};
        //! [on-disconnect]
        // Runs once the connection closed and its last call returned.
        options.onDisconnect = [&files](const rpc::ConnectionId connection, const rpc::ReleasedCallback*, std::size_t)
        {
            const std::size_t closed = files.closeAll(connection);
            if (closed != 0U)
            {
                std::printf("closed %zu files that connection %u left open\n", closed,
                            static_cast<unsigned int>(connection));
                std::fflush(stdout);
            }
        };
        //! [on-disconnect]
        return options;
    }
} // namespace

int main(const int argc, char** const argv)
{
    if ((argc != 1) && (argc != 3))
    {
        std::fprintf(stderr, "usage: mpcabi_vector_math_remote_server [<endpoint> <heap>]\n");
        return EXIT_FAILURE;
    }
    const char* const endpoint = (argc == 3) ? argv[1] : "mpcabi.vector_math";
    const char* const heapName = (argc == 3) ? argv[2] : "mpcabi.vector_math.heap";
    try
    {
        //! [server-main]
        examples::StopSignals stopSignals; // before anything starts a thread
        gStopSignals = &stopSignals;
        // The heap exists before the Server, so every client that connected can open it.
        mpcabi::heap::ServerHeap heap{heapName, HeapReservedBytes, HeapSegmentBytes, HeapMaxSegments};
        engine::initialize_server(heap);
        FileTable files;
        gFiles = &files;
        {
            rpc::Server server{endpoint, makeFunctions(), makeOptions(files)};
            stopSignals.run(server); // returns once the last call returned and every onDisconnect ran
        }
        // No server function runs any more: release what they used.
        engine::shutdown();
        //! [server-main]
        return EXIT_SUCCESS;
    }
    catch (const rpc::RpcError& error)
    {
        std::fprintf(stderr, "vector math server failed with code %d: %s\n", static_cast<int>(error.code()),
                     error.what());
    }
    catch (const std::exception& exception)
    {
        std::fprintf(stderr, "vector math server failed: %s\n", exception.what());
    }
    return EXIT_FAILURE;
}
