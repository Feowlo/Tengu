// SPDX-License-Identifier: GPL-3.0-or-later
// Dynarmic x64 fastmem fault handler for the PS5 port and its Linux host checks, after
// dynarmic's exception_handler_posix.cpp (0BSD). A fault at a fastmem access in JIT code
// becomes a call to that access's fallback, which returns after the faulting instruction;
// dynarmic then recompiles the access onto the page-table path. Guest code runs on
// fiber stacks with ample room; the guest cores' threads also have a signal stack of their own
// (crash_report.h, UseSignalStack), taken with SA_ONSTACK, so that a fault which leaves the fiber's
// stack unusable still reaches the crash report (on the console it ended the process with the
// system's crash screen and no report).
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <bit>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>

#include "dynarmic/backend/exception_handler.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "../src/fastmem.h"
#include "host_code_file.h"
#include "storage_paths.h"
#include "window_redo.h"
#include "window_step.h"
extern "C" int eden_fiber_stack_fault(const void* address) __attribute__((weak)); // (headless/performance.cpp)
#ifdef __linux__
#include <sys/mman.h>
#else
namespace Common {
void* AllocateMemoryPages(std::size_t) noexcept;
void FreeMemoryPages(void*) noexcept;
void* MapExecutableAlias(void*, std::size_t) noexcept;
}
#endif

extern "C" void eden_window64_sites(char* out, std::size_t size, int most, int frame);
extern "C" [[gnu::weak]] void eden_alive_note(int place, const char* what, unsigned long long a, unsigned long long b);

namespace Dynarmic::Backend {
namespace {
struct CodeRange {
    std::atomic<std::uint64_t> begin{0}, end{0};
    std::atomic<const std::function<FakeCall(u64)>*> callback{nullptr};
};
// One entry per JIT code cache with fastmem (a few per emulated core). Lock-free so the
// handler never waits on a thread that registers or retires a JIT.
std::array<CodeRange, 64> ranges;
std::atomic<std::uint64_t> fault_count{0};
struct sigaction previous_segv{}, previous_bus{}, previous_trap{};
std::once_flag install_once;
bool installed = false;

// (EglantinePS5, measurement) Faults in the 64-bit window that showed memory there, by the code
// that faulted: [0] the JIT's (guest cores), [1] host code (the NVN direct renderer's front end,
// replay and upload helpers, which read the game's memory at arena + address). Count and TSC ticks
// inside this handler (the kernel's delivery of the signal and the return from it are not in it).
// The faulting thread's own totals too: the replay thread reads its own for its hitch report.
std::atomic<std::uint64_t> window_fault_count[2], window_fault_ticks[2];
// (EglantinePS5, measurement) The JIT's faults the window refused: the access went to its fallback and its
// site off the window (dynarmic's FastmemCallback, counted in: it queues the block's recompilation).
std::atomic<std::uint64_t> refused_fault_count{0}, refused_fault_ticks{0};
__thread std::uint64_t window_thread_count, window_thread_ticks;
std::uint64_t ticks_base, ticks_base_ns; // (set once, at Install: the ticks' rate is taken against it)
std::uint64_t MonotonicNs() {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return std::uint64_t(t.tv_sec) * 1000000000ull + std::uint64_t(t.tv_nsec);
}
bool InJitCode(std::uint64_t pc) {
    for (auto& range : ranges) {
        const auto begin = range.begin.load(std::memory_order_acquire);
        if (begin && pc >= begin && pc < range.end.load(std::memory_order_relaxed)) return true;
    }
    return false;
}
// (EglantinePS5, measurement) Who the host-code faults are. Sites: a fixed table keyed by the
// faulting code address (claimed by compare-and-swap, 16 probes; a fault that finds no entry is
// counted in sites_lost). A fault inside a library (memcpy and the like, outside the app's code)
// is keyed by the first word on the faulting thread's stack that points into the app's code,
// its caller as far as can be told without unwinding, with SiteViaLibrary set. Threads: one
// entry a thread, with the name it had at its first fault. Paths: how the window served the fault
// (fastmem.h window64_last_path), for reads and writes.
extern "C" const char __eden_text_start[] __attribute__((weak));
extern "C" const char __eden_text_end[] __attribute__((weak));
extern "C" const char __eh_frame_hdr_start[] __attribute__((weak));
extern "C" const char __eh_frame_hdr_end[] __attribute__((weak));
#ifndef __linux__
extern "C" int pthread_getname_np(pthread_t, char*, std::size_t);
#endif
constexpr std::uint64_t SiteViaLibrary = std::uint64_t{1} << 63;
struct Site {
    std::atomic<std::uint64_t> key{0}, count{0}, ticks{0};
};
std::array<Site, 1024> sites;
std::atomic<std::uint64_t> sites_lost{0};
struct FaultThread {
    char name[24];
    std::atomic<std::uint64_t> count{0}, ticks{0};
};
std::array<FaultThread, 64> fault_threads;
std::atomic<unsigned> fault_threads_used{0};
__thread int fault_thread_slot = -1;
std::atomic<std::uint64_t> path_count[2][2][16], path_ticks[2][2][16]; // [host][write][path]
std::atomic<std::uint64_t> kind_count[Eden::Fastmem::Window64Kinds], kind_ticks[Eden::Fastmem::Window64Kinds]; // the JIT's (fastmem.h, Window64Kind)
std::uint64_t SiteKey(void* context, std::uint64_t pc) {
    const auto begin = reinterpret_cast<std::uint64_t>(&__eden_text_start[0]);
    const auto end = reinterpret_cast<std::uint64_t>(&__eden_text_end[0]);
    if (!begin || (pc >= begin && pc < end)) return pc;
    const auto* stack = reinterpret_cast<const std::uint64_t*>(Eden::Fastmem::ContextRsp(context));
    for (unsigned i = 0; i < 48; ++i) {
        // (the words above the stack pointer of a thread that was running: mapped; stopped at a
        // page's end all the same)
        if (i && ((reinterpret_cast<std::uint64_t>(stack + i) & 0xFFF) == 0)) break;
        if (stack[i] >= begin && stack[i] < end) return stack[i] | SiteViaLibrary;
    }
    return pc;
}
void CountSite(void* context, std::uint64_t pc, std::uint64_t ticks) {
    const std::uint64_t key = SiteKey(context, pc);
    for (std::uint64_t i = 0, at = (key * 0x9E3779B97F4A7C15ull) >> 54; i < 16; ++i, at = (at + 1) % sites.size()) {
        std::uint64_t have = sites[at].key.load(std::memory_order_relaxed);
        if (have != key && (have != 0 || (!sites[at].key.compare_exchange_strong(have, key, std::memory_order_relaxed) && have != key)))
            continue;
        sites[at].count.fetch_add(1, std::memory_order_relaxed);
        sites[at].ticks.fetch_add(ticks, std::memory_order_relaxed);
        return;
    }
    sites_lost.fetch_add(1, std::memory_order_relaxed);
}
void CountThread(std::uint64_t ticks) {
    if (fault_thread_slot < 0) {
        const unsigned slot = fault_threads_used.fetch_add(1, std::memory_order_relaxed);
        fault_thread_slot = static_cast<int>(slot < fault_threads.size() ? slot : fault_threads.size() - 1); // (the last: everyone else)
        if (slot < fault_threads.size() - 1) {
            char name[64] = "?"; // (the console writes up to 32 characters, whatever the size)
            (void)pthread_getname_np(pthread_self(), name, sizeof(name));
            name[sizeof(fault_threads[slot].name) - 1] = 0;
            std::memcpy(fault_threads[slot].name, name, sizeof(fault_threads[slot].name));
        }
    }
    fault_threads[fault_thread_slot].count.fetch_add(1, std::memory_order_relaxed);
    fault_threads[fault_thread_slot].ticks.fetch_add(ticks, std::memory_order_relaxed);
}
void CountWindowFault(bool host, std::uint64_t start, void* context, std::uint64_t pc, unsigned strict = 0) {
    const std::uint64_t ticks = __rdtsc() - start;
    window_fault_count[host].fetch_add(1, std::memory_order_relaxed);
    window_fault_ticks[host].fetch_add(ticks, std::memory_order_relaxed);
    ++window_thread_count;
    window_thread_ticks += ticks;
    const bool write = Eden::Fastmem::ContextFaultWrite(context);
    const unsigned last = Eden::Fastmem::eden_window64_last_fault();
    const unsigned path = (last | strict) & 15;
    path_count[host][write][path].fetch_add(1, std::memory_order_relaxed);
    path_ticks[host][write][path].fetch_add(ticks, std::memory_order_relaxed);
    if (!host) {
        const unsigned kind = path & 4   ? Eden::Fastmem::KindPromoted
                              : path & 1 ? Eden::Fastmem::KindWhole
                                         : (last >> 8) % Eden::Fastmem::Window64Kinds;
        kind_count[kind].fetch_add(1, std::memory_order_relaxed);
        kind_ticks[kind].fetch_add(ticks, std::memory_order_relaxed);
        return;
    }
    CountSite(context, pc, ticks);
    CountThread(ticks);
}

void Forward(int signal, siginfo_t* info, void* context) {
    const struct sigaction& previous = signal == SIGSEGV ? previous_segv : signal == SIGTRAP ? previous_trap : previous_bus;
    if (previous.sa_flags & SA_SIGINFO) {
        previous.sa_sigaction(signal, info, context);
    } else if (previous.sa_handler == SIG_DFL) {
        std::signal(signal, SIG_DFL); // The faulting instruction repeats and terminates.
        if (signal == SIGTRAP) raise(signal); // (a trap does not repeat)
    } else if (previous.sa_handler != SIG_IGN) {
        previous.sa_handler(signal);
    }
}

// (EglantinePS5) A fault inside a fault handler used to end the process with no trace at all (the
// signal was blocked while its handler ran). SIGSEGV/SIGBUS are now taken with SA_NODEFER, so such a
// fault comes back here: on a thread with a signal stack, an interrupted stack pointer inside that
// stack means the fault was in a handler. It is written to stderr and the alive record (note 4)
// with this thread's earlier faults, then the process ends as before. Also the first fault no
// handler takes is written before it is passed on. Raw writes to stderr's descriptor (not 2 on the
// console: stderr is reopened onto stderr.log) only: stdio may be what broke.
struct FaultSeen {
    std::atomic<std::uint64_t> address{0}, rip{0}, rsp{0}, thread{0};
};
std::array<FaultSeen, 16> faults_seen;
std::atomic<unsigned> faults_seen_next{0};
std::atomic<bool> nested_told{false}, forward_told{false};

char* PutText(char* out, char* end, const char* text) {
    while (*text && out < end) *out++ = *text++;
    return out;
}
char* PutHex(char* out, char* end, std::uint64_t value) {
    out = PutText(out, end, "0x");
    char digits[16];
    int n = 0;
    do {
        digits[n++] = "0123456789abcdef"[value & 15];
        value >>= 4;
    } while (value && n < 16);
    while (n && out < end) *out++ = digits[--n];
    return out;
}
char* PutFault(char* out, char* end, const char* what, std::uint64_t address, std::uint64_t rip, std::uint64_t rsp) {
    out = PutText(out, end, what);
    out = PutText(out, end, " address=");
    out = PutHex(out, end, address);
    out = PutText(out, end, " rip=");
    out = PutHex(out, end, rip);
    out = PutText(out, end, " rsp=");
    out = PutHex(out, end, rsp);
    return PutText(out, end, "\n");
}

void TellNested(int signal, siginfo_t* info, void* context) {
    const std::uint64_t address = info ? reinterpret_cast<std::uint64_t>(info->si_addr) : 0;
    const std::uint64_t rip = Eden::Fastmem::ContextRip(context), rsp = Eden::Fastmem::ContextRsp(context);
    if (!nested_told.exchange(true)) {
        const std::uint64_t self = reinterpret_cast<std::uint64_t>(pthread_self());
        char text[1536];
        char* out = text;
        char* const end = text + sizeof text;
        out = PutFault(out, end, signal == SIGBUS ? "EDEN_NESTED_FAULT SIGBUS in a fault handler:"
                                                  : "EDEN_NESTED_FAULT SIGSEGV in a fault handler:",
                       address, rip, rsp);
        std::uint64_t outer_address = 0, outer_rip = 0;
        for (const auto& seen : faults_seen) {
            if (seen.thread.load(std::memory_order_relaxed) != self) continue;
            outer_address = seen.address.load(std::memory_order_relaxed);
            outer_rip = seen.rip.load(std::memory_order_relaxed);
            out = PutFault(out, end, "EDEN_NESTED_FAULT earlier fault on this thread:", outer_address, outer_rip,
                           seen.rsp.load(std::memory_order_relaxed));
        }
        (void)!write(fileno(stderr), text, static_cast<std::size_t>(out - text));
        // (Place 4 is written at once; the others wait for the record thread.)
        if (&eden_alive_note != nullptr) eden_alive_note(4, "nested_fault address rip", address, rip);
        (void)outer_address;
        (void)outer_rip;
    }
    std::signal(signal, SIG_DFL); // The faulting instruction repeats and terminates.
}

// (EglantinePS5) The first accesses made in a copy of their instruction (window_redo.h), one line each.
void TellRedo(std::uint64_t guest, bool write, std::uint64_t pc) {
    static std::atomic<unsigned> told{0};
    if (told.load(std::memory_order_relaxed) >= 16 || told.fetch_add(1, std::memory_order_relaxed) >= 16) return;
    char text[160];
    char* out = text;
    char* const end = text + sizeof text;
    out = PutText(out, end, write ? "EDEN_FASTMEM64_REDO made through the backing: write guest=" : "EDEN_FASTMEM64_REDO made through the backing: read guest=");
    out = PutHex(out, end, guest);
    out = PutText(out, end, " pc=");
    out = PutHex(out, end, pc);
    out = PutText(out, end, "\n");
    (void)!::write(fileno(stderr), text, static_cast<std::size_t>(out - text));
}

void Handle(int signal, siginfo_t* info, void* context) {
    // (EglantinePS5) A guest thread's stack that grows, also under this handler's own feet (fiber_stack.h).
    if (&eden_fiber_stack_fault != nullptr && info && eden_fiber_stack_fault(info->si_addr)) return;
    // The end of a host-code access made in a copy of its instruction (window_redo.h).
    if (context && Eden::WindowRedo::Finish(context)) return;
    if (context) {
        stack_t own{};
        if (sigaltstack(nullptr, &own) == 0 && (own.ss_flags & SS_ONSTACK) && own.ss_size) {
            const std::uint64_t low = reinterpret_cast<std::uint64_t>(own.ss_sp);
            if (Eden::Fastmem::ContextRsp(context) - low < own.ss_size) {
                // (window_redo.h reads and writes the backing itself for an access across two pages apart.)
                if (const auto guest = Eden::Fastmem::guest_write_fault.load(std::memory_order_acquire);
                    guest && info && Eden::WindowRedo::Touching() && guest(info->si_addr, Eden::Fastmem::ContextFaultWrite(context)))
                    return;
                TellNested(signal, info, context);
                return;
            }
        }
        auto& seen = faults_seen[faults_seen_next.fetch_add(1, std::memory_order_relaxed) % faults_seen.size()];
        seen.thread.store(reinterpret_cast<std::uint64_t>(pthread_self()), std::memory_order_relaxed);
        seen.address.store(info ? reinterpret_cast<std::uint64_t>(info->si_addr) : 0, std::memory_order_relaxed);
        seen.rip.store(Eden::Fastmem::ContextRip(context), std::memory_order_relaxed);
        seen.rsp.store(Eden::Fastmem::ContextRsp(context), std::memory_order_relaxed);
    }
    // A write to a slot of the guest's memory that shows the zero block is the service's to give a block.
    if (const auto guest = Eden::Fastmem::guest_write_fault.load(std::memory_order_acquire);
        guest && guest(info ? info->si_addr : nullptr, context ? Eden::Fastmem::ContextFaultWrite(context) : -1))
        return;
    // A fault in the 64-bit window (src/host_memory.cpp, Window64) that it can serve by showing the
    // guest's memory there: the access repeats.
    const std::uint64_t start = __rdtsc();
    if (const auto window = Eden::Fastmem::window64_fault.load(std::memory_order_acquire);
        window && info && window(info->si_addr, Eden::Fastmem::ContextFaultWrite(context))) {
        const std::uint64_t at = Eden::Fastmem::ContextRip(context);
        CountWindowFault(!InJitCode(at), start, context, at);
        return;
    }
    const std::uint64_t pc = Eden::Fastmem::ContextRip(context);
    for (auto& range : ranges) {
        const auto begin = range.begin.load(std::memory_order_acquire);
        if (!begin || pc < begin || pc >= range.end.load(std::memory_order_relaxed)) continue;
        const auto* callback = range.callback.load(std::memory_order_acquire);
        if (!callback) break;
        const FakeCall call = (*callback)(pc);
        if (call.call_rip == 0) break; // JIT code, but not an access with a fallback: the fault goes on
        fault_count.fetch_add(1, std::memory_order_relaxed);
        auto& sp = Eden::Fastmem::ContextRsp(context);
        sp -= sizeof(std::uint64_t);
        *reinterpret_cast<std::uint64_t*>(sp) = call.ret_rip;
        Eden::Fastmem::ContextRip(context) = call.call_rip;
        refused_fault_count.fetch_add(1, std::memory_order_relaxed);
        refused_fault_ticks.fetch_add(__rdtsc() - start, std::memory_order_relaxed);
        return;
    }
    // Not JIT code: host code read or wrote the 64-bit window (the NVN direct renderer). Nothing
    // can take the access over, so the page is shown if it can be shown at all; a page that cannot
    // is reached through the backing for that one instruction (window_redo.h: a copy of it with another
    // operand; else window_step.h: a single step, where those work); one that cannot be
    // either is named before the fault is passed on (and ends the process).
    if (const auto strict = Eden::Fastmem::window64_fault_strict.load(std::memory_order_acquire);
        strict && info && Eden::Fastmem::Window64Base() != 0) {
        const auto address = reinterpret_cast<std::uint64_t>(info->si_addr);
        const std::uint64_t base = Eden::Fastmem::Window64Base();
        if (address >= base && address - base < (std::uint64_t{1} << Eden::Fastmem::Window64Bits)) {
            const char* why = "";
            const bool write = Eden::Fastmem::ContextFaultWrite(context);
            // (A fault inside such a step is the step's: another register, or the instruction's other side.)
            const bool stepping = Eden::WindowStep::Stepping();
            if (!stepping && strict(info->si_addr, write, &why)) {
                CountWindowFault(true, start, context, pc, 8);
                return;
            }
            if (!stepping && Eden::WindowRedo::Begin(info->si_addr, write, context)) {
                TellRedo(address - base, write, pc);
                return;
            }
            Eden::WindowRedo::Abandon(context); // (a fault in such a copy: the report names the instruction itself)
            if (Eden::WindowStep::Begin(info->si_addr, write, context)) return;
            if (stepping) why = "in a step through the backing (EDEN_FASTMEM64_STEP lines)";
            static std::atomic<unsigned> reports{0};
            if (reports.fetch_add(1, std::memory_order_relaxed) < 16) {
                // (The process ends with this fault: stdio from a handler is no worry here.)
                // (EglantinePS5) With why the step through the backing did not take it, and how many did (window_step.h).
                std::fprintf(stderr, "EDEN_FASTMEM64_STRICT refused guest=%#llx %s pc=%#llx: %s; the copy through the backing: %s; the step through the backing: %s "
                                     "(steps done %llu, refused %llu, single steps %s)\n",
                             static_cast<unsigned long long>(address - base), write ? "write" : "read",
                             static_cast<unsigned long long>(Eden::Fastmem::ContextRip(context)), why,
                             Eden::WindowRedo::executable ? Eden::WindowRedo::last_refusal.load(std::memory_order_relaxed) : "off",
                             Eden::WindowStep::enabled.load(std::memory_order_relaxed)
                                 ? Eden::WindowStep::last_refusal.load(std::memory_order_relaxed) : "off (EDEN_FASTMEM64_STEP)",
                             static_cast<unsigned long long>(Eden::WindowStep::done.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(Eden::WindowStep::refused.load(std::memory_order_relaxed)),
                             Eden::WindowStep::works.load(std::memory_order_relaxed) == 1 ? "work" :
                             Eden::WindowStep::works.load(std::memory_order_relaxed) == 2 ? "do not work" : "not tried");
                std::fflush(stderr);
            }
        }
    }
    if (context) Eden::WindowRedo::Abandon(context);
    if (context && !forward_told.exchange(true)) {
        char text[256];
        char* const out = PutFault(text, text + sizeof text, "EDEN_FAULT_UNHANDLED (passed to the crash report):",
                                   info ? reinterpret_cast<std::uint64_t>(info->si_addr) : 0,
                                   Eden::Fastmem::ContextRip(context), Eden::Fastmem::ContextRsp(context));
        (void)!write(fileno(stderr), text, static_cast<std::size_t>(out - text));
        if (&eden_alive_note != nullptr)
            eden_alive_note(4, "fault_unhandled address rip", info ? reinterpret_cast<std::uint64_t>(info->si_addr) : 0,
                            Eden::Fastmem::ContextRip(context));
    }
    Forward(signal, info, context);
}

// The trace trap that ends a step through the backing (window_step.h); any other goes on.
void HandleTrap(int signal, siginfo_t* info, void* context) {
    if (context && Eden::WindowStep::Trap(context)) return;
    Forward(signal, info, context);
}

// (EglantinePS5) What window_redo.h needs: the app's code to read, and memory for the copies, written at one
// address and run at another as the JIT's. EDEN_FASTMEM64_REDO=0: off.
Eden::HostCodeFile host_code;
const char* SetUpRedo() {
    if (const char* value = std::getenv("EDEN_FASTMEM64_REDO"); value && value[0] == '0') return "off (EDEN_FASTMEM64_REDO=0)";
    void *writable = nullptr, *executable = nullptr;
#ifdef __linux__
    // (The host checks: the code is readable where it is.)
    const int file = memfd_create("eden-redo", MFD_CLOEXEC);
    if (file < 0 || ftruncate(file, Eden::WindowRedo::CodeBytes) != 0) return "no memory for the copies";
    writable = mmap(nullptr, Eden::WindowRedo::CodeBytes, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    executable = mmap(nullptr, Eden::WindowRedo::CodeBytes, PROT_READ | PROT_EXEC, MAP_SHARED, file, 0);
    close(file);
    if (writable == MAP_FAILED || executable == MAP_FAILED) return "no memory for the copies";
    Eden::WindowRedo::read_code = [](std::uint64_t address, std::uint8_t* out, std::size_t size) noexcept -> std::size_t {
        std::memcpy(out, reinterpret_cast<const void*>(address), size);
        return size;
    };
#else
    const auto bytes = [](const char* at) { return reinterpret_cast<const std::uint8_t*>(at); };
    if (const char* const why = host_code.Open(Eden::AppFile("eboot.bin").c_str(), bytes(&__eden_text_start[0]), bytes(&__eden_text_end[0]),
                                               bytes(&__eh_frame_hdr_start[0]), bytes(&__eh_frame_hdr_end[0])))
        return why;
    writable = ::Common::AllocateMemoryPages(Eden::WindowRedo::CodeBytes);
    if (!writable) return "no memory for the copies";
    executable = ::Common::MapExecutableAlias(writable, Eden::WindowRedo::CodeBytes);
    if (!executable) {
        ::Common::FreeMemoryPages(writable);
        return "no executable memory for the copies";
    }
    Eden::WindowRedo::read_code = [](std::uint64_t address, std::uint8_t* out, std::size_t size) noexcept {
        return host_code.Read(address, out, size);
    };
#endif
    Eden::WindowRedo::writable = static_cast<std::uint8_t*>(writable);
    Eden::WindowRedo::executable = reinterpret_cast<std::uint64_t>(executable);
    return "ready";
}

bool Install() {
    std::call_once(install_once, [] {
        struct sigaction action{};
        action.sa_sigaction = Handle;
        action.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK | SA_NODEFER;
        sigemptyset(&action.sa_mask);
        ticks_base = __rdtsc();
        ticks_base_ns = MonotonicNs();
        const char* const redo = SetUpRedo();
        installed = sigaction(SIGSEGV, &action, &previous_segv) == 0 &&
                    sigaction(SIGBUS, &action, &previous_bus) == 0;
        // (EglantinePS5) Host-code accesses the window cannot show, made through the backing in one single
        // step (window_step.h). EDEN_FASTMEM64_STEP=0: off (such an access ends the process, as before).
        const char* step = std::getenv("EDEN_FASTMEM64_STEP");
        bool stepping = false;
        if (installed && !(step && step[0] == '0')) {
            struct sigaction trap{};
            trap.sa_sigaction = HandleTrap;
            trap.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
            sigemptyset(&trap.sa_mask);
            stepping = sigaction(SIGTRAP, &trap, &previous_trap) == 0;
            Eden::WindowStep::enabled.store(stepping, std::memory_order_release);
        }
        std::printf("EDEN_FASTMEM_HANDLER installed=%d host_steps=%d\n", installed ? 1 : 0, stepping ? 1 : 0);
        std::fprintf(stderr, "EDEN_FASTMEM64_REDO %s (host code's accesses to pages the window cannot show)\n", redo);
        // (EglantinePS5, measurement) The host-code window faults' sites once more as the process ends.
        std::atexit([] {
            static char text[4096];
            eden_window64_sites(text, sizeof(text), 40, 0);
            if (window_fault_count[1].load(std::memory_order_relaxed)) std::fprintf(stderr, "EDEN_FASTMEM64_SITES (exit) %s\n", text);
        });
    });
    return installed;
}
} // namespace

struct ExceptionHandler::Impl final {
    std::uint64_t begin{}, size{};
    std::function<FakeCall(u64)> callback;
    CodeRange* range{};
    ~Impl() {
        if (!range) return;
        range->callback.store(nullptr, std::memory_order_release);
        range->begin.store(0, std::memory_order_release);
    }
};

ExceptionHandler::ExceptionHandler() = default;
ExceptionHandler::~ExceptionHandler() = default;

void ExceptionHandler::Register(X64::BlockOfCode& code) {
    impl = std::make_unique<Impl>();
    impl->begin = std::bit_cast<u64>(code.getCode());
    impl->size = code.GetTotalCodeSize();
}

bool ExceptionHandler::SupportsFastmem() const noexcept {
    return impl && impl->range;
}

void ExceptionHandler::SetFastmemCallback(std::function<FakeCall(u64)> cb) {
    if (!impl || impl->range || !Install()) return;
    impl->callback = std::move(cb);
    for (auto& range : ranges) {
        std::uint64_t expected = 0;
        // Claim a free entry; publish the callback before the range becomes visible.
        if (!range.callback.load(std::memory_order_acquire) &&
            range.begin.compare_exchange_strong(expected, ~std::uint64_t{0}, std::memory_order_acq_rel)) {
            range.end.store(impl->begin + impl->size, std::memory_order_relaxed);
            range.callback.store(&impl->callback, std::memory_order_release);
            range.begin.store(impl->begin, std::memory_order_release);
            impl->range = &range;
            return;
        }
    }
    std::printf("EDEN_FASTMEM_HANDLER ranges=full\n");
}

} // namespace Dynarmic::Backend

namespace Eden::Fastmem {
std::uint64_t Faults() noexcept {
    return Dynarmic::Backend::fault_count.load(std::memory_order_relaxed);
}
} // namespace Eden::Fastmem

// (EglantinePS5, measurement) The window faults that showed memory, cumulative: out[0], out[1] the
// JIT's (count, ns in the handler); out[2], out[3] host code's; out[4], out[5] the calling thread's
// own. Not from a fault handler. (src/host_memory.cpp Window64Report; the NVN direct renderer's
// hitch report, vka_perf.c)
extern "C" void eden_window64_faults(unsigned long long out[6]) {
    using namespace Dynarmic::Backend;
    // The ticks' rate: against the clock since the handler was installed.
    const std::uint64_t ticks = __rdtsc() - ticks_base, ns = ticks_base ? MonotonicNs() - ticks_base_ns : 0;
    const auto to_ns = [&](std::uint64_t t) {
        return ticks ? static_cast<unsigned long long>((static_cast<unsigned __int128>(t) * ns) / ticks) : 0ull;
    };
    for (int kind = 0; kind < 2; ++kind) {
        out[kind * 2] = window_fault_count[kind].load(std::memory_order_relaxed);
        out[kind * 2 + 1] = to_ns(window_fault_ticks[kind].load(std::memory_order_relaxed));
    }
    out[4] = window_thread_count;
    out[5] = to_ns(window_thread_ticks);
}

// (EglantinePS5, measurement) The JIT's window faults by what they were for (fastmem.h, Window64Kind), cumulative: count and
// ns in the handler of each; then those the window refused (the access went to its fallback). Not from a fault handler. (vka_perf.c, the per-second line)
extern "C" void eden_window64_kinds(unsigned long long out[12]) {
    using namespace Dynarmic::Backend;
    static_assert(Eden::Fastmem::Window64Kinds == 5);
    const std::uint64_t ticks = __rdtsc() - ticks_base, ns = ticks_base ? MonotonicNs() - ticks_base_ns : 0;
    const auto to_ns = [&](std::uint64_t t) {
        return ticks ? static_cast<unsigned long long>((static_cast<unsigned __int128>(t) * ns) / ticks) : 0ull;
    };
    for (unsigned kind = 0; kind < 5; ++kind) {
        out[kind * 2] = kind_count[kind].load(std::memory_order_relaxed);
        out[kind * 2 + 1] = to_ns(kind_ticks[kind].load(std::memory_order_relaxed));
    }
    out[10] = refused_fault_count.load(std::memory_order_relaxed);
    out[11] = to_ns(refused_fault_ticks.load(std::memory_order_relaxed));
}

// (EglantinePS5, measurement) Where the window's faults spent their time, on every thread, cumulative: out[0] the ns of waiting for the
// window's lock, out[1] the faults that waited, out[2] the ns of giving slots their memory, out[3] how often, out[4] of those outside the
// window's lock, out[5] pieces shown again beside the one asked for, out[6] the guest cores' ns in the calls that show memory, out[7] the calls.
extern "C" void eden_window64_times(unsigned long long out[8]) {
    using namespace Dynarmic::Backend;
    const auto& times = Eden::Fastmem::window64_times;
    const auto& calls = Eden::Fastmem::window_calls;
    const std::uint64_t ticks = __rdtsc() - ticks_base, ns = ticks_base ? MonotonicNs() - ticks_base_ns : 0;
    const auto to_ns = [&](std::uint64_t t) {
        return ticks ? static_cast<unsigned long long>((static_cast<unsigned __int128>(t) * ns) / ticks) : 0ull;
    };
    out[0] = to_ns(times.wait_ticks.load(std::memory_order_relaxed));
    out[1] = times.waits.load(std::memory_order_relaxed);
    out[2] = to_ns(times.promote_ticks.load(std::memory_order_relaxed));
    out[3] = times.promotes.load(std::memory_order_relaxed);
    out[4] = times.promotes_out.load(std::memory_order_relaxed);
    out[5] = times.again_pieces.load(std::memory_order_relaxed);
    out[6] = calls.guest_ns[Eden::Fastmem::CallShowPieces].load(std::memory_order_relaxed) +
             calls.guest_ns[Eden::Fastmem::CallShowSlot].load(std::memory_order_relaxed);
    out[7] = calls.guest[Eden::Fastmem::CallShowPieces].load(std::memory_order_relaxed) +
             calls.guest[Eden::Fastmem::CallShowSlot].load(std::memory_order_relaxed);
}

// (EglantinePS5, measurement) The JIT's faults the window refused, cumulative: out[0] the count, out[1] the
// ns in the handler. Not from a fault handler. (src/host_memory.cpp Window64Paths)
extern "C" void eden_window64_refused_faults(unsigned long long out[2]) {
    using namespace Dynarmic::Backend;
    const std::uint64_t ticks = __rdtsc() - ticks_base, ns = ticks_base ? MonotonicNs() - ticks_base_ns : 0;
    out[0] = refused_fault_count.load(std::memory_order_relaxed);
    out[1] = ticks ? static_cast<unsigned long long>(
                         (static_cast<unsigned __int128>(refused_fault_ticks.load(std::memory_order_relaxed)) * ns) / ticks)
                   : 0ull;
}

// (EglantinePS5, measurement) The host-code window faults by site, thread and path, as text: up to
// `most` sites by time, "+offset" from the app's code start (__eden_text_start: the symbols ELF's
// address less that symbol's), "@address" outside it, "^+offset" the app's caller of a library
// function that faulted; then the threads, then the paths ("host read piece" ...). `frame` != 0:
// what was added since the last call with `frame` (the renderer's hitch report asks once a
// present, from one thread); 0: the totals. Not from a fault handler.
extern "C" void eden_window64_sites(char* out, std::size_t size, int most, int frame) {
    using namespace Dynarmic::Backend;
    static std::array<std::uint64_t, 1024> seen_count, seen_ticks;
    static std::array<std::uint64_t, 64> seen_thread;
    const std::uint64_t span = __rdtsc() - ticks_base, ns = ticks_base ? MonotonicNs() - ticks_base_ns : 0;
    const auto ms = [&](std::uint64_t t) { return span ? static_cast<double>((static_cast<unsigned __int128>(t) * ns) / span) / 1e6 : 0.0; };
    struct Row { std::uint64_t key, count, ticks; };
    static std::array<Row, 1024> rows; // (one caller at a time: the 5 s report and the hitch report are both the replay's or the frame thread's own; a torn line at worst)
    std::size_t n = 0, used = 0;
    if (size) out[0] = 0;
    if (most <= 0) size = 0; // (the frame's mark only)
    for (std::size_t i = 0; i < sites.size(); ++i) {
        const std::uint64_t key = sites[i].key.load(std::memory_order_relaxed);
        if (!key) continue;
        std::uint64_t count = sites[i].count.load(std::memory_order_relaxed), ticks = sites[i].ticks.load(std::memory_order_relaxed);
        if (frame) {
            const std::uint64_t c = count - seen_count[i], t = ticks - seen_ticks[i];
            seen_count[i] = count, seen_ticks[i] = ticks;
            count = c, ticks = t;
        }
        if (count) rows[n++] = {key, count, ticks};
    }
    const auto begin = reinterpret_cast<std::uint64_t>(&__eden_text_start[0]), end = reinterpret_cast<std::uint64_t>(&__eden_text_end[0]);
    const auto add = [&](const char* format, auto... values) {
        if (used < size) used += static_cast<std::size_t>(std::snprintf(out + used, size - used, format, values...));
    };
    const auto put = [&](const char* text) { add("%s", text); };
    add("sites (%zu, %llu lost):", n, static_cast<unsigned long long>(sites_lost.load(std::memory_order_relaxed)));
    for (int k = 0; k < most && n; ++k) {
        std::size_t best = 0;
        for (std::size_t i = 1; i < n; ++i) if (rows[i].ticks > rows[best].ticks) best = i;
        const Row row = rows[best];
        rows[best] = rows[--n];
        const std::uint64_t address = row.key & ~SiteViaLibrary;
        const bool app = begin && address >= begin && address < end;
        add(" %s%s%llx=%llu/%.1fms", (row.key & SiteViaLibrary) ? "^" : "", app ? "+" : "@",
            static_cast<unsigned long long>(app ? address - begin : address), static_cast<unsigned long long>(row.count), ms(row.ticks));
    }
    put("; threads:");
    const std::size_t threads = std::min<std::size_t>(fault_threads_used.load(std::memory_order_relaxed), fault_threads.size());
    for (std::size_t i = 0; i < threads; ++i) {
        std::uint64_t count = fault_threads[i].count.load(std::memory_order_relaxed);
        if (frame) {
            const std::uint64_t c = count - seen_thread[i];
            seen_thread[i] = count;
            count = c;
        }
        if (count) add(" %.23s=%llu", i == fault_threads.size() - 1 ? "(others)" : fault_threads[i].name, static_cast<unsigned long long>(count));
    }
    if (frame) return;
    put("; paths:");
    static const char* const names[16] = {"?", "whole", "piece", "?", "?", "whole+promote", "piece+promote", "?",
                                          "strict?", "strict whole", "strict piece", "?", "?", "strict whole+promote", "strict piece+promote", "?"};
    for (int host = 0; host < 2; ++host)
        for (int write = 0; write < 2; ++write)
            for (int path = 0; path < 16; ++path)
                if (const std::uint64_t count = path_count[host][write][path].load(std::memory_order_relaxed))
                    add(" %s %s %s=%llu/%.1fms", host ? "host" : "jit", write ? "write" : "read", names[path],
                        static_cast<unsigned long long>(count), ms(path_ticks[host][write][path].load(std::memory_order_relaxed)));
}

// (EglantinePS5, measurement) Host-code accesses the window could not show, made through the backing in a
// single step (window_step.h): out[0] made, out[1] refused (the process then ended), out[2] registers tried
// again, out[3] whether single steps work here (0 not tried yet, 1 yes, 2 no). (src/host_memory.cpp Window64Report)
extern "C" void eden_window64_steps(unsigned long long out[4]) {
    out[0] = Eden::WindowStep::done.load(std::memory_order_relaxed);
    out[1] = Eden::WindowStep::refused.load(std::memory_order_relaxed);
    out[2] = Eden::WindowStep::retries.load(std::memory_order_relaxed);
    out[3] = static_cast<unsigned long long>(Eden::WindowStep::works.load(std::memory_order_relaxed));
}

// (EglantinePS5) The same made in a copy of their instruction (window_redo.h): out[0] made, out[1] of them on a copy
// of the bytes of two pages, out[2] locked ones among those, out[3] refused, out[4] whether it is on.
extern "C" void eden_window64_redo(unsigned long long out[5]) {
    out[0] = Eden::WindowRedo::done.load(std::memory_order_relaxed);
    out[1] = Eden::WindowRedo::copied.load(std::memory_order_relaxed);
    out[2] = Eden::WindowRedo::copied_locked.load(std::memory_order_relaxed);
    out[3] = Eden::WindowRedo::refused.load(std::memory_order_relaxed);
    out[4] = Eden::WindowRedo::executable != 0;
}
