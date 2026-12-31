// SPDX-License-Identifier: GPL-3.0-or-later
// One request of the achievements' threads (sharing, marketplace, lists), over remote/http.h. It waits: never from the thread that draws.
#pragma once
#include <atomic>
#include <cstddef>
#include <string>

#include "../achievements/sharing.h"

namespace Eden {

// What a request may be. Sent of us: the name and version every request has, and what `post` says.
struct AchievementRequest {
    std::size_t most = 0; // bytes of the answer; a longer one is none
    const char* content_type = "application/json";
    bool no_redirect = false;
    int timeout_ms = 20000;
    std::string authorization = {}; // the whole header; empty: none
};
// What only the app sends is signed here (app_signature.h). Status 0: there was no answer, or *stop became true.
Achievements::Sharing::Answer Ask(const AchievementRequest& how, const std::string& url, const std::string* post, const std::atomic<bool>& stop);

// The thread that calls this is below everything else the console runs.
void RunBelowAll();

} // namespace Eden
