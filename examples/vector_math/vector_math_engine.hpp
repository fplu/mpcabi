// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#pragma once

#include "vector_math.hpp"

#include <mpcabi/heap.hpp>

namespace vector_math::engine
{
    void initialize_local();
    void initialize_server(mpcabi::heap::ServerHeap& heap);
    void shutdown() noexcept;

    VectorFile open_vector(const char* path);
    void close_vector(VectorFile file) noexcept;
    std::size_t length(VectorFile file);
    std::uint32_t get_at(VectorFile file, std::size_t index);
    const std::uint32_t* load_range(VectorFile file, std::size_t offset, std::size_t count);
    void free_range(const std::uint32_t* values) noexcept;
    std::uint64_t sum_buffer(const std::uint32_t* values, std::size_t count);
    void write_at(VectorFile file, std::size_t offset, const std::uint32_t* values, std::size_t count);
    std::size_t copy_range_to_buffer(VectorFile file, std::size_t offset, std::uint32_t* values, std::size_t count);
    std::size_t visit_ranges_until(VectorFile file, std::size_t chunkSize, OnRange visitor);
    std::size_t find_first(VectorFile file, Predicate predicate);
    VectorMetadata get_metadata(VectorFile file);
    int compare_ranges(VectorFile left, std::size_t leftOffset, VectorFile right, std::size_t rightOffset,
                       std::size_t count);
} // namespace vector_math::engine
