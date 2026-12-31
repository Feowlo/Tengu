# The launcher's design language

**One idea: someone took the colours of the painting behind the menu and made the menu from them.**
Everything in the app is either the picture, paint (or cut paper) on it, or words and icons on that.

The paint is loose. What you read is exact: words, icons and pictures are straight, aligned and crisp, and so is
every hit area. **What you aim at is painted**: the item with the focus lies under the bright stroke (or slab), not in
a ring. The one ring left in the painted looks is the page bar's, where a stroke already marks the page shown.

## The themes

Everything is **drawn**: shapes with a dark outline, a little uneven, lying on a plain ground in the theme's colour. There
are no bars: the page bar's names and the hints stand on the page, the page shown has a label behind its name.
All pages have this one style (`pe/ui/shaped.cpp`); **a theme is only its colours**, one entry in `pe/ui/look_style.cpp`:
the ground, its second shape, the panels, and what is chosen. The words' colours follow from those (4.5:1).

**Settings > Appearance > Theme** (`launcher.surfaces` in the settings file):

| Character | id | Colour | Names of earlier versions |
|---|---|---|---|
| Jacket | `jacket` | orange | `jacket-puffer`, `jacket-air` |
| Hoodie | `hoodie` | mint green | `hoodie-patches`, `hoodie-splash` |
| Punk | `punk` | yellow and teal | `punk-teeth`, `punk-polish` |
| Emo | `emo` | violet | `emo-studs`, `emo-shadow` |
| White coat | `coat` | ice blue | `coat-clouds`, `coat-fan` |
| Blades | `vesper` | magenta | `vesper-plates`, `vesper-blades` |
| Streetwear | `street` | pink | `street-cut`, `street-beat` |

- The six first are offered to everyone, Streetwear's to a profile with that character.
- A name of an earlier version is its character's theme (`look_for`). Any other, or none: the theme of the profile's character.
- High contrast draws solid panels and bars in every theme, with the accent the player chose.
- **Her trophies replace the medals** wherever achievements show (`art/characters/<id>/trophies.png`, made by
  `tools/launcher/trophy-icons.py`).
- **A new character:** a line in `characters.hpp`, one in `home_layout.hpp`, an entry in `look_style.cpp`, a folder in
  `art/characters`. `tools/check-launcher-theme.py` measures every theme's words against what they lie on.

**Home** (`home.cpp`, `home_parts.cpp`): the game's own picture is the page. The game chosen is a wide banner or a larger
square (Settings > Appearance > **Game pictures on Home**, `launcher.home_pictures`: `""` never chosen, shown as the banner;
`square`; `wide`); the setup guide of a new install asks for it, with nothing chosen beforehand. The game's name has an
outline and a side in the theme's colour, or in a darker cream (**Game name on Home**, `launcher.home_name_side`: `character`,
`letters`; the guide's next step). Play, Game settings and the achievements are one row; the achievements open the
game's list and Circle comes back to them.

The parts below are from the painted looks before this style. The composition of the pages, the words and the motion hold;
where they speak of paint, strokes and coats, the drawn shapes have their place.

## The composition

Every page is the Library's page (`paint_page.hpp`, namespace `page`):

| Part | What draws it | Bold strokes | Ink | One stroke |
|---|---|---|---|---|
| the list | `list_page`, `list_coat`, `rows`, `row_words`, `row_picture` | a coat in the lists' colour | a cut shape, a splash at its corner | a dab for each row |
| what is chosen in it | `list_choice` with a `Choice` | the bright stroke, out over the list's left edge, a few drops at its end | the slab and its splash | the stroke that runs on to the title |
| a gap | - | the painting shows | same | same |
| what the choice is | `details_coat`, `Title`, `draw_large`, `progress`, `fact`, `paragraph` | a coat in the details' colour | a cut shape with a bright edge | the name on the stroke, the rest on a coat under it |
| a page without the page bar | `header`, `side_note` | its name on a strip in the bar's place | same | same |
| a dialog | `glass` (`panel_coat`) | the details' coat | with the bright edge | the details' coat |
| the item with the focus anywhere else | `focus_fill` (`bright_row`; `mark` for buttons and cards) | the stroke starts outside the panel | the slab | the stroke slides there |

- The stroke opens up as wide as what stands on it: `kOpening` for a picture and a name, `kHeading` for a name.
- **Words on bright paint** are drawn while an `OnMark` is alive: every ink of the theme is then `marks().ink`, switches,
  bars and tags turn round with it, and the row's name is larger. Nothing else is needed for a new kind of row.
- Rows have nothing between them: no hairlines, no plates. A list cut by its window fades its last row.
- `Choice` is a list's motion (where the stroke is, the words' ink, the picture changing over). A highlight that is not a
  `Choice` is a `FocusHighlight`, as in Classic: `bright_row` and `mark` draw it where that is now.

## The highlight

One rule for every kind of control: **bright paint is where the focus is, and there is one of it on the screen.**

| State | Shown by |
|---|---|
| has the focus (a row, a card, a button, a tab with the page bar focused) | the mark, words in its ink |
| Home's game has the focus | the mark lies under its picture: its rim is wide and bright (One stroke: nearly white, its colour is the picture's own) |
| chosen or shown, without the focus (the page's tab, a chosen card, the row a list waits on) | `here_line`: a line of the same paint under it |
| nothing of these | quiet paint; also the main action (Play): filled bright it looked focused all the time |


| Page | List | Beside it |
|---|---|---|
| Achievements | the games, "6 of 32" | the game: count, a bar for each tier |
| a game's achievements | the achievements, with a tick or how far | the achievement; the game's count under it |
| Settings, Game settings, a version | the categories | the category's settings. Entered, they take the page, the list's coat gives way to a short stroke with a mark for each category, and the setting chosen is under the stroke |
| Mods and cheats | the mods (cheats set in under theirs), their switches | what the chosen one is |
| Mods from GameBanana | - | cards, each on a dab; the chosen one on the bright paint |
| Game files, Language | folders, languages | what the folder holds, the language |
| Credits | the projects it is built on | music, sounds, art, and where mods and cheats come from |
| About | who made it | how to start |

Home is not made of these parts: it is Classic's page, place for place (`home.cpp`, `home_layout.hpp`), with paint for its
surfaces. The game's wide picture is seen as it is behind. **The chosen game's picture is the paint**: a broad stroke filled
with it (Ink: a cut shape that bursts into a splash), as high as Classic's card, ending before the other games; only its
upper bristles run on above them. One quad (`gfx::PictureLook`, shapes `painted_stroke` and `painted_cut`): the picture is as
it was in the middle, and towards the ends each bristle drags its colours along. With the focus the bright paint shows round
it and ahead of its bristles; without it a dark edge, and the page behind steps back by a quarter, so that a picture on a page of
the same artwork is not lost. It is painted on from the left in 0.18 s, and whole while the row
is run through. Logos are at the upper left of such pictures, so that corner is never cropped. With Bold strokes
its two sides run together and thin out a little (`soft`; `gfx::blur_pair`, a small blurred copy); the others are sharp to
their edges. `PE_HOME_PAINT` (`soft`, `sharp`, `dabs`) shows the other ways in the PC preview. The lines lie on one coat as wide as they are; Play is deeper paint and
Game settings dark paint until the bright stroke is laid on them. A game with only a cover: `gfx::paint::spread` makes three
colours and a wide backdrop from it; the backdrop fills the stroke, the cover (tilted, framed) and the name lie on it, and
the page behind is coats in those colours.

## Colour

- **The rule** (`gfx/paint.cpp`, in OKLab, once for a painting): blur it with the colourful pixels weighing
  more; lean dark yellow to green and dark orange to red, or they read as mud; blur again, wide; keep the
  lightness between 0.33 and 0.41 and the chroma between 0.03 and 0.105. Bold strokes, every details
  panel and every coat over 200 px tall are pulled towards one leading colour: large and colourful, **at least 15 % of the area**, and
  unlike the panel's beside it. A panel never leads with a hue from 66 to 128 degrees (olive: mud over a
  whole panel): it goes to brown or green, whichever is nearer and not beside it already.
- **Words decide how dark.** No paint is lighter than a luminance of 0.085, its ridges add at most 18 %, and
  the theme's greys are raised until they stand 4.6:1 on that. So it holds for any picture. Never tune by eye.
- Inside a coat the colour changes softly: each bristle fetches its colour up to 105 px along and 34 px
  across from where it is.
- **Bright paint has one meaning: this is chosen** (or how far a bar is). One bright stroke for a list, one
  for a row of tabs, its dry end short of the next name. Words on it are `marks().ink`. Buttons and switches use the same hue as dark as white words need.
- What lies on paint is darker than it, never lighter: a lighter card would take the words' contrast.

## Shapes

- **A stroke** starts round and a little ragged at the left, its long sides waver, it rises a little to the
  right, and its bristles run dry one after another. Words stay left of where the first one ends. It has fine
  ridges, light on its upper edges, shade on its lower ones, a small shadow. Always from left to right.
- **A cut shape** has long straight edges, each a little wrong, some started again a little off. No curves.
- **Panels float**: neither the list nor the details touch the screen's edge. Only the one stroke runs out of it.
- **Splashes** only in Ink: behind the list, the chosen row and the cover. Never behind words.
- The chosen game's cover is a photograph: tilted 3 to 5 degrees, in a white (or cream) frame. All
  others are straight.
- A page is two floating coats with the painting between them, never one slab over all of it. No boxes inside boxes.
- A stroke comes from its place: the same in every frame, on every machine. It never shimmers.
- Only what is not paint has corners: tiles and pictures 14.

## Type and icons

- Montserrat, one weight, the letters grown a little where they must carry: 30 px for the Library's rows and
  37 for the chosen one, 64 for a game's name (two lines, smaller when it needs more), 26 for what it is. The same on
  every page: rows 30 and 34 to 37, second lines and hints 24, a dialog's title 44, an achievement's description 28.
  What is laid out for smaller letters shrinks its own (`text_shrink`). Bold strokes: a warm white; the others white.
- Icons are plain 2 px lines with round ends, never painted.

## Motion and sound

Input is never held up: a press during any of these acts at once. **At rest nothing moves.**

**One clock.** What answers a press leaves in the first frame and is there after 0.15 s, on one ease-out, without
overshoot (`motion_spec::kMoveSeconds`, `follow_seconds`, `tween::kick`, `Slide::fly`). What goes along with it (the list's scroll, Home's
row 0.18 s, the picture) keeps the same time. Pages, columns and dialogs take 0.18 to 0.20 s on the same curve. Motion is stepped
by whole display frames (`pe/core/frame_pace.hpp`), not by the clock's wobble.

| What | In every look | Sound |
|---|---|---|
| **Choose another** | the mark goes to it, whole (Classic, Lift: the ring rises there). A word turns to the mark's ink when the mark is behind it. At a window's edge the mark holds still and the rows come under it | `focus` |
| **What the choice is** | changes in place, a little faint for the length of the move; the large picture comes in over the one before | |
| **Home, another game** | the picture's paint and the focus round it stay; the picture in it changes as the row slides; the picture behind follows once the row rests | `focus` |
| **Another page, a dialog** | is there at once and eases in the last 24 px; the paint of both is whole | `page`, `open`, `back` |
| **Play** | Ink: a splash bursts on the slab | `launch` |

- A held direction (a step every 110 ms) is the same move again and again: nothing is done differently when presses are quick.
- Press: dips 2 %, 0.10 s. Switches: the stroke runs with the knob, 0.16 s. Settings > Accessibility > Focus motion says how the
  mark travels (Glide a spring, Pulse at once, ...). Reduced motion: it is there at once. Nothing shakes; a refusal says why on a strip.
- What moves keeps its shape: a stroke's edges go by its size, never by its place.

### In the hands

Each cue is also felt, on the controller that drives the menu: short ticks, never a buzz. Sound and rumble
start from the same cue (`pe/audio/cue_feel.cpp` has the patterns, `pe/platform/menu_rumble.cpp` plays them).

| Action | Feels like | Cue |
|---|---|---|
| Choose another | a very light tick, on the side of a left or right move; running through a list about half of that, at most one every 60 ms | `focus` |
| Confirm | one short firm click | `select` |
| Back | the same, softer and lower | `back` |
| Turn on / off | two ticks, rising / falling; one tick for a change that is neither | `toggle` |
| A level's step | a fine detent, with a stop behind it at the ends | `slider` |
| A page, a tab | a sweep from one hand to the other, the way the page goes | `page` |
| A page or a dialog opens / closes | a soft rise / fall | `open`, `modal_open`, `modal_close` |
| The end of a list | a dull bump | `boundary` |
| Refused | a short double knock | `error` |
| Stored | one gentle swell | `saved` |
| Play | gathers for half a second and lands with a thump | `launch` |
| A message | left, right, both, each higher | `notify` |

- One pattern a frame: the one that says most. **What the player did not cause is not felt**, but for a
  message and a game starting.
- A screen gives a switch's cue its way (`cue(Cue::toggle, on ? 1 : -1)`); a move takes it from the button.
- Settings > Controls > Menu vibration: Off, Light, Normal, Strong. The games' vibration and reduced motion
  do not change it.
- Without the vibration port the two motors stand in with pulses of 30 ms and more; ticks, detents and
  rises are left out there: a motor could only buzz them.
- The port is closed before a game opens the controller. In a game nothing of this is felt but an
  achievement: with its pop-up player 1 feels left, right, both, each higher, in 0.35 s and lightly. It is
  mixed into the game's own rumble, in the room that leaves; the game's is never changed.

## What it costs

A stroke or shape is one quad (One stroke's: five). Inside it a pixel reads three rows of one 1024 x 32 sheet
and one 160 x 270 picture; at its edge one more for the shadow. A cut shape reads two rows. The sheets
(128 KB, and four splashes in 192 x 192) are made by code the first time a look is used; the colour rule runs once
for a painting. Nothing is allocated for paint in a frame.

## The tab bar

One component, `TabBar` (`pe/ui/tab_bar.hpp`), draws every row of tabs: names, the pill that glides
under the chosen one, a shoulder glyph at each end (it pops while its button is held and is dim where
there is no tab to go to), the `page` sound and the keys. A screen never draws tabs of its own.

**Use it** to move between sibling views of one screen, each replacing the other's content. Not for
choosing a value (cards, a list, a chooser), for filters or sorting, or for the steps of a guide.

**Which buttons** is given where the bar is made (`TabButtons`), and everything follows from that:

| Where | Buttons | Size |
|---|---|---|
| at the top of the screen: the page bar | `l1_r1` | `page_bar` |
| inside a page under the page bar: a settings category's tabs | `l2_r2` | `in_page` |
| a full page without the page bar: Mods and cheats | `l1_r1` | `in_page` |

Two bars with the same pair never take keys on one screen.
