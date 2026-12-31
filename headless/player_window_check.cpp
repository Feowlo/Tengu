// SPDX-License-Identifier: GPL-3.0-or-later
// The profiles inside a game: their Miis (profile_miis.h), the "Who is playing?" window (player_window.h) and the
// pictures games are given. Run with the folder of the characters (art/characters).
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>
#include "core/hle/service/acc/default_profile_image.h"
#include "common/stb.h"
#include "core/hle/service/mii/types/char_info.h"
#include "player_start.h"
#include "player_window.h"

using namespace Eden;
namespace Mii = Service::Mii;
using namespace ps5::pad;

static std::string Folder(const char* name) {
    return (std::filesystem::temp_directory_path() / name).string();
}
static std::string Bytes(const std::string& file) {
    std::string bytes;
    (void)Settings::ReadFile(file, bytes);
    return bytes;
}
static std::unique_ptr<Mii::NintendoFigurineDatabase> Load(const std::string& file) {
    const std::string bytes = Bytes(file);
    assert(bytes.size() == sizeof(Mii::NintendoFigurineDatabase));
    auto database = std::make_unique<Mii::NintendoFigurineDatabase>();
    std::memcpy(static_cast<void*>(database.get()), bytes.data(), bytes.size());
    assert(database->CheckIntegrity().IsSuccess());
    return database;
}
static bool Same(const Mii::StoreData& a, const Mii::StoreData& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; }

static void Names() {
    using ProfileMiis::FitName;
    assert(FitName(u"Vesper") == u"Vesper" && FitName(u"  Ten Units!") == u"Ten Units!");
    assert(FitName(u"Captain Vesper") == u"Captain");       // whole words
    assert(FitName(u"Jo Bartholomeus") == u"Jo Barthol");   // the words that fit are too little
    assert(FitName(u"Bartholomeus") == u"Bartholome");
    assert(FitName(u"abcdefghi\U0001F600x") == u"abcdefghi");                 // a pair across the edge
    assert(FitName(u"abcdefgh\U0001F600xy") == u"abcdefgh\U0001F600");         // one before it stays whole
    assert(FitName(u"abcdefghie\u0301z") == u"abcdefghi");                     // a letter keeps its accent or goes
    assert(FitName(u"abcdefg\U0001F468\u200D\U0001F469zz") == u"abcdefg");     // a joined sign
    assert(FitName(std::u16string(30, u'\u0301')).size() == Mii::MaxNameSize); // nothing but marks
    for (std::size_t lead = 0; lead < 14; ++lead) {
        const std::u16string cut = FitName(std::u16string(lead, u'a') + u"\U0001F600\U0001F680\U0001F600\U0001F680\U0001F600\U0001F680");
        assert(!cut.empty() && cut.size() <= 10);
        for (std::size_t at = 0; at < cut.size(); ++at) {
            const bool high = cut[at] >= 0xD800 && cut[at] < 0xDC00, low = cut[at] >= 0xDC00 && cut[at] < 0xE000;
            assert(!high || (at + 1 < cut.size() && cut[at + 1] >= 0xDC00 && cut[at + 1] < 0xE000));
            assert(!low || (at > 0 && cut[at - 1] >= 0xD800 && cut[at - 1] < 0xDC00));
        }
    }
    assert(ProfileMiis::Utf16("\xC3\xA9\xE3\x81\x82\xF0\x9F\x98\x80") == u"\u00E9\u3042\U0001F600");
    assert(ProfileMiis::Utf16("a\xFF" "b\xE3\x81\n") == u"ab" && ProfileMiis::Utf16("\xED\xA0\x80").empty());
    const auto text = [](const Mii::Nickname& name) {
        assert(name.IsValid());
        std::u16string out;
        for (const char16_t unit : name.data)
            if (unit) out += unit;
        return out;
    };
    assert(text(ProfileMiis::NicknameOf("Nova", "Alex")) == u"Nova");
    assert(text(ProfileMiis::NicknameOf("", "Alex")) == u"Alex" && text(ProfileMiis::NicknameOf(" ", "")) == u"Player");
}

static void Looks(const std::string& characters) {
    std::string wrong;
    assert(ProfileMiis::ReadLook("{}", wrong));
    const auto look = ProfileMiis::ReadLook(R"({"gender": 1, "hair_type": 131, "eye_color": 99, "eyebrow_y": 3, "glasses_type": 19})", wrong);
    assert(look && look->GetGender() == Mii::Gender::Female && look->GetHairType() == Mii::HairType::Max &&
           static_cast<int>(look->GetEyeColor()) == 99 && look->GetEyebrowY() == 0 && look->GetGlassType() == Mii::GlassType::Max);
    for (const char* bad : {"", "[]", "nonsense", R"({"hair_type": 132})", R"({"hair_type": -1})", R"({"hair_type": 1.5})",
                            R"({"hair_type": "1"})", R"({"gender": 2})", R"({"eyebrow_y": 2})", R"({"eyebrow_y": 19})",
                            R"({"hat": 1})", R"({"height": 128})", R"({"favorite_color": 12})", R"({"eye_color": 4294967297})"}) {
        wrong.clear();
        assert(!ProfileMiis::ReadLook(bad, wrong) && !wrong.empty());
    }
    // Every field at both its ends is what the console takes.
    for (const auto& field : ProfileMiis::kLookFields)
        for (const int value : {field.least, field.most}) {
            assert(ProfileMiis::ReadLook("{\"" + std::string(field.name) + "\":" + std::to_string(value) + "}", wrong));
            assert(!ProfileMiis::ReadLook("{\"" + std::string(field.name) + "\":" + std::to_string(field.most + 1) + "}", wrong));
        }
    // Our characters: a look and a picture each, and no two the same.
    std::vector<std::string> seen;
    const auto ids = Profiles::CharacterIds(characters);
    assert(ids.size() >= 2);
    for (const auto& id : ids) {
        const auto ours = ProfileMiis::ReadLook(Bytes(characters + "/" + id + "/mii.json"), wrong);
        if (!ours) std::printf("%s: %s\n", id.c_str(), wrong.c_str());
        assert(ours);
        Mii::CharInfo shown;
        shown.SetFromStoreData(ProfileMiis::MiiOf({1}, *ours, ProfileMiis::NicknameOf("Name", "")));
        assert(shown.Verify() == Mii::ValidationResult::NoErrors);
        const std::string picture = Bytes(characters + "/" + id + "/profile.jpg");
        std::vector<u8> image(picture.begin(), picture.end()), as_it_was = image;
        assert(Service::Account::FitProfileImage(image) && image == as_it_was);
    }
}

static Mii::StoreData Somebody(char16_t letter) {
    Mii::StoreData mii;
    mii.BuildRandom(Mii::Age::All, Mii::Gender::All, Mii::Race::All);
    mii.SetNickname({letter});
    mii.SetChecksum();
    return mii;
}

static void Database() {
    const std::string folder = Folder("eden-miis-check"), file = folder + "/save/MiiDatabase.dat";
    std::filesystem::remove_all(folder);
    Mii::StoreData look;
    look.BuildBase(Mii::Gender::Male);
    const auto name = ProfileMiis::NicknameOf("Nova", "");
    const auto a = ProfileMiis::MiiOf({1, 2, 3}, look, name), b = ProfileMiis::MiiOf({4, 5, 6}, look, name);
    assert(a.GetCreateId() == ProfileMiis::CreateIdOf({1, 2, 3}) && !(a.GetCreateId() == b.GetCreateId()));

    // None yet: made. The same again: nothing is written.
    auto done = ProfileMiis::Update({a, b}, file);
    assert(done.written && done.added == 2 && done.changed == 0);
    assert(Load(file)->GetDatabaseLength() == 2);
    done = ProfileMiis::Update({a, b}, file);
    assert(!done.written && !done.failed && done.added == 0 && done.changed == 0);

    // One with a player's own Miis: they stay, byte for byte and in their order, behind the profiles'.
    auto database = std::make_unique<Mii::NintendoFigurineDatabase>();
    database->CleanDatabase();
    std::vector<Mii::StoreData> own;
    for (char16_t letter = u'a'; letter < u'f'; ++letter) own.push_back(Somebody(letter)), database->Add(own.back());
    assert(Settings::WriteFile(file, {reinterpret_cast<const char*>(database.get()), sizeof(*database)}));
    const auto check = [&](const std::vector<Mii::StoreData>& first) {
        const auto now = Load(file);
        assert(now->GetDatabaseLength() == first.size() + own.size());
        for (std::size_t at = 0; at < first.size(); ++at) assert(Same(now->Get(at), first[at]));
        for (std::size_t at = 0; at < own.size(); ++at) assert(Same(now->Get(first.size() + at), own[at]));
    };
    done = ProfileMiis::Update({a, b}, file);
    assert(done.added == 2 && done.written);
    check({a, b});
    // One left out: only that one goes. Then it is back.
    done = ProfileMiis::Update({b}, file, {a.GetCreateId()});
    assert(done.written);
    check({b});
    assert(ProfileMiis::Update({a, b}, file).added == 1);
    check({a, b});
    // Another player first, with a new look and name: the ID stays.
    auto changed = look;
    changed.SetHairColor(static_cast<Mii::CommonColor>(15));
    const auto b2 = ProfileMiis::MiiOf({4, 5, 6}, changed, ProfileMiis::NicknameOf("Kit", ""));
    done = ProfileMiis::Update({b2, a}, file);
    assert(done.added == 0 && done.changed == 1 && b2.GetCreateId() == b.GetCreateId());
    check({b2, a});

    // Full: what is there stays; a profile that is in it is still updated.
    while (!database->IsFull()) own.push_back(Somebody(u'z')), database->Add(own.back());
    assert(Settings::WriteFile(file, {reinterpret_cast<const char*>(database.get()), sizeof(*database)}));
    const std::string full = Bytes(file);
    done = ProfileMiis::Update({a, b}, file);
    assert(done.no_room == 2 && !done.written && Bytes(file) == full);

    // One that cannot be read is left alone.
    std::string broken = full;
    broken[100] ^= 1;
    assert(Settings::WriteFile(file, broken));
    done = ProfileMiis::Update({a}, file);
    assert(done.unreadable && !done.written && Bytes(file) == broken);
    assert(Settings::WriteFile(file, "short"));
    assert(ProfileMiis::Update({a}, file).unreadable && Bytes(file) == "short");
    std::filesystem::remove_all(folder);

    // What the editor gives out: each player's own once, the one who joined last first.
    using Mii::OwnMiis;
    OwnMiis::Begin(a.GetCreateId());
    OwnMiis::Joined(b.GetCreateId());
    OwnMiis::Joined(b.GetCreateId());
    assert(OwnMiis::Take() == b.GetCreateId() && OwnMiis::Take() == a.GetCreateId() && !OwnMiis::Take());
    OwnMiis::Joined(b.GetCreateId());
    assert(!OwnMiis::Take());
    assert(!OwnMiis::TakeFileChanged());
    OwnMiis::FileChanged();
    assert(OwnMiis::TakeFileChanged() && !OwnMiis::TakeFileChanged());
}

static Common::UUID Id(u8 number) {
    Common::UUID id{};
    id.uuid[0] = number;
    return id;
}

using pe::ui::UserPage;
using pe::ui::UserResult;
using Kind = UserPage::Item::Kind;

struct Fake {
    std::vector<pe::ui::UserPerson> people;
    std::vector<std::string> characters{"1", "2", "3", "4", "5"};
    int shows = 0, changes = 0;
    std::optional<std::string> typed;
    std::string made, before;
    bool answered = false;
    std::optional<Common::UUID> answer;
    PlayerAsk ask;

    // Whom `people` says is playing is people[0].
    explicit Fake(int count) {
        for (int i = 1; i <= count; ++i) {
            auto& person = people.emplace_back();
            person.id = KeyOf(Id(static_cast<u8>(i)));
            person.name = "P" + std::to_string(i);
            person.current = i == 1;
        }
        PlayerHost host;
        host.users.people = [this] { return people; };
        host.users.characters = [this](const std::string&) { return characters; };
        host.users.change = [this](const std::string& id, int character) {
            ++changes;
            Of(id).character = character;
            return true;
        };
        host.users.rename = [this](const std::string& id, const std::string& name, bool character) {
            ++changes;
            (character ? Of(id).character_name : Of(id).name) = name;
            return name.empty() ? pe::ui::UserNamed::empty : pe::ui::UserNamed::saved;
        };
        host.users.hide = [this](const std::string& id, bool hidden) {
            ++changes;
            Of(id).hidden = hidden;
            return true;
        };
        host.users.leave_out = [this](const std::string& id, const std::string& other, bool out) {
            ++changes;
            std::erase(Of(id).left_out, other);
            if (out) Of(id).left_out.push_back(other);
            return true;
        };
        host.users.remove = [this](const std::string& id) {
            std::erase_if(people, [&](const auto& person) { return person.id == id; });
            return true;
        };
        host.users.make = [this](int character, const std::string& name) -> std::optional<std::string> {
            made = name;
            auto& person = people.emplace_back();
            person.id = KeyOf(Id(99));
            person.name = name;
            person.character = character;
            return person.id;
        };
        host.users.ask_name = [this](const std::string& initial, bool, const std::atomic<bool>&) {
            before = initial;
            return typed;
        };
        host.can_show = [] { return true; };
        host.show = [this](const UserPage&) { ++shows; };
        host.shown = [] { return true; };
        ask.SetHost(std::move(host));
        ask.Serve(true);
        ask.Plays(Id(1));
    }
    pe::ui::UserPerson& Of(const std::string& id) {
        return *std::find_if(people.begin(), people.end(), [&](const auto& person) { return person.id == id; });
    }
    const UserPage& page() const { return ask.Page(); }
    // The row as text: a user's name, + for "Add user", ? for "Show hidden users", the mark before it.
    std::string Row() const {
        std::string row;
        for (std::size_t i = 0; i < page().items().size(); ++i) {
            const auto& item = page().items()[i];
            row += static_cast<int>(i) == page().cursor() ? ">" : " ";
            row += item.kind == Kind::add ? "+" : item.kind == Kind::show_hidden ? "?" : item.kind == Kind::character ? "c" :
                   page().people()[static_cast<std::size_t>(item.index)].name;
        }
        return row;
    }
    bool Open(PlayerAsk::Request request) {
        answered = false;
        answer.reset();
        const bool open = ask.Open(std::move(request), [this](std::optional<Common::UUID> id) { answered = true, answer = id; });
        assert(open == ask.IsOpen() && !answered);
        ask.Step(0);
        return open;
    }
    void Press(u32 button) { ask.Step(button), ask.Step(button), ask.Step(0); } // (held: it counts once)
    void Wait() {
        for (int i = 0; i < 2000 && page().typing(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
            ask.Step(0);
        }
        assert(!page().typing());
        ask.Step(0); // (every button is seen up again)
    }
};

static void Window() {
    using Page = UserPage::Page;
    for (int number : {1, 99}) assert(IdOf(KeyOf(Id(static_cast<u8>(number)))) == Id(static_cast<u8>(number)));
    {   // One user, and nobody is to be added: Cross takes it. What was held when it opened does not count.
        Fake f(1);
        PlayerAsk::Request request;
        request.add = false;
        assert(f.ask.Open(request, [&](std::optional<Common::UUID> id) { f.answered = true, f.answer = id; }));
        f.ask.Step(kButtonCross);
        f.ask.Step(kButtonCross);
        assert(!f.answered && f.Row() == ">P1");
        f.ask.Step(0);
        f.Press(kButtonCross);
        assert(f.answered && f.answer == Id(1) && !f.ask.IsOpen());
    }
    {   // Four, one taken already: the mark, moving it (which changes nothing), choosing, cancelling.
        Fake f(4);
        PlayerAsk::Request request;
        request.taken = {Id(1)};
        request.mark = Id(3);
        assert(f.Open(request) && f.Row() == " P2>P3 P4 +");
        f.Press(kButtonLeft), f.Press(kButtonLeft); // (the row ends there)
        assert(f.Row() == ">P2 P3 P4 +");
        f.Press(kButtonRight), f.Press(kButtonRight), f.Press(kButtonRight), f.Press(kButtonRight);
        assert(f.Row() == " P2 P3 P4>+" && f.changes == 0 && !f.answered);
        f.Press(kButtonLeft);
        const int shows = f.shows;
        f.ask.Step(0), f.ask.Step(0);
        assert(f.shows == shows); // nothing new: nothing is drawn
        f.Press(kButtonSquare);   // the game offers no going on without a user
        assert(!f.answered);
        f.Press(kButtonCross);
        assert(f.answer == Id(4));
        assert(f.Open(request));
        f.Press(kButtonCircle);
        assert(f.answered && !f.answer);
        request.skip = true;
        assert(f.Open(request));
        f.Press(kButtonSquare);
        assert(f.answered && f.answer && f.answer->IsInvalid());
        assert(f.Open(request));
        f.ask.Cancel(); // by the game
        assert(f.answered && !f.answer && !f.ask.IsOpen());
        assert(f.Open(request));
        f.ask.Serve(false); // the game ends: no answer
        assert(!f.answered && !f.ask.IsOpen());
        f.ask.Step(kButtonCross);
        assert(!f.answered && !f.ask.Open(request, [](auto) { assert(false); }));
    }
    {   // A user's page: another character, a name, the character's name; the mark alone changes nothing.
        Fake f(2);
        assert(f.Open({}));
        f.Press(kButtonRight), f.Press(kButtonTriangle);
        assert(f.page().page() == Page::user);
        f.Press(kButtonDown), f.Press(kButtonCross);
        assert(f.page().page() == Page::characters && f.Row() == ">c c c c c");
        f.Press(kButtonRight), f.Press(kButtonCircle);
        assert(f.page().page() == Page::user && f.page().cursor() == 1 && f.changes == 0);
        f.Press(kButtonCross), f.Press(kButtonRight), f.Press(kButtonCross);
        assert(f.changes == 1 && f.people[1].character == 1 && f.page().page() == Page::user);
        f.typed = "Sam";
        f.Press(kButtonUp), f.Press(kButtonCross);
        f.Wait();
        assert(f.before == "P2" && f.people[1].name == "Sam" && f.changes == 2);
        f.typed.reset(); // the keyboard left: nothing changes
        f.Press(kButtonDown), f.Press(kButtonDown), f.Press(kButtonCross);
        f.Wait();
        assert(f.changes == 2 && f.page().page() == Page::user);
        f.typed = "Nox";
        f.Press(kButtonCross);
        f.Wait();
        assert(f.people[1].character_name == "Nox" && f.people[1].name == "Sam");
        for (int i = 0; i < 6; ++i) f.Press(kButtonDown);
        assert(f.page().cursor() == 4); // deleting is not offered here
        f.Press(kButtonCircle);
        assert(f.page().page() == Page::users && f.Row() == " P1>Sam +");
        f.Press(kButtonCross);
        assert(f.answer == Id(2));
        PlayerAsk::Request edit;
        edit.edit = Id(1);
        assert(f.Open(edit) && f.page().page() == Page::characters);
        f.Press(kButtonCross);
        assert(f.answer == Id(1));
    }
    {   // A new user: a character, a name, and chosen at once. The keyboard left: back to the characters.
        Fake f(1);
        assert(f.Open({}));
        f.Press(kButtonRight);
        assert(f.Row() == " P1>+");
        f.Press(kButtonTriangle); // not on that one
        assert(f.page().page() == Page::users);
        f.Press(kButtonCross), f.Press(kButtonRight), f.Press(kButtonCross);
        f.Wait();
        assert(!f.answered && f.page().page() == Page::new_character && f.people.size() == 1);
        f.typed = "Kit";
        f.Press(kButtonCross);
        f.Wait();
        assert(f.answered && f.answer == Id(99) && f.made == "Kit" && f.people[1].character == 1);
        PlayerAsk::Request only;
        only.only_add = true;
        assert(f.Open(only) && f.page().page() == Page::new_character);
        f.Press(kButtonCircle);
        assert(f.answered && !f.answer);
    }
    {   // Eight: no more. All taken and none to add: the page does not open.
        Fake f(8);
        assert(f.Open({}) && f.page().items().size() == 8);
        f.Press(kButtonCircle);
        PlayerAsk::Request request;
        for (const auto& person : f.people) request.taken.push_back(IdOf(person.id));
        assert(!f.Open(request));
        request = {};
        request.only_add = true;
        assert(!f.Open(request));
    }
    {   // Hidden: not in the row until asked for, but in a game's question after the others; whoever plays always shows.
        Fake f(4);
        f.people[0].hidden = f.people[1].hidden = true;
        assert(f.Open({}) && f.Row() == ">P1 P3 P4 + ?");
        for (int i = 0; i < 4; ++i) f.Press(kButtonRight);
        f.Press(kButtonCross);
        assert(!f.answered && f.Row() == " P1 P3 P4>P2 +");
        f.Press(kButtonCross);
        assert(f.answer == Id(2));
        PlayerAsk::Request game;
        game.everyone = true;
        game.taken = {Id(1)};
        assert(f.Open(game) && f.Row() == ">P3 P4 P2 +");
        f.Press(kButtonCircle);
        // The last one that is not hidden stays.
        f.people[3].hidden = true;
        assert(f.Open({}) && f.Row() == ">P1 P3 + ?");
        f.Press(kButtonRight), f.Press(kButtonTriangle);
        f.Press(kButtonDown), f.Press(kButtonDown), f.Press(kButtonDown), f.Press(kButtonCross);
        assert(!f.people[2].hidden && f.changes == 0 && f.page().message());
        f.Press(kButtonCircle), f.Press(kButtonLeft), f.Press(kButtonTriangle);
        f.Press(kButtonDown), f.Press(kButtonDown), f.Press(kButtonDown), f.Press(kButtonCross);
        assert(!f.people[0].hidden && f.changes == 1);
        f.Press(kButtonCross); // the one who plays may be hidden
        assert(f.people[0].hidden);
        f.Press(kButtonCircle);
        assert(f.Row() == ">P1 P3 + ?");
    }
    {   // "Not in my games": every other user with a switch; a game is not offered them, unless they play or are asked for elsewhere.
        Fake f(4);
        f.people[1].hidden = true;
        PlayerAsk::Request game;
        game.everyone = true;
        assert(f.Open(game) && f.Row() == ">P1 P3 P4 P2 +"); // (nobody is left out by default)
        f.Press(kButtonTriangle);
        for (int i = 0; i < 4; ++i) f.Press(kButtonDown);
        f.Press(kButtonCross);
        assert(f.page().page() == Page::others && f.page().cursor() == 0 && f.changes == 0);
        for (int i = 0; i < 6; ++i) f.Press(kButtonDown);
        assert(f.page().cursor() == 2 && f.changes == 0); // three others, never oneself; moving changes nothing
        f.Press(kButtonUp), f.Press(kButtonCross);        // P3
        assert(f.changes == 1 && f.people[0].left_out == std::vector<std::string>{KeyOf(Id(3))} && f.page().message());
        f.Press(kButtonCircle);
        assert(f.page().page() == Page::user && f.page().cursor() == 4);
        f.Press(kButtonCircle);
        assert(f.Row() == ">P1 P4 P2 +");
        f.Press(kButtonCircle);
        // The other places have everybody: the launcher's picker, and Touchpad + Triangle.
        assert(f.Open({}) && f.Row() == ">P1 P3 P4 + ?");
        f.Press(kButtonCircle);
        // Somebody else's list does not count in P1's game, and the one who plays is there whatever a file says.
        f.people[3].left_out = {KeyOf(Id(2))};
        f.people[0].left_out.push_back(KeyOf(Id(1)));
        assert(f.Open(game) && f.Row() == ">P1 P4 P2 +");
        f.Press(kButtonCircle);
        // Joined already: stays. Without that one, and nobody left to choose or add: the left-out ones, not a dead end.
        f.ask.Plays(Id(3));
        assert(f.Open(game) && f.Row() == ">P1 P3 P4 P2 +");
        f.Press(kButtonCircle);
        f.ask.Serve(false), f.ask.Serve(true);
        game.add = false;
        game.taken = {Id(1), Id(2), Id(4)};
        assert(f.Open(game) && f.Row() == ">P3");
        f.Press(kButtonCircle);
        // Offered again.
        f.people[0].left_out = {KeyOf(Id(3))};
        assert(f.Open({}));
        f.Press(kButtonTriangle);
        for (int i = 0; i < 4; ++i) f.Press(kButtonDown);
        f.Press(kButtonCross), f.Press(kButtonDown), f.Press(kButtonCross);
        assert(f.people[0].left_out.empty() && !f.page().message());
    }
    {   // Touchpad + Triangle in a game: who plays, and another user only after a question.
        Fake f(3);
        f.ask.Plays(Id(3)), f.ask.Plays(Id(3));
        PlayerAsk::Request request;
        request.running = true;
        assert(f.Open(request));
        assert(f.page().people()[0].player == 1 && f.page().people()[1].player == 0 && f.page().people()[2].player == 2);
        f.Press(kButtonCross); // already playing: nothing to do
        assert(f.answered && !f.answer);
        assert(f.Open(request));
        f.Press(kButtonRight), f.Press(kButtonCross);
        assert(!f.answered && f.page().page() == Page::restart);
        f.Press(kButtonCross); // "Keep playing" has the mark
        assert(!f.answered && f.page().page() == Page::users && f.Row() == " P1>P2 P3 +");
        f.typed = "Kit";
        f.Press(kButtonRight), f.Press(kButtonRight), f.Press(kButtonCross), f.Press(kButtonCross);
        f.Wait();
        assert(!f.answered && f.Row() == " P1 P2 P3>Kit" + std::string{" +"} && f.page().message());
        f.Press(kButtonCross), f.Press(kButtonRight), f.Press(kButtonCross);
        assert(f.answer == Id(99));
    }
    {   // Settings > Users (the launcher's own use of the page): Cross opens a user, who can be deleted, asked twice.
        Fake f(2);
        pe::ui::UserHost host;
        host.people = [&] { return f.people; };
        host.characters = [&](const std::string&) { return f.characters; };
        host.remove = [&](const std::string& id) { return std::erase_if(f.people, [&](const auto& p) { return p.id == id; }) == 1; };
        UserPage page;
        pe::ui::UserRequest request;
        request.manage = true;
        assert(page.open(host, request));
        using pe::ui::UserKey;
        assert(page.press(UserKey::cross).what == UserResult::What::opened && page.page() == Page::user);
        for (int i = 0; i < 6; ++i) page.press(UserKey::down);
        assert(page.cursor() == 3); // not whoever is playing
        page.press(UserKey::circle), page.press(UserKey::right), page.press(UserKey::cross);
        for (int i = 0; i < 6; ++i) page.press(UserKey::down);
        page.press(UserKey::cross);
        assert(page.cursor() == 4 && f.people.size() == 2);
        page.press(UserKey::up), page.press(UserKey::down), page.press(UserKey::cross); // moved away: asked again
        assert(f.people.size() == 2);
        assert(page.press(UserKey::cross).what == UserResult::What::changed && f.people.size() == 1 && page.page() == Page::users);
        assert(page.press(UserKey::circle).what == UserResult::What::cancelled && !page.is_open());
    }
}

// What the game's own list has: all but those left out, without gaps, and they come back while it runs.
static void Listed() {
    using namespace Service::Account;
    UserIDArray all{};
    for (int i = 0; i < 4; ++i) all[static_cast<std::size_t>(i)] = Id(static_cast<u8>(i + 1));
    NotListed::Begin({});
    assert(ListedUsers(all) == all && CountUsers(all) == 4);
    NotListed::Begin({Id(2), Id(3), Id(77)});
    auto some = ListedUsers(all);
    assert(CountUsers(some) == 2 && some[0] == Id(1) && some[1] == Id(4) && some[2].IsInvalid());
    NotListed::Show(Id(3));
    some = ListedUsers(all);
    assert(CountUsers(some) == 3 && some[1] == Id(3) && some[2] == Id(4));
    NotListed::Begin({});
}

static void Marks() {
    std::vector<Profiles::Profile> four(4);
    for (std::size_t i = 0; i < four.size(); ++i) four[i].id = Id(static_cast<u8>(i + 1)).uuid;
    Settings::Json settings;
    settings["profiles"]["users"] = {{"7", four[2].Key()}, {"9", four[0].Key()}};
    assert(MarkFor(four, 0, {}, false, {7}, settings) == Id(1));
    assert(MarkFor(four, 0, {Id(1)}, false, {7}, settings) == Id(3)); // player 2's PS5 user has profile 3
    assert(MarkFor(four, 0, {}, true, {9, 7}, settings) == Id(3));
    assert(MarkFor(four, 0, {Id(1)}, false, {5}, settings) == Id(2)); // not known: the first
    assert(MarkFor(four, 0, {Id(1), Id(2), Id(3)}, false, {7}, settings) == Id(4));
    assert(!MarkFor(four, 0, {Id(1), Id(2), Id(3), Id(4)}, false, {7}, settings));
}

// The real files: two profiles, a picture for the one who does not play, a third made in the game.
static void Files(const std::string& characters) {
    const std::string folder = Folder("eden-window-check");
    std::filesystem::remove_all(folder);
    const std::string profiles = folder + "/profiles.dat", settings = folder + "/settings.json", file = folder + "/MiiDatabase.dat";
    std::filesystem::create_directories(folder);
    std::vector<Profiles::Profile> two{Profiles::Make("Alex"), Profiles::Make("Sam")};
    assert(Profiles::Write(two, profiles) && Profiles::Choose(two[0], 1, settings));
    assert(Profiles::ShownCharacter(two[1], characters, profiles, settings) == "vesper");
    const auto ids = Profiles::CharacterIds(characters);
    assert(ids[1] == "emo" && Profiles::ChoosePicture(two[1], 2, characters, profiles, settings));
    assert(Profiles::ShownCharacter(two[1], characters, profiles, settings) == "emo");
    assert(Profiles::ShownCharacter(two[0], characters, profiles, settings) == "vesper");
    assert(Profiles::SaveCharacter(two[1].Key(), {"", "Captain Midnight"}, settings));
    std::string said;
    const auto report = [&](const std::string& line) { said += line; };
    assert(ProfileMiis::PutAll({two, 1}, characters, report, settings, profiles, file));
    const auto database = Load(file);
    assert(database->GetDatabaseLength() == 2);
    const auto sam = database->Get(0), alex = database->Get(1);
    std::string wrong;
    const auto emo = ProfileMiis::ReadLook(Bytes(characters + "/emo/mii.json"), wrong);
    assert(sam.GetNickname().data[7] == 0 && sam.GetNickname().data[0] == u'C' && alex.GetNickname().data[0] == u'A');
    assert(sam.GetHairColor() == emo->GetHairColor() && sam.GetEyeColor() == emo->GetEyeColor() && sam.GetHairType() == emo->GetHairType());
    assert(alex.GetHairColor() != sam.GetHairColor());
    // Alex is not in Sam's games: their Mii is not either, and is as it was in the next game that has them.
    using Service::Account::NotListed;
    NotListed::Begin({Common::UUID{two[0].id}});
    assert(ProfileMiis::PutAll({two, 1}, characters, report, settings, profiles, file));
    assert(Load(file)->GetDatabaseLength() == 1 && Same(Load(file)->Get(0), sam));
    NotListed::Begin({});
    assert(ProfileMiis::PutAll({two, 0}, characters, report, settings, profiles, file));
    assert(Load(file)->GetDatabaseLength() == 2 && Same(Load(file)->Get(0), alex) && Same(Load(file)->Get(1), sam));
    std::filesystem::remove_all(folder);
}

static void Pictures() {
    using Service::Account::FitProfileImage;
    std::vector<u8> none{1, 2, 3};
    std::vector<u8> empty;
    assert(!FitProfileImage(none) && !FitProfileImage(empty));
    // One of noise, too large for what a game keeps: made smaller, never cut short.
    std::vector<u8> noise(512 * 512 * 3);
    unsigned state = 1;
    for (auto& byte : noise) byte = static_cast<u8>((state = state * 1103515245u + 12345u) >> 16);
    for (const int side : {256, 512}) {
        std::vector<u8> image;
        stbi_write_jpg_to_func([](void* to, void* data, int size) {
            static_cast<std::vector<u8>*>(to)->insert(static_cast<std::vector<u8>*>(to)->end(), static_cast<u8*>(data), static_cast<u8*>(data) + size);
        }, &image, side, side, 3, noise.data(), 100);
        assert(side == 512 || image.size() > 0x20000);
        assert(FitProfileImage(image) && image.size() <= 0x20000 && image[image.size() - 2] == 0xFF && image.back() == 0xD9);
        int width = 0, height = 0, channels = 0;
        assert(stbi_info_from_memory(image.data(), static_cast<int>(image.size()), &width, &height, &channels) && width == 256 && height == 256);
    }
}

// Asked before the launcher or a tile's game: when, the answer kept over the app's own restarts, and the app's settings.
static void Starts() {
    const std::string folder = Folder("eden-start-check");
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    const std::string profiles = folder + "/profiles.dat", settings = folder + "/settings.json", note = folder + "/note.txt";
    using PlayerStart::Ask;
    Settings::AppWide app = Settings::LoadAppWide(settings);
    const PlayerStart::Start open{.first = true}, tile{.first = true, .tile = true};
    // On until somebody switches them off, and never with one user to choose from.
    assert(app.ask_app && app.ask_tile);
    assert(PlayerStart::Wanted(open, app, 2) == Ask::app && PlayerStart::Wanted(tile, app, 2) == Ask::tile);
    assert(PlayerStart::Wanted(open, app, 1) == Ask::no && PlayerStart::Wanted(tile, app, 1) == Ask::no);
    assert(PlayerStart::ToChooseFrom({false, true, true}) == 1 && PlayerStart::ToChooseFrom({false, false}) == 2);
    app.ask_app = false;
    assert(PlayerStart::Wanted(open, app, 2) == Ask::no && PlayerStart::Wanted(tile, app, 2) == Ask::tile);
    app.ask_app = true;
    assert(PlayerStart::Wanted({.first = false}, app, 2) == Ask::no);
    assert(PlayerStart::Wanted({.first = true, .carries_on = true}, app, 2) == Ask::no);
    assert(PlayerStart::Wanted({.first = true, .other_game = true}, app, 2) == Ask::no);
    setenv("EDEN_PLAYER_SCREEN", "0", 1);
    assert(PlayerStart::Wanted(open, app, 2) == Ask::no && PlayerStart::Wanted(tile, app, 2) == Ask::no && !PlayerAsk::Enabled());
    unsetenv("EDEN_PLAYER_SCREEN");
    app.ask_app = app.ask_tile = false; // (switched off: has to last)

    // One for the app: it stays when another profile's settings are written.
    std::vector<Profiles::Profile> two{Profiles::Make("Alex"), Profiles::Make("Sam")};
    assert(Profiles::Write(two, profiles) && Profiles::Choose(two[0], 1, settings));
    Settings::Json old = Settings::Load(settings);
    assert(Settings::SaveAppWide(app, settings));
    assert(Settings::Write(old, settings) && !Settings::LoadAppWide(settings).ask_app);  // (read before it was changed)
    assert(Profiles::Choose(two[1], -1, settings));
    Settings::Json own = Settings::Load(settings);
    own["interface"]["x"] = 1;
    assert(Settings::Write(own, settings) && !Settings::LoadAppWide(settings).ask_tile);
    assert(!Settings::LoadWhole(settings)["profile_settings"][two[1].Key()].contains("app"));

    // The PS5 user's own profile comes back, unless somebody else said they play this time.
    assert(Profiles::Resolve(1, profiles, settings).current == 0);
    assert(Profiles::Choose(two[1], -1, settings));
    Profiles::SetChosenNow(two[1].Key());
    assert(Profiles::Resolve(1, profiles, settings).current == 1 && Profiles::Resolve(1, profiles, settings).current == 1);
    assert(Profiles::Choose(two[0], 1, settings) && Profiles::Resolve(1, profiles, settings).current == 0); // (in the menu)
    assert(std::string{Profiles::chosen_now.data()} == two[0].Key());
    Profiles::SetChosenNow("");
    // The note of a restart (src/lifecycle.c writes it).
    const auto written = [&](const std::string& text) { assert(Settings::WriteFile(note, text)); };
    written("1000 " + two[1].Key() + "\n");
    assert(PlayerStart::TakeNote(note, 1100) == two[1].Key() && !std::filesystem::exists(note));
    assert(PlayerStart::TakeNote(note, 1100).empty());
    for (const std::string& bad : {"1000 " + two[1].Key() + "\n", std::string{"2000 abc\n"}, std::string{}, two[1].Key()}) {
        written(bad);
        assert(PlayerStart::TakeNote(note, 2000).empty() && !std::filesystem::exists(note));
    }

    // The home screen's picture: it stays while others play, until somebody chooses another.
    Settings::AppWide home;
    assert(Settings::HomePicture(home, "a", false) == "a" && Settings::HomePicture(home, "b", false) == "a");
    assert(Settings::HomePicture(home, "b", true) == "b" && Settings::HomePicture(home, "a", false) == "b");
    // A look's picture of an earlier version gives way to the App background.
    home.home_picture = "look-emo-studs";
    assert(Settings::HomePicture(home, "a", false) == "a");
    // An earlier version could let the picture follow the player: read without error, the rest kept.
    {
        const std::string earlier = folder + "/earlier.json";
        assert(Settings::WriteFile(earlier, "{\"version\":1,\"app\":{\"ask_player\":{\"at_start\":false,\"from_tile\":false},"
                                            "\"home_picture\":{\"follows_player\":true,\"id\":\"low-tide-island\"}}}"));
        // (Its two questions were off for everyone, chosen or not: not read.)
        Settings::AppWide kept = Settings::LoadAppWide(earlier);
        assert(kept.ask_tile && kept.ask_app && kept.home_picture == "low-tide-island");
        kept.ask_tile = false;
        assert(Settings::SaveAppWide(kept, earlier) && !Settings::LoadAppWide(earlier).ask_tile && Settings::LoadAppWide(earlier).ask_app);
    }
    // Hidden from the picker: a file without it hides nobody; the last one that shows stays; the first shows when only
    // hidden ones are left.
    {
        std::vector<Profiles::Profile> three{Profiles::Make("Alex"), Profiles::Make("Sam"), Profiles::Make("Kit")};
        assert(Settings::WriteFile(settings, "{\"version\": 1, \"profiles\": {\"current\": \"" + three[0].Key() + "\"}}"));
        const auto hidden = [&] { return Profiles::Hidden(three, settings); };
        assert(hidden() == std::vector<bool>({false, false, false}));
        assert(Profiles::SetHidden(three, 0, true, settings) && hidden() == std::vector<bool>({true, false, false})); // (who plays)
        assert(Profiles::SettingsValue(Settings::LoadWhole(settings), "/profiles/current") == three[0].Key());
        assert(Profiles::Choose(three[2], 1, settings) && hidden()[0]); // one list for everybody
        assert(Profiles::SetHidden(three, 1, true, settings) && !Profiles::SetHidden(three, 2, true, settings));
        assert(hidden() == std::vector<bool>({true, true, false}));
        three.pop_back();
        assert(hidden() == std::vector<bool>({false, true}));
        assert(Profiles::SetHidden(three, 1, false, settings) && hidden() == std::vector<bool>({false, false}));
        assert(!Profiles::SetHidden(three, 5, true, settings));
        std::filesystem::remove_all(folder);
    }

    Fake f(1);  // no way back when the app opens
    PlayerAsk::Request request;
    request.must = true;
    assert(f.Open(request));
    f.Press(kButtonCircle);
    assert(!f.answered && f.ask.IsOpen());
    f.Press(kButtonTriangle), f.Press(kButtonCircle), f.Press(kButtonCross);
    assert(f.answer == Id(1));
}

int main(int argc, char** argv) {
    assert(argc == 2);
    Names();
    Looks(argv[1]);
    Database();
    Window();
    Listed();
    Marks();
    Files(argv[1]);
    Pictures();
    Starts();
    std::puts("Players in games: Mii names cut whole, looks in the console's ranges, the Mii database's other entries untouched, "
              "the users' page with 1 to 8 users, cancelled, a new user, a user's own page, hidden ones, over a running game, the pictures, and who plays from the start PASS");
    return 0;
}
