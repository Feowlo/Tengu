// SPDX-License-Identifier: GPL-3.0-or-later
// The mods browser behind the launcher's "Mods and cheats" page: GameBanana's lists, mod pages and
// pictures fetched on one thread, a chosen file downloaded, checked and installed on another
// (headless/gamebanana.h, headless/mod_install.h). Every call is from the UI thread and returns at
// once. Nothing is downloaded but what the page shows, and a mod only on install().
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <pthread.h>

#include "gamebanana.h"
#include "nexus.h"
#include "mod_install.h"
#include "../mod_parts.h"
#include "mod_fetcher.h"
#include "pe/ui/services.hpp"

namespace Eden {
class ModBrowser {
public:
    static constexpr std::size_t kScreen = 8; // cards in view: two rows of four
    static constexpr int kAutoPages = 10;     // asked for by itself at most, for one query or Show more
    static constexpr int kAutoFitPages = 4;   // fewer when each mod's page must be read as well
    struct Setup {
        std::string cache;   // a folder for the kept pictures and the downloads' staging
        std::string mods;    // mods/
        std::string choices; // the games the player picked (gamebanana.h Choose)
        // Encoded picture to a TGA file of this width and height (cut from its middle); false when
        // it cannot be read.
        std::function<bool(const std::string&, const std::string&, int, int)> keep_picture;
        std::function<bool()> show_sensitive;
        std::shared_ptr<Fetcher> fetcher{}; // other sources than GameBanana; none: they are not offered
        std::string page_helper{}; // the program that opens a port for the phone's page (phone_file.h)
    };
    // What the install needs from the services, called on the UI thread when it ends.
    struct Installed {
        std::uint64_t title_id = 0;
        std::vector<std::string> added; // new folders: to switch on and into the chosen version
        std::vector<std::string> names; // those and the ones it replaced
    };

    explicit ModBrowser(Setup setup);
    ~ModBrowser();
    ModBrowser(const ModBrowser&) = delete;
    ModBrowser& operator=(const ModBrowser&) = delete;

    // The installed versions of the game, and the one that launches.
    struct Versions {
        std::vector<Compat::Build> builds;
        std::uint32_t chosen = 0;
    };
    void open(std::uint64_t title_id, const std::string& name, const pe::ui::BrowseQuery& query, Versions versions);
    void pick(std::uint64_t game);
    void more();
    void retry();
    void close(); // stops fetching; an install goes on
    unsigned revision() const { return revision_.load(); }
    pe::ui::BrowseList list();
    void mod(std::uint64_t id);
    pe::ui::BrowsePage page();
    std::string thumbnail(std::uint64_t mod, bool* waits); // waits: it has one, not here yet, that can still come
    std::string shot(int index);

    bool install(std::uint64_t file);
    pe::ui::ModInstall state();
    bool install_source(const std::string& url);
    void choose(int index);
    void pause();
    void reopen();
    std::vector<pe::ui::PausedDownload> paused();
    bool delete_paused(const std::string& id);
    void confirm(bool go);
    void cancel();
    std::optional<Installed> take_installed();

    void check_updates(std::uint64_t title_id);
    std::set<std::string> newer(); // the folders of the title last checked that have something newer

private:
    struct Job {
        enum Kind { search, nexus_game, list, page, picture, update, categories, detail, mine } kind;
        std::uint64_t id = 0; // game, or mod
        int number = 0;       // page of a list
        std::string url, file;
        int width = 0, height = 0;
        unsigned session = 0; // of open(): an older one's answers are dropped
        bool pause = false;   // a page asked for by itself: not at once after the one before
    };
    // What only a mod's own page says, read for the cards shown and for the filters.
    struct Detail {
        std::uint64_t downloads = 0;
        std::vector<std::string> hints; // the game versions its files say they are for
    };
    // One of the lists a query is made of: a category, the featured ones, or all of them.
    struct Stream {
        std::uint64_t category = 0;
        bool featured = false;
        bool more = false;
        bool nexus = false; // the other site's list (nexus.h)
    };
    struct Answer {
        bool sent = false;
        int status = 0;
        std::string body;
    };
    struct Install {
        std::uint64_t title_id = 0;
        Gamebanana::File file;
        Gamebanana::Mod mod;
        Versions versions;
        std::string hint;
        std::string says{}; // the game version its page names, for the player only
        std::vector<Gamebanana::File> parts{}; // of an archive in several files: all, in order
        ModParts::Scheme scheme = ModParts::Scheme::none;
        std::string url{}; // another source; then file.id is 0
        std::string phone{}; // the page a phone downloads it from: it comes from there (phone_file.h)
    };

    Answer get(const std::string& url, std::size_t most);
    void fetch_loop();
    void run(const Job& job);
    // The pictures come over several connections of their own, beside the questions to the site.
    void add_picture(Job job, bool first); // lock held
    void picture_loop();
    void run_picture(const Job& job);
    void add(Job job, bool first);
    void install_run(Install install);
    bool begin(Install install);
    void unpack(Install& install, const std::string& staging, std::string archive);
    // The archive (rar volumes: one to a line) in staging, or "" with why.
    std::string fetch_files(Install& install, const std::string& staging, std::string* why);
    std::string fetch_phone(Install& install, const std::string& staging, std::string* why);
    std::string fetch_source(Install& install, const std::string& staging, std::string* why);
    std::string together(const std::vector<std::string>& parts, ModParts::Scheme scheme, const std::string& staging,
                         std::string* why);
    bool ask(const std::string& warning, const std::string& yes, const std::string& no);
    void leave_page(std::uint64_t mod); // lock held
    void failed_source(const std::string& url, const std::string& why);
    std::string work() const; // where downloads keep their own folders
    void finish(pe::ui::ModInstall::Stage stage, std::string message);
    void changed() { ++revision_; }
    void start_list(int number, bool pause = false);
    void rebuild(); // list_.mods from found_, as the filters have it
    void settle();  // after answers: still waiting, a further page by itself, or done
    void sort_found();
    void want_detail(std::uint64_t mod);
    void run_mine(const Job& job, const std::string& body);
    std::string chosen_label() const;
    bool covered(const std::string& hint) const; // by one of the installed versions
    bool fits(std::uint64_t mod) const;
    void add_categories();
    void join_install();

    Setup setup_;
    std::mutex lock_;
    std::condition_variable wake_;
    std::deque<Job> jobs_;
    pthread_t fetcher_{};
    bool fetching_ = false;
    std::condition_variable picture_wake_;
    std::deque<Job> picture_jobs_;
    std::vector<pthread_t> picture_threads_;
    std::map<std::string, int> picture_tries_; // by file: how often it did not come
    std::atomic<bool> quit_{false};
    std::atomic<unsigned> revision_{1};
    std::atomic<unsigned> session_{1};
    std::chrono::steady_clock::time_point last_request_{};
    std::chrono::steady_clock::time_point back_off_until_{};
    int failures_ = 0;

    // Under lock_.
    std::uint64_t title_id_ = 0;
    std::string title_name_;
    pe::ui::BrowseQuery query_;
    Versions versions_;
    std::vector<Stream> streams_;
    std::vector<Gamebanana::Mod> found_; // every mod listed so far, in order
    std::map<std::uint64_t, Detail> details_;
    int details_waiting_ = 0; // asked for because a filter needs them
    int mine_waiting_ = 0;    // the installed mods' pages, for the Installed filter
    std::size_t want_ = 0;    // rows the list should reach before it stops asking by itself
    int auto_left_ = 0;       // further pages it may still ask for by itself
    int waiting_ = 0;                    // lists of the page asked for, not yet in
    std::uint64_t game_ = 0;
    std::map<std::uint64_t, Nexus::Game> nexus_games_; // by title, for the session; id 0: the site has none
    bool nexus_wanted() const; // the filters leave its mods in
    void ask_nexus();
    void nexus_list(int number, bool pause);
    std::string nexus_domain(std::uint64_t mod) const;
    pe::ui::BrowseList list_;
    int pages_ = 0;
    std::uint64_t mod_wanted_ = 0;
    Gamebanana::Page page_;
    bool page_busy_ = false;
    std::string page_error_;
    std::map<std::string, std::string> answers_; // the session's answers, by address
    std::map<std::uint64_t, Gamebanana::Picture> pictures_; // the listed mods' first picture
    std::set<std::string> asked_;                           // pictures queued, or given up
    std::map<std::uint64_t, std::vector<Gamebanana::Mod>> incoming_; // a page's lists, by stream
    std::set<std::string> newer_;
    std::uint64_t newer_title_ = 0;

    pe::ui::ModInstall install_;
    std::optional<Installed> installed_;
    pthread_t installer_{};
    bool installing_ = false;
    std::atomic<bool> stop_install_{false};
    std::condition_variable answered_;
    int answer_ = 0; // to the confirmation: 1 go on, -1 not
    int choice_ = -2; // of the files asked about: -2 not yet, -1 none
    std::atomic<bool> pause_{false};
    std::atomic<bool> reopen_{false};
    bool retry_asked_ = false; // the question under way goes with the mod's page
    std::map<std::string, std::string> notes_;                        // a source's address -> why it failed
    std::map<std::uint64_t, std::vector<ModLinks::Link>> found_links_; // links a mod's downloads held
};
} // namespace Eden
