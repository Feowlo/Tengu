#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Two of the JIT's lists against plain ones: the label lists given to Xbyak (Eglantine/src/common/x64/xbyak_lists.h) against
std::unordered_*, and the group's links between blocks (dynarmic's jit_group.h) against a model: after every publication, invalidation
and clear, each jump of each block goes to its target's code when that is published and to its stub when not. Address and undefined
behaviour sanitizers on."""
from pathlib import Path
import os, subprocess, sys, tempfile
root = Path(__file__).resolve().parents[1]
cache = Path((root / '.local/headless-cache').read_text().strip()) / 'source/.cache/cpm' if (root / '.local/headless-cache').is_file() else None
if os.environ.get('EG_JIT_LISTS_CPM'): cache = Path(os.environ['EG_JIT_LISTS_CPM'])
if cache is None or not cache.is_dir():
    print('cannot run here: no package cache (.local/headless-cache)'); sys.exit(77)
SOURCE = r'''
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include "common/x64/xbyak_lists.h"
#include "dynarmic/backend/x64/jit_group.h"
#define NEED(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
void AssertFailSoftImpl() { std::puts("assert"); std::exit(1); }
void AssertFatalImpl() { std::puts("assert"); std::exit(1); }
using namespace Dynarmic; using namespace Dynarmic::Backend::X64;
static std::mt19937_64 rng(1);
static void Labels() {
    struct Jump { int at; };
    for (int round = 0; round < 300; ++round) {
        Eden::XbyakLists::Map<int, int> map; std::unordered_map<int, int> map0;
        Eden::XbyakLists::MultiMap<int, const Jump> multi; std::unordered_multimap<int, Jump> multi0;
        Eden::XbyakLists::Set<int*> set; std::unordered_set<int*> set0; static int objects[64];
        for (int step = 0; step < 600; ++step) {
            const int key = int(rng() % 40), value = int(rng());
            switch (rng() % 9) {
            case 0: NEED(map.insert({key, value}).second == map0.insert({key, value}).second); break;
            case 1: NEED(map.erase(key) == map0.erase(key)); break;
            case 2: map[key] += value & 255; map0[key] += value & 255; break;
            case 3: case 4: multi.insert({key, Jump{value}}); multi0.insert({key, Jump{value}}); break;
            case 5: { // (as define_inner: every entry of a key, each once)
                std::multiset<int> a, b;
                for (;;) { const auto at = multi.find(key); if (at == multi.end()) break; a.insert(at->second.at); multi.erase(at); }
                for (auto [i, e] = multi0.equal_range(key); i != e; ++i) b.insert(i->second.at);
                multi0.erase(key); NEED(a == b); break; }
            case 6: NEED(set.insert(&objects[key]).second == set0.insert(&objects[key]).second); break;
            case 7: NEED(set.erase(&objects[key]) == set0.erase(&objects[key])); break;
            default: if (step % 50 == 0) { map.clear(); map0.clear(); multi.clear(); multi0.clear(); set.clear(); set0.clear(); }
            }
            NEED(map.size() == map0.size() && multi.size() == multi0.size() && set.size() == set0.size() && multi.empty() == multi0.empty());
            const auto a = std::as_const(map).find(key); const auto b = map0.find(key);
            NEED((a == map.end()) == (b == map0.end()) && (b == map0.end() || a->second == b->second));
        }
        for (int* p : set) NEED(set0.count(p) == 1);
    }
}
static void Links(bool split) {
    constexpr unsigned count = 3000; // locations; each block has up to 4 jumps
    static u8 code[count * 64]; // a block's entry is its place here; the jumps lie in `jumps`
    struct Jump { unsigned target; JitGroup::Site site; };
    static u8 jumps[1 << 22]; std::size_t used = 0; static u8 stubs[16];
    JitGroup group; if (split) group.Split();
    std::vector<Jump> all; std::map<unsigned, const void*> published;
    const auto location = [](unsigned i) { return IR::LocationDescriptor{0x80000000ull + i * 16}; };
    const auto goes_to = [](const Jump& j) { return j.site.kind == JitGroup::SiteKind::Imm64At2 ? reinterpret_cast<const u8*>(*reinterpret_cast<u64*>(j.site.write + 2))
        : j.site.code + (j.site.kind == JitGroup::SiteKind::Rel32At2 ? 6 : 5) + *reinterpret_cast<s32*>(j.site.write + (j.site.kind == JitGroup::SiteKind::Rel32At2 ? 2 : 1)); };
    const auto check = [&](bool every) {
        for (std::size_t n = every ? all.size() : std::min<std::size_t>(all.size(), 40), i = 0; i < n; ++i) {
            const Jump& j = all[every ? i : rng() % all.size()]; const auto at = published.find(j.target);
            NEED(goes_to(j) == (at == published.end() ? j.site.unlinked : at->second));
        }
    };
    for (unsigned step = 0; step < 60000; ++step) {
        const unsigned i = unsigned(rng() % count), what = unsigned(rng() % 1000);
        if (what < 930 && used + 4 * 16 < sizeof(jumps)) {
            std::vector<JitGroup::PendingSite> own; std::vector<Jump> mine;
            for (unsigned n = unsigned(rng() % 5); n; --n) {
                const auto kind = static_cast<JitGroup::SiteKind>(rng() % 3); const unsigned target = unsigned(rng() % count);
                // (the 32-bit displacement or the 64-bit address aligned, as the emitter places them)
                u8* const at = jumps + used + (kind == JitGroup::SiteKind::Rel32At1 ? 3 : kind == JitGroup::SiteKind::Rel32At2 ? 2 : 6); used += 16;
                const JitGroup::Site site{at, at, stubs + rng() % 16, kind}; JitGroup::Link(site, nullptr);
                own.push_back({location(target), site}); mine.push_back({target, site});
            }
            JitGroup::Block result{}; const u64 first = 0x80000000ull + i * 16;
            const bool fresh = group.Register(location(i), {code + i * 64, 64}, first, first + 15 + rng() % 40, own, result);
            NEED(fresh == !published.count(i) && result.entrypoint == code + i * 64);
            if (fresh) { published[i] = code + i * 64; all.insert(all.end(), mine.begin(), mine.end()); }
        } else if (what < 975) {
            boost::icl::interval_set<u64> range; const u64 from = 0x80000000ull + i * 16; range.add(boost::icl::discrete_interval<u64>::closed(from, from + rng() % 600));
            for (const u64 gone : group.Invalidate(range)) NEED(published.erase(unsigned((gone - 0x80000000ull) / 16)) == 1);
        } else if (what < 999 || rng() % 12) {
            NEED(group.InvalidateLocation(location(i)).size() == published.erase(i));
        } else { check(true); group.Clear(); published.clear(); all.clear(); used = 0; }
        NEED((group.Find(location(i)) != nullptr) == (published.count(i) == 1)); check(step % 2000 == 0);
    }
    check(true); NEED(!all.empty());
}
int main() { Labels(); Links(false); Links(true); std::puts("JIT lists PASS: the label lists as std::unordered_*, every link where the model has it (60,000 steps, whole and in parts)"); }
'''
def newest(name): return sorted((cache / name).iterdir())[-1]
with tempfile.TemporaryDirectory() as folder:
    test = Path(folder) / 'test.cpp'; test.write_text(SOURCE)
    includes = [root / 'Eglantine/src', root / 'Eglantine/src/dynarmic/src', *(newest(n) / 'include' for n in ('fmt', 'unordered_dense') if (cache / n).is_dir()),
                *(p for p in (newest('boost') / 'libs').glob('*/include'))]
    command = [os.environ.get('CXX', 'clang++-18'), '-std=c++20', '-O1', '-g', '-w', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined', '-DFMT_HEADER_ONLY=1',
               *(f'-I{p}' for p in includes), str(test), str(root / 'Eglantine/src/dynarmic/src/dynarmic/backend/block_range_information.cpp'), '-o', folder + '/test', '-lpthread']
    built = subprocess.run(command, capture_output=True, text=True)
    if built.returncode: print(built.stderr[:4000]); sys.exit(1)
    sys.exit(subprocess.run([folder + '/test']).returncode)
