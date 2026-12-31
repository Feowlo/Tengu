// SPDX-License-Identifier: GPL-3.0-or-later
// The launcher's requests for art (eden_services.cpp, background_art.h): one at a time, to SteamGridDB with the
// player's key or to the art server (art_server.h).
#pragma once
#include <atomic>
#include <cstdint>
#include <optional>
#include <string>

#include "art_server.h"
#include "background_art.h"

namespace Eden::ArtFetch {

// later: the art server told the app to wait (art_server.h): nothing is said, the games stay to do.
// skip: only this game has to wait (the server's small number for new titles is used up, or the server is silent and its
// mirror does not have the game).
enum class Fetched { ok, missing, offline, later, skip };

// One GET over https to memory (remote/http.h, the download sources' libcurl). missing: the server
// answered without it; offline: no answer (no network, the app is closing, or the server stays
// busy: 429 after every wait, or a 5xx); never a miss note for those. no_redirect: only `url` itself
// is asked (a redirect is missing). The art server's "wait" answers (to a signed request) are not
// waited out here: later or skip, `retry_after` the seconds it named. status: the HTTP status, 0
// without an answer.
Fetched Get(const std::string& url, const std::string& authorization, const std::atomic<bool>& stop,
            std::string* body, bool no_redirect = false, int* status = nullptr, long* retry_after = nullptr);

// Get for SteamGridDB's `url` with the player's key, or (`key`: ArtServer::kAccess) for the art server's.
Fetched GetArt(const std::string& key, const std::string& url, const std::atomic<bool>& stop, std::string* body);

// The art server's answer for a game on iiDB (iidb_art.h ReadGame), nothing when it gave none. After it said that iiDB is
// not to be asked, or could not answer, it is not asked again until the app's next start. Art thread only.
std::optional<std::string> ListIiDb(std::uint64_t title_id, const std::string& name, const std::atomic<bool>& stop);

// Tells the art server that `link` does not load (`failed`: links of this list that did not, so far),
// and returns the others it gives.
ArtServer::Reply ReportLink(BackgroundArt::Kind kind, std::uint64_t game, const std::string& link, int failed,
                            const std::atomic<bool>& stop);

// Until when (as time()) the art server told the app to wait; before `now`: not waiting.
long long WaitUntil(long long now);

} // namespace Eden::ArtFetch
