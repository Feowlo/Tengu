// SPDX-License-Identifier: GPL-3.0-or-later
// "Who's playing?": the users in one row of round pictures, a user's own page, a new user. One page for every place
// that asks or switches: the launcher's top left corner and Settings > Users (profiles.cpp), before the launcher or a
// tile's game (frontend.cpp), and over a running game (headless/player_window.h). It knows nothing of the console:
// UserHost does the work, UserPaint the drawing (the launcher's list, or a picture in memory over a game).
//
// Moving the mark changes nothing; Cross does. Circle goes back.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "pe/core/tween.hpp"
#include "pe/gfx/draw_list.hpp"
#include "pe/gfx/font.hpp"
#include "pe/gfx/image.hpp"

namespace pe::ui
{

struct UserPerson
{
    std::string id, name;
    std::string picture;        // a file
    std::string character_name; // empty: not named
    int character = 0;          // of UserHost::characters(id)
    bool current = false;       // who is playing
    bool hidden = false;        // not in the main picker
    int player = 0;             // in a game: 1 is player 1; 0: the game has not opened them
    std::vector<std::string> left_out; // the users not in this one's games
};

enum class UserNamed : std::uint8_t
{
    saved,
    cut,      // to what a name can hold
    numbered, // another user has it: "Alex 2"
    empty,    // no name in it: the old one stays
    failed,
};

struct UserHost
{
    std::function<std::vector<UserPerson>()> people;                          // every user, in their order
    std::function<std::vector<std::string>(const std::string &id)> characters; // pictures to choose from; "": a new user's
    std::function<bool(const std::string &id, int character)> change;
    std::function<UserNamed(const std::string &id, const std::string &name, bool character)> rename;
    std::function<bool(const std::string &id, bool hidden)> hide;
    std::function<bool(const std::string &id, const std::string &other, bool out)> leave_out; // "Not in my games"
    std::function<bool(const std::string &id)> remove;                        // off the list; the save data stays
    std::function<std::optional<std::string>(int character, const std::string &name)> make; // name "": one is found
    // Waits for the player, on a thread of its own. Empty: no keyboard. None: they went back.
    std::function<std::optional<std::string>(const std::string &initial, bool character, const std::atomic<bool> &stop)> ask_name;
};

struct UserRequest
{
    std::vector<std::string> taken; // not to be chosen
    std::string mark;               // whom the mark starts on
    std::string edit;               // only this user's character
    bool add = true, only_add = false;
    bool skip = false;     // Square goes on without a user
    bool must = false;     // no way back from the row
    bool everyone = false; // a game asks: the hidden ones too, after the others, and none who are not in this user's games
    bool manage = false;   // Settings > Users: Cross opens a user's page, and they can be deleted there
    bool running = false;  // over a game nobody was asked in: another user means starting the game again
};

struct UserResult
{
    enum class What : std::uint8_t
    {
        nothing,
        moved,
        edge,    // there is nothing further that way
        opened,  // another page
        back,
        changed, // something was saved
        refused,
        typing,  // the keyboard opens
        chosen,  // the end: `id`
        without, // the end: nobody
        cancelled, // the end
    } what = What::nothing;
    std::string id;
    bool ends() const
    {
        return what >= What::chosen;
    }
};

enum class UserKey : std::uint8_t
{
    left,
    right,
    up,
    down,
    cross,
    circle,
    triangle,
    square,
};

struct UserHint
{
    UserKey key;
    std::string text;
    bool on = true;
};

// Where the page is drawn, in 1920 x 1080.
class UserPaint
{
  public:
    virtual ~UserPaint() = default;
    virtual const gfx::Font &font() const = 0;
    virtual void rounded(const gfx::Rect &r, float radius, gfx::Color color) = 0;
    virtual void ring(float cx, float cy, float radius, float thickness, gfx::Color color) = 0;
    virtual void line(float x1, float y1, float x2, float y2, float thickness, gfx::Color color) = 0;
    virtual void words(const std::string &text, float x, float baseline, float size, gfx::Color color) = 0;
    virtual void picture(const std::string &file, float cx, float cy, float radius, float alpha) = 0; // round, or as corner() has it
    // The corner of a picture of this radius: round, but in a look that cuts its corners.
    virtual float corner(float radius) const
    {
        return radius;
    }
    // What lies under a picture, a row or a button that is chosen, as its frame.
    virtual void frame(const gfx::Rect &r, float radius, gfx::Color color)
    {
        rounded(r, radius, color);
    }
    // Whether characters can be shown whole here; and one of them, by its picture, `tall` for a person, on `foot`.
    virtual bool stage() const
    {
        return false;
    }
    virtual void figure(const std::string & /*picture*/, float /*cx*/, float /*foot*/, float /*tall*/) {}
    virtual void hints(const std::vector<UserHint> &hints);
    // English text as the language has it, where the font can draw that.
    std::string say(const char *english) const;
    // A line within `room`: a little smaller first, then with an ellipsis. Returns its width.
    float fitted(const std::string &text, float x, float baseline, float size, float room, gfx::Color color,
                 gfx::Align align);
};

// On a draw list: the launcher's, and what the app shows before it.
class UserListPaint : public UserPaint
{
  public:
    UserListPaint(gfx::DrawList &list, const gfx::Font &font, std::uint32_t font_texture)
        : list_(list), font_(font), font_texture_(font_texture)
    {
    }
    std::function<std::uint32_t(const std::string &file, float side)> texture_of; // 0: not there (yet)
    std::function<float(float radius)> corner_of;                                 // corner(); else round
    std::function<void(const std::string &picture, float cx, float foot, float tall)> figure_of; // a character shown whole
    std::function<void(const gfx::Rect &r, float radius, float alpha)> frame_of;  // frame() in the theme; else plain
    std::function<void(const std::vector<UserHint> &)> hint_bar;                  // the launcher's own; else as in a game
    const gfx::Font &font() const override
    {
        return font_;
    }
    void rounded(const gfx::Rect &r, float radius, gfx::Color color) override;
    void ring(float cx, float cy, float radius, float thickness, gfx::Color color) override;
    void line(float x1, float y1, float x2, float y2, float thickness, gfx::Color color) override;
    void words(const std::string &text, float x, float baseline, float size, gfx::Color color) override;
    void picture(const std::string &file, float cx, float cy, float radius, float alpha) override;
    void hints(const std::vector<UserHint> &hints) override;
    float corner(float radius) const override
    {
        return corner_of ? corner_of(radius) : radius;
    }
    void frame(const gfx::Rect &r, float radius, gfx::Color color) override
    {
        frame_of ? frame_of(r, radius, color.a) : rounded(r, radius, color);
    }
    bool stage() const override
    {
        return static_cast<bool>(figure_of);
    }
    void figure(const std::string &picture, float cx, float foot, float tall) override
    {
        figure_of(picture, cx, foot, tall);
    }

  private:
    gfx::DrawList &list_;
    const gfx::Font &font_;
    std::uint32_t font_texture_;
};

class UserPage
{
  public:
    enum class Page : std::uint8_t
    {
        users,
        user,          // one user's page
        characters,    // another character for them
        new_character, // a new user's
        restart,       // "Restart the game as ...?"
        others,        // "Not in my games": every other user, with a switch
    };
    static constexpr int kMost = 8; // users a console has

    UserPage() = default;
    UserPage(const UserPage &) = delete;
    UserPage &operator=(const UserPage &) = delete;
    ~UserPage()
    {
        close();
    }

    // False: nobody to choose and nobody to add.
    bool open(const UserHost &host, UserRequest request);
    void close(); // (waits for the keyboard to go)
    bool is_open() const
    {
        return open_;
    }
    UserResult press(UserKey key);
    UserResult poll(); // once a frame: the keyboard's answer
    void update(float dt, float omega); // omega: the look's motion (motion_spec), 0 for none
    void settle(); // everything in its place at once
    void draw(UserPaint &paint) const;

    // For the checks, and for whoever draws only what changed.
    struct Item
    {
        enum class Kind : std::uint8_t
        {
            user,
            add,
            show_hidden,
            character,
        } kind = Kind::user;
        int index = 0; // into people() or characters
    };
    Page page() const
    {
        return page_;
    }
    const std::vector<Item> &items() const
    {
        return items_;
    }
    const std::vector<UserPerson> &people() const
    {
        return people_;
    }
    int cursor() const
    {
        return cursor_;
    }
    bool choosing_character() const
    {
        return open_ && (page_ == Page::characters || page_ == Page::new_character);
    }
    bool typing() const
    {
        return typing_.valid();
    }
    const char *message() const
    {
        return message_;
    }
    std::uint32_t loads() const // how often the pictures may have changed
    {
        return loads_;
    }

  private:
    enum class Row : std::uint8_t
    {
        name,
        character,
        character_name,
        hidden,
        others,
        remove,
    };
    void load();
    void lay_out();
    void go(Page page, int cursor);
    void to_users(const std::string &mark);
    bool can_add() const;
    std::vector<Row> rows() const;
    int row_of(Row row) const;
    std::vector<const UserPerson *> others() const;
    int count() const; // the places the mark has
    UserResult switch_other();
    const UserPerson *subject() const;
    void tell(const char *english, bool warning = false, std::string with = {});
    UserResult choose(const Item &item);
    UserResult press_row(Row row);
    UserResult type(bool character);
    UserResult typed(const std::string &name);
    void draw_users(UserPaint &p) const;
    void draw_user(UserPaint &p) const;
    void draw_restart(UserPaint &p) const;
    void draw_others(UserPaint &p) const;
    std::vector<UserHint> hint_list(const UserPaint &p) const;

    UserHost host_;
    UserRequest request_;
    bool open_ = false, hidden_shown_ = false, removing_ = false;
    Page page_ = Page::users;
    std::vector<UserPerson> people_;
    std::vector<std::string> characters_;
    std::vector<Item> items_;
    std::string subject_;
    int cursor_ = 0;
    std::uint32_t loads_ = 0;
    const char *message_ = nullptr; // English
    std::string message_with_;
    bool message_warning_ = false;
    std::shared_ptr<std::atomic<bool>> stop_;
    std::future<std::optional<std::string>> typing_;
    bool typing_character_ = false;
    tween::Spring at_; // where the mark is, on its way
};

// The page as a picture of 1920 x 1080 to put over a game, clear where nothing is. The users' pictures are kept in
// `files` from one drawing to the next.
struct CardImage;
struct UserPictures
{
    std::map<std::string, gfx::Image> files;
    std::uint32_t loads = 0; // UserPage::loads() they are of
};
CardImage draw_user_picture(const UserPage &page, const gfx::Font &font, UserPictures &files);

// The card that says who is playing when a game starts (top left), as a picture. scale: its height over 1080.
CardImage draw_user_notice(const gfx::Font &font, const std::string &name, const gfx::Image &picture, float scale);

} // namespace pe::ui
