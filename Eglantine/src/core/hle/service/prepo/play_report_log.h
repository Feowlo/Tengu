// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>

#include <nlohmann/json.hpp>

#include "common/common_types.h"
#include "hid_core/resources/mouse/jcms_input.h"

namespace Service::PlayReport {

/// EglantinePS5 (EDEN_PLAY_REPORTS=1, default off): the play reports a game makes, readable, on stderr, to see which
/// events its trophies could follow. `name`: the event; `data`: MessagePack. Nothing is sent anywhere, and the user's
/// ID is left out.
inline void LogReport(u64 title_id, std::span<const u8> name, std::span<const u8> data) {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_PLAY_REPORTS");
        return value != nullptr && value[0] == '1';
    }();
    static std::atomic<unsigned> count{0};
    constexpr unsigned MaxReports = 4096;
    constexpr std::size_t MaxText = 6000;
    if (!on) {
        return;
    }
    const unsigned number = count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (number > MaxReports) {
        return;
    }
    std::string event;
    for (const u8 c : name) {
        if (c == 0) {
            break;
        }
        event += c >= 0x20 && c < 0x7f ? static_cast<char>(c) : '?';
    }
    const auto report = nlohmann::json::from_msgpack(data.begin(), data.end(), false, false);
    std::string text = report.is_discarded()
                           ? std::string{"(not MessagePack)"}
                           : report.dump(-1, ' ', true, nlohmann::json::error_handler_t::replace);
    if (text.size() > MaxText) {
        text.resize(MaxText);
        text += "...";
    }
    std::fprintf(stderr, "EDEN_PLAY_REPORT n=%u title=%016llx event=%s bytes=%zu %s\n", number,
                 static_cast<unsigned long long>(title_id), event.c_str(), data.size(), text.c_str());
}

/// EglantinePS5: which sport a party game plays, for the DualSense as a Joy-Con 2 mouse
/// (headless/joycon_mouse.h): of the reports it makes, "sports_start_common" names it ("Sports":"Skateboard", run
/// resort387t) as a match or tour starts, and "sports_end_common" ends it. Lessons come before the first.
inline void NoteSport(u64 title_id, std::span<const u8> name, std::span<const u8> data) {
    using Service::HID::JcmsInput;
    if (title_id != 0x04008E001F098000ULL) {
        return;
    }
    const std::string event(name.begin(), std::ranges::find(name, u8{0}));
    if (event == "sports_end_common") {
        JcmsInput::sport = JcmsInput::UnknownSport;
    } else if (event == "sports_start_common") {
        const auto report = nlohmann::json::from_msgpack(data.begin(), data.end(), false, false);
        const auto sport = report.is_object() ? report.find("Sports") : report.end();
        if (sport != report.end() && sport->is_string()) {
            const bool mouse = sport->get_ref<const std::string&>() == "Skateboard";
            JcmsInput::sport = mouse ? JcmsInput::MouseSport : JcmsInput::OtherSport;
        }
    }
}

} // namespace Service::PlayReport
