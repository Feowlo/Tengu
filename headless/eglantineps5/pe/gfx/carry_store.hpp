// EglantinePS5 - Heaps of trophies that were laid, kept on the disk: the next time they are there at once.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A file a count, kFiles of them at most (the ones used longest ago go). One that is damaged, or was laid with another
// table of armfuls or by another version of carry_heap.cpp (kLaid), is as good as none.

#pragma once

#include "pe/gfx/carry_heap.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

namespace pe::gfx
{

class CarryStore
{
  public:
    static constexpr std::size_t kFiles = 8;
    static constexpr std::size_t kMost = 256u << 10; // bytes a file: some 5000 trophies
    static constexpr std::uint64_t kLaid = 1;        // raised whenever carry_heap.cpp or carry_plan.cpp lays a heap differently

    // `folder` empty: nothing is kept. `key`: of the table (CarryFile::key).
    CarryStore(std::string folder, std::uint64_t key) : folder_(std::move(folder)), key_(key) {}

    // The heap laid for this wish, if it is there and whole.
    bool read(const HeapWish &wish, Heap *heap) const;
    // Failing is no harm: it is laid again.
    void write(const HeapWish &wish, const Heap &heap) const;

  private:
    std::string file(const HeapWish &wish) const;
    std::uint64_t of(const HeapWish &wish) const; // everything the heap comes from

    std::string folder_;
    std::uint64_t key_;
};

// A number that tells one content from another (FNV-1a); `from`: goes on from an earlier one.
std::uint64_t content_key(const void *data, std::size_t size, std::uint64_t from = 14695981039346656037u);

} // namespace pe::gfx
