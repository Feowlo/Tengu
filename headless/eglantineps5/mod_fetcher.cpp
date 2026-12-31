// SPDX-License-Identifier: GPL-3.0-or-later
// The console's Fetcher (mod_fetcher.h): browser_download.h, with its words in the player's
// language.
#include "mod_fetcher.h"

#include "../leftovers.h"
#include "../mod_links.h"
#include "assets_dir.h"
#include "../browser_download/protocol.h"
#include "browser_download.h"
#include "pe/core/strings.hpp"

namespace Eden {
namespace {

using pe::tr;
using Reason = BrowserDownload::Reason;

const char* Why(Reason reason) {
    switch (reason) {
    case Reason::none: return "";
    case Reason::bad_page: return TR("This address cannot be used.");
    case Reason::no_loader: return TR("The browser's helper did not start. The console's ELF loader is needed for web pages.");
    case Reason::not_opened: return TR("The PS5's browser did not open. Scan the code with a phone instead.");
    case Reason::nothing: return TR("No download was seen on the page.");
    case Reason::timed_out: return TR("No download was seen on the page in time.");
    case Reason::built_in_page: return TR("This page makes the file inside the browser, so it cannot be downloaded here.");
    case Reason::needs_browser: return TR("This site gives the file only to its own browser. Use a phone or a PC.");
    case Reason::gone: return TR("The file is not there any more.");
    case Reason::limit: return TR("Mega's download limit is reached. Try again later.");
    case Reason::not_archive: return TR("There is no .zip, .7z or .rar file at this address.");
    case Reason::too_large: return TR("This file is larger than allowed.");
    case Reason::no_space: return TR("Not enough free space.");
    case Reason::damaged: return TR("The downloaded file is damaged. Nothing was installed.");
    case Reason::network: return TR("The download did not finish. Nothing was installed.");
    case Reason::write: return TR("The file could not be written.");
    }
    return "";
}

class BrowserFetcher final : public Fetcher {
public:
    BrowserFetcher() { download_.Configure(ConsoleBrowser()); }
    bool Start(const std::string& page, const std::string& work, const std::string& tag) override {
        Leftovers::Wait(); // what a stopped app left goes first
        BrowserDownload::Want want;
        want.page = page;
        want.work_folder = work;
        want.tag = tag;
        return download_.Start(want);
    }
    Status Get() override {
        const BrowserDownload::Status from = download_.Get();
        Status status;
        // (the two state lists are the same, in the same order)
        status.state = static_cast<State>(from.state);
        status.received = from.received;
        status.file = from.file;
        status.retry = from.retry;
        for (const BrowserDownload::Candidate& found : from.found) status.found.push_back({found.host, found.name, found.size});
        if (from.by_hand) status.message = tr("Press the PS button to come back to this app.");
        else if (from.builds_file)
            status.message = tr("This page seems to make the file itself. Cancel, and try another source.");
        else if (status.state == State::opening) status.message = tr("Looking at the page...");
        else if (status.state == State::waiting)
            status.message = tr("In the PS5's browser, press the site's download button. This app comes back by itself.");
        else if (status.state == State::returning) status.message = tr("Closing the browser...");
        else if (from.reason != Reason::none) status.message = tr(Why(from.reason));
        return status;
    }
    bool Choose(std::size_t index) override { return download_.Choose(index); }
    void Again() override { (void)download_.Again(); }
    void Pause() override { download_.Pause(); }
    void Reopen() override { (void)download_.Reopen(); }
    std::string Explain(const std::string& page) override {
        return BrowserDownload::UsesBrowser(page) ? tr(BrowserDownload::Explain()) : "";
    }
    void Cancel() override { download_.Cancel(); }
    void Done() override { download_.Done(); }
    std::vector<Paused> List(const std::string& work) override {
        std::vector<Paused> list;
        for (const BrowserJobs::Job& job : download_.CleanUp(work))
            if (job.paused) list.push_back({job.id, job.name, job.host, job.size, job.done});
        return list;
    }
    bool Delete(const std::string& work, const std::string& id) override { return download_.DeletePaused(work, id); }

private:
    BrowserDownload download_;
};

} // namespace

std::shared_ptr<Fetcher> ConsoleFetcher() { return std::make_shared<BrowserFetcher>(); }

} // namespace Eden
