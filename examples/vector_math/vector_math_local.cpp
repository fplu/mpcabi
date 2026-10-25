// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "vector_math.hpp"
#include "vector_math_engine.hpp"

namespace vector_math
{
    void initialize(const ClientConfig& config)
    {
        static_cast<void>(config);
        engine::initialize_local();
    }

    void shutdown() noexcept
    {
        engine::shutdown();
    }

    void request_server_shutdown() noexcept {}

    VectorFile open_vector(const char* const path)
    {
        return engine::open_vector(path);
    }

    void close_vector(const VectorFile file) noexcept
    {
        engine::close_vector(file);
    }

    std::size_t length(const VectorFile file)
    {
        return engine::length(file);
    }

    //! [local]
    std::uint32_t get_at(const VectorFile file, const std::size_t index)
    {
        return engine::get_at(file, index);
    }
    //! [local]

    const std::uint32_t* load_range(const VectorFile file, const std::size_t offset, const std::size_t count)
    {
        return engine::load_range(file, offset, count);
    }

    void free_range(const std::uint32_t* const values) noexcept
    {
        engine::free_range(values);
    }

    std::uint64_t sum_buffer(const std::uint32_t* const values, const std::size_t count)
    {
        return engine::sum_buffer(values, count);
    }

    void write_at(const VectorFile file, const std::size_t offset, const std::uint32_t* const values,
                  const std::size_t count)
    {
        engine::write_at(file, offset, values, count);
    }

    std::size_t copy_range_to_buffer(const VectorFile file, const std::size_t offset, std::uint32_t* const values,
                                     const std::size_t count)
    {
        return engine::copy_range_to_buffer(file, offset, values, count);
    }

    std::size_t visit_ranges_until(const VectorFile file, const std::size_t chunkSize, const OnRange visitor)
    {
        return engine::visit_ranges_until(file, chunkSize, visitor);
    }

    std::size_t find_first(const VectorFile file, const Predicate predicate)
    {
        return engine::find_first(file, predicate);
    }

    VectorMetadata get_metadata(const VectorFile file)
    {
        return engine::get_metadata(file);
    }

    int compare_ranges(const VectorFile left, const std::size_t leftOffset, const VectorFile right,
                       const std::size_t rightOffset, const std::size_t count)
    {
        return engine::compare_ranges(left, leftOffset, right, rightOffset, count);
    }
} // namespace vector_math
