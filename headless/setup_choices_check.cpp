// What "New options" shows after an update (eglantineps5/pe/ui/setup_choices.hpp), on the PC.
// SPDX-License-Identifier: GPL-3.0-or-later
#undef NDEBUG
#include "eglantineps5/pe/ui/setup_choices.hpp"

#include <cassert>
#include <cstdio>

using namespace pe::ui;
using Ids = std::vector<std::string>;

namespace {

struct Step {
    std::string id;
    Ids choices; // none: a switch, a plate
};

struct Player {
    Ids introduced;
    SetupChoices shown;
};

// The guide as an app start offers it, then closed.
Ids Offer(const std::vector<Step>& build, Player& player) {
    Ids out;
    for (const Step& step : build)
        if (setup_step_unseen(step.id, step.choices, player.introduced, player.shown)) out.push_back(step.id);
    for (const Step& step : build)
        if (setup_has(out, step.id)) remember_setup_step(step.id, step.choices, player.introduced, player.shown);
    return out;
}

} // namespace

int main() {
    const Ids backgrounds = first_setup_choices().at("app-background");
    std::vector<Step> build = {{"app-background", backgrounds}, {"logs", {}}};

    // A first install: every step, nothing marked new.
    Player player;
    assert(new_setup_choices("app-background", backgrounds, player.introduced, player.shown).empty());
    assert((Offer(build, player) == Ids{"app-background", "logs"}));
    assert(player.shown.at("app-background") == backgrounds && !player.shown.contains("logs"));
    // An update with nothing new.
    assert(Offer(build, player).empty());
    // A new step alone.
    build.push_back({"focus-glint", {"ring-light", "ring", "off"}});
    assert((Offer(build, player) == Ids{"focus-glint"}));
    assert(Offer(build, player).empty());
    // A new choice: its step, with that choice alone marked.
    build[0].choices.push_back("new-painting");
    assert((new_setup_choices("app-background", build[0].choices, player.introduced, player.shown) ==
            Ids{"new-painting"}));
    assert((Offer(build, player) == Ids{"app-background"}));
    assert(Offer(build, player).empty());
    // Taken out and put back: not new again.
    build[0].choices.pop_back();
    assert(Offer(build, player).empty());
    build[0].choices.push_back("new-painting");
    assert(Offer(build, player).empty());
    // A new step and a new choice together.
    build[0].choices.push_back("another");
    build.push_back({"games-row", {"top", "bottom"}});
    assert((Offer(build, player) == Ids{"app-background", "games-row"}));
    assert(Offer(build, player).empty());

    // A player of an earlier version: steps seen, no lists. Nothing is shown twice; a step that is
    // new to them shows; and a choice added after this version still does.
    Player old{{"interface-sounds", "video-preset", "logs"}, {}};
    std::vector<Step> now = {{"interface-sounds", first_setup_choices().at("interface-sounds")},
                             {"video-preset", first_setup_choices().at("video-preset")},
                             {"app-background", backgrounds},
                             {"logs", {}}};
    Player later = old;
    assert((Offer(now, old) == Ids{"app-background"}));
    assert(Offer(now, old).empty());
    now[0].choices.push_back("new-set");
    assert((new_setup_choices("interface-sounds", now[0].choices, later.introduced, later.shown) == Ids{"new-set"}));
    assert((Offer(now, later) == Ids{"interface-sounds", "app-background"}));
    assert(Offer(now, later).empty());

    // Build 403: the looks, a step of its own near the start. A player who finished the guide sees that step alone, once, with
    // nothing in it marked "New"; a look added later comes back with its tag.
    const Ids looks = {"classic", "ink", "one-stroke"};
    Player done{{"language", "app-background", "logs"}, {{"app-background", backgrounds}}};
    std::vector<Step> with_looks = {{"language", {}}, {"look", looks}, {"app-background", backgrounds}, {"logs", {}}};
    assert(new_setup_choices("look", looks, done.introduced, done.shown).empty());
    assert((Offer(with_looks, done) == Ids{"look"}));
    assert(done.shown.at("look") == looks);
    assert(Offer(with_looks, done).empty());
    with_looks[1].choices.push_back("another-look");
    assert((new_setup_choices("look", with_looks[1].choices, done.introduced, done.shown) == Ids{"another-look"}));
    assert((Offer(with_looks, done) == Ids{"look"}));

    std::puts("setup choices: all checks passed");
    return 0;
}
