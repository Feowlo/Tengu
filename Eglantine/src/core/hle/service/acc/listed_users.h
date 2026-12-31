// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <mutex>
#include <vector>

#include "common/uuid.h"
#include "core/hle/service/acc/profile_manager.h"

namespace Service::Account {

/// Users the one who is playing does not want in their games ("Not in my games", headless/profiles.h): left out of
/// the lists of users a game asks for, and of nothing else. Asked about directly they exist as before, with their
/// profile and their save data, so a game has no reason to take one for deleted. Set when a game starts; while it
/// runs, users only come back.
class NotListed {
public:
    static void Begin(std::vector<Common::UUID> users) {
        const std::scoped_lock lock{mutex};
        left_out = std::move(users);
    }
    static void Show(const Common::UUID& user) {
        const std::scoped_lock lock{mutex};
        std::erase(left_out, user);
    }
    static bool Has(const Common::UUID& user) {
        const std::scoped_lock lock{mutex};
        return std::ranges::find(left_out, user) != left_out.end();
    }

private:
    static inline std::mutex mutex;
    static inline std::vector<Common::UUID> left_out;
};

/// The users a game is told of, in their order, without gaps.
inline UserIDArray ListedUsers(const UserIDArray& all) {
    UserIDArray listed{};
    std::size_t count = 0;
    for (const Common::UUID& user : all) {
        if (user.IsValid() && !NotListed::Has(user)) {
            listed[count++] = user;
        }
    }
    return listed;
}
inline std::size_t CountUsers(const UserIDArray& users) {
    return static_cast<std::size_t>(
        std::ranges::count_if(users, [](const Common::UUID& user) { return user.IsValid(); }));
}

} // namespace Service::Account
