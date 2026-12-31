// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

// Plain types and rules (no core dependencies): headless/locked_content_check.cpp runs them.
namespace FileSys {

/// An update or DLC an NSP holds whose data cannot be opened for want of a title key.
struct LockedContent {
    std::uint64_t title_id = 0;
    bool update = false;       // else a DLC
    std::uint32_t version = 0; // of its content meta
    bool has_ticket = false;   // a ticket for it came with the file but gave no key
};

/// Whether a file in a package is a ticket, whatever the case of its extension.
inline bool IsTicketFileName(std::string_view name) {
    constexpr std::string_view extension = ".tik";
    return name.size() > extension.size() &&
           std::equal(extension.begin(), extension.end(), name.end() - extension.size(),
                      [](char wanted, char c) {
                          return wanted == (c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c);
                      });
}

/// Adds an entry, once for a title.
inline void AddLocked(std::vector<LockedContent>& list, const LockedContent& item) {
    if (std::none_of(list.begin(), list.end(), [&](const LockedContent& known) {
            return known.title_id == item.title_id && known.version == item.version;
        })) {
        list.push_back(item);
    }
}

/// What of one package's locked content to tell the player about: what nothing else provides.
struct LockedSummary {
    bool update = false;
    int dlc = 0;
    bool unusable_ticket = false; // one of them came with a ticket that gave no key
};

/// Leaves out an update that a readable one reaches, and DLC that are readable elsewhere.
inline LockedSummary SummarizeLocked(const std::vector<LockedContent>& locked,
                                     const std::vector<std::uint32_t>& update_versions,
                                     const std::vector<std::uint64_t>& dlc_ids) {
    LockedSummary out;
    std::vector<std::uint64_t> counted;
    for (const LockedContent& item : locked) {
        if (item.update) {
            if (std::any_of(update_versions.begin(), update_versions.end(),
                            [&](std::uint32_t version) { return version >= item.version; })) {
                continue;
            }
            out.update = true;
        } else {
            if (std::find(dlc_ids.begin(), dlc_ids.end(), item.title_id) != dlc_ids.end() ||
                std::find(counted.begin(), counted.end(), item.title_id) != counted.end()) {
                continue;
            }
            counted.push_back(item.title_id);
            ++out.dlc;
        }
        out.unusable_ticket = out.unusable_ticket || item.has_ticket;
    }
    return out;
}

} // namespace FileSys
