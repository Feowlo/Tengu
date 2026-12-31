// SPDX-License-Identifier: GPL-3.0-or-later
// Host check: each player's controller type follows what the game takes (HIDCore::FollowStyles,
// hid_core/npad_style_choice.h, controller_applet.h), seen as the game sees it: through the HID
// service's NPad and its shared memory. No kernel and no console: the game's events are not made.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>

#include "controller_applet.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/acc/default_profile_image.h"
#include "core/hle/service/kernel_helpers.h"
#include "hid_core/hid_util.h"
#include "hid_core/resources/applet_resource.h"
#include "hid_core/resources/npad/npad.h"
#include "hid_core/resources/shared_memory_format.h"

#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::to_string(__LINE__) + ": " #x); } while (false)

using Core::HID::NpadIdType;
using Core::HID::NpadStyleIndex;
using Core::HID::NpadStyleSet;
using Service::HID::NpadJoyAssignmentMode;
using Service::HID::NpadJoyDeviceType;

namespace {
constexpr u64 kGame = 0x51;
constexpr auto kPro = NpadStyleSet::Fullkey, kPair = NpadStyleSet::JoyDual, kHandheld = NpadStyleSet::Handheld;
constexpr auto kSingles = NpadStyleSet::JoyLeft | NpadStyleSet::JoyRight;
constexpr auto kEverything = kPro | kPair | kSingles | kHandheld;

// Only passed on as references here (no event is ever made), so never built.
template <class T> T& Unused() {
    alignas(T) static unsigned char storage[sizeof(T)];
    return *reinterpret_cast<T*>(storage);
}

// A session of a game with `players` DualSenses, whose player chose `own` (the setting, -1: none).
struct Session {
    explicit Session(std::size_t players, int own = -1) : count{players} {
        for (auto& player : Settings::values.players.GetValue()) player.connected = false;
        Eden::session_controller = own;
        Eden::handheld_in_use = false;
        npad = std::make_unique<Service::HID::NPad>(hid, Unused<Service::KernelHelpers::ServiceContext>());
        CHECK(applets->RegisterAppletResourceUserId(kGame, true).IsSuccess());
        auto* const data = applets->GetAruidData(kGame);
        data->shared_memory_format = memory.get();
        data->flag.is_assigned.Assign(true);
        npad->SetNpadExternals(applets, &shared_mutex, nullptr, nullptr, nullptr, nullptr);
        CHECK(npad->RegisterAppletResourceUserId(kGame).IsSuccess());
        CHECK(npad->Activate().IsSuccess() && npad->Activate(kGame).IsSuccess());
        // As at the start of a session (main.cpp): the players as their setting has them.
        Eden::FollowStyles(hid);
        for (std::size_t index = 0; index < count; ++index) hid.SetPlayerPresent(index, true);
        for (std::size_t index = 0; index < 8; ++index)
            hid.GetEmulatedControllerByIndex(index)->SetCallback({
                .on_change = [this](Core::HID::ControllerTriggerType type) {
                    changes += type == Core::HID::ControllerTriggerType::Connected ||
                               type == Core::HID::ControllerTriggerType::Disconnected;
                },
                .is_npad_service = false});
    }

    void Styles(NpadStyleSet styles) {
        CHECK(npad->SetSupportedNpadStyleSet(Unused<Kernel::KernelCore>(), kGame, styles).IsSuccess());
        Eden::FollowHandheld(hid);
    }
    void Assign(std::size_t index, NpadJoyAssignmentMode mode, NpadJoyDeviceType side = NpadJoyDeviceType::Left,
                bool any_side = false) {
        NpadIdType made{};
        CHECK(!npad->SetNpadMode(Unused<Kernel::KernelCore>(), kGame, made, Service::HID::IndexToNpadIdType(index),
                                 side, mode, any_side));
    }
    // The game's controller screen, for the styles it takes at present (that is what its own code sends).
    // Four DualSenses are counted throughout (EDEN_DEV_PLAYERS, read once): the session's `count` limits them.
    void Ask(int least, int most, bool permit_pair = true) {
        const Core::HID::NpadStyleTag styles = Core::HID::AnsweredStyles(hid.GetSupportedStyleTag());
        Core::Frontend::ControllerParameters parameters{};
        parameters.min_players = static_cast<s8>(least);
        parameters.max_players = static_cast<s8>(std::min<int>(most, static_cast<int>(count)));
        parameters.permit_dual_joycons = permit_pair;
        parameters.allow_pro_controller = styles.fullkey != 0;
        parameters.allow_handheld = styles.handheld != 0;
        parameters.allow_dual_joycons = styles.joycon_dual != 0;
        parameters.allow_left_joycon = styles.joycon_left != 0;
        parameters.allow_right_joycon = styles.joycon_right != 0;
        bool yes = false;
        applet.ReconfigureControllers([&](bool success) { yes = success; }, parameters);
        CHECK(yes);
        npad->OnUpdate(Unused<Kernel::KernelCore>(), Unused<Core::Timing::CoreTiming>());
    }

    // The style the game reads for a player in its shared memory (0: nobody), which is the type of
    // the connected device behind it.
    NpadStyleSet Seen(std::size_t index) {
        const auto seen = memory->npad.npad_entry[index].internal_state.style_tag.raw;
        const auto* const device = hid.GetEmulatedControllerByIndex(index);
        CHECK(device->IsConnected() == (seen != NpadStyleSet::None));
        if (device->IsConnected() && device->GetNpadStyleIndex() != NpadStyleIndex::Handheld)
            CHECK(Core::HID::TakesStyle({seen}, device->GetNpadStyleIndex()));
        return seen;
    }
    bool All(NpadStyleSet style) {
        for (std::size_t index = 0; index < 8; ++index)
            if (Seen(index) != (index < count ? style : NpadStyleSet::None)) return false;
        return true;
    }

    std::size_t count;
    int changes = 0;  // connects and disconnects of players 1 to 8
    Core::HID::HIDCore hid{Unused<Kernel::KernelCore>()};
    Eden::Pad pad;
    Eden::PadControllerApplet applet{hid, pad};
    std::recursive_mutex shared_mutex;
    std::unique_ptr<Service::HID::SharedMemoryFormat> memory{new Service::HID::SharedMemoryFormat{}};
    std::shared_ptr<Service::HID::AppletResource> applets{
        std::make_shared<Service::HID::AppletResource>(Unused<Core::System>())};
    std::unique_ptr<Service::HID::NPad> npad;
};

void Check(int players) {
    const auto n = static_cast<std::size_t>(players);
    const auto left_or_right = [](std::size_t index) { return index % 2 == 0 ? NpadStyleSet::JoyLeft : NpadStyleSet::JoyRight; };
    const auto singles = [&](Session& game) {
        for (std::size_t index = 0; index < n; ++index)
            if (game.Seen(index) != left_or_right(index)) return false;
        return true;
    };
    {   // 1: only pairs; and back to the Pro Controller with everything.
        Session game(n);
        game.Styles(kEverything);
        CHECK(game.All(kPro));
        game.Styles(kPair | kHandheld);
        CHECK(game.All(kPair));
        game.Ask(1, 4);
        CHECK(game.All(kPair));
        game.Styles(kEverything);
        CHECK(game.All(kPro));
    }
    {   // 2: only single small controllers (a player with a Pro Controller was disconnected for good here).
        Session game(n);
        game.Styles(kEverything);
        game.Styles(kSingles | kHandheld);
        CHECK(singles(game));
        game.Ask(players, 4);
        CHECK(singles(game));
        game.Styles(NpadStyleSet::JoyRight);
        CHECK(game.All(NpadStyleSet::JoyRight));
        game.Styles(kEverything);
        CHECK(game.All(kPro));
    }
    {   // 3: both: a pair, unless the game's screen permits none; the player's own type when taken.
        Session game(n);
        game.Styles(kPair | kSingles);
        CHECK(game.All(kPair));
        game.Ask(1, 4, false);
        CHECK(singles(game));
        game.changes = 0;
        game.Styles(kPair | kSingles);  // the same again: the refusal stands, nothing is reconnected
        CHECK(singles(game) && game.changes == 0);
        game.Styles(kPair);
        CHECK(game.All(kPair));
        Session own(n, 4);              // "right small controller" in the game's settings
        own.Styles(kPair | kSingles);
        CHECK(own.All(NpadStyleSet::JoyRight));
        own.Styles(kPair);
        CHECK(own.All(kPair));
        own.Styles(kEverything);
        CHECK(own.All(NpadStyleSet::JoyRight));
        Session pair(n, 2);
        pair.Styles(kEverything);
        CHECK(pair.All(kPair));
    }
    {   // 5: the styles change without the game's screen, also to none the player can have.
        Session game(n);
        game.Styles(kEverything);
        for (int round = 0; round < 3; ++round) {
            game.Styles(kSingles);
            CHECK(singles(game));
            game.Styles(NpadStyleSet::Palma);
            CHECK(game.All(NpadStyleSet::None));
            game.Styles(NpadStyleSet::None);
            game.Styles(kPair);
            CHECK(game.All(kPair));
        }
        // The handheld alone is player 1's, played on their DualSense; the others wait for it to end.
        game.Styles(kHandheld);
        CHECK(game.Seen(8) == kHandheld && Eden::handheld_in_use);
        for (std::size_t index = 0; index < 8; ++index) CHECK(game.Seen(index) == NpadStyleSet::None);
        game.Styles(kEverything);
        CHECK(game.All(kPro) && game.Seen(8) == NpadStyleSet::None && !Eden::handheld_in_use);
    }
    {   // 6: asked although everybody has the right controller: nobody is reconnected.
        for (const auto styles : {kEverything, kPair | kHandheld, kSingles | kHandheld}) {
            Session game(n);
            game.Styles(styles);
            game.changes = 0;
            for (int round = 0; round < 5; ++round) {
                game.Ask(1, 4);
                game.Styles(styles);
            }
            CHECK(game.changes == 0);
            for (std::size_t index = 0; index < n; ++index) CHECK(game.Seen(index) != NpadStyleSet::None);
        }
    }
}

// 4: different types for different players: the game says so per player (its assignment modes).
void CheckEachPlayer() {
    Session game(2);
    game.Styles(kPair | kSingles);
    game.Assign(1, NpadJoyAssignmentMode::Single, NpadJoyDeviceType::Right);
    CHECK(game.Seen(0) == kPair && game.Seen(1) == NpadStyleSet::JoyRight);
    CHECK(game.hid.GetPlayerCount() == 2);  // no third player out of player 2's other small controller
    game.changes = 0;
    game.Ask(2, 2);
    game.Styles(kPair | kSingles);
    CHECK(game.Seen(0) == kPair && game.Seen(1) == NpadStyleSet::JoyRight && game.changes == 0);
    game.Assign(0, NpadJoyAssignmentMode::Single, NpadJoyDeviceType::Left, true);
    CHECK(game.Seen(0) == NpadStyleSet::JoyLeft);
    // Two single small controllers made one pair: both people keep a controller.
    CHECK(game.npad->MergeSingleJoyAsDualJoy(Unused<Kernel::KernelCore>(), kGame, NpadIdType::Player1,
                                             NpadIdType::Player2).IsSuccess());
    CHECK(game.All(kPair));
    // A single one asked of a player where the game takes pairs only: the pair stays.
    game.Styles(kPair);
    game.Assign(0, NpadJoyAssignmentMode::Single);
    CHECK(game.All(kPair));
    game.Styles(kEverything);
    CHECK(game.All(kPro));
    std::puts("4: a pair for one player and a single small controller for another PASS");
}

void CheckComingAndGoing() {
    Session game(2);
    game.Styles(kSingles);
    game.hid.SetPlayerPresent(1, false);
    game.Styles(kPair);
    CHECK(game.Seen(0) == kPair && game.Seen(1) == NpadStyleSet::None);
    game.hid.SetPlayerPresent(1, true);
    CHECK(game.All(kPair));
    // A one-player screen sends the second away, and new styles do not bring them back.
    game.Ask(1, 1);
    game.Styles(kEverything);
    CHECK(game.Seen(0) == kPro && game.Seen(1) == NpadStyleSet::None);
    // A handheld chosen for the game (setting 1), where it takes it, else what it does take.
    Session handheld(1, 1);
    handheld.Styles(kEverything);
    CHECK(handheld.Seen(8) == kHandheld && handheld.Seen(0) == NpadStyleSet::None && Eden::handheld_in_use);
    handheld.Styles(kPair);
    CHECK(handheld.Seen(8) == NpadStyleSet::None && handheld.Seen(0) == kPair && !Eden::handheld_in_use);
    handheld.Styles(kEverything);
    CHECK(handheld.Seen(8) == kHandheld && handheld.Seen(0) == NpadStyleSet::None);
    std::puts("Controllers that come and go, one-player screens, the handheld as own type PASS");
}

// The skateboarding of a sports game: a style without a name, played with a pair.
void CheckUnnamed() {
    Core::HID::unnamed_styles_as_pair = true;
    Session game(1);
    game.Styles(static_cast<NpadStyleSet>(0x1002));
    CHECK(game.hid.GetEmulatedControllerByIndex(0)->GetNpadStyleIndex() == NpadStyleIndex::JoyconDual);
    CHECK(static_cast<u32>(game.Seen(0)) == 0x1004);
    game.Ask(1, 1);
    CHECK(static_cast<u32>(game.Seen(0)) == 0x1004);
    Core::HID::unnamed_styles_as_pair = false;
    std::puts("A style without a name as a pair PASS");
}

// The picture of a profile without its own: the character's, and a plain figure without the file.
void CheckProfileImage(const char* characters) {
    using Service::Account::DefaultProfileImage;
    // (the character of each profile, as the settings would say)
    const auto of = [](std::string_view profile) { return std::string{profile == "A" ? "nobody" : profile == "B" ? "../vesper" : ""}; };
    Service::Account::SetCharacters({}, of);
    const auto& plain = DefaultProfileImage("A");
    CHECK(plain.size() > 1000 && plain.size() < 0x20000 && plain[0] == 0xFF && plain[1] == 0xD8);
    CHECK(&plain == &DefaultProfileImage("A"));
    if (std::FILE* const out = std::fopen("plain-figure.jpg", "wb")) {
        std::fwrite(plain.data(), 1, plain.size(), out);
        std::fclose(out);
    }
    Service::Account::SetCharacters(characters, of);
    const auto& portrait = DefaultProfileImage();
    CHECK(portrait != plain && portrait.size() < 0x20000 && &portrait == &DefaultProfileImage("C"));
    CHECK(&portrait == &DefaultProfileImage("B"));  // no name of a folder: the default one
    std::puts("Profile picture: the character's portrait, and a plain figure without the file PASS");
}
} // namespace

int main(int argc, char** argv) {
    try {
        CHECK(argc == 2);
        setenv("EDEN_DEV_PLAYERS", "4", 1);
        for (const int players : {1, 2, 4}) Check(players);
        std::puts("1, 2, 3, 5, 6: pairs, single small controllers, both, styles that change, a screen that need not ask PASS");
        CheckEachPlayer();
        CheckComingAndGoing();
        CheckUnnamed();
        CheckProfileImage(argv[1]);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    return 0;
}
