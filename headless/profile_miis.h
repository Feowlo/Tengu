// SPDX-License-Identifier: GPL-3.0-or-later
// Each profile's own Mii, for the games that take their players' Miis from the console: it looks like the
// character the profile's player chose and has the name they gave it (else the profile's name).
//
// The look is a small file beside the character's picture, art/characters/<id>/mii.json: numbers only, in the
// ranges the console's Mii data has (kLookFields). A character without one, or with one that is not valid, gets a
// plain Mii.
//
// The Miis go into the console's own database (nand/system/save/8000000000000030/MiiDatabase.dat), which every
// profile shares, as on a Switch: a game shows the Miis of all players in it. A profile's Mii keeps one ID, made
// from the profile's, so a game that remembers it finds it again after its look or name changed. The ones of the
// profiles come first, that of the profile playing before the others. Every other Mii stays as it is, byte for byte
// and in its order; a database that is full or cannot be read is left alone.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>
#include "core/hle/service/acc/listed_users.h"
#include "core/hle/service/mii/mii_database.h"
#include "core/hle/service/mii/own_miis.h"
#include "profiles.h"
#include "settings_store.h"
#include "storage_paths.h"

namespace Eden::ProfileMiis {
namespace Mii = Service::Mii;

// ---- the name ----

inline std::u16string Utf16(std::string_view text) {
    std::u16string units;
    for (std::size_t at = 0; at < text.size();) {
        const auto first = static_cast<unsigned char>(text[at]);
        const std::size_t length = first < 0x80 ? 1 : first >= 0xC2 && first < 0xE0 ? 2 : first >= 0xE0 && first < 0xF0 ? 3 :
                                   first >= 0xF0 && first < 0xF5 ? 4 : 0;
        if (length == 0 || at + length > text.size()) {
            ++at;
            continue;
        }
        char32_t point = length == 1 ? first : first & (0xFF >> (length + 1));
        bool good = true;
        for (std::size_t i = 1; i < length; ++i) {
            const auto next = static_cast<unsigned char>(text[at + i]);
            good = good && (next & 0xC0) == 0x80;
            point = point << 6 | (next & 0x3F);
        }
        if (!good || (point >= 0xD800 && point < 0xE000) || point > 0x10FFFF || (length == 3 && point < 0x800) ||
            (length == 4 && point < 0x10000)) {
            ++at;
            continue;
        }
        at += length;
        if (point < 0x20 || point == 0x7F) continue;
        if (point >= 0x10000) {
            units += static_cast<char16_t>(0xD800 + ((point - 0x10000) >> 10));
            units += static_cast<char16_t>(0xDC00 + ((point - 0x10000) & 0x3FF));
        } else {
            units += static_cast<char16_t>(point);
        }
    }
    return units;
}

// A name in the 10 units a Mii has: the whole words that fit when they fill at least half of it, else cut between
// two letters as a reader sees them (never inside a surrogate pair, nor between a letter and its marks).
inline std::u16string FitName(std::u16string name) {
    const auto trim = [](std::u16string& text) {
        while (!text.empty() && (text.back() == u' ' || text.back() == 0x3000 || text.back() == 0x200D)) text.pop_back();
        text.erase(0, std::min(text.find_first_not_of(u" 　"), text.size()));
    };
    trim(name);
    if (name.size() <= Mii::MaxNameSize) return name;
    std::size_t cut = Mii::MaxNameSize;
    const std::size_t space = name.find_last_of(u" 　", cut);
    if (space != std::u16string::npos && space >= Mii::MaxNameSize / 2) {
        cut = space;
    } else {
        // What belongs to the unit before it: a pair's second half, combining marks, variation selectors, joiners.
        const auto belongs = [&](std::size_t at) {
            const char16_t unit = name[at];
            const bool skin_tone = unit == 0xD83C && at + 1 < name.size() && name[at + 1] >= 0xDFFB && name[at + 1] <= 0xDFFF;
            return (unit >= 0xDC00 && unit < 0xE000) || (unit >= 0x0300 && unit < 0x0370) || (unit >= 0x1AB0 && unit < 0x1B00) ||
                   (unit >= 0x20D0 && unit < 0x2100) || (unit >= 0x3099 && unit <= 0x309A) || (unit >= 0xFE00 && unit < 0xFE10) ||
                   unit == 0x200D || skin_tone || name[at - 1] == 0x200D;
        };
        while (cut > 0 && belongs(cut)) --cut;
        if (cut == 0) {  // (one letter with more marks than there is room for)
            cut = Mii::MaxNameSize;
            if (name[cut] >= 0xDC00 && name[cut] < 0xE000) --cut;
        }
    }
    name.resize(cut);
    trim(name);
    return name;
}

inline Mii::Nickname NicknameOf(std::string_view character, std::string_view profile) {
    std::u16string name = FitName(Utf16(character));
    if (name.empty()) name = FitName(Utf16(profile));
    if (name.empty()) name = u"Player";
    Mii::Nickname nickname{};
    std::copy(name.begin(), name.end(), nickname.data.begin());
    return nickname;
}

// ---- the look ----

struct LookField {
    const char* name;
    int least, most;
    void (*set)(Mii::StoreData& mii, int value);
};
template <auto Setter>
struct SetterOf;
template <class Value, void (Mii::StoreData::*Setter)(Value)>
struct SetterOf<Setter> {
    static void Set(Mii::StoreData& mii, int value) { (mii.*Setter)(static_cast<Value>(value)); }
};
template <auto Setter, class Most>
constexpr LookField Field(const char* name, Most most) {
    return {name, 0, static_cast<int>(most), &SetterOf<Setter>::Set};
}
// The colours of hair, eyes, brows, mouth, beard and glasses are of the console's one list of 100: 0-7 the hair
// colours the older consoles had, 8-13 the eyes' (8 black, 11 brown, 12 blue, 13 green), 14-18 the frames', 19-23 the
// lips'; the rest by hue: 24-37 reds to pinks, 38-47 purples, 48-55 blues, 56-82 greens, 83-93 yellows, 94-99 greys.
inline constexpr LookField kLookFields[] = {
    Field<&Mii::StoreData::SetFavoriteColor>("favorite_color", Mii::FavoriteColor::Max),
    Field<&Mii::StoreData::SetHeight>("height", Mii::MaxHeight),
    Field<&Mii::StoreData::SetBuild>("build", Mii::MaxBuild),
    Field<&Mii::StoreData::SetFacelineType>("face_type", Mii::FacelineType::Max),
    Field<&Mii::StoreData::SetFacelineColor>("skin_color", Mii::FacelineColor::Max),
    Field<&Mii::StoreData::SetFacelineWrinkle>("face_wrinkle", Mii::FacelineWrinkle::Max),
    Field<&Mii::StoreData::SetFacelineMake>("face_makeup", Mii::FacelineMake::Max),
    Field<&Mii::StoreData::SetHairType>("hair_type", Mii::HairType::Max),
    Field<&Mii::StoreData::SetHairColor>("hair_color", Mii::CommonColor::Max),
    Field<&Mii::StoreData::SetHairFlip>("hair_flip", Mii::HairFlip::Max),
    Field<&Mii::StoreData::SetEyeType>("eye_type", Mii::EyeType::Max),
    Field<&Mii::StoreData::SetEyeColor>("eye_color", Mii::CommonColor::Max),
    Field<&Mii::StoreData::SetEyeScale>("eye_scale", Mii::MaxEyeScale),
    Field<&Mii::StoreData::SetEyeAspect>("eye_aspect", Mii::MaxEyeAspect),
    Field<&Mii::StoreData::SetEyeRotate>("eye_rotate", Mii::MaxEyeRotate),
    Field<&Mii::StoreData::SetEyeX>("eye_x", Mii::MaxEyeX),
    Field<&Mii::StoreData::SetEyeY>("eye_y", Mii::MaxEyeY),
    Field<&Mii::StoreData::SetEyebrowType>("eyebrow_type", Mii::EyebrowType::Max),
    Field<&Mii::StoreData::SetEyebrowColor>("eyebrow_color", Mii::CommonColor::Max),
    Field<&Mii::StoreData::SetEyebrowScale>("eyebrow_scale", Mii::MaxEyebrowScale),
    Field<&Mii::StoreData::SetEyebrowAspect>("eyebrow_aspect", Mii::MaxEyebrowAspect),
    Field<&Mii::StoreData::SetEyebrowRotate>("eyebrow_rotate", Mii::MaxEyebrowRotate),
    Field<&Mii::StoreData::SetEyebrowX>("eyebrow_x", Mii::MaxEyebrowX),
    // (3 to 18, as games see it; the database holds it from 0)
    {"eyebrow_y", 3, Mii::MaxEyebrowY + 3, [](Mii::StoreData& mii, int value) { mii.SetEyebrowY(static_cast<u8>(value - 3)); }},
    Field<&Mii::StoreData::SetNoseType>("nose_type", Mii::NoseType::Max),
    Field<&Mii::StoreData::SetNoseScale>("nose_scale", Mii::MaxNoseScale),
    Field<&Mii::StoreData::SetNoseY>("nose_y", Mii::MaxNoseY),
    Field<&Mii::StoreData::SetMouthType>("mouth_type", Mii::MouthType::Max),
    Field<&Mii::StoreData::SetMouthColor>("mouth_color", Mii::CommonColor::Max),
    Field<&Mii::StoreData::SetMouthScale>("mouth_scale", Mii::MaxMouthScale),
    Field<&Mii::StoreData::SetMouthAspect>("mouth_aspect", Mii::MaxMoutAspect),
    Field<&Mii::StoreData::SetMouthY>("mouth_y", Mii::MaxMouthY),
    Field<&Mii::StoreData::SetBeardType>("beard_type", Mii::BeardType::Max),
    Field<&Mii::StoreData::SetBeardColor>("beard_color", Mii::CommonColor::Max),
    Field<&Mii::StoreData::SetMustacheType>("mustache_type", Mii::MustacheType::Max),
    Field<&Mii::StoreData::SetMustacheScale>("mustache_scale", Mii::MaxMustacheScale),
    Field<&Mii::StoreData::SetMustacheY>("mustache_y", Mii::MaxMustacheY),
    Field<&Mii::StoreData::SetGlassType>("glasses_type", Mii::GlassType::Max),
    Field<&Mii::StoreData::SetGlassColor>("glasses_color", Mii::CommonColor::Max),
    Field<&Mii::StoreData::SetGlassScale>("glasses_scale", Mii::MaxGlassScale),
    Field<&Mii::StoreData::SetGlassY>("glasses_y", Mii::MaxGlassY),
    Field<&Mii::StoreData::SetMoleType>("mole_type", Mii::MoleType::Max),
    Field<&Mii::StoreData::SetMoleScale>("mole_scale", Mii::MaxMoleScale),
    Field<&Mii::StoreData::SetMoleX>("mole_x", Mii::MaxMoleX),
    Field<&Mii::StoreData::SetMoleY>("mole_y", Mii::MaxMoleY),
};

// A look file's Mii (no name, a random ID), what it does not say as the console's base Mii has it. Empty when
// anything in it is wrong: then `wrong` says what.
inline std::optional<Mii::StoreData> ReadLook(std::string_view text, std::string& wrong) {
    const auto look = Settings::Json::parse(text, nullptr, false);
    if (!look.is_object()) {
        wrong = "not a JSON object";
        return std::nullopt;
    }
    const auto number = [&](const std::string& name, const Settings::Json& value, int least, int most) -> std::optional<int> {
        if (value.is_number_integer() && value >= least && value <= most) return value.get<int>();
        wrong = name + " is not a number from " + std::to_string(least) + " to " + std::to_string(most);
        return std::nullopt;
    };
    int gender = 0;
    if (look.contains("gender")) {
        const auto value = number("gender", look["gender"], 0, 1);
        if (!value) return std::nullopt;
        gender = *value;
    }
    Mii::StoreData mii;
    mii.BuildBase(static_cast<Mii::Gender>(gender));
    for (const auto& [name, value] : look.items()) {
        if (name == "gender") continue;
        const auto* const field = std::find_if(std::begin(kLookFields), std::end(kLookFields),
                                               [&](const LookField& known) { return name == known.name; });
        if (field == std::end(kLookFields)) {
            wrong = "\"" + name + "\" is no part of a look";
            return std::nullopt;
        }
        const auto wanted = number(name, value, field->least, field->most);
        if (!wanted) return std::nullopt;
        field->set(mii, *wanted);
    }
    mii.SetChecksum();
    if (mii.IsValid() != Mii::ValidationResult::NoErrors) {
        wrong = "the console would not take it";
        return std::nullopt;
    }
    return mii;
}

// ---- the database ----

// The one ID of a profile's Mii.
inline Common::UUID CreateIdOf(const std::array<std::uint8_t, 16>& profile) {
    static constexpr std::array<std::uint8_t, 16> kOther{0x45, 0x70, 0x35, 0x4D, 0x69, 0x69, 0x9C, 0x21,
                                                         0xB7, 0x0E, 0x53, 0xD8, 0x6A, 0x14, 0xF2, 0x8B};
    Common::UUID id{};
    for (std::size_t at = 0; at < profile.size(); ++at) id.uuid[at] = profile[at] ^ kOther[at];
    id.uuid[6] = static_cast<u8>((id.uuid[6] & 0x0F) | 0x40);  // a random UUID's marks, as every Mii's ID has them
    id.uuid[8] = static_cast<u8>((id.uuid[8] & 0x3F) | 0x80);
    return id;
}

inline Mii::StoreData MiiOf(const std::array<std::uint8_t, 16>& profile, Mii::StoreData look, const Mii::Nickname& name) {
    look.SetNickname(name);
    look.SetCreateId(CreateIdOf(profile));
    look.SetChecksum();
    return look;
}

inline std::string DatabaseFile() { return UserDir() + "/nand/system/save/8000000000000030/MiiDatabase.dat"; }

struct Updated {
    int added = 0, changed = 0, no_room = 0;
    bool unreadable = false, failed = false, written = false;
};
// Puts these Miis first in the database, in this order, and takes those of `left_out` out; the rest stays. The Mii service
// reads the file when a game opens it, and again after OwnMiis::FileChanged.
inline Updated Update(const std::vector<Mii::StoreData>& miis, const std::string& file = DatabaseFile(),
                      const std::vector<Common::UUID>& left_out = {}) {
    static_assert(std::is_trivially_copyable_v<Mii::NintendoFigurineDatabase>);
    Updated result;
    const auto database = std::make_unique<Mii::NintendoFigurineDatabase>();
    database->CleanDatabase();
    constexpr std::size_t kSize = sizeof(Mii::NintendoFigurineDatabase);
    std::string before;
    std::error_code error;
    if (std::filesystem::exists(file, error)) {
        if (!Settings::ReadFile(file, before) || before.size() != kSize) {
            result.unreadable = true;
            return result;
        }
        std::memcpy(static_cast<void*>(database.get()), before.data(), kSize);
        if (database->CheckIntegrity().IsError()) {
            result.unreadable = true;
            return result;
        }
    } else if (error) {
        result.unreadable = true;
        return result;
    }
    for (const Common::UUID& id : left_out)
        if (u32 index = 0; database->GetIndexByCreatorId(index, id)) database->Delete(index);
    u32 place = 0;
    for (const Mii::StoreData& mii : miis) {
        u32 index = 0;
        if (database->GetIndexByCreatorId(index, mii.GetCreateId())) {
            const Mii::StoreData old = database->Get(index);
            if (std::memcmp(&old, &mii, sizeof(mii)) != 0) {
                database->Replace(index, mii);
                ++result.changed;
            }
        } else if (database->IsFull()) {
            ++result.no_room;
            continue;
        } else {
            index = database->GetDatabaseLength();
            database->Add(mii);
            ++result.added;
        }
        (void)database->Move(index, place++);
    }
    const std::string_view after{reinterpret_cast<const char*>(database.get()), kSize};
    if (after == before) return result;
    std::filesystem::create_directories(std::filesystem::path(file).parent_path(), error);
    result.written = Settings::WriteFile(file, after);
    result.failed = !result.written;
    return result;
}

// A profile's Mii as it is to be now. `report` gets a line when the character's look cannot be used.
template <class Report>
Mii::StoreData MiiFor(const Profiles::Profile& profile, const std::string& characters, Report&& report,
                      const std::string& settings = SettingsFile(), const std::string& profiles = Profiles::File()) {
    const std::string id = Profiles::ShownCharacter(profile, characters, profiles, settings);
    std::string text, wrong = "no file";
    std::optional<Mii::StoreData> look;
    if (Settings::ReadFile(characters + "/" + id + "/mii.json", text)) look = ReadLook(text, wrong);
    if (!look) {
        report("The look of the character " + id + " is not used: " + wrong);
        look.emplace().BuildBase(Mii::Gender::Male);
    }
    return MiiOf(profile.id, *look, NicknameOf(Profiles::LoadCharacter(profile.Key(), settings).name, profile.name));
}

// EDEN_PROFILE_MIIS=0: no Miis of the profiles, as before.
inline bool Enabled() {
    const char* const value = std::getenv("EDEN_PROFILE_MIIS");
    return value == nullptr || *value != '0';
}

template <class Report>
bool Put(const std::vector<Mii::StoreData>& miis, Report&& report, const std::string& file,
         const std::vector<Common::UUID>& left_out = {}) {
    const Updated done = Update(miis, file, left_out);
    report("Miis of " + std::to_string(miis.size()) + " profile(s): " +
           (done.unreadable ? std::string("the database cannot be read and is left as it is") :
            done.failed     ? std::string("the database could not be written") :
                              std::to_string(done.added) + " added, " + std::to_string(done.changed) + " changed, " +
                                  std::to_string(done.no_room) + " without room, " +
                                  std::to_string(left_out.size()) + " not in these games"));
    return !done.unreadable && !done.failed;
}

// Every profile's Mii, in the order games are to offer them: the player's first. Those who are not in this user's games
// (listed_users.h) go until a game starts that has them: a profile's Mii is made from its character each time.
template <class Report>
bool PutAll(const Profiles::State& who, const std::string& characters, Report&& report,
            const std::string& settings = SettingsFile(), const std::string& profiles = Profiles::File(),
            const std::string& file = DatabaseFile()) {
    if (who.profiles.empty() || !Enabled()) return false;
    std::vector<Mii::StoreData> miis{
        MiiFor(who.profiles[static_cast<std::size_t>(who.current)], characters, report, settings, profiles)};
    std::vector<Common::UUID> left_out;
    for (std::size_t index = 0; index < who.profiles.size(); ++index) {
        const Profiles::Profile& profile = who.profiles[index];
        if (static_cast<int>(index) == who.current) continue;
        if (Service::Account::NotListed::Has(Common::UUID{profile.id})) left_out.push_back(CreateIdOf(profile.id));
        else miis.push_back(MiiFor(profile, characters, report, settings, profiles));
    }
    return Put(miis, report, file, left_out);
}

// Before a game starts.
template <class Report>
void Prepare(const Profiles::State& who, const std::string& characters, Report&& report) {
    std::vector<Common::UUID> not_listed;
    if (!who.profiles.empty()) {
        const auto out = Profiles::NotInGames(who.profiles, who.profiles[static_cast<std::size_t>(who.current)].Key());
        for (std::size_t index = 0; index < out.size(); ++index)
            if (out[index]) not_listed.push_back(Common::UUID{who.profiles[index].id});
    }
    if (!not_listed.empty()) report(std::to_string(not_listed.size()) + " user(s) not in this user's games: left out of the game's list");
    Service::Account::NotListed::Begin(std::move(not_listed));
    const bool put = PutAll(who, characters, report);
    Mii::OwnMiis::Begin(put ? std::optional{CreateIdOf(who.profiles[static_cast<std::size_t>(who.current)].id)} : std::nullopt);
}
} // namespace Eden::ProfileMiis
