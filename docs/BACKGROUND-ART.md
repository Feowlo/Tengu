# Background art on Home

Home can show two wide pictures for each game:

- **card**: the game's key art with its name or logo, shown whole in its own shape (16:9 or 2:1) on
  the focused game's card;
- **background**: a clean wide picture without text or logo, behind everything.

Neither is in the game files (a game's control data only holds its name and a square icon), and
**the repository contains no picture of any game**: the previews draw invented sample art
(`headless/eglantineps5/host/fake_services.cpp`). Pictures only ever come from the player's own
files, or are downloaded by the player's console when the player asks for it.

## Where the pictures come from

For each game in the library, in this order (the code is `headless/background_art.h`):

1. **Your own pictures.** Sent from a phone or a PC (Game settings > Art), or put `<title ID>-card.jpg` and `<title ID>-background.jpg` (or `.jpeg`, `.png`) in
   the covers folder, `/data/Tengu/covers/`. The covers folder's always win, and are never deleted by
   the app; uploads go with the game.
2. **Downloads, only when you turn them on**: Settings > Appearance > *Download game art* (off by default). A build of
   your own also needs your *SteamGridDB API key*, on the same page (a free key from
   [steamgriddb.com](https://www.steamgriddb.com/profile/preferences), Preferences > API). Then,
   once per game, **SteamGridDB** is asked through its public
   [API v2](https://www.steamgriddb.com/api/v2) with your key: the game is looked up by name, a
   *hero* (wide art without logos, by SteamGridDB's rules) becomes the background and a wide
   *grid* (920x430 key art) the card (see "How SteamGridDB's art is picked"). The pictures are uploaded by SteamGridDB's community.
   In a build with the project's art server **iiDB** is asked too, and the background is chosen from both (see
   "How the background is chosen").
   No other site is asked: nothing is downloaded from the console maker's websites or store. The releases
   can do without a key: see the next section.
3. **Nothing found**: the card shows the game's square cover, and the background is the card or
   the cover blurred and darkened until no detail or letter of it can be read.

## A build with the project's art server

The releases have it, with SteamGridDB's permission. Art then needs no key: without a player's own, the console asks
the project's server which SteamGridDB game it is and which pictures it has, and then downloads them
itself from SteamGridDB's CDN (`https://cdn2.steamgriddb.com/`, no key sent, no redirect followed),
which therefore sees its internet address. The server is sent the games' title IDs and names and a
random number; it answers for the emulated console's games only, keeps the lists as text for 4 days and no picture.

- It limits what one internet address may ask. Told to wait, the app keeps the games still to do,
  waits that long (also after a restart) and says nothing. It asks at most about 55 times a minute.
- A picture link that does not load while the server answers is reported to it, and the server gives
  the others. Nothing is reported when there is no network or the server does not answer.
- Where art is chosen (Game settings > Art) the picture's maker is named, with a player's own key too.

With a player's own key the server is not asked for SteamGridDB's art, only for iiDB's.

## iiDB

[iiDB](https://iidb.iisu.network) is a second source, asked only through the project's art server (`headless/iidb_art.h`):
one list per game, at most once in 14 days. The pictures come from its CDN (`https://assets.iisu.network/`, no key sent, no
redirect followed), which therefore sees the console's internet address. The game's name has to match as for SteamGridDB.

- **Background**: its *banners* (16:9, no logo) and *heroes* are weighed together with SteamGridDB's heroes, by one rule:
  see "How the background is chosen".
- **Square** (a tile's icon, for a game without one): its first box art, else SteamGridDB's.
- **Card**: SteamGridDB's. While it has none, a banner with the game's logo on it, where the picture is calmest: the one behind
  Home when that is a banner, else the best of them. When
  SteamGridDB has one later, that is used and Home asks which of the two stays; the other is deleted.

If you chose the SteamGridDB game yourself, iiDB is not asked for that game. If iiDB is not to be asked or does not answer,
everything goes on with SteamGridDB alone.

## How the background is chosen

One rule for the pictures of both sites (`headless/art_agree.h`), judged by their small copies, at most 24 from each site:

- **like the game's icon**: how much of its colours the picture has;
- **in company**: how many of the others show the same scene, whichever site they are on. The official art of a game
  comes in many copies; a joke or a mod's picture is alone;
- **less** for much white, for large flat areas, for hardly anything to see, and on SteamGridDB for a low score (below);
  a little more for iiDB's likes.

The best scene is taken from an iiDB banner when there is one of it, which fills the screen without being cut. Only
that picture is then downloaded in full; when it does not load or is not fit, the next best is. When it is not clearly
better than another scene, it is shown and Home asks which of up to three different scenes you like best.

With only one of the two sites the same rule goes by that one's pictures. Without the game's icon, or with fewer than two
small copies, iiDB's first banner that is a real picture is used, else SteamGridDB's best scored hero.

A background that is already there stays, however it was chosen: the rule is for games without one, for *Try another* and
for *Reset to automatic*.

## How SteamGridDB's art is picked

- **The game, never guessed.** The game's name and SteamGridDB's are compared once both are
  normalized: lower case, without ™ ®, punctuation, a year in brackets at the end ("Prince of
  Persia (2008)"; a year in the name itself, as in "FIFA 23", stays) and an edition at the end
  ("second-generation edition", "Deluxe Edition"). One game of that name is taken; of several, the
  one from the game's own release year when that is known (no game file holds it yet), else the
  one SteamGridDB verified when only one is. Anything less sure downloads nothing: the closest games (up to four,
  with their year and whether SteamGridDB verified them) wait for you in Game settings > Art.
- **Banners, by the game's own icon** (`art_rank.h`). Nearly all pictures have no votes, so the first of the list says little.
  For a card, the small copies of up to 24 grids are compared with the icon the game brings: its colours, its drawing, and
  which of the fitting ones most of the others look like. One with a console's strip or logo comes after all without.
- **The pictures, scored.** Each hero (background) and grid (card) gets a score: its votes, +5 for
  the "alternate" style, -30 for "blurred", "material" or "white_logo", -100 for a card without
  the game's name ("no_logo"); +10 at full size (a hero at least 1920x620, a grid 920x430), less
  when smaller; -40 in a language other than English. The best is downloaded and looked at: large
  enough, of its kind's shape, not mostly black and not one flat colour. The first that passes is
  used. When the best two score within 3 of each other, the pick is "not sure".
- **Not sure means you are asked, quietly.** Home's line under the focused game says "Its art
  needs your choice: Game settings > Art", and that game's settings open on Art. Nothing waits for
  it: the best-scored picture shows meanwhile, and games always start.
- Every score, verdict and choice is in the log (Settings > Diagnostics > Logs), for tuning.

## Game settings > Art

- **Background** and **Card** say where each comes from: SteamGridDB (automatic or chosen by
  you), your upload, your file in the covers folder, or none. Cross opens **your own picture**:
  - an upload page: while that screen is open, the console serves a small page on your network at
    a one-time address (`http://<console>:47815/<random>`), shown with a QR code. A phone or a PC
    on the same network opens it and sends a JPEG or PNG of up to 20 MB (WebP is not read yet).
    The console crops and sizes it, shows it at once on the screen and on Home, and closes the
    page. Nothing else is served; the page also closes when you leave the screen;
  - the covers folder's file name for this game, which comes before everything else.
- **Try another background / card**: the next best that passes the checks (a background from either site, a card from
  SteamGridDB). It stays until you reset.
- **Keep this background / card**: when the pick was not sure, keeps it as it is.
- **SteamGridDB game**: when the name matched no single game, the closest ones to choose from.
- **Reset to automatic**: your uploads and choices go; the art is picked again.

## What is stored where

Everything the app makes is in `/data/Tengu/covers/backgrounds/`, as 24-bit TGA files at
the menu's output size:

| File | What it is |
|---|---|
| `<title ID>-card-user.tga`, `-background-user.tga` | your own pictures in the covers folder, converted |
| `<title ID>-card-upload.tga`, `-background-upload.tga` | pictures you sent from a phone or a PC |
| `<title ID>-<kind>-iidb.tga` | the same from iiDB; a card with this name was made of a banner and a logo |
| `<title ID>-iidb.miss` | when iiDB was last asked for the game |
| `<title ID>-art.json` | what was decided: the SteamGridDB game, each picture picked, what you chose |
| `<title ID>-card-steamgriddb.tga` | a downloaded card |
| `<title ID>-background-steamgriddb.tga` | a downloaded background |
| `<title ID>-square-steamgriddb.tga` | a downloaded square, for a game on the PS5's home screen that has no icon (docs/FORWARDER.md) |
| `<title ID>-background-blur.tga`, `blur-<hash>.tga` | the card or the cover, blurred |
| `<title ID>-card.miss`, `-background.miss`, `-square.miss` | which sources had nothing for the game (asked again after 14 days) |

The folder follows the library:

- art is fetched only for the games in your library, each game once; what you chose or sent is
  never replaced by anything automatic;
- when a game leaves the library (no file of that title is left in the games folder, on a
  network share or drive, or on a download source), everything kept for it in this folder,
  including its "no art" notes, is deleted the next time the library is read; your own files in
  the covers folder stay. When the games folder cannot be read, nothing is deleted;
- the folder is capped at 256 MB (the oldest files go first) and files unused for 30 days go;
- cards that earlier versions downloaded from the console maker's website (`<title ID>-card-nintendo.tga`)
  and the blurred backgrounds made from them are deleted the next time the library is read.

## Nothing is redistributed

The app downloads a picture to the console that shows it, for the person who asked for it, and
keeps it there. It never uploads, shares or publishes pictures, and the project ships none.
The only data sent is what each request needs: the game's name and your own key (SteamGridDB).

## Terms of the sources

- **SteamGridDB**: its [Terms of Use](https://www.steamgriddb.com/terms) (effective 2019-07-31)
  allow access "for your personal, non-commercial use"; they also forbid "automated use of the
  Site, the Service or the related systems" and loads that are unreasonable. The API exists for
  applications and each player uses their own key; the app makes a few requests per game, once,
  one at a time and 0.4 s apart. SteamGridDB publishes no hard limit but answers "too many
  requests" (HTTP 429) to quick or parallel requests: the app then waits as its `Retry-After`
  asks, or else 2, 4, 8 s and so on up to 60 s, and asks again (8 tries; after that the game is
  tried at the next library read). A 429 never counts as "no art" for the game. The pictures
  are uploaded by SteamGridDB's users, who license them to every user of the service; the
  games' own artwork in them remains its owners'.
