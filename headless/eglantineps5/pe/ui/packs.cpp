// EglantinePS5 - Launcher: trophy packs that players made ("Get packs", from the achievements). The lists of the marketplace, a pack's
// own page, those of the player's own; what is asked and answered. Drawn in packs_draw.cpp. The services do the work beside
// the menu (pack_data.hpp): nothing here waits for it.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <string>
#include <utility>

namespace pe::ui
{

using audio::Cue;

namespace
{

// The letters of a code: none that can be taken for another.
bool is_code(const std::string &words)
{
    int letters = 0;
    for (const char c : words)
    {
        const char big = c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
        if (c == ' ' || c == '#')
            continue;
        if (std::string_view{"23456789BCDFGHJKMNPQRSTVWXZ"}.find(big) == std::string_view::npos)
            return false;
        ++letters;
    }
    return letters == 4;
}

const Pack *pack_of(const std::vector<Pack> &all, const std::string &code)
{
    const auto at = std::find_if(all.begin(), all.end(), [&](const Pack &p) { return p.code == code; });
    return at != all.end() ? &*at : nullptr;
}

} // namespace

std::string pack_trouble(const PackState &now)
{
    static constexpr struct
    {
        const char *why, *text;
    } kSaid[] = {
        {"offline", TR("The marketplace cannot be reached. Is the console online? The packs you have keep working.")},
        {"busy", TR("The marketplace has had more visitors today than it can serve. It opens again tomorrow. The packs you have keep working.")},
        {"off", TR("The marketplace is closed at the moment. The packs you have keep working.")},
        {"hidden", TR("This pack was reported. It is hidden until it has been looked at.")},
        {"uncopied", TR("The marketplace does not answer, and its copy does not have this pack. Try again later.")},
        {"missing", TR("This pack is not in the marketplace any more.")},
        {"full", TR("You have as many packs as there is room for. Remove one first.")},
        {"disk", TR("It could not be saved on the console.")},
        {"daily", TR("You reached today's limit. Try again tomorrow.")},
        {"slow", TR("Too many requests at once. Wait a minute, then try again.")},
        {"code", TR("The marketplace does not accept the edit code of this pack.")},
        {"work", TR("That didn't work. Try again.")},
        {"form", TR("That didn't work. Try again.")},
        {"statement", TR("The text you agree to when you publish has changed. Please read it again.")},
        {"version", TR("The pack was changed in the meantime. Try again.")},
    };
    if (now.why == "closed")
        return tr(now.work == PackWork::publish ? TR("Publishing is closed at the moment. Your file stays where it is: try again later.") :
                                                  TR("This cannot be sent at the moment. Try again later."));
    for (const auto &[why, text] : kSaid)
        if (now.why == why && !(now.why == "full" && now.work == PackWork::publish))
            return tr(text);
    // (Which name is too much like which pack's, which line of a file is wrong.)
    return now.text;
}

// ---------------------------------------------------------------- opening, and what comes back

void Launcher::open_packs(std::uint64_t game)
{
    PackServices *const from = services_.packs();
    if (from == nullptr || !prefs_.achievements)
    {
        cue(Cue::error);
        return;
    }
    PackPages &p = packs_;
    p.game = game;
    p.tabs = {PackShelf::popular, PackShelf::fresh};
    if (game != 0)
        p.tabs.insert(p.tabs.begin(), PackShelf::game);
    p.tabs.insert(p.tabs.end(), {PackShelf::installed, PackShelf::mine});
    p.tab = 0;
    p.bar.reset();
    p.words.clear();
    p.straight = p.open = false;
    p.asking = p.drawn = PackAsk::none;
    p.address = from->address();
    p.qr = make_qr_code(p.address);
    modal_ = modal_shown_ = Modal::packs;
    message_.clear();
    cue(Cue::open);
    if (from->agreed())
        return list_packs();
    // Nothing is asked of the marketplace before the notice was read, but whether there is a newer one.
    p.now = {};
    p.rows.reset(0, 0);
    from->refresh_notice();
    ask_packs(PackAsk::notice, 2, 0);
}

void Launcher::close_packs()
{
    if (PackServices *const from = services_.packs())
        from->cancel();
    if (packs_.game != 0)
    {
        // Back on the game's page, whose list may be another one now.
        modal_ = modal_shown_ = Modal::achievements;
        message_.clear();
        cue(Cue::back);
        return;
    }
    close_modal();
}

// The list of the tab, or of the words searched.
void Launcher::list_packs()
{
    PackServices *const from = services_.packs();
    PackPages &p = packs_;
    p.rows.visible = PackPages::kRows;
    p.rows.pitch = painted() ? page::places().pitch : kPackPitch;
    p.rows.wrap = false;
    p.rows.reset(p.lead(), 0);
    p.choice.row = -1;
    if (p.searching())
        from->list(PackShelf::search, p.words, 1);
    else if (p.shelf() == PackShelf::game)
        from->list_game(p.game);
    else
        from->list(p.shelf(), {}, 1);
}

void Launcher::open_pack(const Pack &pack)
{
    PackPages &p = packs_;
    p.open = true;
    p.of = pack.code;
    p.lines.clear();
    p.trophies.visible = PackPages::kRows;
    p.trophies.pitch = painted() ? page::places().pitch : kPackPitch;
    p.trophies.wrap = false;
    p.trophies.reset(0, 0);
    p.trophy_choice.row = -1;
    services_.packs()->look(pack);
    message_.clear();
    cue(Cue::open);
}

void Launcher::update_packs(float dt)
{
    PackPages &p = packs_;
    p.rise.update(dt);
    p.pane.update(dt);
    if (modal_ != Modal::packs && modal_shown_ != Modal::packs)
        return;
    PackServices *const from = services_.packs();
    if (from == nullptr)
        return;
    p.rows.update(dt);
    p.trophies.update(dt);
    p.bar.update(dt, p.searching() ? -1 : p.tab);
    p.choice.update(dt, p.rows.selected, p.rows.count, !p.open);
    p.trophy_choice.update(dt, p.trophies.selected, p.trophies.count, p.open);
    take_pack_words();
    const PackState &now = from->state();
    if (now.revision == p.seen)
        return;
    p.seen = now.revision;
    p.now = now;
    if (!now.busy)
        packs_answered();
    else
        p.rows.count = std::max(p.rows.count, p.lead());
    page_dirty_ = true;
}

// A piece of work has ended.
void Launcher::packs_answered()
{
    PackPages &p = packs_;
    const PackState &now = p.now;
    const bool well = now.why.empty();
    switch (now.work)
    {
    case PackWork::list:
    {
        const int count = p.lead() + static_cast<int>(now.list.size()), kept = std::clamp(p.rows.selected, 0, std::max(0, count - 1));
        p.rows.count = count;
        if (kept != p.rows.selected || now.page == 1)
            p.rows.reset(count, kept);
        if (std::exchange(p.straight, false) && well && now.list.size() == 1 && !p.open)
            open_pack(Pack{now.list.front()});
        return;
    }
    case PackWork::look:
    {
        if (!well || now.pack.code != p.of)
            return;
        p.lines.clear();
        for (std::size_t g = 0; g < now.pack.games.size(); ++g)
        {
            if (now.pack.games.size() > 1)
                p.lines.push_back({static_cast<int>(g), -1});
            for (std::size_t t = 0; t < now.pack.games[g].trophies.size(); ++t)
                p.lines.push_back({static_cast<int>(g), static_cast<int>(t)});
        }
        p.trophies.reset(static_cast<int>(p.lines.size()), now.pack.games.size() > 1 ? 1 : 0);
        return;
    }
    case PackWork::take:
        say(well ? std::string{tr("Installed. Its achievements are in the game's list.")} : pack_trouble(now), !well);
        cue(well ? Cue::notify : Cue::error);
        return;
    case PackWork::remove:
        say(well ? std::string{tr("Removed. What you earned with it is kept.")} : pack_trouble(now), !well);
        cue(well ? Cue::select : Cue::error);
        if (!well || !p.open)
            return;
        // It can be installed again while it is in the marketplace.
        if (!now.pack.gone)
            return services_.packs()->look(Pack{now.pack});
        p.open = false;
        return list_packs();
    case PackWork::report:
        say(well ? std::string{tr("Reported. Enough reports hide a pack until it is looked at.")} : pack_trouble(now), !well);
        cue(well ? Cue::notify : Cue::error);
        return;
    case PackWork::erase:
        p.rows.reset(p.lead() + static_cast<int>(now.list.size()), 0);
        say(well ? std::string{tr("Deleted from the marketplace. Players who have it keep it.")} : pack_trouble(now), !well);
        cue(well ? Cue::select : Cue::error);
        return;
    case PackWork::drafts:
        p.count = static_cast<int>(now.drafts.size()) + 1;
        p.row = 0;
        return;
    case PackWork::publish:
        cue(well ? Cue::notify : Cue::error);
        if (!well)
            return say(pack_trouble(now), true);
        close_packs_ask();
        if (!now.edit_code.empty())
            return ask_packs(PackAsk::code, 1, 0);
        say(fill(tr("Version {0} of #{1} is in the marketplace."), {std::to_string(now.published_version), now.published}));
        return list_packs();
    case PackWork::none:
    case PackWork::notice:
        return;
    }
}

// ---------------------------------------------------------------- the keyboard

void Launcher::type_pack_words(bool name)
{
    PackPages &p = packs_;
    if (p.typed.valid())
        return;
    p.typed_stop = false;
    p.typing_name = name;
    try
    {
        p.typed = std::async(std::launch::async, [this, name, now = name ? p.draft_name : p.words] { return services_.packs()->ask(name, now, packs_.typed_stop); });
    }
    catch (const std::exception &)
    {
        say(tr("The keyboard could not be opened."), true);
    }
}

void Launcher::take_pack_words()
{
    PackPages &p = packs_;
    if (!p.typed.valid() || p.typed.wait_for(std::chrono::seconds{0}) != std::future_status::ready)
        return;
    try
    {
        const std::optional<std::string> typed = p.typed.get();
        if (!typed || modal_ != Modal::packs)
            return;
        if (p.typing_name)
        {
            p.draft_name = *typed;
            return;
        }
        p.words = typed->find_first_not_of(' ') == std::string::npos ? std::string{} : *typed;
        p.straight = is_code(p.words);
        list_packs();
    }
    catch (const std::exception &)
    {
        say(tr("The keyboard could not be opened."), true);
    }
}

// ---------------------------------------------------------------- the pages' buttons

void Launcher::press_packs(Key key)
{
    PackPages &p = packs_;
    if (p.typed.valid())
    {
        if (key == Key::circle)
            p.typed_stop = true;
        return;
    }
    // (What is being sent has to be seen through: its answer may be a code that is shown once.)
    if (p.sending())
        return;
    if (p.asking != PackAsk::none)
        return press_packs_ask(key);
    if (p.open)
        return press_pack(key);
    switch (key)
    {
    case Key::circle:
        if (p.searching())
        {
            p.words.clear();
            cue(Cue::back);
            return list_packs();
        }
        return close_packs();
    case Key::l1:
    case Key::r1:
    {
        const int count = static_cast<int>(p.tabs.size());
        p.tab = (p.tab + (key == Key::r1 ? 1 : count - 1)) % count;
        p.words.clear();
        play(TabBar::kMoved);
        return list_packs();
    }
    case Key::up:
    case Key::down:
        if (p.rows.move(key == Key::down ? 1 : -1))
            cue(Cue::focus);
        // The next page is asked for before the end of this one is reached.
        if (p.now.more && !p.now.busy && p.rows.selected + PackPages::kRows > p.rows.count)
            services_.packs()->list(p.shelf(), {}, p.now.page + 1);
        return;
    case Key::triangle:
        cue(Cue::open);
        return type_pack_words(false);
    case Key::cross:
        if (p.rows.selected < p.lead())
        {
            if (p.rows.selected == 1)
                return ask_packs(PackAsk::address, 1, 0);
            p.draft_for.clear();
            services_.packs()->read_drafts();
            return ask_packs(PackAsk::file, 1, 0);
        }
        if (const Pack *pack = p.chosen(); pack == nullptr)
        {
            if (p.now.why.empty() || p.now.busy)
                return;
            cue(Cue::select); // (it went wrong: again)
            return list_packs();
        }
        else if (pack->mine && p.shelf() == PackShelf::mine && !p.searching())
        {
            p.own = pack->code;
            return ask_packs(PackAsk::own, 3, 0);
        }
        else
            return open_pack(Pack{*pack});
    default:
        return;
    }
}

void Launcher::press_pack(Key key)
{
    PackPages &p = packs_;
    const Pack &pack = p.now.pack;
    switch (key)
    {
    case Key::circle:
        p.open = false;
        services_.packs()->cancel();
        cue(Cue::back);
        if (p.shelf() == PackShelf::installed && !p.searching())
            list_packs();
        return;
    case Key::up:
    case Key::down:
    case Key::l1:
    case Key::r1:
    {
        const bool paged = key == Key::l1 || key == Key::r1;
        const int step = key == Key::down || key == Key::r1 ? 1 : -1, count = static_cast<int>(p.lines.size());
        int row = p.trophies.selected;
        for (int i = 0; i < (paged ? PackPages::kRows - 1 : 1); ++i)
            for (int next = row + step; next >= 0 && next < count; next += step)
                if (p.lines[static_cast<std::size_t>(next)].trophy >= 0)
                {
                    row = next;
                    break;
                }
        if (row == p.trophies.selected)
            return;
        p.trophies.move(row - p.trophies.selected);
        if (row == 1 && p.lines.front().trophy < 0) // (the heading over the first one comes into view with it)
        {
            p.trophies.move(-1);
            p.trophies.move(1);
        }
        cue(paged ? Cue::page : Cue::focus);
        return;
    }
    case Key::cross:
        if (!p.here())
        {
            if (!p.now.why.empty() && !p.now.busy)
                services_.packs()->look(Pack{pack});
            return;
        }
        if (p.now.busy)
            return;
        if (pack.update())
            return ask_packs(PackAsk::update, 2, 0);
        if (pack.here > 0)
            return ask_packs(PackAsk::remove, 2, 0);
        services_.packs()->take();
        cue(Cue::select);
        return;
    case Key::triangle:
        if (p.here() && pack.update())
            ask_packs(PackAsk::remove, 2, 0);
        return;
    case Key::square:
        if (p.here() && can_report(pack))
            ask_packs(PackAsk::report, 4, 0);
        return;
    default:
        return;
    }
}

bool Launcher::can_report(const Pack &pack)
{
    return !pack.mine && !pack.gone && !pack.hidden;
}

// ---------------------------------------------------------------- the questions

void Launcher::ask_packs(PackAsk what, int count, int row)
{
    PackPages &p = packs_;
    p.asking = p.drawn = what;
    p.count = count;
    p.row = row;
    p.pane.restart();
    p.rise.seconds = tok::kDialog;
    p.rise.curve = tok::kEaseSlide;
    p.rise.set(true);
    message_.clear();
    cue(Cue::modal_open);
}

void Launcher::close_packs_ask()
{
    packs_.asking = PackAsk::none;
    packs_.rise.set(false);
}

void Launcher::press_packs_ask(Key key)
{
    PackPages &p = packs_;
    if (key == Key::up || key == Key::down)
    {
        if (p.count > 1)
        {
            p.row = (p.row + (key == Key::down ? 1 : p.count - 1)) % p.count;
            cue(Cue::focus);
        }
        return;
    }
    if (key == Key::circle)
    {
        if (p.asking == PackAsk::code) // (not by the button that takes everything else away)
            return;
        cue(Cue::modal_close);
        const PackAsk was = p.asking;
        close_packs_ask();
        if (was == PackAsk::notice)
            close_packs();
        else if (was == PackAsk::publish)
            ask_packs(PackAsk::file, static_cast<int>(p.now.drafts.size()) + 1, 0);
        return;
    }
    if (key != Key::cross)
        return;
    p.pane.press();
    answer_packs_ask();
}

void Launcher::answer_packs_ask()
{
    PackPages &p = packs_;
    PackServices &from = *services_.packs();
    const PackAsk asked = p.asking;
    const int row = p.row;
    const auto done = [&](Cue sound) {
        cue(sound);
        close_packs_ask();
    };
    switch (asked)
    {
    case PackAsk::none:
        return;
    case PackAsk::notice:
        done(row == 0 ? Cue::select : Cue::modal_close);
        if (row != 0)
            return close_packs();
        if (from.agree(from.notice().version))
            return list_packs();
        close_packs();
        return say(tr("It could not be saved on the console."), true);
    case PackAsk::report:
        done(Cue::select);
        return from.report(p.now.pack.code, row);
    case PackAsk::remove:
        done(row == 1 ? Cue::select : Cue::modal_close);
        return row == 1 ? from.remove(p.now.pack.code) : void();
    case PackAsk::update:
        done(row == 0 ? Cue::select : Cue::modal_close);
        return row == 0 ? from.take() : void();
    case PackAsk::file:
    {
        if (p.now.busy)
            return;
        if (row >= static_cast<int>(p.now.drafts.size()))
        {
            cue(Cue::select);
            return from.read_drafts();
        }
        const PackDraft &draft = p.now.drafts[static_cast<std::size_t>(row)];
        if (!draft.why.empty())
            return cue(Cue::error);
        p.draft = draft;
        p.draft_name = draft.name;
        return ask_packs(PackAsk::publish, 3, 0);
    }
    case PackAsk::publish:
        if (row == 0)
        {
            cue(Cue::open);
            return type_pack_words(true);
        }
        if (row == 2)
        {
            done(Cue::modal_close);
            return;
        }
        if (p.draft_name.empty())
        {
            say(tr("Give it a name first."), true);
            return cue(Cue::error);
        }
        cue(Cue::select);
        message_.clear();
        return from.publish(p.draft.file, p.draft_name == p.draft.name ? std::string{} : p.draft_name, p.draft_for, from.notice().statement_version);
    case PackAsk::code:
        done(Cue::select);
        p.tab = static_cast<int>(p.tabs.size()) - 1; // "My packs"
        p.words.clear();
        return list_packs();
    case PackAsk::own:
    {
        done(Cue::select);
        const Pack *const pack = pack_of(p.now.list, p.own);
        if (pack == nullptr)
            return;
        if (row == 0)
            return pack->gone || pack->newest == 0 ? cue(Cue::error) : open_pack(Pack{*pack});
        if (row == 2)
            return ask_packs(PackAsk::erase, 2, 0);
        p.draft_for = p.own;
        from.read_drafts();
        return ask_packs(PackAsk::file, 1, 0);
    }
    case PackAsk::erase:
        done(row == 1 ? Cue::select : Cue::modal_close);
        return row == 1 ? from.erase(p.own) : void();
    case PackAsk::address:
        return done(Cue::modal_close);
    }
}

} // namespace pe::ui
