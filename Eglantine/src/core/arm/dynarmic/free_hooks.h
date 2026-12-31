// SPDX-License-Identifier: GPL-3.0-or-later

// Memory a game frees, given back to the console as it is freed (on; EDEN_FREE_HOOKS=0 turns it off).
//
// A game takes its heap from its kernel once and hands memory out and back inside it. The guest
// memory service sees the kernel's calls only, so a block the game frees stays held for good, and a
// game that streams (a racing game: a track, then the next) holds more and more of the console's
// pool: 1.5 GB at the title, 6 GB by the second race (docs/MKW-MEMORY-LEAK.md). On a Switch 2 the
// whole heap is real memory, and nothing is lost by that.
//
// Every game links the system's SDK as its own module ("sdk"), and that module exports its
// allocators by name: the C library's (malloc, free, ...), C++'s (operator new and delete),
// nn::mem::StandardAllocator and nn::lmem's expanded heap. Nothing here is particular to a game.
// When the SDK module loads, the entry of each of these functions, and every return of the ones
// that allocate, is shown to the JIT as a breakpoint in place of an instruction that does nothing
// here (PACIBSP and the other hints; pointer authentication is not emulated) or that only returns
// (RETAB, RET after AUTIBSP), as the shooter window trace does (window_trace.h). The game's memory
// is not changed.
//
// - An allocation's entry notes the size asked for, per guest thread, with the stack pointer; its
//   return (same function, same stack pointer) records the block when it is large
//   (EDEN_FREE_HOOKS_MIN_KIB, 256 KiB).
// - A free of a recorded block gives back its inside: whole 2 MiB slots go back to the pool
//   (GuestMemoryFreed), smaller whole pages in a slot are cleared for the scanner to give back
//   (GuestMemoryFreedPart), as for memory the guest's kernel frees. The block's first and last
//   EDEN_FREE_HOOKS_GUARD_KIB (16 KiB) are left alone: allocators keep their records there (the
//   block's header before it, the free list's links in its first bytes once it is free, the next
//   block's header after it).
// - A reallocation is a free of the old block when it moves; a resize in place forgets the block.
//
// What can go wrong is a block recorded larger than it is now: then live data past its end would be
// cleared. A block is recorded only from the return of the call that made it, and forgotten when any
// hooked function frees, reallocates or resizes it, or when any hooked allocation returns it again
// (it was freed by a way not hooked and handed out anew). A block is recorded only for an allocator
// family whose free is hooked (in a racing game operator delete is not: a block from operator new
// would have stayed recorded after its delete, and a later free of a smaller block at that address
// cleared live memory past its end), and given back only by a free of the family that recorded it.
// A reallocation that moves gives nothing back: by its return the allocator has released the old
// block, and another thread can be using it already. Functions whose entry or returns cannot be
// shown as breakpoints this way are not hooked at all (the report lists what was).
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "common/common_types.h"

namespace Kernel {
class KProcess;
}

namespace Core::FreeHooks {

inline bool Enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_FREE_HOOKS");
        return value == nullptr || value[0] != '0'; // on unless EDEN_FREE_HOOKS=0
    }();
    return enabled;
}

inline u64 EnvBytes(const char* name, u64 fallback_kib) {
    const char* value = std::getenv(name);
    const u64 kib = value != nullptr ? std::strtoull(value, nullptr, 10) : fallback_kib;
    return kib << 10;
}

// What a hooked function does, and where its arguments are.
enum class Role : u8 { Alloc, Free, Realloc, Forget };
// The allocators: a block goes back only to the family that handed it out.
enum class Family : u8 { C, New, Standard, Exp, Unit, Frame, Count };
struct Function {
    std::string_view name;   // exact, or a prefix when `prefix`
    bool prefix;
    Role role;
    u8 size_reg;             // Alloc, Realloc: the size asked for
    u8 count_reg;            // Alloc: a count the size is multiplied by (calloc), 0xFF: none
    u8 ptr_reg;              // Free, Realloc, Forget: the block
    Family family;
};
inline constexpr u8 None = 0xFF;

// The SDK's exported allocators (Itanium-mangled names: the prefix stops before the parameters,
// so each overload is taken).
inline constexpr std::array<Function, 19> Functions{{
    {"malloc", false, Role::Alloc, 0, None, None, Family::C},
    {"calloc", false, Role::Alloc, 1, 0, None, Family::C},
    {"aligned_alloc", false, Role::Alloc, 1, None, None, Family::C},
    {"memalign", false, Role::Alloc, 1, None, None, Family::C},
    {"realloc", false, Role::Realloc, 1, None, 0, Family::C},
    {"free", false, Role::Free, None, None, 0, Family::C},
    {"_Znwm", true, Role::Alloc, 0, None, None, Family::New},   // operator new(size_t ...)
    {"_Znam", true, Role::Alloc, 0, None, None, Family::New},   // operator new[](size_t ...)
    {"_ZdlPv", true, Role::Free, None, None, 0, Family::New},   // operator delete(void* ...)
    {"_ZdaPv", true, Role::Free, None, None, 0, Family::New},   // operator delete[](void* ...)
    {"_ZN2nn3mem17StandardAllocator8AllocateE", true, Role::Alloc, 1, None, None, Family::Standard},
    {"_ZN2nn3mem17StandardAllocator4FreeE", true, Role::Free, None, None, 1, Family::Standard},
    {"_ZN2nn3mem17StandardAllocator10ReallocateE", true, Role::Realloc, 2, None, 1, Family::Standard},
    {"_ZN2nn4lmem19AllocateFromExpHeapE", true, Role::Alloc, 1, None, None, Family::Exp},
    {"_ZN2nn4lmem13FreeToExpHeapE", true, Role::Free, None, None, 1, Family::Exp},
    {"_ZN2nn4lmem18ResizeExpHeapBlockE", true, Role::Forget, None, None, 1, Family::Exp},
    {"_ZN2nn4lmem20AllocateFromUnitHeapE", true, Role::Alloc, None, None, None, Family::Unit}, // fixed size: not recorded
    {"_ZN2nn4lmem14FreeToUnitHeapE", true, Role::Free, None, None, 1, Family::Unit},
    {"_ZN2nn4lmem17FreeToFrameHeapE", true, Role::Forget, None, None, 1, Family::Frame},
}};

inline const Function* Match(std::string_view symbol) {
    for (const auto& function : Functions) {
        if (function.prefix ? symbol.starts_with(function.name) : symbol == function.name) {
            return &function;
        }
    }
    return nullptr;
}

// Instructions a breakpoint may stand in for.
inline constexpr bool IsHint(u32 instruction) {
    // HINT #imm (NOP, PACIBSP, PACIASP, BTI, ...): 1101 0101 0000 0011 0010 xxxx xxx1 1111.
    return (instruction & 0xFFFFF01Fu) == 0xD503201Fu && instruction != 0xD503203Fu /* YIELD */ &&
           instruction != 0xD503205Fu /* WFE */ && instruction != 0xD503207Fu /* WFI */ &&
           instruction != 0xD503209Fu /* SEV */ && instruction != 0xD50320BFu /* SEVL */;
}
inline constexpr u32 Retab = 0xD65F0FFFu, Retaa = 0xD65F0BFFu, Ret = 0xD65F03C0u;
inline constexpr u32 Autibsp = 0xD50323FFu, Autiasp = 0xD50323BFu;
inline constexpr u32 Brk = 0xD4200000u;

enum class Kind : u8 { Entry, Return };
struct Point {
    Kind kind;
    u8 function; // index in Functions
};

// The points of one function: its entry, and for an allocation every return. Empty: not hooked.
// `code` is the function's instructions.
inline std::vector<std::pair<u64, Point>> PointsFor(u8 index, u64 address, std::span<const u32> code) {
    std::vector<std::pair<u64, Point>> points;
    if (code.empty() || !IsHint(code[0])) {
        return points;
    }
    points.emplace_back(address, Point{Kind::Entry, index});
    const auto& function = Functions[index];
    const bool wants_return = function.role == Role::Alloc || function.role == Role::Realloc;
    if (!wants_return || (function.role == Role::Alloc && function.size_reg == None)) {
        return function.role == Role::Alloc ? std::vector<std::pair<u64, Point>>{} : points;
    }
    std::size_t returns = 0;
    for (std::size_t i = 1; i < code.size(); ++i) {
        const u32 instruction = code[i];
        const bool authenticated_ret = instruction == Ret && (code[i - 1] == Autibsp || code[i - 1] == Autiasp);
        if (instruction == Retab || instruction == Retaa || authenticated_ret) {
            points.emplace_back(address + i * 4, Point{Kind::Return, index});
            ++returns;
        }
    }
    if (returns == 0) {
        points.clear(); // no return to read the block from: not hooked
    }
    return points;
}

// The inside of a freed block that can go back: [begin, end), page aligned; empty when none.
inline std::pair<u64, u64> Inside(u64 block, u64 size, u64 guard, u64 page = 0x1000) {
    if (size <= 2 * guard) {
        return {0, 0};
    }
    const u64 begin = (block + guard + page - 1) & ~(page - 1);
    const u64 end = (block + size - guard) & ~(page - 1);
    return begin < end ? std::pair<u64, u64>{begin, end} : std::pair<u64, u64>{0, 0};
}

struct Pending {
    u8 function;
    u64 sp;
    u64 size;
    u64 old_block; // Realloc: the block being reallocated
};

// What the hooks decide, apart from the JIT and the memory (so it can be checked on its own).
class Tracker {
public:
    explicit Tracker(u64 min_bytes_, u64 guard_) : min_bytes{min_bytes_}, guard{guard_} {}

    // A family whose free is hooked: its blocks are recorded from now on (from the loader, before
    // the module runs).
    void AllowFamily(Family family) {
        std::scoped_lock lock{mutex};
        can_free[static_cast<std::size_t>(family)] = true;
    }

    // A function's entry. Returns a range to give back now (a free of a recorded block), or {0, 0}.
    std::pair<u64, u64> Enter(u8 index, u64 thread, u64 sp, const std::array<u64, 4>& args) {
        const auto& function = Functions[index];
        std::scoped_lock lock{mutex};
        switch (function.role) {
        case Role::Alloc: {
            if (function.size_reg == None) {
                return {0, 0};
            }
            u64 size = args[function.size_reg];
            if (function.count_reg != None) {
                const u64 count = args[function.count_reg];
                size = count != 0 && size > ~u64{0} / count ? 0 : size * count;
            }
            // Small ones too: their return forgets a record left at the address they hand out.
            Push(thread, Pending{index, sp, size, 0});
            return {0, 0};
        }
        case Role::Realloc: {
            const u64 block = args[function.ptr_reg];
            // Whatever it becomes, the old block is not what was recorded any more. Nothing goes
            // back if it moves: by the return another thread can hold it.
            Take(block);
            Push(thread, Pending{index, sp, args[function.size_reg], block});
            return {0, 0};
        }
        case Role::Free: {
            const u64 block = args[function.ptr_reg];
            const Record record = Take(block);
            ++frees;
            if (record.size == 0 || record.family != function.family) {
                return {0, 0};
            }
            return Inside(block, record.size, guard);
        }
        case Role::Forget:
            Take(args[function.ptr_reg]);
            return {0, 0};
        }
        return {0, 0};
    }

    // A return of an allocating function. Returns a range to give back now (a reallocation that
    // moved a recorded block), or {0, 0}.
    std::pair<u64, u64> Return(u8 index, u64 thread, u64 sp, u64 result) {
        std::scoped_lock lock{mutex};
        auto it = pending.find(thread);
        if (it == pending.end()) {
            return {0, 0};
        }
        auto& stack = it->second;
        for (std::size_t i = stack.size(); i-- > 0;) {
            if (stack[i].function != index || stack[i].sp != sp) {
                continue;
            }
            const Pending call = stack[i];
            stack.erase(stack.begin() + static_cast<std::ptrdiff_t>(i));
            if (stack.empty()) {
                pending.erase(it);
            }
            if (result == 0) {
                return {0, 0};
            }
            const Family family = Functions[index].family;
            if (call.size >= min_bytes && can_free[static_cast<std::size_t>(family)]) {
                blocks[result] = Record{call.size, family};
                ++recorded;
            } else if (const auto it = blocks.find(result); it != blocks.end() && it->second.size > call.size) {
                // Handed out anew, smaller than recorded: the record was left by a free not hooked.
                // (One no larger is kept: operator new's malloc inside it recorded this very block.)
                blocks.erase(it);
            }
            return {0, 0};
        }
        return {0, 0};
    }

    struct Numbers {
        u64 recorded, live, frees, given_back_bytes;
    };
    Numbers Snapshot() const {
        std::scoped_lock lock{mutex};
        return {recorded, blocks.size(), frees, given_back};
    }
    void CountGivenBack(u64 bytes) {
        std::scoped_lock lock{mutex};
        given_back += bytes;
    }

private:
    void Push(u64 thread, const Pending& call) {
        auto& stack = pending[thread];
        // A call whose return was never seen (a tail call out of the function, an exception) would
        // stay: keep the latest few.
        if (stack.size() >= 16) {
            stack.erase(stack.begin());
        }
        stack.push_back(call);
    }
    struct Record {
        u64 size;
        Family family;
    };
    Record Take(u64 block) {
        const auto it = blocks.find(block);
        if (it == blocks.end()) {
            return {0, Family::Count};
        }
        const Record record = it->second;
        blocks.erase(it);
        return record;
    }

    const u64 min_bytes;
    const u64 guard;
    mutable std::mutex mutex;
    std::unordered_map<u64, std::vector<Pending>> pending;
    std::unordered_map<u64, Record> blocks;
    std::array<bool, static_cast<std::size_t>(Family::Count)> can_free{};
    u64 recorded{};
    u64 frees{};
    u64 given_back{};
};

// One process's hooks: its points and its tracker.
class Session {
public:
    Session(const Kernel::KProcess* owner_)
        : owner{owner_}, tracker{EnvBytes("EDEN_FREE_HOOKS_MIN_KIB", 256), EnvBytes("EDEN_FREE_HOOKS_GUARD_KIB", 16)} {}

    // From the loader: the SDK module's image (`image` starts at the module's first byte, loaded at
    // `base`). Returns how many functions were hooked.
    template <typename SymbolTable>
    unsigned Install(u64 base, std::span<const u8> image, const SymbolTable& symbols) {
        unsigned hooked = 0;
        for (const auto& [name, place] : symbols) {
            const auto [offset, size] = place;
            if (offset == 0 || size < 4 || offset + size > image.size()) {
                continue;
            }
            const Function* function = Match(name);
            if (function == nullptr) {
                continue;
            }
            const u8 index = static_cast<u8>(function - Functions.data());
            std::vector<u32> code(size / 4);
            std::memcpy(code.data(), image.data() + offset, code.size() * 4);
            const auto points = PointsFor(index, base + offset, code);
            std::fprintf(stderr, "[Tengu] free hooks: %s %s (%zu returns)\n", name.c_str(),
                         points.empty() ? "not hooked" : "hooked",
                         points.empty() ? std::size_t{0} : points.size() - 1);
            if (points.empty()) {
                continue;
            }
            for (const auto& [address, point] : points) {
                at[address] = point;
            }
            if (function->role == Role::Free) {
                tracker.AllowFamily(function->family);
            }
            ++hooked;
        }
        return hooked;
    }

    // The instruction the JIT sees at `address`.
    u32 InstructionFor(u64 address, u32 instruction) const {
        return at.contains(address) ? Brk : instruction;
    }
    const Point* Find(u64 address) const {
        const auto it = at.find(address);
        return it != at.end() ? &it->second : nullptr;
    }

    const Kernel::KProcess* const owner;
    Tracker tracker;

private:
    std::map<u64, Point> at; // written before the module runs, read only after
};

class Sessions {
public:
    std::shared_ptr<Session> Start(const Kernel::KProcess* owner) {
        auto session = std::make_shared<Session>(owner);
        std::scoped_lock lock{mutex};
        current = session;
        return session;
    }
    std::shared_ptr<Session> Find(const Kernel::KProcess* owner) const {
        std::scoped_lock lock{mutex};
        return current && current->owner == owner ? current : nullptr;
    }

private:
    mutable std::mutex mutex;
    std::shared_ptr<Session> current;
};

inline Sessions sessions;

// After the breakpoint: the instruction it stood for. An entry's was a hint (nothing to do: the JIT
// continues after it); a return's returns.
template <typename Jit>
void Resume(const Point& point, Jit& jit) {
    if (point.kind == Kind::Return) {
        jit.SetPC(jit.GetRegister(30));
    }
}

} // namespace Core::FreeHooks
