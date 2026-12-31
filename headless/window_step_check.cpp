// SPDX-License-Identifier: GPL-3.0-or-later
// Host check of window_step.h: host code that touches a window page the window cannot show has the
// access made through the backing in one single step. A small window here never shows anything (all
// of it reserved); its pages lie one page out of step in a backing of their own, as the soak probe's
// stack did on the console. The handlers are fastmem_handler.cpp's, cut down to the window's part.
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <initializer_list>
#include <thread>
#include <vector>
#include <sys/mman.h>
#include "window_step.h"

namespace {
constexpr std::size_t Page = 0x1000, Pages = 64;
std::uint8_t* window;
std::uint8_t* backing;
std::atomic<unsigned> notes{0};
unsigned failures;
sigjmp_buf refused_jump;
volatile sig_atomic_t expect_refusal;

// The fake guest: page p lies at backing + (p + 1) pages (out of step), except page 10 (elsewhere in
// the backing: apart from page 9), page 20 (not mapped by the guest) and page 30 (write-tracked).
std::uintptr_t BackingOf(std::size_t page) {
    return reinterpret_cast<std::uintptr_t>(backing) + (page == 10 ? 50 : page + 1) * Page;
}
bool Redirect(void* fault, bool write, std::int64_t* delta, std::uintptr_t* lo, std::uintptr_t* hi, bool* tracked,
              const char** why) noexcept {
    const auto address = reinterpret_cast<std::uintptr_t>(fault), at = reinterpret_cast<std::uintptr_t>(window);
    *tracked = false;
    *why = "outside";
    if (address < at || address >= at + Pages * Page) return false;
    const std::size_t page = (address - at) / Page;
    *why = "page not mapped by the guest";
    if (page == 20) return false;
    *why = "page write-blocked (tracked) for a write";
    if (page == 30 && write) return false;
    *tracked = page == 30;
    *delta = static_cast<std::int64_t>(BackingOf(page) - (at + page * Page));
    *lo = at + page * Page;
    *hi = *lo + Page;
    for (const bool after : {false, true}) {
        const std::uintptr_t offset = address - *lo;
        if (after ? Page - offset > 64 : offset >= 64) continue;
        if (after ? page + 1 >= Pages : page == 0) continue;
        const std::size_t beside = after ? page + 1 : page - 1;
        if (beside == 20) continue;
        *why = "the page beside lies apart in the backing";
        if (BackingOf(beside) - beside * Page != BackingOf(page) - page * Page) return false;
        *tracked |= beside == 30;
        if (after) *hi += Page;
        else *lo -= Page;
    }
    return true;
}
void NoteWritten(void*) noexcept { ++notes; }

void OnFault(int, siginfo_t* info, void* context) {
    const auto address = reinterpret_cast<std::uintptr_t>(info->si_addr), at = reinterpret_cast<std::uintptr_t>(window);
    if (address >= at && address < at + Pages * Page &&
        Eden::WindowStep::Begin(info->si_addr, Eden::Fastmem::ContextFaultWrite(context), context))
        return;
    if (expect_refusal) siglongjmp(refused_jump, 1);
    std::fprintf(stderr, "unexpected fault at %p\n", info->si_addr);
    std::_Exit(2);
}
void OnTrap(int, siginfo_t*, void* context) {
    if (Eden::WindowStep::Trap(context)) return;
    std::fprintf(stderr, "unexpected trap\n");
    std::_Exit(3);
}

void Expect(bool value, const char* what) {
    std::printf("%s %s\n", value ? "ok  " : "FAIL", what);
    failures += !value;
}
std::uint8_t* Back(std::size_t offset) { return reinterpret_cast<std::uint8_t*>(BackingOf(offset / Page)) + offset % Page; }
bool Refused(void (*access)()) {
    expect_refusal = 1;
    const bool refused = sigsetjmp(refused_jump, 1) != 0;
    if (!refused) access();
    expect_refusal = 0;
    return refused && !Eden::WindowStep::Stepping();
}

__attribute__((target("avx"), noinline)) void ZeroWithAvx(std::uint8_t* at) {
    asm volatile("vxorps %%ymm0, %%ymm0, %%ymm0\n\tvmovups %%ymm0, (%0)\n\tvzeroupper" : : "D"(at) : "memory", "xmm0");
}
} // namespace

namespace Eden::Fastmem {
std::uint64_t Window64Base() noexcept { return reinterpret_cast<std::uintptr_t>(window); }
} // namespace Eden::Fastmem

int main() {
    window = static_cast<std::uint8_t*>(mmap(nullptr, Pages * Page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    backing = static_cast<std::uint8_t*>(mmap(nullptr, (Pages + 2) * Page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (window == MAP_FAILED || backing == MAP_FAILED) return 1;
    std::memset(backing, 0xaa, (Pages + 2) * Page);
    struct sigaction action{};
    action.sa_sigaction = OnFault;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, nullptr);
    action.sa_sigaction = OnTrap;
    sigaction(SIGTRAP, &action, nullptr);
    Eden::Fastmem::window64_redirect.store(&Redirect);
    Eden::Fastmem::window64_note_written.store(&NoteWritten);
    Eden::WindowStep::enabled.store(true);

    // The soak probe's crash: a 32-byte AVX store of zeroes at a builder on an out-of-step stack.
    std::uint8_t* const builder = window + 0x1c30;
    ZeroWithAvx(builder);
    bool zeroed = true;
    for (int i = 0; i < 32; ++i) zeroed &= *Back(0x1c30 + i) == 0;
    Expect(zeroed && *Back(0x1c30 + 32) == 0xaa && *Back(0x1c30 - 1) == 0xaa, "AVX store made in the backing");
    Expect(Eden::WindowStep::works.load() == 1, "single steps work here");

    // An object given its own address: the window's is stored, not the backing's.
    std::uint8_t* object = window + 0x2100;
    asm volatile("movq %0, 8(%0)" : : "r"(object) : "memory");
    std::uint64_t stored;
    std::memcpy(&stored, Back(0x2108), 8);
    Expect(stored == reinterpret_cast<std::uintptr_t>(object), "a stored base register is the window address");

    // A load into the base register itself keeps the loaded value.
    const std::uint64_t pattern = 0x1122334455667788ull;
    std::memcpy(Back(0x2200), &pattern, 8);
    std::uint64_t pointer = reinterpret_cast<std::uintptr_t>(window + 0x2200);
    asm volatile("movq (%0), %0" : "+r"(pointer) : : "memory");
    Expect(pointer == pattern, "a load into the base register is kept");

    // A read with a displacement; the register keeps its value.
    std::uint32_t word = 0x5566aabb, read = 0;
    std::memcpy(Back(0x3030), &word, 4);
    std::uint8_t* base = window + 0x3000;
    std::uint8_t* const base_before = base;
    asm volatile("movl 0x30(%1), %0" : "=r"(read), "+r"(base) : : "memory");
    Expect(read == word && base == base_before, "a read with a displacement, its base put back");

    // A string copy into the window across a page boundary (pages 4 and 5 in line in the backing).
    std::uint8_t source[64];
    for (int i = 0; i < 64; ++i) source[i] = static_cast<std::uint8_t>(i + 1);
    std::uint8_t* to = window + 0x4ff0;
    const std::uint8_t* from = source;
    std::size_t count = sizeof(source);
    asm volatile("rep movsb" : "+D"(to), "+S"(from), "+c"(count) : : "memory");
    bool copied = to == window + 0x4ff0 + 64 && count == 0;
    for (int i = 0; i < 64; ++i) copied &= *Back(0x4ff0 + i) == source[i];
    Expect(copied, "rep movsb into the window across pages, rdi moved on as in the window");

    // ... and out of it.
    std::uint8_t sink[48]{};
    std::uint8_t* out = sink;
    const std::uint8_t* in = window + 0x4ff8;
    count = sizeof(sink);
    asm volatile("rep movsb" : "+D"(out), "+S"(in), "+c"(count) : : "memory");
    Expect(std::memcmp(sink, source + 8, sizeof(sink)) == 0 && in == window + 0x4ff8 + 48, "rep movsb out of the window");

    // A string copy from the window into the window, within one page (two moves in one step).
    to = window + 0x5800;
    from = window + 0x4ff0;
    count = 40;
    asm volatile("rep movsb" : "+D"(to), "+S"(from), "+c"(count) : : "memory");
    Expect(std::memcmp(Back(0x5800), source, 40) == 0 && to == window + 0x5800 + 40 && from == window + 0x4ff0 + 40,
           "rep movsb from the window into the window");
    to = window + 0x5900;
    from = window + 0x5800;
    count = 24;
    asm volatile("rep movsb" : "+D"(to), "+S"(from), "+c"(count) : : "memory");
    Expect(std::memcmp(Back(0x5900), source, 24) == 0 && to == window + 0x5900 + 24, "... within one page");

    // A locked add stays one access on the memory.
    std::uint32_t counter = 40, add = 2;
    std::memcpy(Back(0x5100), &counter, 4);
    asm volatile("lock xaddl %0, (%1)" : "+r"(add) : "r"(window + 0x5100) : "memory");
    std::memcpy(&counter, Back(0x5100), 4);
    Expect(add == 40 && counter == 42, "lock xadd");

    // A nearer pointer that is not the base is tried first, then the base.
    const std::uint64_t retries = Eden::WindowStep::retries.load();
    std::uint8_t* decoy = window + 0x6008;
    std::uint8_t* const decoy_before = decoy;
    asm volatile("movl $7, 0x10(%%rbx)" : "+a"(decoy) : "b"(window + 0x6000) : "memory");
    std::memcpy(&counter, Back(0x6010), 4);
    Expect(counter == 7 && decoy == decoy_before && Eden::WindowStep::retries.load() > retries,
           "the wrong register put back, the base found next");

    // Refused: a page the guest does not map, an access reaching a page apart in the backing, a
    // write to a tracked page. A read of a tracked page is made and its range noted written.
    Expect(Refused([] { *reinterpret_cast<volatile std::uint32_t*>(window + 20 * Page + 8) = 1; }), "refused: unmapped page");
    Expect(Refused([] { *reinterpret_cast<volatile std::uint32_t*>(window + 10 * Page - 8) = 1; }), "refused: the next page apart");
    Expect(Refused([] { *reinterpret_cast<volatile std::uint32_t*>(window + 30 * Page + 8) = 1; }), "refused: write to a tracked page");
    std::memcpy(Back(30 * Page + 8), &word, 4);
    const unsigned notes_before = notes.load();
    Expect(*reinterpret_cast<volatile std::uint32_t*>(window + 30 * Page + 8) == word && notes.load() > notes_before,
           "a read of a tracked page, noted");

    // Many in a row (each step's slot is given back), and on eight threads at once, each its own page.
    unsigned long long sum = 0;
    for (int i = 0; i < 200; ++i) sum += *reinterpret_cast<volatile std::uint8_t*>(window + 0x7000 + i);
    Expect(sum == 200ull * 0xaa && !Eden::WindowStep::Stepping(), "200 reads, no step left open");
    std::vector<std::thread> threads;
    for (unsigned t = 0; t < 8; ++t)
        threads.emplace_back([t] {
            auto* page = reinterpret_cast<volatile std::uint32_t*>(window + (40 + t) * Page);
            for (std::uint32_t i = 0; i < 500; ++i) page[i % 1024] = page[i % 1024] + i;
        });
    for (auto& thread : threads) thread.join();
    bool all = true;
    for (unsigned t = 0; t < 8; ++t)
        for (std::uint32_t i = 0; i < 500; ++i) {
            std::uint32_t value;
            std::memcpy(&value, Back((40 + t) * Page + i * 4), 4);
            all &= value == 0xaaaaaaaau + i;
        }
    Expect(all, "eight threads, 1000 steps each");

    std::printf("steps done=%llu refused=%llu retries=%llu\n", static_cast<unsigned long long>(Eden::WindowStep::done.load()),
                static_cast<unsigned long long>(Eden::WindowStep::refused.load()),
                static_cast<unsigned long long>(Eden::WindowStep::retries.load()));
    std::printf("%s\n", failures ? "Window step check FAILED" : "Window step check PASS");
    return failures ? 1 : 0;
}
