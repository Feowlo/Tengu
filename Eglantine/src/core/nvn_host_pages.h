// SPDX-FileCopyrightText: 2026 Feowlo
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <vector>

#include "common/common_types.h"
#include "common/host_memory.h"

namespace Core::NvnHook {

/// The PS5 maps whole pages of 16 KiB, the guest pages of 4 KiB. Where a host page of a view holds a few guest pages with gaps between them, and all of them lie
/// in one host page of the backing memory at their own places, the whole host page is mapped: the gaps then show what the backing holds there, and the guest,
/// which has nothing mapped at them, never reads or writes them. A host page whose guest pages come from elsewhere is left as it is (no view of it can be made).
/// runs: ascending by view_offset. size: the view's, whole host pages.
inline std::vector<Common::HostMemory::BackingRun> JoinHostPages(
    const std::vector<Common::HostMemory::BackingRun>& runs, u64 size, u64 backing_size,
    u64 host_page = 0x4000) {
    std::vector<Common::HostMemory::BackingRun> joined;
    for (size_t i = 0; i < runs.size(); ++i) {
        auto run = runs[i];
        const u64 view = run.view_offset, host = run.host_offset, end = view + run.length;
        if ((view - host) % host_page == 0) {
            const u64 low = view / host_page * host_page;
            const u64 high = std::min<u64>((end + host_page - 1) / host_page * host_page, size);
            const auto same = [&](size_t other) {
                return runs[other].host_offset - runs[other].view_offset == host - view;
            };
            bool front = true, back = high - view + host <= backing_size;
            for (size_t k = i; k-- > 0 && runs[k].view_offset + runs[k].length > low;) {
                front = front && same(k);
            }
            for (size_t k = i + 1; k < runs.size() && runs[k].view_offset < high; ++k) {
                back = back && same(k);
            }
            const u64 from = front ? low : view, to = back ? high : end;
            run = {.view_offset = from, .host_offset = host - view + from, .length = to - from};
        }
        if (!joined.empty()) {
            auto& last = joined.back();
            const u64 last_end = last.view_offset + last.length;
            if (last_end >= run.view_offset &&
                last.host_offset - last.view_offset == run.host_offset - run.view_offset) {
                last.length = std::max<u64>(last_end, run.view_offset + run.length) - last.view_offset;
                continue;
            }
        }
        joined.push_back(run);
    }
    return joined;
}

} // namespace Core::NvnHook
