// SPDX-License-Identifier: GPL-3.0-or-later
// How the users' page (user_page.hpp) looks, and the notice at a game's start.
#include "pe/ui/user_page.hpp"

#include "pe/core/strings.hpp"
#include "pe/ui/card_paint.hpp"
#include "pe/ui/theme.hpp"

#include <algorithm>
#include <cmath>

namespace pe::ui
{

using Kind = UserPage::Item::Kind;

namespace
{
constexpr float kMiddle = 960.0f;
// The row's middle, from one picture to the next, a picture's radius and that of the one the mark is on.
struct RowPlace
{
    float y = 470.0f, pitch = 262.0f, rest = 88.0f, marked = 122.0f, frame = 7.0f;
};
constexpr RowPlace kUnderFigure{888.0f, 132.0f, 46.0f, 58.0f, 5.0f}; // the characters, with the chosen one whole above them
constexpr float kRoom = 1640.0f;                 // of the row; more users than fit slide through it
} // namespace

// ---------------------------------------------------------------- how it looks

std::string UserPaint::say(const char *english) const
{
    const std::string_view translated = tr(english);
    return std::string{font().can_draw(translated) ? translated : std::string_view{english}};
}

float UserPaint::fitted(const std::string &text, float x, float baseline, float size, float room, gfx::Color color,
                        gfx::Align align)
{
    size = text_size(size);
    const float wide = font().measure(text, size);
    const float used = wide > room ? std::max(size * 0.80f, size * room / wide) : size;
    const std::string shown = font().fit(text, used, room);
    const float took = font().measure(shown, used);
    words(shown, x - (align == gfx::Align::center ? took * 0.5f : align == gfx::Align::right ? took : 0.0f), baseline, used, color);
    return took;
}

void UserPaint::hints(const std::vector<UserHint> &hints)
{
    float size = text_size(th().size_small);
    const auto wide = [&] {
        float sum = -44.0f;
        for (const UserHint &h : hints)
            sum += 38.0f + font().measure(h.text, size) + 44.0f;
        return sum;
    };
    while (size > 14.0f && wide() > 1700.0f)
        size -= 1.0f;
    float x = kMiddle - wide() * 0.5f;
    constexpr float y = 1000.0f;
    for (const UserHint &h : hints)
    {
        const float cx = x + 14.0f, on = h.on ? 1.0f : 0.35f;
        const gfx::Color ink = th().title.with_alpha(on);
        ring(cx, y, 14.0f, 1.6f, ink.with_alpha(0.40f * on));
        if (h.key == UserKey::cross)
        {
            line(cx - 4.8f, y - 4.8f, cx + 4.8f, y + 4.8f, 2.4f, ink);
            line(cx - 4.8f, y + 4.8f, cx + 4.8f, y - 4.8f, 2.4f, ink);
        }
        else if (h.key == UserKey::circle)
            ring(cx, y, 7.0f, 2.4f, ink);
        else if (h.key == UserKey::square)
        {
            line(cx - 5.8f, y - 5.8f, cx + 5.8f, y - 5.8f, 2.4f, ink);
            line(cx + 5.8f, y - 5.8f, cx + 5.8f, y + 5.8f, 2.4f, ink);
            line(cx + 5.8f, y + 5.8f, cx - 5.8f, y + 5.8f, 2.4f, ink);
            line(cx - 5.8f, y + 5.8f, cx - 5.8f, y - 5.8f, 2.4f, ink);
        }
        else
        {
            line(cx, y - 7.4f, cx + 6.4f, y + 3.7f, 2.4f, ink);
            line(cx + 6.4f, y + 3.7f, cx - 6.4f, y + 3.7f, 2.4f, ink);
            line(cx - 6.4f, y + 3.7f, cx, y - 7.4f, 2.4f, ink);
        }
        words(h.text, x + 38.0f, y + size * 0.35f, size, th().copy.with_alpha(on));
        x += 38.0f + font().measure(h.text, size) + 44.0f;
    }
}

std::vector<UserHint> UserPage::hint_list(const UserPaint &p) const
{
    std::vector<UserHint> out;
    const bool on_user = page_ == Page::users && items_[static_cast<std::size_t>(cursor_)].kind == Kind::user;
    const auto cross = [&](const char *english) { out.push_back({UserKey::cross, p.say(english)}); };
    if (page_ == Page::user)
    {
        const Row row = rows()[static_cast<std::size_t>(cursor_)];
        cross(row == Row::hidden ? TR("Turn on or off") : row == Row::others ? TR("Open") : TR("Change"));
    }
    else if (page_ == Page::others)
        cross(TR("Turn on or off"));
    else if (on_user && request_.manage)
        cross(TR("Open"));
    else
        cross(TR("Choose"));
    if (page_ == Page::users && !request_.manage)
        out.push_back({UserKey::triangle, p.say(TR("Edit")), on_user});
    if (page_ == Page::users && request_.skip)
        out.push_back({UserKey::square, p.say(TR("Without a user"))});
    if (page_ != Page::users || !request_.must)
        out.push_back({UserKey::circle, p.say(TR("Back"))});
    return out;
}

void UserPage::draw_users(UserPaint &p) const
{
    const int count = static_cast<int>(items_.size());
    const bool whole_figure = choosing_character() && p.stage();
    const auto [kRowY, kPitch, kRest, kMarked, kFrame] = whole_figure ? kUnderFigure : RowPlace{};
    if (whole_figure)
        p.figure(characters_[static_cast<std::size_t>(items_[static_cast<std::size_t>(cursor_)].index)], kMiddle, 806.0f, 610.0f);
    // Where the row stands: in the middle, or, wider than the screen, as far along as the mark needs.
    const float whole = static_cast<float>(count - 1) * kPitch, room = kRoom - 2.0f * kMarked;
    float first = kMiddle - whole * 0.5f;
    if (whole > room)
        first = std::clamp(kMiddle - at_.value * kPitch, kMiddle + room * 0.5f - whole, kMiddle - room * 0.5f);
    for (int i = 0; i < count; ++i)
    {
        const Item &item = items_[static_cast<std::size_t>(i)];
        const float x = first + static_cast<float>(i) * kPitch;
        const float seen = std::clamp((960.0f - std::fabs(x - kMiddle) - 30.0f) / 110.0f, 0.0f, 1.0f);
        if (seen <= 0.0f)
            continue;
        const float here = std::clamp(1.0f - std::fabs(static_cast<float>(i) - at_.value), 0.0f, 1.0f);
        const float quiet = item.kind == Kind::show_hidden ? 0.62f : 1.0f;
        const float r = (kRest + (kMarked - kRest) * here) * quiet;
        const UserPerson *person = item.kind == Kind::user ? &people_[static_cast<std::size_t>(item.index)] : nullptr;
        // The mark: larger, and in a plain frame, as a printed picture. Nothing shines.
        const float framed = r + kFrame * here;
        if (here > 0.01f)
            p.frame({x - framed, kRowY - framed, 2.0f * framed, 2.0f * framed}, p.corner(framed), th().title.with_alpha(here * seen));
        const gfx::Color ink = gfx::mix(th().copy, th().title, here);
        if (item.kind == Kind::user || item.kind == Kind::character)
        {
            const float strong = person != nullptr && person->hidden && !person->current ? 0.45f + 0.55f * here : 0.80f + 0.20f * here;
            p.picture(person != nullptr ? person->picture : characters_[static_cast<std::size_t>(item.index)], x, kRowY, r, strong * seen);
        }
        else
        {
            const gfx::Rect tile{x - r, kRowY - r, 2.0f * r, 2.0f * r};
            p.rounded(tile, p.corner(r), th().base.with_alpha(seen));
            p.rounded(tile, p.corner(r), th().title.with_alpha((0.12f + 0.06f * here) * seen));
            if (item.kind == Kind::add)
            {
                const float arm = r * 0.34f;
                p.line(x - arm, kRowY, x + arm, kRowY, 7.0f, ink.with_alpha(seen));
                p.line(x, kRowY - arm, x, kRowY + arm, 7.0f, ink.with_alpha(seen));
            }
            else
                for (const float dx : {-0.34f, 0.0f, 0.34f})
                    p.rounded({x + dx * r - 4.5f, kRowY - 4.5f, 9.0f, 9.0f}, 4.5f, ink.with_alpha(seen));
        }
        if (person != nullptr && person->current)
        {
            // Who is playing: a check on the picture's edge, and in words under the name.
            const float bx = x + r * 0.72f, by = kRowY + r * 0.72f;
            p.rounded({bx - 23.0f, by - 23.0f, 46.0f, 46.0f}, 23.0f, th().base.with_alpha(seen));
            p.rounded({bx - 19.0f, by - 19.0f, 38.0f, 38.0f}, 19.0f, th().accent_pale.with_alpha(seen));
            p.line(bx - 8.0f, by + 0.5f, bx - 2.0f, by + 7.0f, 3.6f, th().on_accent.with_alpha(seen));
            p.line(bx - 2.0f, by + 7.0f, bx + 9.0f, by - 6.5f, 3.6f, th().on_accent.with_alpha(seen));
        }
        if (item.kind == Kind::character)
            continue;
        const float below = kRowY + r + 54.0f;
        const std::string name = person != nullptr ? p.font().drawable(person->name) :
                                 p.say(item.kind == Kind::add ? TR("Add user") : TR("Show hidden users"));
        const float size = (item.kind == Kind::show_hidden ? 22.0f : 26.0f) + 6.0f * here;
        p.fitted(name, x, below, size, kPitch - 22.0f, ink.with_alpha(seen), gfx::Align::center);
        std::string under;
        if (person != nullptr && person->player > 0)
            under = fill(p.say(TR("Player {0}")), {std::to_string(person->player)});
        else if (person != nullptr && person->current)
            under = p.say(TR("Playing now"));
        else if (person != nullptr && person->hidden)
            under = p.say(TR("Hidden"));
        if (!under.empty())
            p.fitted(under, x, below + 36.0f, 22.0f, kPitch - 22.0f,
                     (person->hidden && !person->current && person->player == 0 ? th().meta : th().accent_pale).with_alpha(seen),
                     gfx::Align::center);
    }
}

namespace
{
// A row of a list, and a switch at its right end.
void draw_row(UserPaint &p, const gfx::Rect &r, bool here)
{
    if (here)
    {
        p.frame({r.x - 3.0f, r.y - 3.0f, r.w + 6.0f, r.h + 6.0f}, 19.0f, th().accent);
        p.rounded(r, 16.0f, th().base);
    }
    p.rounded(r, 16.0f, th().title.with_alpha(here ? 0.12f : 0.07f));
}
void draw_switch(UserPaint &p, float right, float cy, bool on)
{
    p.rounded({right - 64.0f, cy - 17.0f, 64.0f, 34.0f}, 17.0f, on ? th().accent : th().title.with_alpha(0.22f));
    p.rounded({(on ? right - 17.0f : right - 47.0f) - 13.0f, cy - 13.0f, 26.0f, 26.0f}, 13.0f, on ? on_accent_fill(th().title) : th().title);
}
} // namespace

void UserPage::draw_others(UserPaint &p) const
{
    const UserPerson *owner = subject();
    if (owner == nullptr)
        return;
    p.fitted(p.say(TR("Not in my games")), kMiddle, 150.0f, 40.0f, 1500.0f, th().title, gfx::Align::center);
    p.fitted(fill(p.say(TR("The users you switch on don't appear in the games {0} plays. Nothing of theirs is deleted.")),
                  {p.font().drawable(owner->name)}),
             kMiddle, 200.0f, 24.0f, 1500.0f, th().copy, gfx::Align::center);
    constexpr float kLeft = 510.0f, kWide = 900.0f, kTall = 76.0f, kStep = 88.0f, kTop = 252.0f;
    const auto list = others();
    for (int i = 0; i < static_cast<int>(list.size()); ++i)
    {
        const UserPerson &other = *list[static_cast<std::size_t>(i)];
        const float y = kTop + static_cast<float>(i) * kStep, cy = y + kTall * 0.5f, right = kLeft + kWide - 28.0f;
        const bool here = i == cursor_, out = std::find(owner->left_out.begin(), owner->left_out.end(), other.id) != owner->left_out.end();
        draw_row(p, {kLeft, y, kWide, kTall}, here);
        p.picture(other.picture, kLeft + 54.0f, cy, 27.0f, out ? 0.5f : 1.0f);
        p.fitted(p.font().drawable(other.name), kLeft + 104.0f, cy + 9.0f, 26.0f, 480.0f, here ? th().title : th().copy, gfx::Align::left);
        if (other.hidden)
            p.fitted(p.say(TR("Hidden")), right - 92.0f, cy + 8.0f, 22.0f, 170.0f, th().meta, gfx::Align::right);
        draw_switch(p, right, cy, out);
    }
}

void UserPage::draw_user(UserPaint &p) const
{
    const UserPerson *person = subject();
    if (person == nullptr)
        return;
    p.picture(person->picture, kMiddle, 250.0f, 108.0f, 1.0f);
    p.fitted(p.font().drawable(person->name), kMiddle, 414.0f, 40.0f, 1100.0f, th().title, gfx::Align::center);
    constexpr float kLeft = 510.0f, kWide = 900.0f, kTall = 70.0f, kStep = 78.0f, kTop = 446.0f;
    const std::vector<Row> list = rows();
    for (int i = 0; i < static_cast<int>(list.size()); ++i)
    {
        const float y = kTop + static_cast<float>(i) * kStep, line = y + kTall * 0.5f + 9.0f;
        const bool here = i == cursor_;
        draw_row(p, {kLeft, y, kWide, kTall}, here);
        const Row row = list[static_cast<std::size_t>(i)];
        const gfx::Color ink = row == Row::remove ? th().warning : here ? th().title : th().copy;
        const char *label = row == Row::name           ? TR("Name") :
                            row == Row::character      ? TR("Character") :
                            row == Row::character_name ? TR("The character's name in games") :
                            row == Row::hidden         ? TR("Hide on \"Who's playing?\"") :
                            row == Row::others         ? TR("Not in my games") :
                                                         TR("Delete user");
        const float took = p.fitted(p.say(label), kLeft + 28.0f, line, 26.0f, 560.0f, ink, gfx::Align::left);
        const float right = kLeft + kWide - 28.0f, left = kWide - 84.0f - took;
        if (row == Row::name)
            p.fitted(p.font().drawable(person->name), right, line, 24.0f, left, th().accent_pale, gfx::Align::right);
        else if (row == Row::character_name)
            p.fitted(person->character_name.empty() ? p.say(TR("Same as the user")) : p.font().drawable(person->character_name), right, line, 24.0f, left,
                     person->character_name.empty() ? th().meta : th().accent_pale, gfx::Align::right);
        else if (row == Row::character)
            p.picture(person->picture, right - 26.0f, y + kTall * 0.5f, 26.0f, 1.0f);
        else if (row == Row::hidden)
            draw_switch(p, right, y + kTall * 0.5f, person->hidden);
        else if (row == Row::others)
        {
            // Nobody, the one there is, or how many.
            std::string who;
            int many = 0;
            for (const UserPerson &other : people_)
                if (std::find(person->left_out.begin(), person->left_out.end(), other.id) != person->left_out.end() && ++many == 1)
                    who = p.font().drawable(other.name);
            p.fitted(many == 0 ? p.say(TR("Nobody")) : many == 1 ? who : fill(p.say(TR("{0} users")), {std::to_string(many)}), right, line, 24.0f,
                     left, many == 0 ? th().meta : th().accent_pale, gfx::Align::right);
        }
    }
}

void UserPage::draw_restart(UserPaint &p) const
{
    const UserPerson *person = subject();
    if (person == nullptr)
        return;
    p.picture(person->picture, kMiddle, 320.0f, 128.0f, 1.0f);
    p.fitted(fill(p.say(TR("Restart the game as {0}?")), {p.font().drawable(person->name)}), kMiddle, 540.0f, 40.0f, 1500.0f, th().title, gfx::Align::center);
    p.fitted(p.say(TR("The game closes and opens with that user's save data. What it has not saved is lost.")), kMiddle, 596.0f, 24.0f, 1500.0f,
             th().copy, gfx::Align::center);
    for (int i = 0; i < 2; ++i)
    {
        const gfx::Rect r{kMiddle - 380.0f + static_cast<float>(i) * 400.0f, 680.0f, 360.0f, 84.0f};
        const bool here = i == cursor_;
        if (here)
        {
            p.frame({r.x - 3.0f, r.y - 3.0f, r.w + 6.0f, r.h + 6.0f}, 21.0f, th().accent);
            p.rounded(r, 18.0f, th().base);
        }
        p.rounded(r, 18.0f, th().title.with_alpha(here ? 0.14f : 0.07f));
        p.fitted(p.say(i == 0 ? TR("Keep playing") : TR("Restart")), r.x + r.w * 0.5f, r.y + 51.0f, 26.0f, r.w - 40.0f, here ? th().title : th().copy,
                 gfx::Align::center);
    }
}

void UserPage::draw(UserPaint &p) const
{
    if (!open_)
        return;
    if (page_ == Page::user)
        draw_user(p);
    else if (page_ == Page::restart)
        draw_restart(p);
    else if (page_ == Page::others)
        draw_others(p);
    else
    {
        const char *title = page_ != Page::users ? TR("Choose a character") : request_.manage || request_.running ? TR("Users") : TR("Who's playing?");
        const bool whole_figure = choosing_character() && p.stage();
        p.fitted(p.say(title), kMiddle, whole_figure ? 112.0f : 214.0f, th().size_display, 1500.0f, th().title, gfx::Align::center);
        draw_users(p);
    }
    if (message_ != nullptr)
        p.fitted(fill(p.say(message_), {p.font().drawable(message_with_)}), kMiddle, page_ == Page::user || page_ == Page::others ? 946.0f : choosing_character() && p.stage() ? 166.0f : 850.0f, 24.0f, 1640.0f,
                 message_warning_ ? th().warning : th().copy, gfx::Align::center);
    p.hints(hint_list(p));
}

// ---------------------------------------------------------------- on a draw list

void UserListPaint::rounded(const gfx::Rect &r, float radius, gfx::Color color)
{
    list_.rounded_rect(r, radius, color);
}
void UserListPaint::ring(float cx, float cy, float radius, float thickness, gfx::Color color)
{
    list_.ring(cx, cy, radius, thickness, color);
}
void UserListPaint::line(float x1, float y1, float x2, float y2, float thickness, gfx::Color color)
{
    list_.line(x1, y1, x2, y2, thickness, color);
}
void UserListPaint::words(const std::string &text, float x, float baseline, float size, gfx::Color color)
{
    list_.text(font_, font_texture_, text, x, baseline, size, color);
}
void UserListPaint::picture(const std::string &file, float cx, float cy, float radius, float alpha)
{
    const gfx::Rect r{cx - radius, cy - radius, 2.0f * radius, 2.0f * radius};
    const std::uint32_t texture = texture_of && !file.empty() ? texture_of(file, r.w) : 0;
    if (texture == 0)
        list_.rounded_rect(r, corner(radius), th().accent.with_alpha(0.25f * alpha));
    else
        list_.rounded_image(texture, r, {0.0f, 0.0f, 1.0f, 1.0f}, corner(radius), {1.0f, 1.0f, 1.0f, alpha});
}
void UserListPaint::hints(const std::vector<UserHint> &hints)
{
    if (hint_bar)
        hint_bar(hints);
    else
        UserPaint::hints(hints);
}

// ---------------------------------------------------------------- as a picture

namespace
{
class PicturePaint final : public UserPaint {
public:
    PicturePaint(const gfx::Font& font_, UserPictures& decoded_) : with{font_}, files{decoded_}, paint{1920, 1080, 1.0f} {}
    const gfx::Font& font() const override { return with; }
    void rounded(const gfx::Rect& r, float radius, gfx::Color color) override { paint.rounded_rect(r, radius, color); }
    void ring(float cx, float cy, float radius, float thickness, gfx::Color color) override {
        paint.ring(cx, cy, radius, thickness, color);
    }
    void line(float x1, float y1, float x2, float y2, float thickness, gfx::Color color) override {
        paint.line(x1, y1, x2, y2, thickness, color);
    }
    void words(const std::string& text, float x, float baseline, float size, gfx::Color color) override {
        paint.text(with, text, x, baseline, size, color);
    }
    void picture(const std::string& file, float cx, float cy, float radius, float alpha) override {
        auto [image, added] = files.files.try_emplace(file);
        if (added && !file.empty()) (void)gfx::load_jpeg(file, &image->second);
        if (image->second.empty()) paint.circle(cx, cy, radius, th().accent.with_alpha(0.25f * alpha));
        else paint.picture(image->second, cx - radius, cy - radius, 2 * radius, radius, alpha);
    }
    CardImage image() const { return paint.image(); }

private:
    const gfx::Font& with;
    UserPictures& files;
    CardPaint paint;
};
} // namespace

CardImage draw_user_picture(const UserPage &page, const gfx::Font &font, UserPictures &files)
{
    if (files.loads != page.loads())
        files.files.clear(); // (a user's file keeps its name when it changes)
    files.loads = page.loads();
    PicturePaint paint{font, files};
    page.draw(paint);
    return paint.image();
}

// ---------------------------------------------------------------- the notice at a game's start

CardImage draw_user_notice(const gfx::Font &font, const std::string &name, const gfx::Image &picture, float scale)
{
    scale = std::clamp(scale, 0.5f, 2.0f);
    const std::string_view translated = tr(TR("Playing now"));
    const std::string kicker{font.can_draw(translated) ? translated : std::string_view{"Playing now"}};
    const float size = text_size(28.0f), small = text_size(20.0f);
    const std::string shown = font.fit(font.drawable(name), size, 420.0f);
    const float width = std::ceil(108.0f + std::max(font.measure(shown, size), font.measure(kicker, small)) + 40.0f), height = 104.0f;
    CardPaint p(static_cast<int>(std::lround(width * scale)), static_cast<int>(std::lround(height * scale)), scale);
    p.rounded_rect({0.0f, 0.0f, width, height}, height * 0.5f, th().accent.with_alpha(0.70f));
    p.rounded_rect({2.0f, 2.0f, width - 4.0f, height - 4.0f}, height * 0.5f - 2.0f, th().panel.with_alpha(1.0f));
    if (picture.empty())
        p.circle(54.0f, 52.0f, 38.0f, th().accent.with_alpha(0.25f));
    else
        p.picture(picture, 16.0f, 14.0f, 76.0f, 38.0f);
    p.text(font, kicker, 108.0f, 42.0f, small, th().accent_pale);
    p.text(font, shown, 108.0f, 76.0f, size, th().title);
    return p.image();
}

} // namespace pe::ui
