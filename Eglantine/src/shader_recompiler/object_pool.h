// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include "shader_recompiler/scratch_arena.h"

namespace Shader {

template <typename T>
    requires std::is_destructible_v<T>
class ObjectPool {
public:
    explicit ObjectPool(size_t chunk_size = 8192) : new_chunk_size{chunk_size} {
        node = &chunks.emplace_back(new_chunk_size);
    }

    template <typename... Args>
        requires std::is_constructible_v<T, Args...>
    [[nodiscard]] T* Create(Args&&... args) {
        return std::construct_at(Memory(), std::forward<Args>(args)...);
    }

    /// Destroys the objects and returns their memory; ReleaseContents keeps it for reuse
    void Free() {
        chunks.clear();
        chunks.shrink_to_fit();
        node = &chunks.emplace_back(new_chunk_size);
    }

    /// Bytes of object storage the pool holds, used or not
    [[nodiscard]] size_t CapacityBytes() const noexcept {
        size_t objects = 0;
        for (const Chunk& chunk : chunks) {
            objects += chunk.num_objects;
        }
        return objects * sizeof(Storage);
    }

    void ReleaseContents() {
        if (chunks.empty()) {
            return;
        }
        Chunk& root{chunks.front()};
        if (root.used_objects == root.num_objects) {
            // Root chunk has been filled, squash allocations into it
            const size_t total_objects{root.num_objects + new_chunk_size * (chunks.size() - 1)};
            chunks.clear();
            chunks.emplace_back(total_objects);
        } else {
            root.Release();
            chunks.resize(1);
        }
        chunks.shrink_to_fit();
        node = &chunks.front();
    }

private:
    struct NonTrivialDummy {
        NonTrivialDummy() noexcept {}
    };

    union Storage {
        Storage() noexcept {}
        ~Storage() noexcept {}

        NonTrivialDummy dummy{};
        T object;
    };

    struct Chunk {
        explicit Chunk() = default;
        // EglantinePS5: from the translation's scratch memory when there is one (the heap's
        // otherwise, and for a large chunk either way). Storage's constructor does nothing.
        explicit Chunk(size_t size)
            : num_objects{size},
              storage{static_cast<Storage*>(ScratchArena::Allocate(size * sizeof(Storage)))} {
            static_assert(alignof(Storage) <= 16);
        }

        Chunk& operator=(Chunk&& rhs) noexcept {
            Release();
            FreeStorage();
            used_objects = std::exchange(rhs.used_objects, 0);
            num_objects = std::exchange(rhs.num_objects, 0);
            storage = std::exchange(rhs.storage, nullptr);
            return *this;
        }

        Chunk(Chunk&& rhs) noexcept
            : used_objects{std::exchange(rhs.used_objects, 0)},
              num_objects{std::exchange(rhs.num_objects, 0)},
              storage{std::exchange(rhs.storage, nullptr)} {}

        ~Chunk() {
            Release();
            FreeStorage();
        }

        // Destroys the objects themselves: Storage's destructor is empty on purpose (the union
        // also holds unused slots), so destroying the Storage elements would skip T's
        // destructor and leak what the objects own (e.g. an IR::Inst's phi operand list).
        void Release() {
            for (size_t index = 0; index < used_objects; ++index) {
                std::destroy_at(&storage[index].object);
            }
            used_objects = 0;
        }

        /// Gives the storage back; num_objects is the count it was made with, or 0 with none
        void FreeStorage() noexcept {
            if (storage != nullptr) {
                ScratchArena::Deallocate(storage, num_objects * sizeof(Storage));
                storage = nullptr;
            }
        }

        size_t used_objects{};
        size_t num_objects{};
        Storage* storage{};
    };

    [[nodiscard]] T* Memory() {
        Chunk* const chunk{FreeChunk()};
        return &chunk->storage[chunk->used_objects++].object;
    }

    [[nodiscard]] Chunk* FreeChunk() {
        if (node->used_objects != node->num_objects) {
            return node;
        }
        node = &chunks.emplace_back(new_chunk_size);
        return node;
    }

    Chunk* node{};
    std::vector<Chunk> chunks;
    size_t new_chunk_size{};
};

} // namespace Shader
