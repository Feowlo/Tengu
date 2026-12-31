// SPDX-License-Identifier: GPL-3.0-or-later
// Host check of window_redo.h and src/window_memory.c: host code that touches a window page the window
// cannot show has the access made in a copy of its instruction, on the backing. A small window here never
// shows anything (all of it reserved); its 4 KiB pages lie scattered in a backing of their own, no two
// neighbours in line but for one pair. No trap flag is ever set: SIGTRAP ends the check.
#include <immintrin.h>
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <thread>
#include <vector>
#include <sys/mman.h>
#include <unistd.h>
#include "window_redo.h"

extern "C" void eden_window_memory_range(std::uintptr_t base, std::size_t size);

namespace {
constexpr std::size_t Page = 0x1000, Pages = 64;
std::uint8_t* window;
std::uint8_t* backing;
std::atomic<unsigned> notes{0};
unsigned failures;
sigjmp_buf refused_jump;
volatile sig_atomic_t expect_refusal;
std::uint8_t shadow[Pages * Page]; // what the guest's memory should hold

// Page p of the guest lies at page 2 * (p * 37 mod 64) of the backing, except 41, in line behind 40. Page 20 is
// not mapped by the guest, page 30 write-tracked.
std::uintptr_t BackingOf(std::size_t page) {
    const std::size_t at = page == 41 ? 40 * 37 % 64 * 2 + 1 : page * 37 % 64 * 2;
    return reinterpret_cast<std::uintptr_t>(backing) + at * Page;
}
bool PageOf(void* fault, bool write, std::uintptr_t* out, bool* tracked, const char** why) noexcept {
    const auto address = reinterpret_cast<std::uintptr_t>(fault), at = reinterpret_cast<std::uintptr_t>(window);
    *why = "outside";
    if (address < at || address >= at + Pages * Page) return false;
    const std::size_t page = (address - at) / Page;
    *why = "page not mapped by the guest";
    if (page == 20) return false;
    *why = "page write-blocked (tracked) for a write";
    if (page == 30 && write) return false;
    *tracked = page == 30;
    *out = BackingOf(page);
    return true;
}
void NoteWritten(void*) noexcept { ++notes; }

void OnFault(int, siginfo_t* info, void* context) {
    if (Eden::WindowRedo::Finish(context)) return;
    const auto address = reinterpret_cast<std::uintptr_t>(info->si_addr), at = reinterpret_cast<std::uintptr_t>(window);
    if (address >= at && address < at + Pages * Page &&
        Eden::WindowRedo::Begin(info->si_addr, Eden::Fastmem::ContextFaultWrite(context), context))
        return;
    Eden::WindowRedo::Abandon(context);
    if (expect_refusal) siglongjmp(refused_jump, 1);
    std::fprintf(stderr, "unexpected fault at %p (%s)\n", info->si_addr, Eden::WindowRedo::last_refusal.load());
    std::_Exit(2);
}

void Expect(bool value, const char* what) {
    std::printf("%s %s\n", value ? "ok  " : "FAIL", what);
    failures += !value;
}
std::uint8_t* Back(std::size_t offset) { return reinterpret_cast<std::uint8_t*>(BackingOf(offset / Page)) + offset % Page; }
void Put(std::size_t offset, const void* from, std::size_t size) {
    for (std::size_t i = 0; i < size; ++i) *Back(offset + i) = shadow[offset + i] = static_cast<const std::uint8_t*>(from)[i];
}
template <typename T> T Get(std::size_t offset) {
    std::uint8_t bytes[sizeof(T)];
    for (std::size_t i = 0; i < sizeof(T); ++i) bytes[i] = *Back(offset + i);
    T value;
    std::memcpy(&value, bytes, sizeof(T));
    return value;
}
bool Whole() { // the guest's memory is the shadow
    for (std::size_t i = 0; i < Pages * Page; ++i)
        if (i / Page != 20 && *Back(i) != shadow[i]) return false;
    return true;
}
bool Refused(void (*access)(), const char* why) {
    expect_refusal = 1;
    const bool refused = sigsetjmp(refused_jump, 1) != 0;
    if (!refused) access();
    expect_refusal = 0;
    return refused && !Eden::WindowRedo::Find(Eden::WindowRedo::Self()) && std::strstr(Eden::WindowRedo::last_refusal.load(), why);
}
} // namespace

namespace Eden::Fastmem {
std::uint64_t Window64Base() noexcept { return reinterpret_cast<std::uintptr_t>(window); }
} // namespace Eden::Fastmem

__attribute__((target("avx2,bmi2,movbe"))) int main() {
    namespace Redo = Eden::WindowRedo;
    window = static_cast<std::uint8_t*>(mmap(nullptr, Pages * Page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    backing = static_cast<std::uint8_t*>(mmap(nullptr, 2 * Pages * Page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    const int file = memfd_create("redo", 0);
    if (window == MAP_FAILED || backing == MAP_FAILED || file < 0 || ftruncate(file, Redo::CodeBytes) != 0) return 1;
    Redo::writable = static_cast<std::uint8_t*>(mmap(nullptr, Redo::CodeBytes, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0));
    Redo::executable = reinterpret_cast<std::uint64_t>(mmap(nullptr, Redo::CodeBytes, PROT_READ | PROT_EXEC, MAP_SHARED, file, 0));
    Redo::read_code = [](std::uint64_t address, std::uint8_t* out, std::size_t size) noexcept -> std::size_t {
        __builtin_memcpy(out, reinterpret_cast<const void*>(address), size);
        return size;
    };
    struct sigaction action{};
    action.sa_sigaction = OnFault;
    action.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, nullptr);
    Eden::Fastmem::window64_page.store(&PageOf);
    Eden::Fastmem::window64_note_written.store(&NoteWritten);
    for (std::size_t i = 0; i < Pages * Page; ++i) {
        const auto value = static_cast<std::uint8_t>(i * 7 + i / 251);
        if (i / Page != 20) Put(i, &value, 1);
    }

    // The crash of build 368: movl $imm32, (%rbx), and the stores behind it.
    std::uint64_t kept = 0x1234;
    asm volatile("movl $0x465542, (%%rbx)\n\tmovq %%r8, 8(%%rbx)\n\tmovq $0, 16(%%rbx)" : "+r"(kept) : "b"(window + 0x1530), "r"(0) : "memory", "r8");
    Expect(Get<std::uint32_t>(0x1530) == 0x465542 && Get<std::uint64_t>(0x1540) == 0 && kept == 0x1234, "nvnBufferInitialize's stores");
    std::uint64_t r8 = 0xabcdef, r9 = 5;
    asm volatile("movq %2, %%r8\n\tmovq %%r8, 8(%1,%3,4)\n\tmovq %%r8, %0" : "=r"(r8) : "r"(window + 0x1600), "r"(r8), "r"(r9) : "r8", "memory");
    Expect(r8 == 0xabcdef && Get<std::uint64_t>(0x1600 + 28) == 0xabcdef, "a store of r8, base and index");
    for (std::size_t i = 0x1530; i < 0x1548; ++i) shadow[i] = *Back(i);
    for (std::size_t i = 0x1600 + 28; i < 0x1600 + 36; ++i) shadow[i] = *Back(i);

    // An object given its own address; a load into the base; flags of a compare with the base itself.
    std::uint8_t* object = window + 0x2100;
    asm volatile("movq %0, 8(%0)" : : "r"(object) : "memory");
    Expect(Get<std::uint64_t>(0x2108) == reinterpret_cast<std::uintptr_t>(object), "a stored base register is the window address");
    bool equal = false;
    asm volatile("cmpq %1, 8(%1)\n\tsete %0" : "=q"(equal) : "r"(object) : "cc");
    Expect(equal, "compared with it: equal");
    std::uint64_t pointer = reinterpret_cast<std::uintptr_t>(object + 8);
    asm volatile("movq (%0), %0" : "+r"(pointer) : : "memory");
    Expect(pointer == reinterpret_cast<std::uintptr_t>(object), "a load into the base register");
    for (std::size_t i = 0x2108; i < 0x2110; ++i) shadow[i] = *Back(i);

    // ah to bh (no REX prefix), with a base above r7 and one below.
    const std::uint8_t high = 0x5c;
    asm volatile("movl $0x5c00, %%eax\n\tmovb %%ah, 3(%%rbx)\n\tmovl $0x5d00, %%edx\n\taddb %%dh, 3(%%rbx)" : : "b"(window + 0x2200) : "eax", "edx", "rsi", "memory");
    Expect(Get<std::uint8_t>(0x2203) == static_cast<std::uint8_t>(high + 0x5d), "ah and dh, stored and added");
    shadow[0x2203] = *Back(0x2203);

    // Read-modify-write, locked, and the forms with an immediate or an implicit register.
    Put(0x2300, "\x28\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16);
    std::uint32_t add = 2;
    asm volatile("lock xaddl %0, (%1)" : "+r"(add) : "r"(window + 0x2300) : "memory");
    asm volatile("lock btsl $9, (%0)" : : "r"(window + 0x2300) : "memory");
    asm volatile("shll %%cl, (%0)" : : "r"(window + 0x2300), "c"(3) : "memory");
    asm volatile("notl (%0)\n\tnegl (%0)" : : "r"(window + 0x2300) : "memory");
    asm volatile("testl $1, (%0)\n\tsete %1" : : "r"(window + 0x2300), "m"(equal) : "memory");
    Expect(add == 40 && Get<std::uint32_t>(0x2300) == ((42u | 512u) << 3) + 1, "xadd, bts, shl, not, neg");
    std::uint64_t low = Get<std::uint64_t>(0x2300), upper = 0;
    bool swapped = false;
    asm volatile("lock cmpxchg16b (%3)\n\tsete %2" : "+a"(low), "+d"(upper), "=q"(swapped) : "r"(window + 0x2300), "b"(11ull), "c"(22ull) : "memory");
    Expect(swapped && Get<std::uint64_t>(0x2300) == 11 && Get<std::uint64_t>(0x2308) == 22, "cmpxchg16b");
    asm volatile("pushq (%0)\n\tpopq 8(%0)" : : "r"(window + 0x2300) : "memory");
    Expect(Get<std::uint64_t>(0x2308) == 11, "push and pop");
    asm volatile("fildq (%0)\n\tfistpll 16(%0)" : : "r"(window + 0x2300) : "memory");
    Expect(Get<std::uint64_t>(0x2310) == 11, "x87");
    std::uint32_t swappedBytes = 0;
    asm volatile("movbel (%1), %0" : "=r"(swappedBytes) : "r"(window + 0x2300));
    Expect(swappedBytes == 11u << 24, "movbe");
    std::uint64_t rotated = 0;
    asm volatile("rorxq $1, (%1), %0" : "=r"(rotated) : "r"(window + 0x2300));
    Expect(rotated == (5ull | 1ull << 63), "rorx (VEX, an immediate)");
    for (std::size_t i = 0x2300; i < 0x2318; ++i) shadow[i] = *Back(i);

    // SSE and AVX, with two and three byte prefixes, high registers, an aligned one, and a masked one.
    alignas(32) std::uint8_t out[64], want[64];
    asm volatile("vmovaps 0x40(%1), %%ymm9\n\tvpaddb 0x60(%1,%2), %%ymm9, %%ymm10\n\tvmovdqu %%ymm10, (%0)" : : "r"(out), "r"(window + 0x3000), "r"(0ull) : "ymm9", "ymm10", "memory");
    for (int i = 0; i < 32; ++i) want[i] = static_cast<std::uint8_t>(shadow[0x3040 + i] + shadow[0x3060 + i]);
    Expect(__builtin_memcmp(out, want, 32) == 0, "vmovaps and vpaddb");
    asm volatile("movaps 0x50(%1), %%xmm11\n\tpshufd $0x1b, 0x50(%1), %%xmm12\n\tmovaps %%xmm12, 0x80(%1)\n\tpalignr $4, 0x50(%1), %%xmm11\n\tmovups %%xmm11, (%0)"
                 : : "r"(out), "r"(window + 0x3000) : "xmm11", "xmm12", "memory");
    for (int i = 0; i < 16; ++i) shadow[0x3080 + i] = shadow[0x3050 + (12 - i / 4 * 4) + i % 4], want[i] = shadow[0x3050 + (i + 4) % 16];
    Expect(__builtin_memcmp(out, want, 16) == 0 && Whole(), "SSE with immediates");
    asm volatile("vpcmpeqd %%ymm1, %%ymm1, %%ymm1\n\tvpsrldq $8, %%ymm1, %%ymm1\n\tvpxor %%ymm2, %%ymm2, %%ymm2\n\tvpmaskmovd %%ymm2, %%ymm1, 0xa0(%0)" : : "r"(window + 0x3000) : "ymm1", "ymm2", "memory");
    for (int i = 0; i < 32; ++i) if (i % 16 < 8) shadow[0x30a0 + i] = 0;
    Expect(Whole(), "vpmaskmovd");

    // Across two pages that lie apart, at every offset; and near the end without crossing.
    bool across = true;
    for (std::size_t from = 5 * Page - 40; from < 5 * Page + 8; ++from) {
        __m256i value = _mm256_setzero_si256();
        asm volatile("vmovdqu (%1), %0" : "=x"(value) : "r"(window + from));
        _mm256_store_si256(reinterpret_cast<__m256i*>(out), value);
        across &= __builtin_memcmp(out, shadow + from, 32) == 0;
        value = _mm256_add_epi8(value, _mm256_set1_epi8(3));
        asm volatile("vmovdqu %0, (%1)" : : "x"(value), "r"(window + from) : "memory");
        for (int i = 0; i < 32; ++i) shadow[from + i] += 3;
        asm volatile("lock addb $1, (%0)" : : "r"(window + from) : "memory");
        ++shadow[from];
    }
    Expect(across && Whole(), "32 bytes across pages apart, at every offset");
    Expect(Redo::copied.load() > 0, "(made on a copy)");
    const std::uint64_t copied_before = Redo::copied.load();
    asm volatile("vmovdqu %%ymm0, (%0)" : : "r"(window + 41 * Page - 16) : "memory");
    Expect(Redo::copied.load() == copied_before, "pages in line: not on a copy");
    for (std::size_t i = 41 * Page - 16; i < 41 * Page + 16; ++i) shadow[i] = *Back(i);
    std::uint64_t last = 0;
    asm volatile("movq (%1), %0" : "=r"(last) : "r"(window + 20 * Page - 8));
    Expect(last == Get<std::uint64_t>(20 * Page - 8), "the last bytes before an unmapped page");

    // String instructions: into, out of and within the window, across pages; repeated compares.
    std::uint8_t source[300];
    for (int i = 0; i < 300; ++i) source[i] = static_cast<std::uint8_t>(i * 3 + 1);
    void* to = window + 7 * Page - 100;
    const void* from = source;
    std::size_t count = 300;
    asm volatile("rep movsb" : "+D"(to), "+S"(from), "+c"(count) : : "memory");
    __builtin_memcpy(shadow + 7 * Page - 100, source, 300);
    Expect(Whole() && to == window + 7 * Page + 200 && from == source + 300 && count == 0, "rep movsb into the window");
    to = window + 9 * Page - 60, from = window + 7 * Page - 100, count = 37;
    asm volatile("rep movsq" : "+D"(to), "+S"(from), "+c"(count) : : "memory");
    __builtin_memcpy(shadow + 9 * Page - 60, source, 296);
    Expect(Whole() && to == window + 9 * Page - 60 + 296 && count == 0, "rep movsq within it, elements across pages");
    to = window + 11 * Page - 10, count = 9;
    asm volatile("rep stosl" : "+D"(to), "+c"(count) : "a"(0x01020304) : "memory");
    for (int i = 0; i < 36; ++i) shadow[11 * Page - 10 + i] = static_cast<std::uint8_t>(4 - i % 4);
    Expect(Whole(), "rep stosl");
    to = window + 7 * Page - 100, from = source, count = 300;
    *Back(7 * Page + 20) ^= 1;
    asm volatile("repe cmpsb" : "+D"(to), "+S"(from), "+c"(count) : : "cc");
    Expect(to == window + 7 * Page + 21 && count == 179, "repe cmpsb stops at the difference");
    *Back(7 * Page + 20) ^= 1;
    to = window + 7 * Page - 100, count = 300;
    asm volatile("repne scasb" : "+D"(to), "+c"(count) : "a"(source[50]) : "cc");
    Expect(to == window + 7 * Page - 49 && count == 249, "repne scasb");

    // The app's own memcpy, memmove and memset on the window.
    eden_window_memory_range(reinterpret_cast<std::uintptr_t>(window), Pages * Page);
    void* (*volatile copy)(void*, const void*, std::size_t) = std::memcpy;
    void* (*volatile move)(void*, const void*, std::size_t) = std::memmove;
    void* (*volatile fill)(void*, int, std::size_t) = std::memset;
    static std::uint8_t plain[3 * Page];
    bool same = true;
    for (std::size_t size = 0; size < 400; size += size < 70 ? 1 : 29)
        for (const std::size_t at : {13 * Page + 5, 14 * Page - 33, 14 * Page - size / 2}) {
            same &= copy(plain, window + at, size) == plain && __builtin_memcmp(plain, shadow + at, size) == 0;
            for (std::size_t i = 0; i < size; ++i) plain[i] ^= 0x5a;
            same &= copy(window + at, plain, size) == window + at;
            __builtin_memcpy(shadow + at, plain, size);
            move(window + at + 7, window + at, size);
            __builtin_memmove(shadow + at + 7, shadow + at, size);
            move(window + at - 9, window + at, size);
            __builtin_memmove(shadow + at - 9, shadow + at, size);
            fill(window + at + 40, 0x33, size / 3);
            __builtin_memset(shadow + at + 40, 0x33, size / 3);
        }
    Expect(same && Whole(), "memcpy, memmove, memset on pages apart");
    copy(window + 15 * Page + 17, window + 50 * Page + 3, 2 * Page + 100);
    __builtin_memcpy(shadow + 15 * Page + 17, shadow + 50 * Page + 3, 2 * Page + 100);
    Expect(Whole(), "memcpy of 8 KiB within the window");
    copy(plain, source, sizeof(source));
    Expect(__builtin_memcmp(plain, source, sizeof(source)) == 0, "memcpy elsewhere");

    // Refused, the thread left at its instruction; a tracked page read, noted; written from beside, noted.
    Expect(Refused([] { *reinterpret_cast<volatile std::uint32_t*>(window + 20 * Page + 8) = 1; }, "not mapped"), "refused: unmapped page");
    Expect(Refused([] { *reinterpret_cast<volatile std::uint32_t*>(window + 30 * Page + 8) = 1; }, "tracked"), "refused: write to a tracked page");
    Expect(Refused([] { asm volatile("fxsave64 (%0)" : : "r"(window + 0x3000) : "memory"); }, "state"), "refused: fxsave");
    Expect(Refused([] { asm volatile("jmpq *(%0)" : : "r"(window + 0x3000) : "memory"); }, "jump"), "refused: a jump through memory");
    Expect(Refused([] { asm volatile("addr32 movl (%k0), %%eax" : : "r"(window + 0x3000) : "eax", "memory"); }, "32-bit") ||
               (reinterpret_cast<std::uintptr_t>(window) >> 32) != 0, "refused: a 32-bit address");
    unsigned before = notes.load();
    Expect(*reinterpret_cast<volatile std::uint32_t*>(window + 30 * Page + 8) == Get<std::uint32_t>(30 * Page + 8) && notes.load() == before + 1,
           "a read of a tracked page, noted");
    before = notes.load();
    *reinterpret_cast<volatile std::uint64_t*>(window + 30 * Page - 4) = 0x0102030405060708ull;
    const std::uint64_t beside = 0x0102030405060708ull;
    __builtin_memcpy(shadow + 30 * Page - 4, &beside, 8);
    Expect(Whole() && notes.load() == before + 1, "a write that reaches a tracked page, noted");

    // Eight threads, one counter.
    std::vector<std::thread> threads;
    Put(0x3800, "\0\0\0\0", 4);
    for (unsigned t = 0; t < 8; ++t)
        threads.emplace_back([] {
            for (int i = 0; i < 2000; ++i) reinterpret_cast<std::atomic<std::uint32_t>*>(window + 0x3800)->fetch_add(1);
        });
    for (auto& thread : threads) thread.join();
    Expect(Get<std::uint32_t>(0x3800) == 16000, "eight threads, 16000 locked adds");

    std::printf("done=%llu copied=%llu refused=%llu\n", static_cast<unsigned long long>(Redo::done.load()),
                static_cast<unsigned long long>(Redo::copied.load()), static_cast<unsigned long long>(Redo::refused.load()));
    std::printf("%s\n", failures ? "Window redo check FAILED" : "Window redo check PASS");
    return failures ? 1 : 0;
}
