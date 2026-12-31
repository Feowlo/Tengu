// SPDX-License-Identifier: GPL-3.0-or-later
// The signature of what only the app sends to the project's servers: what was earned, which packs were taken, and how a game
// runs (the confirming server (not in this repository) looks at it; the art server has one of its own, art_server.h).
//
// The secret is that of the art server, from the environment of the build (CMakeLists.txt). A build without it sends none of these
// requests (achievements/sharing_queue.h kCanSend). It is in every released app, so whoever takes one apart can find it: it keeps passers-by
// away, no more. The number in a request is random, another one each time: it says nothing about the console, and is not kept.
#pragma once
#include <cstdint>
#include <random>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "art_server.h"
#include "game_reports_notice.h"

namespace Eden::AppSignature {

inline std::string RandomId() {
    std::random_device device;
    unsigned char bytes[16];
    for (unsigned char& byte : bytes) byte = static_cast<unsigned char>(device());
    return ArtServer::Hex(bytes, sizeof(bytes));
}

inline std::string Sha256(std::string_view text) {
    self_update_sha256 hash;
    unsigned char digest[32];
    self_update_sha256_start(&hash);
    self_update_sha256_add(&hash, text.data(), text.size());
    self_update_sha256_finish(&hash, digest);
    return ArtServer::Hex(digest, sizeof(digest));
}

// The path of "https://<host>/v1/..."; "" when it has none.
inline std::string_view PathOf(std::string_view url) {
    if (!url.starts_with("https://")) return {};
    const std::size_t at = url.find('/', 8);
    return at == std::string_view::npos ? std::string_view{} : url.substr(at);
}
inline bool Wanted(std::string_view url) {
    const std::string_view path = PathOf(url);
    // (The marketplace has a /v1/report of its own, which its page sends too: that one has a proof of work and no signature.)
    if (url.starts_with(GameReports::kServer) && url.size() == GameReports::kServer.size() + path.size() && (path == "/v1/crash" || path == "/v1/report")) return true;
    return path == "/v1/earned" || path == "/v1/taken";
}

// The Authorization header of a POST. hour: hours since 1970, so that a copy of the request is worth nothing some hours later.
inline std::string Authorization(std::string_view secret, std::string_view url, std::string_view body, const std::string& id, std::int64_t hour) {
    const std::string when = std::to_string(hour);
    return "EgApp id=" + id + ", hour=" + when + ", sig=" +
           ArtServer::HmacSha256(secret, "app1\nPOST\n" + std::string(PathOf(url)) + "\n" + Sha256(body) + "\n" + id + "\n" + when);
}

// One POST, by `ask(authorization)`. A console's clock may be wrong: a server that refuses says its hour, and with that it is asked once more.
template <class Ask>
auto Send(std::string_view secret, std::string_view url, std::string_view body, std::int64_t now, Ask&& ask) {
    const std::int64_t hour = now / 3600;
    auto answer = ask(Authorization(secret, url, body, RandomId(), hour));
    if (answer.status != 403) return answer;
    const auto said = nlohmann::json::parse(answer.body, nullptr, false);
    const auto theirs = said.is_object() ? said.find("hour") : said.end();
    if (!said.is_object() || theirs == said.end() || !theirs->is_number_unsigned()) return answer;
    const std::uint64_t right = theirs->template get<std::uint64_t>();
    if (right > 9'999'999 || static_cast<std::int64_t>(right) == hour) return answer;
    return ask(Authorization(secret, url, body, RandomId(), static_cast<std::int64_t>(right)));
}

} // namespace Eden::AppSignature
