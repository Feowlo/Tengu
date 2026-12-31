// SPDX-License-Identifier: GPL-3.0-or-later
// "Who's playing?": a game's user selection (nn::account::ShowUserSelector, "Add user" and the like) on the app's
// users' page (pe/ui/user_page.hpp), over the game; Touchpad + Triangle opens the same page at any time in a game.
// Eden's default took the current user for every player, so player 2 was player 1 again.
//
// The game's service thread leaves its request here (PlayerAsk::Open) and goes on, as with the controllers' screen
// (controller_applet.h, PadAsk): the game waits for the applet as on a Switch. The session's input thread reads the
// buttons (Step), draws the page when it changed (player_screen.h) and answers. Moving the mark changes nothing;
// Cross does, Circle goes back, and from the row of users that is the game's "cancelled".
//
// EDEN_PLAYER_SCREEN=0: the current user for every request, as before (for unattended runs).
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <stdexcept>
#include <utility>
#include <vector>
#include "common/string_util.h"
#include "common/uuid.h"
#include "core/frontend/applets/profile_select.h"
#include "core/hle/service/acc/profile_manager.h"
#include "diagnostics.h"
#include "pad_screen.h"
#include "pe/ui/user_page.hpp"
#include "profile_miis.h"
#include "profiles.h"
#include "ps5_pad.hpp"
#include "system_keyboard.h"

namespace Eden {
// The page (pe/ui/user_page.h) on the real profiles, and how it gets on the screen. Tests have their own.
struct PlayerHost {
    pe::ui::UserHost users;                              // ids are Profiles::Profile::Key()
    std::function<bool()> can_show;                      // the page can be drawn now
    std::function<void(const pe::ui::UserPage&)> show;   // from Step, when something changed
    std::function<bool()> shown;                         // the last one is on the screen (or never will be)
    std::function<void()> hide;
};

inline std::string KeyOf(const Common::UUID& id) {
    Profiles::Profile profile;
    profile.id = id.uuid;
    return profile.Key();
}
inline Common::UUID IdOf(const std::string& key) {
    Common::UUID id{};
    for (std::size_t at = 0; key.size() == 32 && at < 16; ++at)
        id.uuid[15 - at] = static_cast<std::uint8_t>(std::stoul(key.substr(at * 2, 2), nullptr, 16));
    return id;
}

class PlayerAsk {
public:
    using Answer = std::function<void(std::optional<Common::UUID>)>; // as Core::Frontend::ProfileSelectApplet's
    struct Request {
        std::vector<Common::UUID> taken; // not to be chosen
        std::optional<Common::UUID> mark; // the user the mark starts on
        std::optional<Common::UUID> edit; // only this user's character
        bool skip = false, add = true, only_add = false;
        bool must = false;     // no way back from the row
        bool everyone = false; // a game asks: the hidden ones too
        bool running = false;  // nobody asked: the player looks who is playing (TakeUsers in pad.cpp)
    };

    static bool Enabled() {
        const char* const value = std::getenv("EDEN_PLAYER_SCREEN");
        return value == nullptr || *value != '0';
    }

    void SetHost(PlayerHost value) {
        const std::lock_guard lock(mutex);
        host = std::move(value);
    }
    // The input thread runs (true) or has ended (false): an open request is then dropped.
    void Serve(bool on) {
        Answer dropped;
        const std::lock_guard lock(mutex);
        serving = on;
        playing.clear();
        dropped.swap(answer);
        End();
    }
    // The users the game has opened, in the players' order (player 1 first).
    void Plays(const Common::UUID& id) {
        const std::lock_guard lock(mutex);
        const std::string key = KeyOf(id);
        if (std::find(playing.begin(), playing.end(), key) == playing.end()) playing.push_back(key);
    }

    // False: answer the game now, without the page.
    bool Open(Request request, Answer answer_) {
        const std::lock_guard lock(mutex);
        if (!serving || answer || !host.can_show) return false;
        pe::ui::UserRequest wanted;
        for (const auto& id : request.taken) wanted.taken.push_back(KeyOf(id));
        if (request.mark) wanted.mark = KeyOf(*request.mark);
        if (request.edit) wanted.edit = KeyOf(*request.edit);
        wanted.skip = request.skip;
        wanted.add = request.add;
        wanted.only_add = request.only_add;
        wanted.must = request.must;
        wanted.everyone = request.everyone;
        wanted.running = request.running;
        pe::ui::UserHost users = host.users;
        users.people = [people = host.users.people, playing_ = playing] {
            auto list = people();
            for (auto& person : list) {
                const auto at = std::find(playing_.begin(), playing_.end(), person.id);
                person.player = at == playing_.end() ? 0 : static_cast<int>(at - playing_.begin()) + 1;
            }
            return list;
        };
        if (!page.open(users, std::move(wanted))) return false;
        if (!host.can_show()) {
            page.close();
            return false;
        }
        answer = std::move(answer_);
        held = ~0u; // a button counts once it was seen up
        dirty = true;
        PadScreen::player_open.store(true, std::memory_order_release);
        return true;
    }
    bool IsOpen() const { return PadScreen::player_open.load(std::memory_order_acquire); }
    const pe::ui::UserPage& Page() const { return page; }

    // From the input thread: the buttons down on any controller, the left stick as the arrows.
    void Step(std::uint32_t buttons, float seconds = 0, float omega = 0) {
        if (!IsOpen()) return;
        Answer give;
        std::optional<Common::UUID> with;
        {
            const std::lock_guard lock(mutex);
            if (!answer) return;
            // (While the keyboard is open it has the buttons, and the press that closes it is not ours.)
            const std::uint32_t pressed = page.typing() ? 0u : buttons & ~held;
            held = page.typing() ? ~0u : buttons;
            pe::ui::UserResult result = page.poll();
            using namespace ps5::pad;
            using pe::ui::UserKey;
            static constexpr std::pair<std::uint32_t, UserKey> kKeys[] = {
                {kButtonLeft, UserKey::left},     {kButtonRight, UserKey::right},       {kButtonUp, UserKey::up},
                {kButtonDown, UserKey::down},     {kButtonCross, UserKey::cross},       {kButtonCircle, UserKey::circle},
                {kButtonSquare, UserKey::square}, {kButtonTriangle, UserKey::triangle}};
            for (const auto& [button, key] : kKeys)
                if ((pressed & button) && !result.ends()) {
                    dirty = true;
                    result = page.press(key);
                }
            dirty = dirty || result.what != pe::ui::UserResult::What::nothing;
            page.update(seconds, omega);
            if (result.ends()) {
                using What = pe::ui::UserResult::What;
                if (result.what == What::chosen) with = IdOf(result.id);
                else if (result.what == What::without) with = Common::InvalidUUID;
                give.swap(answer);
                End();
            } else if (dirty && host.shown()) {
                host.show(page);
                dirty = false;
            }
        }
        if (give) give(with); // unlocked: the game may ask again from inside its answer's wake
    }

    // The game closes the applet itself: its answer is "cancelled", on the thread that closes it.
    void Cancel() {
        Answer give;
        {
            const std::lock_guard lock(mutex);
            if (!answer) return;
            give.swap(answer);
            End();
        }
        give(std::nullopt);
    }

private:
    void End() {
        page.close();
        if (PadScreen::player_open.exchange(false) || answer) PadScreen::Linger();
        if (host.hide) host.hide();
    }

    std::mutex mutex;
    PlayerHost host;
    Answer answer; // set while the page is open
    bool serving = false, dirty = false;
    pe::ui::UserPage page;
    std::uint32_t held = ~0u;
    std::vector<std::string> playing;
};
inline PlayerAsk player_ask;

// The page's work on the real profiles. The drawing parts are player_screen.cpp's.
inline PlayerHost ProfileHost(std::string characters) {
    const auto log = [](const std::string& line) { Report("players", line.c_str()); };
    const auto index_of = [](const std::string& key) { return Profiles::IndexOf(Profiles::Read(), key); };
    // The change reaches the running game: the picture is read at every request, the Mii after FileChanged.
    const auto put_mii = [characters, log](const std::string& key) {
        if (!ProfileMiis::Enabled()) return;
        Profiles::State who{Profiles::Read(), Profiles::CurrentIndex()};
        const int index = Profiles::IndexOf(who.profiles, key);
        if (index >= 0 && ProfileMiis::PutAll(who, characters, log)) {
            Service::Mii::OwnMiis::FileChanged();
            Service::Mii::OwnMiis::Joined(ProfileMiis::CreateIdOf(who.profiles[static_cast<std::size_t>(index)].id));
        }
    };
    PlayerHost host;
    host.users.people = [characters] {
        std::vector<pe::ui::UserPerson> people;
        const auto ids = Profiles::CharacterIds(characters);
        const auto profiles = Profiles::Read();
        const auto hidden = Profiles::Hidden(profiles);
        const int current = Profiles::CurrentIndex();
        for (std::size_t index = 0; index < profiles.size(); ++index) {
            const auto& profile = profiles[index];
            const auto pictures = Profiles::LoadPictures(profile, characters);
            const auto shown = std::find(ids.begin(), ids.end(), Profiles::ShownCharacter(profile, characters));
            pe::ui::UserPerson person;
            person.id = profile.Key();
            person.name = profile.name;
            person.picture = pictures.files[static_cast<std::size_t>(pictures.chosen)];
            person.character_name = Profiles::LoadCharacter(profile.Key()).name;
            // (LoadPictures' first is the default picture, which stands for the character shown.)
            person.character = pictures.chosen > 0 ? pictures.chosen - 1 : static_cast<int>(shown - ids.begin());
            person.current = static_cast<int>(index) == current;
            person.hidden = hidden[index];
            const auto out = Profiles::NotInGames(profiles, person.id);
            for (std::size_t other = 0; other < out.size(); ++other)
                if (out[other]) person.left_out.push_back(profiles[other].Key());
            people.push_back(std::move(person));
        }
        return people;
    };
    host.users.characters = [characters, index_of](const std::string& key) {
        std::vector<std::string> files;
        const int index = index_of(key);
        if (index >= 0) {
            files = Profiles::LoadPictures(Profiles::Read()[static_cast<std::size_t>(index)], characters).files;
            files.erase(files.begin());
        } else {
            for (const auto& id : Profiles::CharacterIds(characters)) files.push_back(Profiles::FolderOfCharacter(characters, id));
        }
        return files;
    };
    host.users.change = [characters, index_of, put_mii](const std::string& key, int character) {
        const int index = index_of(key);
        if (index < 0 || !Profiles::ChoosePicture(Profiles::Read()[static_cast<std::size_t>(index)], character + 1, characters)) return false;
        put_mii(key);
        return true;
    };
    host.users.rename = [index_of, put_mii](const std::string& key, const std::string& name, bool character) {
        using pe::ui::UserNamed;
        const int index = index_of(key);
        if (index < 0) return UserNamed::failed;
        auto result = UserNamed::saved;
        if (character) {
            auto own = Profiles::LoadCharacter(key);
            own.name = name;
            if (!Profiles::SaveCharacter(key, own)) return UserNamed::failed;
            const std::string wanted = Profiles::CleanName(name);
            if (Profiles::FitName(wanted) != wanted) result = UserNamed::cut;
        } else {
            auto list = Profiles::Read();
            const auto named = Profiles::SetName(list, static_cast<std::size_t>(index), name);
            if (named == Profiles::Named::empty) return UserNamed::empty;
            if (!Profiles::Write(list)) return UserNamed::failed;
            Service::Account::ProfileManager::AddedElsewhere();
            if (named == Profiles::Named::cut) result = UserNamed::cut;
            if (named == Profiles::Named::numbered) result = UserNamed::numbered;
        }
        put_mii(key);
        return result;
    };
    host.users.hide = [index_of](const std::string& key, bool hidden) {
        const int index = index_of(key);
        return index >= 0 && Profiles::SetHidden(Profiles::Read(), static_cast<std::size_t>(index), hidden);
    };
    // The page follows at once. The game's own list takes a user back at once, and leaves one out from its next start:
    // nobody goes while a game runs.
    host.users.leave_out = [index_of, put_mii](const std::string& key, const std::string& other, bool out) {
        const int owner = index_of(key), who = index_of(other);
        if (owner < 0 || who < 0 || !Profiles::SetNotInGames(Profiles::Read(), static_cast<std::size_t>(owner), static_cast<std::size_t>(who), out))
            return false;
        if (!out && owner == Profiles::CurrentIndex() && Service::Account::NotListed::Has(IdOf(other))) {
            Service::Account::NotListed::Show(IdOf(other));
            put_mii(key);
        }
        return true;
    };
    host.users.make = [characters, put_mii, log](int character, const std::string& typed) -> std::optional<std::string> {
        auto list = Profiles::Read();
        if (list.empty() || list.size() >= Profiles::kMax) return std::nullopt;
        const std::string name = Profiles::CleanName(Profiles::FitName(Profiles::CleanName(typed)));
        list.push_back(Profiles::Make(name.empty() ? Profiles::FreeName(list) : Profiles::UniqueName(list, name)));
        if (!Profiles::Write(list)) return std::nullopt;
        const auto& made = list.back();
        (void)Profiles::Seed(made);
        (void)Profiles::ChoosePicture(made, character + 1, characters);
        Service::Account::ProfileManager::AddedElsewhere();
        put_mii(made.Key());
        log("Added: " + made.name);
        return made.Key();
    };
    host.users.ask_name = [](const std::string& initial, bool character, const std::atomic<bool>& stop) -> std::optional<std::string> {
        TextRequest request;
        request.title = character ? u"The character's name" : u"User name";
        request.initial = Common::UTF8ToUTF16(initial.empty() && !character ? Profiles::FreeName(Profiles::Read()) : initial);
        request.max_length = Profiles::kNameBytes - 1;
        const TextAnswer answer = AskSystemKeyboard(request, stop);
        if (answer.outcome == TextOutcome::cancelled) return std::nullopt;
        if (answer.outcome == TextOutcome::accepted) return Common::UTF16ToUTF8(answer.text);
        throw std::runtime_error("The system keyboard is unavailable");
    };
    return host;
}

// The profile the mark starts on: the one playing where it can be chosen (not for one more player); else that of
// another signed-in PS5 user with a controller, in the players' order; else the first.
inline std::optional<Common::UUID> MarkFor(const std::vector<Profiles::Profile>& profiles, int current,
                                           const std::vector<Common::UUID>& taken, bool one_more,
                                           const std::vector<int>& other_users, const Settings::Json& settings) {
    const auto free = [&](const Profiles::Profile& profile) {
        return std::find(taken.begin(), taken.end(), Common::UUID{profile.id}) == taken.end();
    };
    const auto* const own = current >= 0 && current < static_cast<int>(profiles.size()) ? &profiles[static_cast<std::size_t>(current)] : nullptr;
    if (own && !one_more && free(*own)) return Common::UUID{own->id};
    for (const int user : other_users) {
        const std::string key = Profiles::SettingsValue(settings, ("/profiles/users/" + std::to_string(user)).c_str());
        const int index = Profiles::IndexOf(profiles, key);
        if (index >= 0 && free(profiles[static_cast<std::size_t>(index)]) && index != current)
            return Common::UUID{profiles[static_cast<std::size_t>(index)].id};
    }
    for (const auto& profile : profiles)
        if (free(profile) && (!one_more || &profile != own)) return Common::UUID{profile.id};
    return std::nullopt;
}

class PlayerSelectApplet final : public Core::Frontend::ProfileSelectApplet {
public:
    // other_users: the PS5 users of players 2 and on, those with a controller.
    PlayerSelectApplet(PlayerHost host, std::function<std::vector<int>()> other_users_)
        : other_users{std::move(other_users_)} {
        player_ask.SetHost(std::move(host));
        Service::AM::Frontend::ProfileSelect::asks_player = true;
    }
    ~PlayerSelectApplet() override {
        player_ask.Cancel();
        Service::AM::Frontend::ProfileSelect::asks_player = false;
    }

    void Close() const override { player_ask.Cancel(); }

    void SelectProfile(SelectProfileCallback callback, const Core::Frontend::ProfileSelectParameters& parameters) const override {
        using Service::AM::Frontend::UiMode;
        const auto profiles = Profiles::Read();
        const int current = Profiles::CurrentIndex();
        const auto& options = parameters.display_options;
        PlayerAsk::Request request;
        request.add = options.is_registration_permitted;
        request.skip = options.is_skip_enabled && options.show_skip_button;
        bool window = true;
        std::vector<Common::UUID> unmarked; // the mark does not start on them
        switch (parameters.mode) {
        case UiMode::UserSelector:
            for (const auto& id : parameters.invalid_uid_list)
                if (id.IsValid()) request.taken.push_back(id);
            request.everyone = true;
            if (current >= 0 && current < static_cast<int>(profiles.size())) {
                const auto out = Profiles::NotInGames(profiles, profiles[static_cast<std::size_t>(current)].Key());
                for (std::size_t index = 0; index < out.size(); ++index)
                    if (out[index]) unmarked.push_back(Common::UUID{profiles[index].id});
            }
            unmarked.insert(unmarked.end(), request.taken.begin(), request.taken.end());
            request.mark = MarkFor(profiles, current, unmarked, options.additional_select, other_users(),
                                   Settings::LoadWhole(SettingsFile()));
            break;
        case UiMode::UserCreator:
        case UiMode::UserCreatorForStarter:
            request.add = request.only_add = true;
            break;
        case UiMode::UserIconEditor:
            request.edit = parameters.invalid_uid_list[0]; // (the user it is about is given there)
            break;
        default:
            window = false; // an account of the console and the like
        }
        if (window && player_ask.Open(std::move(request), [callback](std::optional<Common::UUID> id) {
                if (id && id->IsValid()) {
                    Service::Account::NotListed::Show(*id);
                    Service::Mii::OwnMiis::Joined(ProfileMiis::CreateIdOf(id->uuid));
                    player_ask.Plays(*id);
                }
                Report("players", !id ? "EDEN_PLAYER_CHOICE cancelled" : id->IsValid() ? "EDEN_PLAYER_CHOICE chosen" :
                                                                                         "EDEN_PLAYER_CHOICE without a profile");
                callback(id);
            })) {
            Report("players", "EDEN_PLAYER_CHOICE open: the game asks who is playing");
            return;
        }
        // Nothing to show it with, or nobody to choose: the player who is playing, as before.
        const bool known = current >= 0 && current < static_cast<int>(profiles.size());
        Report("players", "EDEN_PLAYER_CHOICE not asked: the current profile");
        callback(known ? std::optional{Common::UUID{profiles[static_cast<std::size_t>(current)].id}} : std::nullopt);
    }

private:
    std::function<std::vector<int>()> other_users;
};
} // namespace Eden
