// The note of the library for Home's row (home_row_note.h).
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <string>

#include "home_row_note.h"

using namespace Eden::HomeRowNote;

int main() {
    const std::vector<Game> games{{0x0123456789ABCDEFull, "one [x].nsp", "One: a game", "/a/1.tga"}, {0, "two.dir", "", ""}};
    const std::string text = Text(games);
    const std::vector<Game> back = Parse(text);
    assert(back.size() == 2 && back[0].title_id == games[0].title_id && back[0].file == games[0].file && back[0].name == games[0].name &&
           back[0].cover == games[0].cover && back[1].title_id == 0 && back[1].file == "two.dir" && back[1].cover.empty());
    // What cannot stand in a line is left out; a damaged or cut-off line is passed over.
    assert(Text({{1, "a\tb", "n", "c"}, {1, "", "n", "c"}, {1, "f", "n\n", "c"}}).empty());
    assert(Parse("").empty() && Parse("no line end").empty() && Parse("\n\n\t\t\t\nXYZ\tf\tn\tc\n").empty());
    assert(Parse("0123456789ABCDEG\tf\tn\tc\n").empty() && Parse("0123456789ABCDEF\tf\tn\tc\td\n").empty());
    assert(Parse("0123456789ABCDEF\tf\n" + text + "0123456789ABCDEF\tcut").size() == 2);
    std::vector<Game> many(kMost + 50, games[0]);
    assert(Parse(Text(many)).size() == kMost);
    const std::string path = "/tmp/home-row-note-check.txt";
    std::remove(path.c_str());
    assert(Load(path).empty() && Save(path, games) && Load(path).size() == 2 && Save(path, games));
    assert(Save(path, {}) && Load(path).empty() && !Save("/nowhere/at/all.txt", games));
    std::remove(path.c_str());
    std::puts("home row note: ok");
}
