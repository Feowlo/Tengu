// SPDX-License-Identifier: GPL-3.0-or-later
#include "pack_desk.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <utility>

#include "../achievements/places.h"
#include "../system_keyboard.h"
#include "common/string_util.h"

namespace Eden {
namespace Market = Achievements::Market;
using pe::ui::PackShelf;
using pe::ui::PackState;
using pe::ui::PackWork;

namespace {
std::string Base(std::uint64_t title) {
    char name[17];
    std::snprintf(name, sizeof(name), "%016llX", static_cast<unsigned long long>(title & ~0xFFFull));
    return name;
}
std::string State() { return Achievements::AppPlaces().state; }

pe::ui::Pack Shown(const Market::Card& card) {
    pe::ui::Pack out;
    out.code = card.pack.code, out.name = card.pack.name, out.about = card.pack.about, out.licence = card.pack.licence, out.likes = card.pack.likes;
    for (const std::string& title : card.pack.games) out.games.push_back({std::strtoull(title.c_str(), nullptr, 16), {}, {}});
    out.trophies = card.pack.trophies, out.takes = card.pack.takes;
    out.here = card.here, out.newest = card.newest;
    out.copied = card.pack.copied;
    out.ours = card.pack.ours, out.mine = card.mine, out.hidden = card.hidden, out.gone = card.gone;
    return out;
}
Market::Pack Wanted(const pe::ui::Pack& pack) {
    Market::Pack out;
    out.code = pack.code, out.version = pack.newest, out.likes = pack.likes, out.takes = pack.takes, out.ours = pack.ours, out.copied = pack.copied;
    return out;
}
void Fill(PackState& state, const std::vector<Market::Card>& cards) {
    state.list.clear();
    for (const Market::Card& card : cards) state.list.push_back(Shown(card));
}
} // namespace

const PackState& PackDesk::state() {
    if (next_ && !market_.Busy() && market_.Start(next_)) next_ = nullptr;
    const std::lock_guard lock(shared_->lock);
    if (shared_->state.revision != shown_.revision) shown_ = shared_->state;
    return shown_;
}

void PackDesk::Start(PackWork what, std::function<Result(const Client&, PackState&, Shared&)> work) {
    const std::lock_guard lock(shared_->lock);
    PackState& state = shared_->state;
    // Another question while one is under way: that one stops, unless it is sending or writing something.
    if (market_.Busy() && (state.work == PackWork::list || state.work == PackWork::look || state.work == PackWork::notice || state.work == PackWork::drafts)) market_.Cancel();
    const unsigned number = ++shared_->asked;
    state.work = what, state.busy = true, state.why.clear(), state.text.clear(), ++state.revision;
    next_ = [what, number, work = std::move(work), shared = shared_, changed = changed_](const Client& client) {
        PackState out;
        {
            const std::lock_guard inner(shared->lock);
            out = shared->state;
        }
        const Result r = work(client, out, *shared);
        if (r && (what == PackWork::take || what == PackWork::remove)) changed();
        const std::lock_guard inner(shared->lock);
        if (number != shared->asked) return;
        out.why = r.why, out.text = r.text, out.busy = false, out.work = what, out.revision = shared->state.revision + 1;
        shared->state = std::move(out);
    };
}

void PackDesk::cancel() {
    const std::lock_guard lock(shared_->lock);
    PackState& state = shared_->state;
    if (!state.busy) return;
    if (state.work == PackWork::take || state.work == PackWork::publish || state.work == PackWork::erase || state.work == PackWork::report) return;
    next_ = nullptr;
    market_.Cancel();
    ++shared_->asked;
    state.busy = false, ++state.revision;
}

bool PackDesk::agreed() {
    if (agreed_ < 0) agreed_ = Market::Agreed(State()) ? 1 : 0;
    return agreed_ == 1;
}
bool PackDesk::agree(int version) {
    if (!Market::Agree(State(), version)) return false;
    agreed_ = 1;
    return true;
}
pe::ui::PackNotice PackDesk::notice() {
    const std::lock_guard lock(shared_->lock);
    const Market::Notice& n = shared_->notice;
    return {n.version, n.statement_version, n.text, n.statement, std::string{Market::kAnonymous}};
}
void PackDesk::refresh_notice() {
    Start(PackWork::notice, [](const Client& c, PackState&, Shared& shared) {
        Market::Notice now = Market::NoticeOf(c);
        const std::lock_guard lock(shared.lock);
        shared.notice = std::move(now);
        return Result{};
    });
}

void PackDesk::list(PackShelf shelf, const std::string& what, int page) {
    Start(PackWork::list, [shelf, what, page](const Client& c, PackState& state, Shared&) {
        if (page == 1) state.list.clear();
        state.page = page, state.more = false;
        std::vector<Market::Card> cards;
        if (shelf == PackShelf::installed) return Fill(state, Market::Installed(c.state)), Result{};
        if (shelf == PackShelf::mine) {
            const Result r = Market::Own(c, cards);
            return Fill(state, cards), r;
        }
        std::vector<Market::Pack> found;
        const Market::Shelf from = shelf == PackShelf::popular ? Market::Shelf::popular : shelf == PackShelf::fresh ? Market::Shelf::fresh :
                                   shelf == PackShelf::game ? Market::Shelf::game : Market::Shelf::search;
        const Result r = Market::Browse(c, from, what, page, found);
        state.more = (shelf == PackShelf::popular || shelf == PackShelf::fresh) && found.size() >= Market::kPage && page < 10;
        for (Market::Pack& pack : found) state.list.push_back(Shown(Market::CardOf(c.state, std::move(pack))));
        return r;
    });
}
void PackDesk::list_game(std::uint64_t title_id) { list(PackShelf::game, Base(title_id), 1); }

void PackDesk::look(const pe::ui::Pack& pack) {
    Start(PackWork::look, [pack](const Client& c, PackState& state, Shared& shared) {
        state.pack = pack, state.changes = {};
        Market::Look look;
        const Result r = Market::LookAt(c, Wanted(pack), look);
        if (!r) return r;
        const bool gone = pack.gone, hidden = pack.hidden;
        state.pack = Shown(look.card);
        state.pack.gone = gone, state.pack.hidden = state.pack.hidden || hidden;
        state.pack.credits = look.credits;
        state.pack.games.clear();
        for (Market::GameOf& game : look.games) {
            pe::ui::PackGame one{std::strtoull(game.title.c_str(), nullptr, 16), std::move(game.name), {}};
            for (Market::Trophy& t : game.trophies) one.trophies.push_back({std::move(t.name), std::move(t.about), std::move(t.tier), t.hidden});
            state.pack.games.push_back(std::move(one));
        }
        state.changes = {look.changes.added, look.changes.removed, look.changes.changed};
        const std::lock_guard lock(shared.lock);
        shared.offer = std::move(look.offer);
        return r;
    });
}
void PackDesk::take() {
    Start(PackWork::take, [](const Client& c, PackState& state, Shared& shared) {
        Market::Offer offer;
        {
            const std::lock_guard lock(shared.lock);
            offer = shared.offer;
        }
        const Result r = Market::Take(c, offer);
        if (!r) return r;
        state.pack.here = offer.read.pack["version"], state.pack.newest = std::max(state.pack.newest, state.pack.here);
        state.changes = {};
        for (pe::ui::Pack& pack : state.list)
            if (pack.code == state.pack.code) pack.here = state.pack.here;
        return r;
    });
}
void PackDesk::remove(const std::string& code) {
    Start(PackWork::remove, [code](const Client& c, PackState& state, Shared&) {
        const Result r = Market::Remove(c.state, code);
        if (!r) return r;
        if (state.pack.code == code) state.pack.here = 0;
        for (pe::ui::Pack& pack : state.list)
            if (pack.code == code) pack.here = 0;
        return r;
    });
}
void PackDesk::report(const std::string& code, int reason) {
    Start(PackWork::report, [code, reason](const Client& c, PackState&, Shared&) { return Market::Report(c, code, static_cast<Market::Reason>(reason)); });
}

void PackDesk::read_drafts() {
    Start(PackWork::drafts, [folder = folder()](const Client&, PackState& state, Shared&) {
        state.drafts.clear();
        for (Market::Draft& draft : Market::Drafts(folder))
            state.drafts.push_back({std::move(draft.file), std::move(draft.name), std::move(draft.why), draft.trophies, static_cast<int>(draft.games.size()), draft.left});
        return Result{};
    });
}
void PackDesk::publish(const std::string& file, const std::string& name, const std::string& code, int statement) {
    Start(PackWork::publish, [folder = folder(), file, name, code, statement](const Client& c, PackState& state, Shared&) {
        Market::Published done;
        const Result r = Market::Bring(c, folder, file, name, code, statement, done);
        if (!r) return r;
        state.published = done.code, state.published_version = done.version;
        state.edit_code = code.empty() ? done.edit_code : std::string{}, state.edit_code_kept = done.kept;
        return r;
    });
}
void PackDesk::erase(const std::string& code) {
    Start(PackWork::erase, [code](const Client& c, PackState& state, Shared&) {
        for (const Market::Mine& mine : Market::MyPacks(c.state)) {
            if (mine.code != code) continue;
            const Result r = Market::Delete(c, mine);
            if (r) std::erase_if(state.list, [&](const pe::ui::Pack& pack) { return pack.code == code; });
            return r;
        }
        return Result{"missing", "There is no such pack."};
    });
}

std::string PackDesk::folder() { return DataDir() + "/my-packs"; }
std::string PackDesk::address() { return std::string{Market::kServer}; }

std::optional<std::string> PackDesk::ask(bool name, const std::string& now, const std::atomic<bool>& stop) {
    TextRequest request;
    request.title = name ? u"The pack's name" : u"A name, or a code such as #K7Q2";
    request.initial = Common::UTF8ToUTF16(now);
    request.max_length = name ? 60 : 40;
    const auto answer = AskSystemKeyboard(request, stop);
    if (answer.outcome == TextOutcome::unavailable) throw std::runtime_error("The system keyboard is unavailable");
    if (answer.outcome != TextOutcome::accepted) return std::nullopt;
    return Common::UTF16ToUTF8(answer.text);
}

} // namespace Eden
