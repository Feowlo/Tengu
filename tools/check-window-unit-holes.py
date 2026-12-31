#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A pinned slot in units shown whole in the fastmem window, units of it voided there (DropSlotUnits, EDEN_CRAM_PIN_PARTS): the next
fault on each unit must show it (AliasGuestSlot), or the guest's access faults for ever. The service's own functions, taken from
src/guest_memory_service.inc (or the file given), against a model of the console's mapping calls."""
import pathlib, re, subprocess, sys, tempfile
source = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).parents[1] / 'src/guest_memory_service.inc')
text = re.sub(r'#include "(guest_memory/[^"]+)"[^\n]*\n', lambda m: (source.parent / m[1]).read_text(encoding='latin-1'),
              source.read_text(encoding='latin-1'))   # with its parts in their places
def part(begin, end, optional=False):
    at = text.find(begin)
    if at < 0 and optional: return ''
    return text[at:text.index(end, at)]
aliases = part('constexpr std::uintptr_t AliasReadOnly = 1', 'std::atomic<std::uint64_t> aliases_made{0}')
code = (part('[[maybe_unused]] void DropSlotUnits', 'void ResetCounters()')
        + part('std::int64_t PinnedUnitAt(', '// All of such a slot at `at` of the window')
        + part('bool PinMapUnits(', '#endif')
        + part('bool AliasGuestSlot(std::uintptr_t backing, std::uintptr_t window_at, bool writable, bool write, bool* promote,\n                    [[maybe', '// From a JIT fault in a window region that cannot'))
program = r"""
#include <atomic>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#define PS5_NATIVE 1
constexpr int PROT_READ = 1, PROT_WRITE = 2, MAP_FIXED = 16;
constexpr std::size_t SparseSlot = 2u << 20, FinePage = 16384, SwapUnit = 65536, SwapUnits = 32;
constexpr unsigned AliasesPerSlot = 64;
""" + aliases + r"""
namespace Eden::Fastmem { enum { CallShowSlot, CallShowPieces }; struct WindowCall { explicit WindowCall(int) {} }; }
enum : std::uint8_t { SlotZero, SlotOwn, SlotShared, SlotClean, SlotIdle, SlotPacked, SlotHoled };
struct SparseRange {
    std::atomic<std::uintptr_t> begin{0x10000000}; std::uintptr_t end = 0x10000000 + SparseSlot; bool guest = true;
    std::uint8_t* state; std::uintptr_t* aliases; std::int64_t* physical;
};
std::uint8_t slot_state = SlotPacked; std::uintptr_t entries[AliasesPerSlot]; std::int64_t blocks[1] = {-1};
SparseRange the_range{.state = &slot_state, .aliases = entries, .physical = blocks};
std::atomic<SparseRange*> guest_range{&the_range};
std::atomic<bool> window_seen{false};
std::atomic<std::uint64_t> aliases_made{0}, aliases_dropped{0}, aliases_refused{0}, parts_voided{0};
struct UnitSlot { std::uint32_t here = 0, idle = 0, window_zero = 0; } unit_slots[1];
constexpr std::uint32_t UnitZero = 0xFFFFFFFF, UnitHere = 0x80000000, UnitIndex = 0x7FFFFFFF;
std::uint32_t swap_units[SwapUnits]; std::int64_t zero_block = 0x100000000;
std::int64_t UnitPhysical(std::uint32_t index) { return std::int64_t(index) * SwapUnit; }
constexpr std::uintptr_t Window = 0x40000000;
struct Page { std::int64_t from = -1; int protection = 0; } window[SparseSlot / FinePage];
void Set(std::uintptr_t at, std::size_t bytes, std::int64_t from, int protection) {
    for (std::size_t i = 0; i < bytes / FinePage; ++i)
        window[(at - Window) / FinePage + i] = {from < 0 ? -1 : from + std::int64_t(i * FinePage), protection};
}
int sceKernelMapDirectMemory(void** at, std::size_t bytes, int protection, int, std::int64_t from, std::size_t) {
    Set(reinterpret_cast<std::uintptr_t>(*at), bytes, from, protection); return 0;
}
void VoidWindowRegion(std::uintptr_t at, std::size_t bytes = SparseSlot) { Set(at, bytes, -1, 0); }
std::uint32_t PinUnitMask(std::size_t within, std::size_t bytes) {
    std::uint32_t mask = 0; for (std::size_t u = within / SwapUnit; u <= (within + bytes - 1) / SwapUnit; ++u) mask |= 1u << u; return mask;
}
std::uint32_t PinMarked(std::size_t) { return 0; }
bool PinnedUnits(std::size_t, std::uint8_t state) { return state == SlotPacked; }
void LockSlotForWindow(SparseRange&, std::size_t) {} std::uint8_t SlotState(SparseRange& r, std::size_t s) { return r.state[s]; }
void UnlockSlot(SparseRange&, std::size_t, std::uint8_t) {}
bool MapSlot(std::uintptr_t at, int protection, std::int64_t from) { Set(at, SparseSlot, from, protection); return true; }
bool PinMapAround(std::uintptr_t, int, std::int64_t, std::uint32_t) { return false; }
std::uintptr_t* SlotAliasEntry(SparseRange& r, std::size_t, std::uintptr_t at, bool* known) {
    for (unsigned i = 0; i < AliasesPerSlot; ++i) if (r.aliases[i] && (r.aliases[i] & ~AliasFlags) == at) return *known = true, &r.aliases[i];
    for (unsigned i = 0; i < AliasesPerSlot; ++i) if (!r.aliases[i]) return &r.aliases[i];
    return nullptr;
}
""" + code + r"""
int main() {
    int failed = 0;
    // Unit 3 gave its memory up before; then units 8 and 20 are voided: 8 keeps its memory (written meanwhile), 20 reads as zeroes.
    for (std::uint32_t u = 0; u < SwapUnits; ++u) swap_units[u] = UnitHere | (u * 7 + 1);
    unit_slots[0].here = ~(1u << 3); swap_units[3] = UnitZero;
    bool promote = false;
    if (!AliasGuestSlot(0x10000000, Window, true, false, &promote, 0)) return std::puts("not shown at first"), 1;
    DropSlotUnits(the_range, 0, 1u << 8 | 1u << 20);
    unit_slots[0].here &= ~(1u << 20); swap_units[20] = UnitZero;
    const auto reads = [&](unsigned unit, const char* what) {
        for (int fault = 0; fault < 17; ++fault) {
            const Page& page = window[unit * 4 + 1];
            if (page.from >= 0) { std::printf("%s: shown after %d fault(s)\n", what, fault); return; }
            promote = false;
            if (!AliasGuestSlot(0x10000000, Window, true, false, &promote, unit * SwapUnit + FinePage)) break;
        }
        std::printf("%s: FAULTS FOR EVER (said to be shown)\n", what); ++failed;
    };
    reads(8, "a unit that kept its memory");
    reads(20, "a unit that reads as zeroes");
    if (window[80].protection & PROT_WRITE) { std::puts("the zero block is writable"); ++failed; }
    if (!failed && (window[32].from != UnitPhysical(8 * 7 + 1) || window[80].from != zero_block + 20 * std::int64_t(SwapUnit))) { std::puts("the wrong memory"); ++failed; }
    if (!(unit_slots[0].window_zero >> 20 & 1)) { std::puts("window_zero does not name the unit"); ++failed; }
    return failed != 0;
}
"""
with tempfile.TemporaryDirectory() as folder:
    cpp, exe = pathlib.Path(folder, 'check.cpp'), pathlib.Path(folder, 'check')
    cpp.write_text(program, encoding='latin-1')
    subprocess.run(['clang++-18', '-std=c++20', '-O1', '-w', '-fsanitize=address,undefined', str(cpp), '-o', str(exe)], check=True)
    sys.exit(subprocess.run(['prlimit', '--core=1:1', str(exe)]).returncode)
