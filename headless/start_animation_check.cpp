// SPDX-License-Identifier: GPL-3.0-or-later
// The start animation's table and timing (eglantineps5/pe/ui/start_animation.hpp): key
// interpolation, the run's states and files that are bad. Argument: the app's ui/art/logo folder.
#include "pe/ui/start_animation.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

using pe::ui::StartAnimation;
using pe::ui::StartKey;
using pe::ui::StartQuad;
using pe::ui::StartRun;
using pe::ui::start_pose;

static bool near(float a, float b) { return std::fabs(a - b) < 0.01f; }

int main(int argc, char** argv) {
    const std::vector<StartKey> keys{{1.0f, {0, 0, 1, 1, 0}}, {2.0f, {100, 0, 2, 1, 8}}};
    assert(near(start_pose(keys, 0.0f).x, 0) && near(start_pose(keys, 3.0f).x, 100));
    assert(near(start_pose(keys, 1.5f).x, 50) && near(start_pose(keys, 1.5f).sx, 1.5f));
    assert(near(start_pose(keys, 1.25f).x, 100 * 0.15625f)); // t*t*(3-2t)
    assert(near(start_pose(keys, 2.0f).turn, 8) && near(start_pose({}, 5.0f).sx, 1));

    const std::string head = "tengu-start 1\npage 0.5 100 100\nbackground 14 15 20\nlength 2 4\n"
                             "group a 0 0 0 1000\n";
    const std::string layer = "layer l a 0 0 10 10 90 90 20 20 0 0\n";
    StartAnimation a;
    assert(a.parse(head + layer + "end\n"));
    assert(a.fits(10, 10) && !a.fits(9, 10));
    std::vector<StartQuad> quads;
    a.quads(0.0f, &quads);
    assert(quads.size() == 1 && near(quads[0].at.x, 955) && near(quads[0].at.y, 535) && near(quads[0].at.w, 10));
    // Shown from-until, and the wait keys past the length.
    assert(a.parse(head + layer + "times 0.5 1\nend\n"));
    a.quads(0.4f, &quads); assert(quads.empty());
    a.quads(0.5f, &quads); assert(quads.size() == 1);
    a.quads(1.0f, &quads); assert(quads.empty());
    assert(a.parse(head + layer + "wait 0 0 0 1 1 0\nwait 1 10 0 1 1 0\nend\n"));
    a.quads(2.0f, &quads); assert(near(quads[0].at.x, 955));
    a.quads(3.0f, &quads); assert(near(quads[0].at.x, 960));
    a.quads(7.0f, &quads); assert(near(quads[0].at.x, 960)); // repeated

    // A group that comes in from nothing.
    assert(a.parse(head + "fade 0.5 1\n" + layer + "end\n"));
    a.quads(0.5f, &quads); assert(near(quads[0].opacity, 0));
    a.quads(0.75f, &quads); assert(near(quads[0].opacity, 0.5f));
    a.quads(1.5f, &quads); assert(near(quads[0].opacity, 1));
    assert(!a.parse(head + "fade 1 1\n" + layer + "end\n") && !a.parse(head + layer + "fade 0 1\nend\n"));

    for (const std::string& bad : {
             std::string{}, std::string{"junk"}, head + layer, head + "end\n", head + "layer l b 0 0 1 1 0 0 1 1 0 0\nend\n",
             head + "layer l a 0 0 0 10 0 0 1 1 0 0\nend\n", head + "layer l a -1 0 10 10 0 0 1 1 0 0\nend\n",
             head + "layer l a 0 0 10 10 nan 0 1 1 0 0\nend\n", head + layer + "key 0 1 2 3\nend\n",
             head + layer + "key 1 0 0 1 1 0\nkey 1 0 0 1 1 0\nend\n", head + layer + "what\nend\n",
             "tengu-start 2\n" + head.substr(14) + layer + "end\n", std::string(70000, '#')}) {
        assert(!a.parse(bad));
        assert(a.layers.empty() && !a.fits(1000, 1000));
    }

    // The run: once, then the fade; waiting while the page is not ready; a press; the still logo.
    StartRun run{.length = 2.0f};
    for (int i = 0; i < 119; ++i) run.step(1.0f / 60, true);
    assert(!run.leaving && run.opacity() == 1.0f);
    for (int i = 0; i < 20; ++i) run.step(1.0f / 60, true);
    assert(run.done() && run.opacity() == 0.0f);
    run = {.length = 2.0f};
    for (int i = 0; i < 300; ++i) run.step(1.0f / 60, false);
    assert(!run.leaving && run.shown_time() > 4.9f);
    run.step(1.0f / 60, true);
    assert(run.leaving);
    run = {.length = 2.0f};
    run.skip();
    for (int i = 0; i < 16; ++i) run.step(1.0f / 60, false);
    assert(run.done());
    run = {.length = 2.0f, .still = true};
    assert(run.shown_time() == 2.0f);
    for (int i = 0; i < 40; ++i) run.step(1.0f / 60, true);
    assert(run.leaving);
    run = {.length = 2.0f};
    for (int i = 0; i < 800; ++i) run.step(1.0f / 60, false);
    assert(run.done()); // never for good

    // In front until the fade begins.
    run = {.length = 2.0f};
    assert(run.covering());
    run.skip();
    assert(!run.covering() && !run.done() && run.opacity() == 1.0f);
    // The switch and a test's script files.
    using pe::ui::start_allowed;
    assert(start_allowed(nullptr, false) && !start_allowed(nullptr, true));
    assert(start_allowed("1", true) && start_allowed("1", false) && !start_allowed("0", false));
    assert(!start_allowed("", true) && start_allowed("", false));
    // The button that ended it is not the page's, until it is let go.
    pe::ui::StartGate gate;
    assert(gate.pass(true, 0) == 0 && gate.pass(true, 4) == 0 && gate.pass(false, 4) == 0);
    assert(gate.pass(false, 0) == 0 && gate.pass(false, 4) == 4);
    gate = {};
    assert(gate.pass(false, 2) == 2);

    // The baked files.
    if (argc > 1) {
        std::ifstream file{std::string{argv[1]} + "/start.txt", std::ios::binary};
        const std::string text{std::istreambuf_iterator<char>{file}, {}};
        std::ifstream png{std::string{argv[1]} + "/start-atlas.png", std::ios::binary};
        unsigned char header[24]{};
        png.read(reinterpret_cast<char*>(header), sizeof(header));
        const auto size = [&](int at) {
            return (header[at] << 24) | (header[at + 1] << 16) | (header[at + 2] << 8) | header[at + 3];
        };
        assert(a.parse(text) && a.fits(size(16), size(20)));
        for (float t = 0.0f; t < 12.0f; t += 1.0f / 60) a.quads(t, &quads);
        assert(quads.size() > 10);
        // The G (the first group; its bodies are its pictures with times): one at each moment, its small
        // beak until the poke, then growing once, a little too far, and the logo's own. Never shorter before.
        std::vector<const pe::ui::StartLayer*> bodies;
        for (float t = 0.0f; t < 8.0f; t += 1.0f / 240) {
            a.quads(t, &quads);
            const pe::ui::StartLayer* body = nullptr;
            for (const StartQuad& quad : quads)
                if (quad.layer->group == 0 && !quad.layer->times.empty()) { assert(!body); body = quad.layer; }
            assert(body);
            if (bodies.empty() || bodies.back() != body) {
                assert(bodies.empty() || (t > 1.1f && t < 1.4f));
                bodies.push_back(body);
            }
        }
        assert(bodies.size() >= 4);
        for (std::size_t i = 1; i + 1 < bodies.size(); ++i) assert(bodies[i]->atlas_w > bodies[i - 1]->atlas_w);
        const auto last = bodies.size() - 1;
        assert(bodies[last]->atlas_w < bodies[last - 1]->atlas_w && bodies[last]->atlas_w > bodies[0]->atlas_w);
    }
    std::puts("start animation: ok");
}
