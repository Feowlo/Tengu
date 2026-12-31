// The games of Home's row that come late (pe/ui/row_arrivals.hpp).
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <vector>

#include "eglantineps5/pe/ui/row_arrivals.hpp"

struct Entry {
    std::string file;
};

int main() {
    using Row = std::vector<Entry>;
    pe::ui::RowArrivals row;
    const auto run = [&](const Row& games, int frames) {
        for (int i = 0; i < frames; ++i) row.step(games, 0.016f, false, false);
    };
    row.step(Row{}, 0.016f, false, false);
    const Row three{{"a"}, {"b"}, {"c"}};
    // Nothing moves before the page shows.
    for (int i = 0; i < 50; ++i) row.step(three, 0.016f, false, true);
    assert(row.in("a") == 0.0f && row.in("c") == 0.0f && row.opened(340, 700) == 340.0f && row.in("unknown") == 1.0f);
    assert(row.slid("a", {100, 172, 10, 10}).y == 540.0f && row.slid("a", {100, 172, 10, 10}).x == 100.0f);
    run(three, 12);
    assert(row.in("a") > row.in("b") && row.in("b") > row.in("c") && row.opened(340, 700) == 340.0f);
    float wide = 340.0f;
    for (int i = 0; i < 100; ++i) {
        run(three, 1);
        assert(row.opened(340, 700) >= wide);
        wide = row.opened(340, 700);
    }
    assert(row.in("c") == 1.0f && wide == 700.0f && row.at("c", 2, 0.0f) == 2.0f && row.slid("c", {0, 172, 1, 1}).y == 172.0f);
    const Row all{{"a"}, {"n"}, {"b"}, {"c"}, {"o"}, {"p"}};
    run(all, 1);
    // New ones not yet seen; the others still where they were, on their way.
    assert(row.in("n") == 0.0f && row.in("p") == 0.0f && row.at("b", 2, 0.0f) < 1.3f && row.at("c", 3, 0.0f) < 2.3f);
    float before = 0.0f;
    bool in_turn = false;
    for (int i = 0; i < 160; ++i) {
        run(all, 1);
        assert(row.in("n") >= before && row.in("n") >= row.in("o") && row.in("o") >= row.in("p") && row.in("a") == 1.0f);
        in_turn |= row.in("n") > row.in("p");
        before = row.in("n");
        for (int k = 0; k < 6; ++k) assert(row.at(all[static_cast<std::size_t>(k)].file, k, 0.0f) >= (k ? 1.0f : 0.0f));
    }
    assert(in_turn && row.in("p") == 1.0f && row.at("b", 2, 0.0f) == 2.0f && row.at("c", 3, 0.0f) == 3.0f);
    // The one on the card and the one sliding onto it go by the row alone.
    run(Row{{"x"}, {"a"}, {"b"}}, 1);
    assert(row.at("a", 1, 1.0f) == 0.0f && row.at("a", 1, 0.5f) == 0.5f && row.at("b", 2, 1.0f) >= 1.0f);
    // The same time between one and the next, also when more are found while the first still come.
    {
        pe::ui::RowArrivals even;
        Row games{{"0"}, {"1"}, {"2"}};
        std::vector<int> began(12, -1);
        for (int frame = 0; frame < 200; ++frame) {
            if (frame == 5)
                for (int k = 3; k < 12; ++k) games.push_back({std::to_string(k)});
            even.step(games, 0.01f, false, false);
            for (std::size_t k = 0; k < games.size(); ++k)
                if (began[k] < 0 && even.in(games[k].file) > 0.0f) began[k] = frame;
        }
        for (std::size_t k = 1; k < began.size(); ++k) assert(began[k] - began[k - 1] >= 6 && began[k] - began[k - 1] <= 8);
    }
    // Nothing may move: all there at once.
    pe::ui::RowArrivals still;
    still.step(all, 0.016f, true, true);
    assert(still.in("o") == 1.0f && still.at("c", 3, 0.0f) == 3.0f && still.opened(340, 700) == 700.0f);
    std::puts("row arrivals: ok");
}
