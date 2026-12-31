// SPDX-License-Identifier: GPL-3.0-or-later
// The PS5 user who started the app, and their profile (profiles.h, Arrive): settled once, before the
// launcher opens or a game from a PS5 home screen tile starts without it.
//
// It is the user in front when the app has just opened. Whoever comes to the front later (another
// player who takes over the controller for a moment) changes nothing: who plays stays as it was until
// the app is started again, or another profile is chosen in Settings. The app starts itself anew after
// a game (fresh_start.h); its note carries the user over.
#pragma once
#include <string>

#include "diagnostics.h"
#include "profiles.h"

extern "C" int sceUserServiceInitialize(void* parameters);
extern "C" int sceUserServiceGetForegroundUser(int* user_id);
extern "C" int sceUserServiceGetUserName(int user, char* name, std::size_t size);

namespace Eden {
struct AppUser {
    int id = -1;  // negative: not known
    std::string name;
    Profiles::Arrival arrival = Profiles::Arrival::known;
    bool carried = false;  // from the start before this one, which has said what there was to say
};

// The first call settles it. `carried`: the user of the fresh start's note (negative: none).
inline const AppUser& SettleAppUser(int carried = -1) {
    static const AppUser settled = [carried] {
        AppUser user;
        (void)sceUserServiceInitialize(nullptr);  // refused, harmlessly, when the controller code was first
        user.id = carried;
        user.carried = carried >= 0;
        if (user.id < 0 && sceUserServiceGetForegroundUser(&user.id) < 0) user.id = -1;
        char name[17]{};
        if (user.id >= 0 && sceUserServiceGetUserName(user.id, name, sizeof(name)) >= 0) user.name = name;
        user.arrival = Profiles::Arrive(user.id, user.name);
        (void)Profiles::Resolve(user.id);
        static constexpr const char* kSaid[] = {"known", "the first one: the profile that was there is theirs",
                                                "new: the profile with their name is theirs",
                                                "new: a profile of their own was made",
                                                "new, but all eight profiles are taken: the one chosen last plays",
                                                "new, but no profile could be written: the one chosen last plays"};
        Report("profile", (std::string("The PS5 user who started the app: ") + (user.id < 0 ? "not known" :
                                                                               kSaid[static_cast<int>(user.arrival)])).c_str());
        return user;
    }();
    return settled;
}
} // namespace Eden
