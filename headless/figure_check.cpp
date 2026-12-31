// EglantinePS5 - Checks the reader of 3D figures (pe/gfx/figure_file.hpp): the characters' own files, and what it does with
// one that is missing, cut off or damaged. Run with the folder of the characters (art/characters)
// and one for the heaps it keeps.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#undef NDEBUG
#include "pe/core/file.hpp"
#include "pe/gfx/carry_plan.hpp"
#include "pe/gfx/carry_store.hpp"
#include "pe/gfx/figure_file.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <random>
#include <span>
#include <string>
#include <vector>

using pe::gfx::FigureFile;

static bool Read(const std::string& bytes, FigureFile* figure, std::string* why) {
    // A copy of exactly its size: a read past its end is one past the allocation, too.
    const std::vector<std::uint8_t> exact(bytes.begin(), bytes.end());
    why->clear();
    const bool ok = pe::gfx::read_figure(exact, figure, why);
    assert(ok == why->empty());          // refused with a reason, and only then
    assert(ok || figure->points.empty()); // nothing half read is left
    return ok;
}

// What the shaders rely on, whatever the file said.
static void Sound(const FigureFile& figure) {
    assert(!figure.points.empty() && !figure.order.empty() && figure.order.size() % 3 == 0);
    assert(figure.top_first > 0 && figure.top_first <= figure.order.size() && figure.face_first <= figure.points.size());
    for (const std::uint32_t point : figure.order) assert(point < figure.points.size());
    for (const auto& point : figure.points)
        for (const std::uint8_t bone : point.bones) assert(bone < figure.bones.size());
    for (std::size_t i = 0; i < figure.bones.size(); ++i) assert(figure.bones[i].parent < static_cast<int>(i));
    for (const auto& shape : figure.shapes) {
        assert(shape.points.size() == shape.by.size());
        for (const std::uint32_t point : shape.points) assert(point < figure.points.size());
    }
    for (const auto& move : figure.moves)
        for (const auto& track : move.tracks) {
            const std::size_t wide = track.path == FigureFile::Path::turn    ? 4
                                     : track.path == FigureFile::Path::shift ? 3
                                                                             : figure.shapes.size();
            assert(track.bone < figure.bones.size() && track.times < move.times.size() &&
                   track.values.size() == move.times[track.times].size() * wide);
        }
    for (const auto* image : {&figure.colour, &figure.tones, &figure.direction})
        assert(!image->empty() && image->rgba.size() == std::size_t(image->width) * std::size_t(image->height) * 4);
}

// Heaps kept on the disk: the same ones come back, a damaged or an old one is laid again, and only a few stay.
static void Kept(const pe::gfx::CarryFile& carry, const std::string& folder) {
    namespace fs = std::filesystem;
    fs::remove_all(folder);
    const std::atomic<bool> stop{false};
    const pe::gfx::CarryStore store(folder, carry.key), other(folder, carry.key + 1);
    const pe::gfx::Won won{{14, 7, 7, 1}, true};
    const auto same = [](const pe::gfx::CarryPlan& a, const pe::gfx::CarryPlan& b) {
        bool out = a.heap.lift == b.heap.lift && a.heap.inside == b.heap.inside && a.heap.pieces.size() == b.heap.pieces.size();
        for (std::size_t i = 0; out && i < a.heap.pieces.size(); ++i)
            out = a.heap.pieces[i].level == b.heap.pieces[i].level && a.heap.pieces[i].matrix == b.heap.pieces[i].matrix;
        return out;
    };
    const pe::gfx::CarryPlan laid = pe::gfx::plan_carry(carry, won, store, stop), kept = pe::gfx::plan_carry(carry, won, store, stop);
    assert(laid.whole && !laid.kept && kept.whole && kept.kept && same(laid, kept));
    assert(!pe::gfx::plan_carry(carry, won, other, stop).kept); // (another table; it writes its own over it)
    assert(!pe::gfx::plan_carry(carry, won, store, stop).kept);
    const std::string file = fs::directory_iterator(folder)->path().string();
    std::string bytes;
    assert(pe::read_file(file, &bytes));
    std::minstd_rand chance(2);
    for (int round = 0; round < 24; ++round) {
        std::string bad = bytes;
        if (round % 3 == 0) bad.resize(chance() % bytes.size());
        else if (round % 3 == 1) bad += "x";
        else bad[chance() % bad.size()] ^= static_cast<char>(1 + chance() % 255);
        std::ofstream(file, std::ios::binary) << bad;
        const pe::gfx::CarryPlan again = pe::gfx::plan_carry(carry, won, store, stop);
        assert(again.whole && !again.kept && same(laid, again));
    }
    for (int i = 0; i < 12; ++i) (void)pe::gfx::plan_carry(carry, {{6 + i, 3, 2, 1}, true}, store, stop);
    assert(std::distance(fs::directory_iterator(folder), fs::directory_iterator{}) == std::ptrdiff_t(pe::gfx::CarryStore::kFiles));
    assert(pe::gfx::plan_carry(carry, {{17, 3, 2, 1}, true}, store, stop).kept);
    fs::remove_all(folder);
    // A folder that cannot be made: laid each time.
    assert(pe::gfx::plan_carry(carry, won, pe::gfx::CarryStore("/dev/null/heaps", carry.key), stop).whole);
}

// A figure that carries (carry.glb) and its table: every armful is whole, and she has exactly the trophies won.
static void Carries(const std::string& folder, const std::string& heaps) {
    FigureFile figure;
    std::string why, bytes;
    if (!std::filesystem::is_regular_file(folder + "/carry.glb")) return;
    assert(pe::gfx::load_figure(folder + "/carry.glb", &figure, &why));
    Sound(figure);
    assert(pe::read_file(folder + "/carry.bin", &bytes));
    const auto read = [&](const std::string& from, pe::gfx::CarryFile* carry) {
        return pe::gfx::read_carry(from, figure.points.size(), figure.order.size(), figure.bones.size(), carry, &why);
    };
    pe::gfx::CarryFile carry;
    if (!read(bytes, &carry)) std::printf("%s: %s\n", folder.c_str(), why.c_str());
    assert(!carry.armfuls.empty());
    for (const auto& state : carry.states) assert(figure.move(state.move) != nullptr && figure.move(state.move)->loop);
    for (const auto& armful : carry.armfuls) assert(carry.held(armful).pieces.size() == armful.pieces);
    const std::atomic<bool> stop{false};
    for (const pe::gfx::Won& won : {pe::gfx::Won{{0, 0, 0, 0}, false}, pe::gfx::Won{{1, 0, 0, 0}, false}, pe::gfx::Won{{7, 3, 1, 0}, false},
                                    pe::gfx::Won{{12, 5, 1, 0}, false}, pe::gfx::Won{{20, 2, 0, 0}, false}, pe::gfx::Won{{0, 0, 9, 0}, false}, pe::gfx::Won{{0, 0, 60, 0}, false}, pe::gfx::Won{{1, 190, 1, 2}, false},
                                    pe::gfx::Won{{6, 3, 2, 1}, true}, pe::gfx::Won{{14, 7, 7, 1}, true}, pe::gfx::Won{{30, 15, 9, 1}, true},
                                    pe::gfx::Won{{56, 24, 13, 2}, false}, pe::gfx::Won{{81, 36, 19, 4}, false}, pe::gfx::Won{{152, 65, 36, 7}, false}}) {
        const auto start = std::chrono::steady_clock::now();
        const pe::gfx::CarryPlan plan = pe::gfx::plan_carry(carry, won, pe::gfx::CarryStore({}, 0), stop);
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        std::array<int, 4> lies{};
        for (const auto& piece : plan.held.pieces) ++lies[std::size_t(piece.level)];
        for (const auto& piece : plan.heap.pieces) ++lies[std::size_t(piece.level)];
        std::printf("  %d+%d+%d+%d%s: %s, %zu held, %zu on the ground, %d ms\n", won.count[0], won.count[1], won.count[2], won.count[3],
                    won.complete ? " (complete)" : "", carry.states[plan.state].move.c_str(), plan.held.pieces.size(), plan.heap.pieces.size(), int(took));
        assert(plan.whole && lies == won.count);
    }
    Kept(carry, heaps);
    // There is a way for whatever can be won: every mix up to 22, and larger ones by steps.
    for (int b = 0; b <= 22; ++b)
        for (int v = 0; b + v <= 22; ++v)
            for (int g = 0; b + v + g <= 22; ++g)
                for (int p = 0; p <= 1; ++p) assert(pe::gfx::can_carry(carry, {{b, v, g, p}, p == 1 && g == 1}));
    for (int all = 23; all < 3000; all += 1 + all / 9)
        for (int p = 0; p <= 30; ++p)
            for (int kind = 0; kind < 4; ++kind) {
                pe::gfx::Won won{{all / 2, all / 4, all / 6, p}, false};
                if (kind > 0) won.count = {0, 0, 0, p}, won.count[std::size_t(kind - 1)] = all;
                assert(pe::gfx::can_carry(carry, won));
            }
    // Cut off or damaged: refused, or read with everything in its place.
    for (const std::size_t size : {std::size_t{0}, std::size_t{7}, bytes.size() / 100, bytes.size() / 2, bytes.size() - 1})
        assert(!read(bytes.substr(0, size), &carry));
    std::minstd_rand chance(1);
    for (int round = 0; round < 60; ++round) {
        std::string bad = bytes;
        for (int i = 0; i <= round; ++i) bad[chance() % (round % 2 == 0 ? 400 : bytes.size())] = static_cast<char>(chance() % 256);
        if (read(bad, &carry))
            for (const auto& armful : carry.armfuls) (void)carry.held(armful);
    }
}

// One figure: whole, cut off, and damaged. How many of the damaged ones were still read.
static int Check(const std::string& path, const std::string& heaps) {
    FigureFile figure;
    std::string why;
    int survived = 0;
    std::string bytes;
    assert(pe::read_file(path, &bytes));
    const bool ok = Read(bytes, &figure, &why);
    if (!ok) std::printf("%s: %s\n", path.c_str(), why.c_str());
    assert(ok);
    Sound(figure);
    // (One with "breathe" has the newer kind of moves, laid on the loop: no whole-pose nod.)
    assert(figure.move("idle") != nullptr && figure.move("nobody") == nullptr);
    assert(figure.move("nod") != nullptr || (figure.move("breathe") != nullptr && figure.move("react_move") != nullptr));
    const std::string who = std::filesystem::path(path).parent_path().filename().string();
    assert((who != "emo" && who != "vesper") || figure.move("habit") != nullptr);
    if (who == "jacket") {
        for (const char* name : {"glance", "react_move", "react_done", "act_hand", "act_tap"})
            assert(figure.move(name) != nullptr && figure.move(name)->add);
        assert(figure.move("breathe") != nullptr && !figure.move("breathe")->add && !figure.move("idle")->add);
    }
    std::printf("%s: %zu points, %zu triangles, %zu bones, %zu faces, %zu moves\n", path.c_str(), figure.points.size(),
                figure.order.size() / 3, figure.bones.size(), figure.shapes.size(), figure.moves.size());

    Carries(std::filesystem::path(path).parent_path().string(), heaps + "/" + who);
    // Cut off anywhere: refused.
    for (const std::size_t size : {std::size_t{0}, std::size_t{1}, std::size_t{12}, std::size_t{19}, std::size_t{20},
                                   std::size_t{28}, bytes.size() / 100, bytes.size() / 2, bytes.size() - 1})
        assert(!Read(bytes.substr(0, size), &figure, &why));
    // Cut off, and its length says so: the text and the parts still name what is gone.
    const auto put = [](std::string& in, std::size_t at, std::uint32_t value) {
        for (int i = 0; i < 4; ++i) in[at + std::size_t(i)] = static_cast<char>(value >> (8 * i));
    };
    const auto get = [&bytes](std::size_t at) {
        std::uint32_t value = 0;
        for (int i = 3; i >= 0; --i) value = value << 8 | static_cast<unsigned char>(bytes[at + std::size_t(i)]);
        return value;
    };
    const std::size_t text = get(12), data = 20 + text + 8;
    for (const std::size_t part : {2, 3, 10}) {
        std::string cut = bytes.substr(0, data + (bytes.size() - data) / part / 4 * 4);
        put(cut, 8, static_cast<std::uint32_t>(cut.size()));
        put(cut, 20 + text, static_cast<std::uint32_t>(cut.size() - data));
        assert(!Read(cut, &figure, &why));
    }
    // Damaged in its text, a few letters or numbers at a time: refused, or read with everything in its place.
    std::minstd_rand chance(1);
    for (int round = 0; round < 400; ++round) {
        std::string bad = bytes.substr(0, data);
        for (int i = 0; i <= round % 3; ++i) {
            std::size_t at = 20 + chance() % text;
            if (round % 2 == 0) // a digit for another: the text stays whole
                while (at < 20 + text - 1 && (bad[at] < '0' || bad[at] > '9')) ++at;
            bad[at] = round % 2 == 0 ? static_cast<char>('0' + chance() % 10) : static_cast<char>(chance() % 256);
        }
        bad += bytes.substr(data);
        if (Read(bad, &figure, &why)) {
            Sound(figure);
            ++survived;
        }
    }
    // And in its data.
    for (int round = 0; round < 12; ++round) {
        std::string bad = bytes;
        for (int i = 0; i < 2000; ++i) bad[data + chance() % (bytes.size() - data)] = static_cast<char>(chance() % 256);
        if (Read(bad, &figure, &why)) Sound(figure);
    }
    return survived;
}

int main(int argc, char** argv) {
    assert(argc > 1);
    const std::string heaps = argc > 2 ? argv[2] : (std::filesystem::temp_directory_path() / "eden-figure-check-heaps").string();
    FigureFile figure;
    std::string why;
    int found = 0, survived = 0;
    assert(!pe::gfx::load_figure(std::string(argv[1]) + "/nobody/figure.glb", &figure, &why) && !why.empty());
    std::vector<std::future<int>> each; // (each figure beside the others: they are large)
    for (const auto& entry : std::filesystem::directory_iterator(argv[1])) {
        const std::string path = entry.path().string() + "/figure.glb";
        if (!std::filesystem::is_regular_file(path)) continue;
        ++found;
        each.push_back(std::async(std::launch::async, Check, path, heaps));
    }
    for (std::future<int>& one : each) survived += one.get();
    assert(found > 0);
    std::printf("figure check: %d figures, %d of the damaged ones still whole\n", found, survived);
}
