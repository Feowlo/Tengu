// SPDX-License-Identifier: GPL-3.0-or-later
// ---- The guest's memory as a service: shared until written (included by memory_pages.cpp) ----
//
// After Gregory Price's "A Compressed RAM Service" (Linux Plumbers 2026, mm/cram.c): memory that
// is read where it lies and promoted when it is written. There the device compresses; here the
// emulator is the device, and the two forms a processor can read without a fault are a slot that
// shares the block of zeroes and a slot that shares a block with another slot of the same bytes.
//
//   Zero    the slot shows the shared block of zeroes, read-only
//   Own     the slot has a block of its own, read-write
//   Shared  the slot shows a block it shares with other slots of the same bytes, read-only
//   Fine    the slot is 128 pages of 16 KiB, read-only: its pages of zeroes show the zero block, the
//           others a compact block that holds only them (a written slot with many pages of zeroes);
//           a write makes it whole again, and it waits longer each time before it may be Fine again
//
//   Packed  the slot has no block: its data is LZ4-compressed in the packed store, or in the swap store
//           on the console's storage ("Swap" below); any access unpacks it
//   Idle    the slot keeps its block but allows no access: the first access of any kind wakes it. How
//           the scanner learns which slots nothing reads or writes; only those are packed or swapped
//   Clean   the slot has its block back from the swap store, read-only, and the store still holds the
//           same bytes: giving the block up again costs no write to the storage. A write makes it Own
//
// A write to a Zero or Shared slot faults; HandleGuestWriteFault gives the slot a block of its
// own (zeroed, or a copy) and the write repeats. So memory is no longer taken when the guest's
// kernel hands pages out, only when they are written; a slot the guest's kernel clears or frees
// whole goes back to the zero block; and a scanner gives back slots that hold only zeroes and
// lets slots of the same bytes share one block. A slot is locked (bit 7 of its state) while it
// changes; a writer that faults on a locked slot waits for it.
//
// 64-bit games only: a 32-bit game's fastmem window aliases the backing, which takes it whole.
//
// The parts below are one unit with memory_pages.cpp, in this order: a part uses what stands before it. After a move of lines
// between them: a test tool of the author's memory_pages.cpp. The way of a slot through them:
//   a write or a touch: handler.inc finds the slot, changes.inc changes it (borrow.inc brings a packed one back), fault.inc
//     waits when no block is to be had
//   idle memory: the scanner (service.inc, passes.inc) finds what nothing touches (idle.inc, pins.inc) and packs it
//     (pack_units.inc, units.inc) or sends it to the store (swap.inc, swap_store.inc)
//   a request for memory: requests.inc, then recover.inc; the keeper gets memory ready before it (keeper.inc, ahead.inc)
//   the guest's kernel and the renderer: kernel.inc, window.inc, views.inc
// Locks, in this order: pack_mutex (scan.inc), a slot's lock (slots.inc), the spin locks of the reserve and the stores. A thread
// that holds pack_mutex only tries a slot's lock. A fault handler holds its slot's lock and only tries pack_mutex, for a limited time.

#include "guest_memory/slots.inc"         // a slot's states and its lock; what the 64-bit window shows of it
#include "guest_memory/blocks.inc"        // blocks, the packed store, pinned slots and their units
#include "guest_memory/swap_store.inc"    // the swap store: its places, files, reads and writes
#include "guest_memory/swap.inc"          // the swap store: its writer thread, start, budget, a slot out and in
#include "guest_memory/swap_check.inc"    // a check of the swap store on the PC (headless/memory_check.cpp)
#include "guest_memory/idle.inc"          // which slots nothing touches; the pins' marks; the reserve
#include "guest_memory/units.inc"         // a packed slot in 64 KiB units; pinned slots in units
#include "guest_memory/gang.inc"          // a packed slot's units unpacked by several threads at once
#include "guest_memory/borrow.inc"        // blocks lent to the renderer; a unit back at a touch; prefetch's queue
#include "guest_memory/changes.inc"       // a slot from one state to another
#include "guest_memory/fault.inc"         // a write with no block to be had; what the renderer and others ask about slots
#include "guest_memory/room.inc"          // a measurement: what the memory holds (EDEN_MEM_ROOM)
#include "guest_memory/handler.inc"       // the fault handler
#include "guest_memory/scan.inc"          // the scanner's and the keeper's data; pack_mutex; when to pack
#include "guest_memory/pack_units.inc"    // a slot packed, in units or whole
#include "guest_memory/passes.inc"        // the scanner's passes: cold slots, assets, packing; the EDEN_CRAM lines
#include "guest_memory/pins.inc"          // units of pinned slots given up and brought back; settled slots
#include "guest_memory/service.inc"       // the scanner's loop; start and stop; blocks kept idle given back
#include "guest_memory/recover.inc"       // a request for memory: RecoverMemory
#include "guest_memory/keeper.inc"        // the pool's reserve; memory made ready early
#include "guest_memory/ahead.inc"         // threads that bring slots back early; the pool kept above a mark
#include "guest_memory/requests.inc"      // what the driver, the heap and the renderer ask for memory
#include "guest_memory/kernel.inc"        // what the guest's kernel says: memory handed out, cleared, freed
#include "guest_memory/window.inc"        // slots shown in the 64-bit fastmem window
#include "guest_memory/views.inc"         // views and alias regions of the guest's memory for the renderer
