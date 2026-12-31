// SPDX-License-Identifier: GPL-3.0-or-later
// Settings > Diagnostics > Make a report to share: the last logs in one file, cleaned (headless/share_logs.h).
#include "pe/ui/launcher.hpp"

#include "pe/core/strings.hpp"

#include <string>
#include <utility>
#include <vector>

namespace pe::ui
{
PageRow Launcher::report_row(int key)
{
    PageRow row;
    row.kind = PageRow::Kind::action;
    row.key = key;
    row.label = tr("Make a report to share");
    row.help = report_said_.empty() ? std::string{tr("The last logs in one file, without game names, users and addresses.")} : report_said_;
    row.open = [this] {
        std::vector<std::string> names;
        for (const Game &game : games_)
            names.push_back(game.name);
        std::string file;
        const Services::Report report = services_.make_report(names, &file);
        report_said_ = report == Services::Report::made    ? fill(tr("Saved: {0}. Read it before you share it."), {file}) :
                       report == Services::Report::no_logs ? std::string{tr("There are no logs yet. Turn on Logs and play first.")} :
                                                             std::string{tr("The file could not be written.")};
    };
    return row;
}
} // namespace pe::ui
