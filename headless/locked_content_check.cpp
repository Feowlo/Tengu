// SPDX-License-Identifier: GPL-3.0-or-later
// What the version page says about updates and DLC without a ticket, and which files of a package
// count as tickets (core/file_sys/locked_content.h). All data here is made up.

#include <cstdio>

#include "core/file_sys/locked_content.h"

namespace {
int failures = 0;
void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}
} // namespace

int main() {
    using namespace FileSys;
    Check(IsTicketFileName("01000000000000000000000000000001.tik"), "a ticket");
    Check(IsTicketFileName("01000000000000000000000000000001.TIK"), "a ticket in capitals");
    Check(IsTicketFileName("a.Tik"), "mixed case");
    Check(!IsTicketFileName("01000000000000000000000000000001.cert"), "a certificate");
    Check(!IsTicketFileName(".tik"), "no name");
    Check(!IsTicketFileName("tik"), "no extension");

    const std::uint64_t update = 0x0100000000010800, dlc = 0x0100000000011001;
    std::vector<LockedContent> locked;
    AddLocked(locked, {update, true, 0x20000, false});
    AddLocked(locked, {update, true, 0x20000, false});
    AddLocked(locked, {dlc, false, 0, false});
    AddLocked(locked, {dlc + 1, false, 0, false});
    Check(locked.size() == 3, "once each");

    LockedSummary all = SummarizeLocked(locked, {}, {});
    Check(all.update && all.dlc == 2 && !all.unusable_ticket, "everything locked");
    Check(SummarizeLocked(locked, {0x10000}, {}).update, "an older readable update is not enough");
    Check(!SummarizeLocked(locked, {0x20000}, {}).update, "the same update from elsewhere");
    Check(!SummarizeLocked(locked, {0x30000}, {}).update, "a newer update from elsewhere");
    Check(SummarizeLocked(locked, {}, {dlc}).dlc == 1, "a DLC from elsewhere");
    locked.push_back({dlc + 1, false, 0, false});
    Check(SummarizeLocked(locked, {}, {}).dlc == 2, "a DLC in two files counts once");
    AddLocked(locked, {dlc + 2, false, 0, true});
    Check(SummarizeLocked(locked, {}, {}).unusable_ticket, "a ticket that gave no key");

    if (failures) return 1;
    std::printf("locked content: ok\n");
    return 0;
}
