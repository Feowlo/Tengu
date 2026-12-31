// SPDX-License-Identifier: GPL-3.0-or-later
// The launcher's side of the reports on how well games run (headless/game_reports.h): a thread that sends what waits, some
// seconds after the launcher opened and when the player presses Send, and what the pages ask (pe/ui/report_page.cpp). It ends
// with the launcher, before a game starts.
#pragma once
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <string>

#include "pe/ui/report_data.hpp"

namespace Eden {

class GameReporting final : public pe::ui::ReportServices {
public:
    GameReporting(); // without a server, or in a build that cannot sign, there is no thread and it is never open
    ~GameReporting() override;
    GameReporting(const GameReporting&) = delete;
    GameReporting& operator=(const GameReporting&) = delete;

    bool open() override { return open_; }
    std::string site() override;
    pe::ui::ReportStart last_start(std::uint64_t title_id) override;
    void send(const pe::ui::ReportDraft& draft) override;
    pe::ui::ReportSent sent() override;
    std::optional<std::string> ask_note(const std::string& now, const std::atomic<bool>& stop) override;
    bool ask_about_crashes() override { return open_ && unasked_; }
    bool in_use() override;
    bool answered() override { return answered_; }
    bool crash_reports() override { return yes_; }
    bool set_crash_reports(bool on) override;

private:
    void Run();
    void Refresh(); // what the menu asks each frame, from the files
    std::optional<pthread_t> thread_;
    std::atomic<bool> stop_{false}, open_{false}, unasked_{false}, yes_{false}, answered_{false};
    std::mutex lock_; // the four below
    std::condition_variable wake_;
    bool again_ = false;
    std::string waited_for_; // the number of the report the player waits for
    pe::ui::ReportSent sent_;
};

} // namespace Eden
