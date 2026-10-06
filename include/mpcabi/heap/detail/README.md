# Heap layout safety boundary

This directory contains shared-memory layout accessors. They are the only helpers that reinterpret mapped bytes as heap metadata headers.

The allocator stores offsets in shared metadata, not process-local pointers. Layout access is valid only after the heap container has mapped the segment and initialized its header.
