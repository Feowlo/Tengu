// SPDX-License-Identifier: GPL-3.0-or-later
// See mod_browser.h.
#include "mod_browser.h"
#include "phone_file.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <exception>
#include <filesystem>
#include <utility>

#include "leftovers.h"
#include "md5.h"
#include "pe/core/strings.hpp"
#include "remote/http.h"

namespace Eden {
namespace {
namespace fs = std::filesystem;
using pe::fill;
using pe::tr;
namespace GB = Gamebanana;
namespace MI = ModInstall;
using Stage = pe::ui::ModInstall::Stage;

constexpr auto kGap = std::chrono::milliseconds(150); // between two requests to the site
constexpr auto kAutoGap = std::chrono::milliseconds(400); // before a page nobody pressed for
constexpr std::uint64_t kPictureCache = 48ull << 20;
constexpr std::size_t kPictureThreads = 4;
constexpr int kPictureTries = 4; // then it stays without
constexpr int kThumbWidth = 224, kThumbHeight = 126, kShotWidth = 576, kShotHeight = 324;

bool StartThread(pthread_t* thread, void* (*run)(void*), void* user) {
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) != 0) return false;
    // 2 MiB of stack, as the art thread's (the console's default is small).
    const bool made = pthread_attr_setstacksize(&attributes, 2u << 20) == 0 &&
                      pthread_create(thread, &attributes, run, user) == 0;
    pthread_attr_destroy(&attributes);
    return made;
}

// The oldest kept pictures go once they are more than the cap.
void TrimPictures(const std::string& folder) {
    std::error_code error;
    std::vector<std::pair<fs::file_time_type, fs::path>> files;
    std::uint64_t total = 0;
    for (const auto& entry : Mods::ListFolder(folder)) {
        const std::uintmax_t size = fs::file_size(entry.path(), error);
        if (error) continue;
        total += size;
        files.emplace_back(fs::last_write_time(entry.path(), error), entry.path());
    }
    std::sort(files.begin(), files.end());
    for (const auto& [time, path] : files) {
        if (total <= kPictureCache) break;
        const std::uintmax_t size = fs::file_size(path, error);
        if (!error && ::unlink(path.c_str()) == 0) total -= std::min<std::uint64_t>(total, size);
    }
}

std::string PictureFile(const std::string& cache, const std::string& url, int width) {
    Md5 sum;
    sum.Add(url.data(), url.size());
    return cache + "/pictures/" + sum.Hex() + "-" + std::to_string(width) + ".tga";
}

const char* ErrorText(MI::Error error) {
    switch (error) {
    case MI::Error::bad_archive: return TR("The download could not be unpacked. Nothing was installed.");
    case MI::Error::encrypted: return TR("The archive is protected with a password. Nothing was installed.");
    case MI::Error::multi_part: return TR("This is one part of an archive in several parts. Nothing was installed.");
    case MI::Error::unsupported: return TR("The archive is packed in a way that can't be unpacked here. Nothing was installed.");
    case MI::Error::unsafe: return TR("The archive has unsafe file names or links. Nothing was installed.");
    case MI::Error::too_large: return TR("The archive is too big to unpack. Nothing was installed.");
    case MI::Error::not_recognised: return TR("This mod's layout isn't recognised. Nothing was installed.");
    case MI::Error::not_console: return TR("This is a program for a computer, not a console mod.");
    case MI::Error::other_game: return TR("This mod is for another game. Nothing was installed.");
    case MI::Error::no_space: return TR("Not enough free space. Nothing was installed.");
    case MI::Error::cancelled: return TR("Cancelled. Nothing was installed.");
    default: return TR("Could not save the mod. Check that the game files folder can be written to.");
    }
}

// Either site's page of a mod: where to ask for it, and what the answer says.
std::string PageUrl(std::uint64_t mod) { return Nexus::Is(mod) ? Nexus::ModUrl(mod) : GB::ModUrl(mod); }
bool ReadPage(const std::string& body, std::uint64_t mod, GB::Page* page) {
    return Nexus::Is(mod) ? Nexus::ParsePage(body, page) : GB::ParsePage(body, page);
}
GB::Refusal RefusedFile(std::uint64_t mod, const GB::File& file) { return Nexus::Is(mod) ? Nexus::Refused(file) : GB::Refused(file); }
} // namespace

// (what a closed app left is cleared at its start: mod_temp.h CleanAll)
ModBrowser::ModBrowser(Setup setup) : setup_(std::move(setup)) {}

ModBrowser::~ModBrowser() {
    {
        const std::lock_guard lock(lock_);
        quit_ = true;
        stop_install_ = true;
        answer_ = -1;
        choice_ = -1;
        jobs_.clear();
        picture_jobs_.clear();
    }
    wake_.notify_all();
    picture_wake_.notify_all();
    answered_.notify_all();
    for (const pthread_t thread : picture_threads_) pthread_join(thread, nullptr);
    if (fetching_) pthread_join(fetcher_, nullptr);
    join_install();
}

void ModBrowser::join_install() {
    if (installing_) pthread_join(installer_, nullptr);
    installing_ = false;
}

// ---- asking ----

void ModBrowser::add(Job job, bool first) {
    job.session = session_;
    if (!fetching_) {
        fetching_ = StartThread(&fetcher_, [](void* self) -> void* {
            static_cast<ModBrowser*>(self)->fetch_loop();
            return nullptr;
        }, this);
        if (!fetching_) return;
    }
    if (first) jobs_.push_front(std::move(job));
    else jobs_.push_back(std::move(job));
    wake_.notify_all();
}

void ModBrowser::add_picture(Job job, bool first) {
    job.session = session_;
    while (picture_threads_.size() < kPictureThreads) {
        pthread_t thread{};
        if (!StartThread(&thread, [](void* self) -> void* {
                static_cast<ModBrowser*>(self)->picture_loop();
                return nullptr;
            }, this))
            break;
        picture_threads_.push_back(thread);
    }
    if (first) picture_jobs_.push_front(std::move(job));
    else picture_jobs_.push_back(std::move(job));
    picture_wake_.notify_all(); // (one that waits to try again must not be the only one woken)
}

void ModBrowser::open(std::uint64_t title_id, const std::string& name, const pe::ui::BrowseQuery& query,
                      Versions versions) {
    const std::lock_guard lock(lock_);
    ++session_;
    jobs_.clear();
    picture_jobs_.clear();
    picture_tries_.clear();
    asked_.clear();
    title_id_ = title_id;
    title_name_ = name;
    query_ = query;
    query_.sort = std::clamp(query_.sort, 0, GB::kSorts - 1);
    versions_ = std::move(versions);
    const std::vector<pe::ui::BrowseCategory> kept = game_ != 0 ? list_.categories : std::vector<pe::ui::BrowseCategory>{};
    const std::uint64_t before = game_;
    list_ = {};
    found_.clear();
    incoming_.clear();
    pages_ = 0;
    waiting_ = 0;
    details_waiting_ = 0;
    mine_waiting_ = 0;
    want_ = kScreen;
    auto_left_ = query_.fits ? kAutoFitPages : kAutoPages;
    mod_wanted_ = 0;
    failures_ = 0;
    game_ = GB::KnownGame(title_id, name);
    if (game_ == 0) {
        char title[17];
        std::snprintf(title, sizeof(title), "%016llX", static_cast<unsigned long long>(title_id));
        game_ = GB::Chosen(setup_.choices, title);
    }
    if (game_ == before) list_.categories = kept;
    // The lists this query is made of. All of them: the site combines a category with featured.
    // Any of them: a list of each, and the plain one when a filter only this side knows is on.
    // Installed is answered from the console: its mods' own pages, whatever the lists hold.
    const bool only_installed = query_.installed && !query_.any;
    streams_.clear();
    if (query_.any) {
        for (const std::uint64_t category : query_.categories) streams_.push_back({category, false, false});
        if (query_.featured) streams_.push_back({0, true, false});
        if (query_.fits || query_.has_file || (streams_.empty() && !query_.installed)) streams_.push_back({});
    } else if (!only_installed) {
        for (const std::uint64_t category : query_.categories) streams_.push_back({category, query_.featured, false});
        if (streams_.empty()) streams_.push_back({0, query_.featured, false});
    }
    if (query_.installed) {
        std::set<std::uint64_t> mine;
        for (const auto& [folder, source] : MI::Installed(setup_.mods, title_id)) mine.insert(source.mod);
        for (const std::uint64_t mod : mine) {
            ++mine_waiting_;
            add({Job::mine, mod, query_.categories.empty() ? 0 : 1, PageUrl(mod), {}}, false);
        }
    }
    if (game_ != 0) {
        start_list(1);
        add_categories();
    } else {
        list_.busy = true;
        add({Job::search, 0, 0, GB::SearchUrl(name), {}}, true);
    }
    ask_nexus();
    changed();
}

// ---- the other site ----

// It knows neither GameBanana's categories nor its featured mods.
bool ModBrowser::nexus_wanted() const {
    if (query_.installed && !query_.any) return false;
    return query_.categories.empty() && !query_.featured;
}

// Its list joins the others once the game is found there; first in line, so that the first page has both.
void ModBrowser::ask_nexus() {
    if (!nexus_wanted()) return;
    if (const auto known = nexus_games_.find(title_id_); known != nexus_games_.end()) {
        if (known->second.id == 0) return;
        streams_.push_back({0, false, true, true});
        if (waiting_ > 0) nexus_list(1, false);
        return;
    }
    if (const std::string words = Nexus::SearchWords(title_name_); words.size() > 2)
        add({Job::nexus_game, 0, 0, Nexus::GameUrl(words), {}}, true);
}

void ModBrowser::nexus_list(int number, bool pause) {
    ++waiting_;
    add({Job::list, streams_.size() - 1, number,
         Nexus::ListUrl(nexus_games_[title_id_].domain, static_cast<GB::Sort>(query_.sort), number, query_.name), {}, 0, 0, 0, pause},
        false);
}

std::string ModBrowser::nexus_domain(std::uint64_t mod) const {
    for (const auto& [title, game] : nexus_games_)
        if (game.id == Nexus::GameOf(mod)) return game.domain;
    return {};
}

void ModBrowser::add_categories() {
    if (list_.categories.empty()) add({Job::categories, game_, 0, GB::GameUrl(game_), {}}, false);
}

void ModBrowser::start_list(int number, bool pause) {
    list_.busy = true;
    list_.error.clear();
    incoming_.clear();
    waiting_ = 0;
    for (std::size_t n = 0; n < streams_.size(); ++n) {
        const Stream& stream = streams_[n];
        if (number > 1 && !stream.more) continue;
        if (stream.nexus) { // (always the last)
            nexus_list(number, pause);
            continue;
        }
        if (game_ == 0) continue;
        const GB::ListFilter filter{query_.name, stream.category, stream.featured};
        ++waiting_;
        add({Job::list, n, number, GB::ListUrl(game_, static_cast<GB::Sort>(query_.sort), number, filter), {}, 0, 0, 0,
             pause},
            false);
    }
    if (waiting_ == 0) settle();
}

// Whether the list is whole, waits for answers, or goes on by itself: a filter that leaves less
// than a screen of a page must not look like the end.
void ModBrowser::settle() {
    if (waiting_ > 0 || mine_waiting_ > 0 || details_waiting_ > 0) {
        list_.busy = true;
        return;
    }
    list_.busy = false;
    if (list_.pick || !list_.error.empty() || !list_.more || auto_left_ <= 0) return;
    rebuild();
    if (list_.mods.size() >= want_) return;
    --auto_left_;
    start_list(pages_ + 1, true);
}

std::string ModBrowser::chosen_label() const {
    for (const Compat::Build& build : versions_.builds)
        if (build.update == versions_.chosen) return build.label;
    return {};
}

bool ModBrowser::fits(std::uint64_t mod) const {
    const auto found = details_.find(mod);
    if (found == details_.end()) return false;
    return std::any_of(found->second.hints.begin(), found->second.hints.end(), [&](const std::string& hint) { return covered(hint); });
}

bool ModBrowser::covered(const std::string& hint) const {
    return std::any_of(versions_.builds.begin(), versions_.builds.end(),
                       [&](const Compat::Build& build) { return GB::HintCovers(hint, build.label); });
}

void ModBrowser::want_detail(std::uint64_t mod) {
    if (details_.contains(mod) || !asked_.insert("detail " + std::to_string(mod)).second) return;
    add({Job::detail, mod, 0, PageUrl(mod), {}}, false);
}

// Lists merged from several questions, in the order asked for, where the answers carry what it
// goes by (a list's answers have no download counts).
void ModBrowser::sort_found() {
    if (streams_.size() < 2 && !query_.installed) return;
    const auto sort = static_cast<GB::Sort>(query_.sort);
    if (sort == GB::Sort::most_downloaded &&
        !std::all_of(found_.begin(), found_.end(), [&](const GB::Mod& mod) { return mod.downloads != 0 || details_.contains(mod.id); }))
        return;
    const auto downloads = [&](const GB::Mod& mod) {
        const auto found = details_.find(mod.id);
        return found != details_.end() ? found->second.downloads : mod.downloads;
    };
    std::stable_sort(found_.begin(), found_.end(), [&](const GB::Mod& a, const GB::Mod& b) {
        switch (sort) {
        case GB::Sort::most_liked: return a.likes > b.likes;
        case GB::Sort::most_viewed: return a.views > b.views;
        case GB::Sort::newest: return a.added > b.added;
        case GB::Sort::latest_updated: return a.modified > b.modified;
        case GB::Sort::by_name: return Mods::Lower(a.name) < Mods::Lower(b.name);
        default: return downloads(a) > downloads(b);
        }
    });
}

void ModBrowser::pick(std::uint64_t game) {
    const std::lock_guard lock(lock_);
    if (game == 0 || !list_.pick) return;
    char title[17];
    std::snprintf(title, sizeof(title), "%016llX", static_cast<unsigned long long>(title_id_));
    (void)GB::Choose(setup_.choices, title, game);
    game_ = game;
    const auto kept = std::move(list_.categories);
    list_ = {};
    pages_ = 0;
    auto_left_ = query_.fits ? kAutoFitPages : kAutoPages;
    start_list(1);
    add_categories();
    changed();
}

void ModBrowser::more() {
    const std::lock_guard lock(lock_);
    if (list_.busy || !list_.more) return;
    rebuild();
    want_ = list_.mods.size() + kScreen;
    auto_left_ = query_.fits ? kAutoFitPages : kAutoPages;
    start_list(pages_ + 1);
    changed();
}

void ModBrowser::retry() {
    const std::lock_guard lock(lock_);
    failures_ = 0;
    back_off_until_ = {};
    asked_.clear();
    if (mod_wanted_ != 0 && !page_error_.empty()) {
        page_error_.clear();
        page_busy_ = true;
        add({Job::page, mod_wanted_, 0, PageUrl(mod_wanted_), {}}, true);
    } else if (!list_.error.empty()) {
        if (game_ != 0 || pages_ > 0) {
            start_list(pages_ + 1);
        } else {
            list_ = {};
            list_.busy = true;
            add({Job::search, 0, 0, GB::SearchUrl(title_name_), {}}, true);
        }
    }
    changed();
}

// What is listed of the mods found: the sensitive ones only when asked for, and the filters.
void ModBrowser::rebuild() {
    const bool sensitive = setup_.show_sensitive && setup_.show_sensitive();
    const auto installed = MI::Installed(setup_.mods, title_id_);
    const std::string wanted = Mods::Lower(query_.name);
    list_.mods.clear();
    for (const GB::Mod& mod : found_) {
        if (mod.rated && !sensitive) continue;
        bool has = false, update = false;
        for (const auto& [folder, source] : installed)
            if (source.mod == mod.id) {
                has = true;
                update |= newer_title_ == title_id_ && newer_.contains(folder);
            }
        // (the site matches the name in its lists; an installed mod's page did not go through one)
        if (query_.installed && has && !wanted.empty() && Mods::Lower(mod.name).find(wanted) == std::string::npos) continue;
        const bool fit = fits(mod.id);
        const std::pair<bool, bool> kinds[] = {
            {!query_.categories.empty(), std::find(query_.categories.begin(), query_.categories.end(), mod.category) !=
                                             query_.categories.end()},
            {query_.featured, mod.featured},
            {query_.fits, fit},
            {query_.installed, has},
            {query_.has_file, mod.has_files},
        };
        bool some = false, one = false, all = true;
        for (const auto& [on, matches] : kinds) {
            if (!on) continue;
            some = true;
            one |= matches;
            all &= matches;
        }
        if (some && !(query_.any ? one : all)) continue;
        const auto detail = details_.find(mod.id);
        pe::ui::BrowseMod shown{mod.id, mod.name, mod.author, mod.version, has, mod.rated};
        shown.likes = mod.likes;
        shown.downloads = detail != details_.end() ? static_cast<std::int64_t>(detail->second.downloads) : -1;
        shown.update = update;
        shown.fits = fit;
        shown.link_only = !mod.has_files;
        shown.site = Nexus::Is(mod.id) ? Nexus::kName : "";
        list_.mods.push_back(std::move(shown));
    }
}

// An installed mod's page, for the Installed filter; without an answer, what its folder says.
void ModBrowser::run_mine(const Job& job, const std::string& body) {
    GB::Page page;
    GB::Mod mod;
    const bool read = !body.empty() && ReadPage(body, job.id, &page) && page.mod.id == job.id;
    if (read) {
        mod = page.mod;
        Detail detail{mod.downloads, {}};
        for (const GB::File& file : page.files)
            if (!file.hint.empty()) detail.hints.push_back(file.hint);
        details_[mod.id] = std::move(detail);
    } else {
        for (const auto& [folder, source] : MI::Installed(setup_.mods, title_id_, job.id)) {
            mod.id = source.mod;
            mod.name = folder;
            mod.version = source.version;
            mod.has_files = true;
        }
    }
    if (mod.id == 0) return;
    const auto had = std::find_if(found_.begin(), found_.end(), [&](const GB::Mod& has) { return has.id == mod.id; });
    if (had == found_.end()) {
        found_.push_back(mod);
        pictures_[mod.id] = mod.picture;
    }
}

void ModBrowser::close() {
    const std::lock_guard lock(lock_);
    leave_page(0);
    ++session_;
    jobs_.clear();
    picture_jobs_.clear();
    picture_tries_.clear();
    asked_.clear();
    list_.busy = false;
    page_busy_ = false;
}

pe::ui::BrowseList ModBrowser::list() {
    const std::lock_guard lock(lock_);
    if (!list_.pick) rebuild();
    return list_;
}

void ModBrowser::mod(std::uint64_t id) {
    const std::lock_guard lock(lock_);
    leave_page(id);
    mod_wanted_ = id;
    page_ = {};
    page_error_.clear();
    page_busy_ = id != 0;
    if (id != 0) add({Job::page, id, 0, PageUrl(id), {}}, true);
    changed();
}

pe::ui::BrowsePage ModBrowser::page() {
    const std::lock_guard lock(lock_);
    pe::ui::BrowsePage page;
    page.id = mod_wanted_;
    page.busy = page_busy_;
    page.error = page_error_;
    if (page_.mod.id != mod_wanted_ || page_.mod.id == 0) return page;
    page.name = page_.mod.name;
    page.author = page_.mod.author;
    page.version = page_.mod.version;
    page.downloads = page_.mod.downloads;
    page.obsolete = page_.mod.obsolete;
    page.site = Nexus::Is(mod_wanted_) ? Nexus::kName : "";
    page.text = page_.text;
    if (setup_.fetcher) {
        std::vector<ModLinks::Link> links = page_.links;
        if (const auto extra = found_links_.find(mod_wanted_); extra != found_links_.end())
            for (const ModLinks::Link& link : extra->second) ModLinks::Add(links, link.url, link.label);
        ModLinks::Order(links);
        for (std::size_t i = 0; i < links.size(); ++i) {
            const ModLinks::Link& link = links[i];
            pe::ui::BrowseSource source{link.url, link.host, link.label, static_cast<int>(link.kind), false, {}};
            for (std::size_t before = 0; before < i; ++before) source.same |= ModLinks::Mirrors(links[before], link);
            if (const auto note = notes_.find(link.url); note != notes_.end()) source.note = note->second;
            page.sources.push_back(std::move(source));
        }
    }
    page.pictures = static_cast<int>(page_.pictures.size());
    page.installed = !MI::Installed(setup_.mods, title_id_, mod_wanted_).empty();
    std::string label;
    for (const Compat::Build& build : versions_.builds)
        if (build.update == versions_.chosen) label = build.label;
    int newest = -1, fitting = -1;
    bool said = false, exact = false;
    for (const GB::File& file : page_.files) {
        pe::ui::BrowseFile shown{file.id, file.size, file.downloads, file.name, {}};
        switch (RefusedFile(mod_wanted_, file)) {
        case GB::Refusal::unchecked: shown.refusal = Nexus::Is(mod_wanted_) ? tr("Failed Nexus Mods' checks") : tr("Failed GameBanana's checks"); break;
        case GB::Refusal::too_large: shown.refusal = tr("Too large"); break;
        case GB::Refusal::not_zip: shown.refusal = tr("This kind of file can't be installed"); break;
        case GB::Refusal::none: break;
        }
        shown.version = file.version;
        if (file.added != 0) {
            const std::time_t when = static_cast<std::time_t>(file.added);
            std::tm date{};
            char text[16]{};
            if (gmtime_r(&when, &date) && std::strftime(text, sizeof(text), "%Y-%m-%d", &date)) shown.date = text;
        }
        shown.says = file.hint;
        shown.fits = covered(file.hint);
        shown.older = file.archived;
        said |= !file.hint.empty();
        const int at = static_cast<int>(page.files.size());
        if (shown.refusal.empty()) {
            if (newest < 0 && !file.archived) newest = at;
            // (for the version that starts first, then for any that is installed)
            if (GB::HintCovers(file.hint, label) && (fitting < 0 || !exact)) fitting = at, exact = true;
            else if (fitting < 0 && shown.fits) fitting = at;
        }
        page.files.push_back(std::move(shown));
    }
    page.preferred = std::max(0, fitting >= 0 ? fitting : newest);
    if (fitting < 0 && said && !label.empty())
        page.note = fill(tr("None of the files says it is for {0}, so the newest is selected."), {label});
    return page;
}

std::string ModBrowser::thumbnail(std::uint64_t id, bool* waits) {
    const std::lock_guard lock(lock_);
    want_detail(id); // the card is shown: its download count and versions
    const auto found = pictures_.find(id);
    if (found == pictures_.end() || found->second.small.empty()) return {};
    const std::string file = PictureFile(setup_.cache, found->second.small, kThumbWidth);
    std::error_code error;
    if (fs::exists(file, error)) return file;
    if (asked_.insert(file).second)
        add_picture({Job::picture, id, 0, found->second.small, file, kThumbWidth, kThumbHeight}, false);
    const auto tried = picture_tries_.find(file);
    *waits = tried == picture_tries_.end() || tried->second < kPictureTries;
    return {};
}

std::string ModBrowser::shot(int index) {
    const std::lock_guard lock(lock_);
    if (page_.mod.id != mod_wanted_ || index < 0 || index >= static_cast<int>(page_.pictures.size())) return {};
    const std::string& url = page_.pictures[static_cast<std::size_t>(index)].large;
    const std::string file = PictureFile(setup_.cache, url, kShotWidth);
    std::error_code error;
    if (fs::exists(file, error)) return file;
    if (asked_.insert(file).second) add_picture({Job::picture, mod_wanted_, 0, url, file, kShotWidth, kShotHeight}, true);
    return {};
}

// ---- the fetching thread ----

ModBrowser::Answer ModBrowser::get(const std::string& url, std::size_t most) {
    struct State {
        ModBrowser* self;
        Answer answer;
        std::size_t most;
        unsigned session;
    } state{this, {}, most, session_};
    remote_http_request request{};
    request.url = url.c_str();
    const std::string question = Nexus::Question(url) ? Nexus::Body(url) : std::string{};
    if (Nexus::Question(url)) {
        request.url = Nexus::kApi;
        request.method = "POST";
        request.body = question.c_str();
        request.body_size = question.size();
        request.content_type = "application/json";
    }
    request.timeout_ms = 30000;
    request.https_only = 1;
    request.user = &state;
    request.sink = [](void* user, const void* data, size_t size) -> int {
        auto& to = *static_cast<State*>(user);
        if (to.answer.body.size() + size > to.most) return 0;
        to.answer.body.append(static_cast<const char*>(data), size);
        return 1;
    };
    request.stop = [](void* user) -> int {
        const auto& to = *static_cast<State*>(user);
        return to.self->quit_ || to.session != to.self->session_ ? 1 : 0;
    };
    remote_http_result result{};
    const int code = remote_http_run(&request, &result);
    std::fprintf(stderr, "[Tengu] mods: GET %s -> curl %d, HTTP %d, %llu bytes%s%s\n", url.c_str(),
                 result.curl_code, result.status, static_cast<unsigned long long>(result.received),
                 code != 0 ? ": " : "", code != 0 ? result.error : "");
    state.answer.sent = code == 0;
    state.answer.status = result.status;
    return std::move(state.answer);
}

void ModBrowser::fetch_loop() {
    Leftovers::Wait(); // the kept pictures' half-written files are swept before any is written
    for (;;) {
        Job job;
        {
            std::unique_lock lock(lock_);
            wake_.wait(lock, [&] { return quit_ || !jobs_.empty(); });
            if (quit_) return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        try {
            run(job);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "[Tengu] mods: %s\n", error.what());
        }
    }
}

void ModBrowser::picture_loop() {
    Leftovers::Wait();
    for (;;) {
        Job job;
        {
            std::unique_lock lock(lock_);
            picture_wake_.wait(lock, [&] { return quit_ || !picture_jobs_.empty(); });
            if (quit_) return;
            job = std::move(picture_jobs_.front());
            picture_jobs_.pop_front();
        }
        try {
            run_picture(job);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "[Tengu] mods: %s\n", error.what());
        }
    }
}

void ModBrowser::run_picture(const Job& job) {
    if (job.session != session_ || !setup_.keep_picture) return;
    const Answer answer = get(job.url, GB::kMaxPicture);
    if (job.session != session_ || quit_) return;
    if (answer.sent && answer.status == 200) {
        (void)MI::MakeFolders(setup_.cache + "/pictures");
        const std::string staged = job.file + ".new";
        if (setup_.keep_picture(answer.body, staged, job.width, job.height) && std::rename(staged.c_str(), job.file.c_str()) == 0) {
            const std::lock_guard lock(lock_);
            TrimPictures(setup_.cache + "/pictures");
            changed();
            return;
        }
    }
    // It did not come: again after a pause, a longer one each time.
    std::unique_lock lock(lock_);
    int& tries = picture_tries_[job.file];
    tries = answer.sent && (answer.status == 200 || answer.status == 404) ? kPictureTries : tries + 1; // (no use asking again)
    if (tries >= kPictureTries) return changed();
    picture_wake_.wait_for(lock, std::chrono::seconds(1 << tries), [&] { return quit_ || job.session != session_; });
    if (!quit_ && job.session == session_) add_picture(job, false);
}

void ModBrowser::run(const Job& job) {
    if (job.session != session_) return;
    std::string body;
    std::string error;
    {
        const std::lock_guard lock(lock_);
        if (const auto found = answers_.find(job.url); found != answers_.end()) body = found->second;
    }
    if (body.empty() && job.pause) {
        std::unique_lock lock(lock_);
        wake_.wait_for(lock, kAutoGap, [&] { return quit_ || job.session != session_; });
        if (quit_ || job.session != session_) return;
    }
    if (body.empty()) {
        // After failures the site is left alone for a while; a Try again ends that.
        const auto now = std::chrono::steady_clock::now();
        if (now < back_off_until_) {
            error = Nexus::Question(job.url) ? tr("Nexus Mods did not answer. Try again later.") : tr("GameBanana did not answer. Try again later.");
        } else {
            std::this_thread::sleep_until(last_request_ + kGap);
            Answer answer = get(job.url, GB::kMaxAnswer);
            last_request_ = std::chrono::steady_clock::now();
            if (job.session != session_ || quit_) return;
            if (!answer.sent || answer.status != 200) {
                // (the other site's silence is no reason to leave this one alone)
                if (!Nexus::Question(job.url)) failures_ = std::min(failures_ + 1, 6);
                if (answer.status == 429 || failures_ >= 3)
                    back_off_until_ = last_request_ + std::chrono::seconds(5 << failures_);
                error = answer.status == 0 ? tr("No internet connection. Try again later.") :
                        Nexus::Question(job.url) ? tr("Nexus Mods did not answer. Try again later.") :
                                             tr("GameBanana did not answer. Try again later.");
            } else {
                failures_ = 0;
                body = std::move(answer.body);
            }
        }
    }
    // An installed mod's root category, for the category filter: its own page does not name it.
    std::uint64_t root = 0;
    if (job.kind == Job::mine && job.number == 1 && !body.empty() && !Nexus::Is(job.id)) {
        std::this_thread::sleep_until(last_request_ + kGap);
        const Answer answer = get(GB::RootUrl(job.id), GB::kMaxAnswer);
        last_request_ = std::chrono::steady_clock::now();
        if (job.session != session_ || quit_) return;
        if (answer.sent && answer.status == 200) root = GB::ParseRoot(answer.body);
    }

    const std::lock_guard lock(lock_);
    if (job.session != session_) return;
    bool read = false;
    if (job.kind == Job::search) {
        std::vector<GB::Game> games;
        read = !body.empty() && GB::ParseSearch(body, &games);
        list_.busy = false;
        const bool only_installed = query_.installed && !query_.any;
        if (read) {
            if (const std::uint64_t exact = GB::ExactGame(games, title_id_, title_name_); exact != 0) {
                game_ = exact;
                start_list(1);
                add_categories();
            } else if (!games.empty() && !only_installed) {
                list_.pick = true;
                for (const GB::Game& game : games) list_.games.push_back({game.id, game.name});
            } else if (!only_installed && !streams_.empty() && streams_.back().nexus) {
                start_list(1); // only the other site has it
            } else {
                settle();
            }
        } else if (!only_installed) {
            list_.error = !error.empty() ? error : tr("The list of mods could not be read.");
        } else {
            settle();
        }
    } else if (job.kind == Job::nexus_game) {
        Nexus::Game game;
        read = !body.empty() && Nexus::ParseGame(body, title_name_, &game);
        if (read) {
            nexus_games_[title_id_] = game;
            ask_nexus();
        }
    } else if (job.kind == Job::list) {
        GB::List list;
        const bool nexus = streams_[job.id].nexus;
        read = !body.empty() && (nexus ? Nexus::ParseList(body, &list) : GB::ParseList(body, &list));
        if (read && nexus && !query_.fits)
            for (const GB::Mod& mod : list.mods) details_[mod.id] = {mod.downloads, {}}; // (its lists say it already)
        if (read) {
            streams_[job.id].more = static_cast<std::uint64_t>(job.number) * GB::kPerPage < list.total;
            incoming_[job.id] = std::move(list.mods);
        } else if (nexus && game_ != 0) {
            streams_[job.id].more = false; // GameBanana's mods are listed all the same
        } else {
            list_.error = !error.empty() ? error : tr("The list of mods could not be read.");
        }
        if (--waiting_ <= 0) {
            if (!list_.error.empty()) {
                // (asked again as a whole: what did arrive is kept for the session)
                incoming_.clear();
            } else {
                // Taken in turn from each list, once each.
                for (std::size_t at = 0, left = 1; left != 0; ++at) {
                    left = 0;
                    for (const auto& [stream, mods] : incoming_) {
                        if (at >= mods.size()) continue;
                        ++left;
                        const GB::Mod& mod = mods[at];
                        if (std::any_of(found_.begin(), found_.end(), [&](const GB::Mod& has) { return has.id == mod.id; }))
                            continue;
                        found_.push_back(mod);
                        pictures_[mod.id] = mod.picture;
                        // Which versions a mod is for is on its own page: asked for, when filtered by.
                        if (query_.fits && !details_.contains(mod.id)) {
                            ++details_waiting_;
                            add({Job::detail, mod.id, 1, PageUrl(mod.id), {}}, false);
                        }
                    }
                }
                incoming_.clear();
                pages_ = job.number;
                list_.more = std::any_of(streams_.begin(), streams_.end(), [](const Stream& s) { return s.more; });
                sort_found();
            }
            settle();
        }
    } else if (job.kind == Job::categories) {
        std::vector<GB::Category> categories;
        read = !body.empty() && GB::ParseCategories(body, &categories);
        if (read && job.id == game_) {
            list_.categories.clear();
            for (const GB::Category& category : categories)
                list_.categories.push_back({category.id, category.count, category.name});
        }
    } else if (job.kind == Job::detail) {
        GB::Page page;
        read = !body.empty() && ReadPage(body, job.id, &page) && page.mod.id == job.id;
        if (read) {
            Detail detail{page.mod.downloads, {}};
            for (const GB::File& file : page.files)
                if (!file.hint.empty()) detail.hints.push_back(file.hint);
            details_[job.id] = std::move(detail);
        }
        if (job.number == 1 && --details_waiting_ <= 0) settle();
    } else if (job.kind == Job::mine) {
        run_mine(job, body);
        if (root != 0)
            for (GB::Mod& mod : found_)
                if (mod.id == job.id) mod.category = root;
        read = !body.empty();
        if (--mine_waiting_ <= 0) {
            sort_found();
            settle();
        }
    } else if (job.kind == Job::page) {
        if (job.id != mod_wanted_) return;
        GB::Page page;
        read = !body.empty() && ReadPage(body, job.id, &page) && page.mod.id == job.id;
        page_busy_ = false;
        if (read) page_ = std::move(page);
        else page_error_ = !error.empty() ? error : tr("This mod's page could not be read.");
    } else if (job.kind == Job::update) {
        GB::Page page;
        read = !body.empty() && ReadPage(body, job.id, &page) && page.mod.id == job.id;
        if (read)
            for (const auto& [folder, source] : MI::Installed(setup_.mods, newer_title_, job.id))
                if (source.file != 0 && GB::Newer(page, source.file, source.added, source.game))
                    newer_.insert(folder);
    }
    if (read) answers_[job.url] = std::move(body);
    changed();
}

void ModBrowser::check_updates(std::uint64_t title_id) {
    const std::lock_guard lock(lock_);
    if (title_id != newer_title_) newer_.clear();
    newer_title_ = title_id;
    std::set<std::uint64_t> mods;
    for (const auto& [folder, source] : MI::Installed(setup_.mods, title_id)) mods.insert(source.mod);
    for (const std::uint64_t mod : mods) add({Job::update, mod, 0, PageUrl(mod), {}}, false);
}

std::set<std::string> ModBrowser::newer() {
    const std::lock_guard lock(lock_);
    return newer_;
}

// ---- installing ----

namespace {
constexpr std::uint64_t kAskAbove = 500ull << 20; // writing this much from the app takes long

std::string Megabytes(std::uint64_t bytes) { return std::to_string((bytes + (1u << 20) - 1) >> 20) + " MB"; }
} // namespace

bool ModBrowser::install(std::uint64_t file) {
    Install install;
    {
        const std::lock_guard lock(lock_);
        if (page_.mod.id != mod_wanted_) return false;
        const auto found = std::find_if(page_.files.begin(), page_.files.end(),
                                        [&](const GB::File& entry) { return entry.id == file; });
        if (found == page_.files.end() || RefusedFile(mod_wanted_, *found) != GB::Refusal::none) return false;
        install = {title_id_, *found, page_.mod, versions_, found->hint};
        install.says = found->hint.empty() ? GB::HintIn(page_.text, false) : found->hint;
        if (install.says.find(',') != std::string::npos && found->hint.empty()) install.says.clear(); // (several: not clear which)
        if (Nexus::Is(mod_wanted_)) {
            const std::string domain = nexus_domain(mod_wanted_);
            if (domain.empty()) return false;
            install.phone = Nexus::FileUrl(domain, mod_wanted_, file);
        }
        // In several files: all of them, or none.
        std::vector<std::string> names;
        for (const GB::File& entry : page_.files) names.push_back(entry.name);
        const ModParts::Set set = ModParts::SetOf(names, static_cast<std::size_t>(found - page_.files.begin()));
        if (!set.missing.empty()) {
            install_ = {};
            install_.stage = Stage::failed;
            install_.mod = page_.mod.id;
            install_.message = fill(tr("A part is missing: {0}. Nothing was installed."), {set.missing});
            changed();
            return true;
        }
        if (set.files.size() > 1 && install.phone.empty()) {
            install.scheme = set.scheme;
            for (const std::size_t index : set.files) {
                if (RefusedFile(mod_wanted_, page_.files[index]) != GB::Refusal::none) return false;
                install.parts.push_back(page_.files[index]);
            }
            install.file = install.parts.front();
        }
    }
    return begin(std::move(install));
}

bool ModBrowser::install_source(const std::string& url) {
    Install install;
    {
        const std::lock_guard lock(lock_);
        if (!setup_.fetcher || page_.mod.id != mod_wanted_) return false;
        install.title_id = title_id_;
        install.mod = page_.mod;
        install.versions = versions_;
        install.url = url;
        if (ModLinks::OnPhone(url)) install.phone = url;
    }
    return begin(std::move(install));
}

bool ModBrowser::begin(Install install) {
    {
        const std::lock_guard lock(lock_);
        if (install_.stage == Stage::downloading || install_.stage == Stage::installing ||
            install_.stage == Stage::confirm || install_.stage == Stage::choose)
            return false;
    }
    join_install();
    {
        const std::lock_guard lock(lock_);
        install_ = {};
        install_.stage = Stage::downloading;
        install_.mod = install.mod.id;
        install_.name = install.mod.name;
        install_.total = install.file.size;
        install_.source = install.url;
        stop_install_ = false;
        pause_ = false;
        reopen_ = false;
        answer_ = 0;
        choice_ = -2;
        notes_.erase(install.url);
    }
    struct Start {
        ModBrowser* self;
        Install install;
    };
    auto start = std::make_unique<Start>(Start{this, std::move(install)});
    installing_ = StartThread(&installer_, [](void* user) -> void* {
        const std::unique_ptr<Start> own(static_cast<Start*>(user));
        own->self->install_run(std::move(own->install));
        return nullptr;
    }, start.get());
    if (installing_) (void)start.release();
    else finish(Stage::failed, tr("Please wait and try again."));
    changed();
    return installing_;
}

void ModBrowser::finish(Stage stage, std::string message) {
    const std::lock_guard lock(lock_);
    install_.stage = stage;
    install_.message = std::move(message);
    install_.warning.clear();
    install_.choices.clear();
    install_.pausable = false;
    install_.reopenable = false;
    install_.phone.clear();
    changed();
}

bool ModBrowser::ask(const std::string& warning, const std::string& yes, const std::string& no) {
    std::unique_lock lock(lock_);
    if (stop_install_) return false;
    const Stage before = install_.stage;
    install_.stage = Stage::confirm;
    install_.warning = warning;
    install_.yes = yes;
    install_.no = no;
    answer_ = 0;
    changed();
    answered_.wait(lock, [&] { return answer_ != 0; });
    const bool go = answer_ > 0;
    install_.stage = before;
    install_.warning.clear();
    install_.yes.clear();
    install_.no.clear();
    changed();
    return go;
}

std::string ModBrowser::work() const {
    std::string mods = setup_.mods;
    while (mods.size() > 1 && mods.back() == '/') mods.pop_back();
    const std::size_t slash = mods.find_last_of('/');
    return slash == std::string::npos ? std::string{"."} : mods.substr(0, slash);
}

void ModBrowser::failed_source(const std::string& url, const std::string& why) {
    if (url.empty()) return;
    const std::lock_guard lock(lock_);
    notes_[url] = why;
}

// GameBanana's own file, or all its parts: each with the size and the sum the site says.
std::string ModBrowser::fetch_files(Install& install, const std::string& staging, std::string* why) {
    const std::vector<GB::File> files = install.parts.empty() ? std::vector<GB::File>{install.file} : install.parts;
    std::uint64_t total = 0, before = 0;
    for (const GB::File& file : files) total += file.size;
    {
        const std::lock_guard lock(lock_);
        install_.total = total;
    }
    if (total > kAskAbove &&
        !ask(fill(tr("This download is {0}. Writing that much takes a long time. Go on?"), {Megabytes(total)}),
             tr("Download"), tr("Don't download"))) {
        *why = tr(ErrorText(MI::Error::cancelled));
        return {};
    }
    if (!MI::RoomFor(staging, 2 * total)) {
        *why = tr(ErrorText(MI::Error::no_space));
        return {};
    }
    std::vector<std::string> saved;
    for (const GB::File& file : files) {
        const std::string path = staging + "/part" + std::to_string(saved.size());
        struct Download {
            ModBrowser* self;
            std::FILE* file;
            std::uint64_t most, before, size = 0, told = 0;
            Md5 md5;
            bool failed = false;
        } download{this, std::fopen(path.c_str(), "wb"), file.size, before, 0, 0, {}, false};
        if (!download.file) {
            *why = tr(ErrorText(MI::Error::write));
            return {};
        }
        remote_http_request request{};
        request.url = file.url.c_str();
        request.https_only = 1;
        request.raw = 1;
        request.user = &download;
        request.sink = [](void* user, const void* data, size_t size) -> int {
            auto& to = *static_cast<Download*>(user);
            if (to.size + size > to.most || std::fwrite(data, 1, size, to.file) != size) {
                to.failed = true;
                return 0;
            }
            to.md5.Add(data, size);
            to.size += size;
            if (to.size - to.told >= (1u << 20) || to.size == to.most) {
                to.told = to.size;
                const std::lock_guard lock(to.self->lock_);
                to.self->install_.received = to.before + to.size;
                to.self->changed();
            }
            return 1;
        };
        request.stop = [](void* user) -> int { return static_cast<Download*>(user)->self->stop_install_ ? 1 : 0; };
        remote_http_result result{};
        const int code = remote_http_run(&request, &result);
        const bool closed = std::fclose(download.file) == 0;
        std::fprintf(stderr, "[Tengu] mods: file %llu -> curl %d, HTTP %d, %llu bytes%s%s\n",
                     static_cast<unsigned long long>(file.id), result.curl_code, result.status,
                     static_cast<unsigned long long>(download.size), code != 0 ? ": " : "",
                     code != 0 ? result.error : "");
        if (stop_install_) *why = tr(ErrorText(MI::Error::cancelled));
        else if (code != 0 || result.status != 200 || download.failed || !closed || download.size != file.size)
            *why = tr("The download did not finish. Nothing was installed.");
        else if (download.md5.Hex() != file.md5)
            *why = tr("The downloaded file is damaged. Nothing was installed.");
        if (!why->empty()) return {};
        before += file.size;
        saved.push_back(path);
    }
    return together(saved, install.scheme, staging, why);
}

// The parts as the reader takes them: rar volumes one to a line, pieces of one file joined.
std::string ModBrowser::together(const std::vector<std::string>& parts, ModParts::Scheme scheme,
                                 const std::string& staging, std::string* why) {
    if (parts.size() == 1) return parts.front();
    if (scheme == ModParts::Scheme::rar) {
        std::string lines;
        for (const std::string& part : parts) lines += (lines.empty() ? "" : "\n") + part;
        return lines;
    }
    const std::string joined = staging + "/joined.archive";
    std::FILE* out = std::fopen(joined.c_str(), "wb");
    bool ok = out != nullptr;
    std::vector<char> buffer(1u << 16);
    for (const std::string& part : parts) {
        std::FILE* in = ok ? std::fopen(part.c_str(), "rb") : nullptr;
        ok = in != nullptr;
        for (std::size_t got; ok && (got = std::fread(buffer.data(), 1, buffer.size(), in)) > 0;)
            ok = !stop_install_ && std::fwrite(buffer.data(), 1, got, out) == got;
        if (in) {
            ok &= !std::ferror(in);
            std::fclose(in);
        }
        (void)std::remove(part.c_str()); // (the room it took is wanted for the unpacking)
    }
    if (out && std::fclose(out) != 0) ok = false;
    if (ok) return joined;
    *why = tr(ErrorText(stop_install_ ? MI::Error::cancelled : MI::Error::write));
    return {};
}

// From another source (mod_fetcher.h). The player is asked first: GameBanana has not seen what
// comes from there. Then as the fetcher goes: perhaps the browser, a list to choose from, the file.
// From the player's phone, which is signed in where it has to be.
std::string ModBrowser::fetch_phone(Install& install, const std::string& staging, std::string* why) {
    if (!install.url.empty() && !ask(tr("GameBanana has not scanned this file. It is checked here before it is installed."), tr("Download"), tr("Don't download"))) {
        *why = tr(ErrorText(MI::Error::cancelled));
        return {};
    }
    PhoneFile phone;
    PhoneFile::Want want;
    want.mod = install.mod.name;
    want.site = Nexus::kName;
    want.page = install.phone;
    want.file = install.url.empty() ? install.file.name : std::string{};
    want.size = install.url.empty() ? install.file.size : 0;
    want.most = GB::kMaxArchive;
    want.path = staging + "/phone.archive";
    want.room = [&](std::uint64_t size) { return MI::RoomFor(staging, 2 * size); };
    const std::string path = want.path;
    if (!phone.Open(std::move(want), setup_.page_helper, 9021)) {
        *why = tr("The page for your phone could not be opened. Please try again.");
        return {};
    }
    PhoneFile::Status status;
    while (!stop_install_) {
        status = phone.Get();
        {
            const std::lock_guard lock(lock_);
            if (install_.phone != status.url || install_.received != status.received || install_.total != status.total) {
                install_.phone = status.url;
                install_.received = status.received;
                install_.total = status.total;
                changed();
            }
        }
        if (status.done || !status.problem.empty()) break;
        usleep(100000);
    }
    if (status.done) usleep(500000); // (the phone hears that it was sent)
    phone.Close();
    {
        const std::lock_guard lock(lock_);
        install_.phone.clear();
    }
    if (status.done && !stop_install_) return path;
    *why = stop_install_ ? std::string{tr(ErrorText(MI::Error::cancelled))} : status.problem;
    return {};
}

std::string ModBrowser::fetch_source(Install& install, const std::string& staging, std::string* why) {
    Fetcher& fetcher = *setup_.fetcher;
    using State = Fetcher::State;
    ModLinks::Link link{install.url, {}, {}, ModLinks::Kind::web_page};
    (void)ModLinks::Classify(&link);
    std::string warning = tr("GameBanana has not scanned this file. It is checked here before it is installed.");
    // How the browser is used, and how to come back, before it opens.
    if (const std::string explain = fetcher.Explain(install.url); !explain.empty()) {
        warning += "\n";
        if (link.kind == ModLinks::Kind::direct) warning += std::string{tr("If the link opens a web page:")} + " ";
        warning += explain;
    }
    if (!ask(warning, tr("Download"), tr("Don't download"))) {
        *why = tr(ErrorText(MI::Error::cancelled));
        return {};
    }
    if (!fetcher.Start(install.url, work(), std::to_string(install.mod.id))) {
        *why = tr("Please wait and try again.");
        return {};
    }
    const auto busy = [](State state) {
        return state == State::opening || state == State::waiting || state == State::returning ||
               state == State::downloading;
    };
    // Cancels and waits until the fetcher has let go (its thread can take some seconds).
    const auto stop = [&] {
        fetcher.Cancel();
        while (busy(fetcher.Get().state)) usleep(100000);
        fetcher.Cancel();
        *why = tr(ErrorText(MI::Error::cancelled));
        return std::string{};
    };
    const auto give_up = [&](const std::string& reason) {
        fetcher.Cancel();
        *why = reason;
        return std::string{};
    };
    std::uint64_t before = 0, total = 0;
    const auto wait = [&]() -> Fetcher::Status {
        for (;;) {
            Fetcher::Status status = fetcher.Get();
            if (!busy(status.state) || stop_install_) return status;
            if (pause_.exchange(false)) fetcher.Pause();
            if (reopen_.exchange(false)) fetcher.Reopen();
            {
                const std::lock_guard lock(lock_);
                const bool loading = status.state == State::downloading;
                const std::uint64_t received = loading ? before + status.received : install_.received;
                const bool waiting = status.state == State::waiting;
                if (received != install_.received || install_.pausable != loading || install_.reopenable != waiting ||
                    install_.message != status.message) {
                    install_.reopenable = waiting;
                    install_.received = received;
                    install_.pausable = loading;
                    install_.message = status.message;
                    changed();
                }
            }
            usleep(100000);
        }
    };
    Fetcher::Status status = wait();
    if (stop_install_) return stop();
    if (status.state != State::found || status.found.empty())
        return give_up(!status.message.empty() ? status.message : std::string{tr("No file was found there.")});
    const std::vector<Fetcher::Found> found = status.found;
    std::size_t chosen = 0;
    if (found.size() > 1) {
        std::unique_lock lock(lock_);
        install_.stage = Stage::choose;
        install_.message.clear();
        for (const Fetcher::Found& file : found)
            install_.choices.push_back(file.name + "  ·  " + (file.size ? Megabytes(file.size) + "  ·  " : std::string{}) +
                                       file.host);
        choice_ = -2;
        changed();
        answered_.wait(lock, [&] { return choice_ != -2 || stop_install_; });
        const int choice = choice_;
        install_.stage = Stage::downloading;
        install_.choices.clear();
        changed();
        lock.unlock();
        if (stop_install_ || choice < 0 || choice >= static_cast<int>(found.size())) return stop();
        chosen = static_cast<std::size_t>(choice);
    }
    std::vector<std::string> names;
    for (const Fetcher::Found& file : found) names.push_back(file.name);
    const ModParts::Set set = ModParts::SetOf(names, chosen);
    if (!set.missing.empty())
        return give_up(fill(tr("A part is missing: {0}. Nothing was installed."), {set.missing}));
    for (const std::size_t index : set.files) total += found[index].size;
    install.scheme = set.scheme;
    {
        const std::lock_guard lock(lock_);
        install_.total = total;
    }
    if (total > kAskAbove &&
        !ask(fill(tr("This download is {0}. Writing that much takes a long time. Go on?"), {Megabytes(total)}),
             tr("Download"), tr("Don't download")))
        return stop();
    if (!MI::RoomFor(staging, 2 * total)) return give_up(tr(ErrorText(MI::Error::no_space)));
    std::vector<std::string> saved;
    for (const std::size_t index : set.files) {
        if (!saved.empty()) fetcher.Again();
        if (!fetcher.Choose(index)) return give_up(tr("The download did not finish. Nothing was installed."));
        status = wait();
        // It broke off: another try where it stopped, for as long as the mod's page is open.
        while (!stop_install_ && status.state == State::failed && status.retry) {
            {
                const std::lock_guard lock(lock_);
                if (mod_wanted_ != install.mod.id) break;
                retry_asked_ = true;
                install_.pausable = false;
            }
            const bool again = ask(status.message, tr("Try again"), tr("Cancel"));
            {
                const std::lock_guard lock(lock_);
                retry_asked_ = false;
            }
            if (!again) return stop();
            if (!fetcher.Choose(index)) break;
            status = wait();
        }
        if (stop_install_) return stop();
        if (status.state == State::paused) {
            // Kept, to go on with later: not cancelled.
            *why = tr("Paused. Choose the same source again within 3 days to go on.");
            return {};
        }
        const std::string path = staging + "/part" + std::to_string(saved.size());
        if (status.state != State::finished || std::rename(status.file.c_str(), path.c_str()) != 0)
            return give_up(!status.message.empty()
                               ? status.message
                               : std::string{tr("The download did not finish. Nothing was installed.")});
        before += found[index].size;
        saved.push_back(path);
    }
    fetcher.Done();
    {
        const std::lock_guard lock(lock_);
        install_.pausable = false;
        install_.reopenable = false;
        install_.phone.clear();
        install_.message.clear();
    }
    return together(saved, install.scheme, staging, why);
}

void ModBrowser::install_run(Install install) {
    // A job folder beside mods/, not in it: the listing would take what is being unpacked for a
    // mod. It goes however this ends, the archive with it.
    const std::string staging = ModTemp::NewJob(setup_.mods);
    try {
        if (staging.empty()) return finish(Stage::failed, tr(ErrorText(MI::Error::write)));
        std::string why;
        const std::string archive = !install.phone.empty() ? fetch_phone(install, staging, &why)
                                    : install.url.empty() ? fetch_files(install, staging, &why)
                                                        : fetch_source(install, staging, &why);
        if (archive.empty()) {
            ModTemp::EndJob(staging);
            if (!stop_install_) failed_source(install.url, why);
            return finish(Stage::failed, why);
        }
        unpack(install, staging, archive);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[Tengu] mods: %s\n", error.what());
        ModTemp::EndJob(staging);
        finish(Stage::failed, tr(ErrorText(MI::Error::write)));
    }
}

void ModBrowser::unpack(Install& install, const std::string& staging, std::string archive) {
    const auto end = [&](Stage stage, const std::string& message) {
        ModTemp::EndJob(staging);
        if (stage == Stage::failed && !stop_install_) failed_source(install.url, message);
        finish(stage, message);
    };
    {
        const std::lock_guard lock(lock_);
        install_.stage = Stage::installing;
        changed();
    }
    MI::Plan plan = MI::Inspect(archive, install.title_id);
    // An archive that holds only another archive: that one is looked at, one level and no more.
    if (const int inner = plan.error == MI::Error::not_recognised ? MI::ArchiveInside(archive) : -1; inner >= 0) {
        const std::string target = staging + "/inner.archive";
        if (const MI::Error taken = MI::TakeOut(archive, inner, target, [this] { return stop_install_.load(); });
            taken != MI::Error::none)
            return end(Stage::failed, tr(ErrorText(taken)));
        archive = target;
        plan = MI::Inspect(archive, install.title_id);
    }
    // No mod in it, but perhaps where to get one.
    if (plan.error == MI::Error::not_recognised) {
        const std::vector<ModLinks::Link> links = MI::LinksInside(archive);
        if (!links.empty()) {
            {
                const std::lock_guard lock(lock_);
                auto& kept = found_links_[install.mod.id];
                for (const ModLinks::Link& link : links) ModLinks::Add(kept, link.url, link.label);
                ModLinks::Order(kept);
            }
            return end(Stage::failed, tr("This download only contains a link. It is listed with the files now."));
        }
    }
    if (plan.error != MI::Error::none) return end(Stage::failed, tr(ErrorText(plan.error)));
    // Which installed versions it is for: the builds its patches and cheats name, for
    // certain; without any, what its file says.
    const bool named = !plan.patch_ids.empty() || !plan.cheat_ids.empty();
    MI::Source source{install.mod.id, install.file.id, install.file.version.empty() ? install.mod.version : install.file.version,
                      install.file.md5, {}, install.hint, {}, install.file.added};
    std::string have, fits; // the installed versions, and those it is for
    bool known = false, chosen = false;
    for (const Compat::Build& build : install.versions.builds) {
        const std::string label = build.label.empty() ? "1.0.0" : build.label;
        have += (have.empty() ? "" : ", ") + label;
        known |= !named || !build.ids.empty();
        if (named ? !build.ids.empty() && !MI::OtherVersion(plan, build.ids) : GB::HintCovers(install.hint, build.label))
        {
            source.updates.push_back(build.update);
            fits += (fits.empty() ? "" : ", ") + label;
            chosen |= build.update == install.versions.chosen;
        }
    }
    // For none of them.
    if (known && source.updates.empty() && (named || !install.hint.empty())) {
        if (!ask(install.says.empty()
                     ? fill(tr("This mod is built for another version of the game. You only have {0} installed. Install it anyway?"), {have})
                     : fill(tr("This mod is built for version {0} of the game, but you only have {1} installed. Install it anyway?"), {install.says, have}),
                 {}, {}))
            return end(Stage::failed, tr(ErrorText(MI::Error::cancelled)));
    }
    const MI::Error unpacked =
        MI::Unpack(archive, plan, staging + "/unpacked", [this] { return stop_install_.load(); });
    if (unpacked != MI::Error::none) return end(Stage::failed, tr(ErrorText(unpacked)));
    const MI::Done done =
        MI::Commit(setup_.mods, install.title_id, staging + "/unpacked", plan, source, install.mod.name);
    {
        const std::lock_guard lock(lock_);
        if (!done.names.empty()) installed_ = Installed{install.title_id, done.added, done.names};
        for (const std::string& name : done.names) newer_.erase(name);
    }
    if (done.error != MI::Error::none) return end(Stage::failed, tr(ErrorText(done.error)));
    // In a collection: which of its games it is for.
    std::string parts, message = done.added.empty() ? tr("Installed.") :
                                                      tr("Installed, but off. Turn it on in the game's settings, or in one of its versions.");
    if (!fits.empty() && !chosen) message += " " + fill(tr("It is for {0}."), {fits});
    for (const Compat::Build& build : install.versions.builds) {
        if (build.update != install.versions.chosen) continue;
        for (const int part : Compat::PartsFitting(build, plan.patch_ids, plan.cheat_ids)) {
            std::string name = Compat::PartName(install.title_id, part);
            if (name.empty()) name = fill(tr("game {0}"), {std::to_string(part)});
            parts += (parts.empty() ? "" : ", ") + name;
        }
    }
    if (!parts.empty()) message += " " + fill(tr("Fits {0}"), {parts});
    end(Stage::done, message);
}

pe::ui::ModInstall ModBrowser::state() {
    const std::lock_guard lock(lock_);
    return install_;
}

void ModBrowser::confirm(bool go) {
    const std::lock_guard lock(lock_);
    if (install_.stage != Stage::confirm) return;
    answer_ = go ? 1 : -1;
    answered_.notify_all();
}

void ModBrowser::choose(int index) {
    const std::lock_guard lock(lock_);
    if (install_.stage != Stage::choose) return;
    choice_ = index < 0 ? -1 : index;
    answered_.notify_all();
}

void ModBrowser::reopen() {
    const std::lock_guard lock(lock_);
    if (install_.reopenable) reopen_ = true;
}

// A download that broke off is offered again only while its mod's page is open.
void ModBrowser::leave_page(std::uint64_t mod) {
    if (install_.mod == mod) return;
    if (!install_.phone.empty()) stop_install_ = true; // its code is on that page alone
    if (!retry_asked_) return;
    answer_ = -1;
    answered_.notify_all();
}

void ModBrowser::pause() {
    const std::lock_guard lock(lock_);
    if (install_.pausable) pause_ = true;
}

std::vector<pe::ui::PausedDownload> ModBrowser::paused() {
    std::vector<pe::ui::PausedDownload> list;
    {
        const std::lock_guard lock(lock_);
        if (!setup_.fetcher || install_.stage == Stage::downloading || install_.stage == Stage::installing ||
            install_.stage == Stage::confirm || install_.stage == Stage::choose)
            return list;
    }
    for (const Fetcher::Paused& job : setup_.fetcher->List(work()))
        list.push_back({job.id, job.name, job.host, job.size, job.done});
    return list;
}

bool ModBrowser::delete_paused(const std::string& id) {
    return setup_.fetcher && setup_.fetcher->Delete(work(), id);
}

void ModBrowser::cancel() {
    const std::lock_guard lock(lock_);
    stop_install_ = true;
    if (install_.stage == Stage::confirm) answer_ = -1;
    answered_.notify_all();
}

std::optional<ModBrowser::Installed> ModBrowser::take_installed() {
    const std::lock_guard lock(lock_);
    return std::exchange(installed_, std::nullopt);
}
} // namespace Eden
