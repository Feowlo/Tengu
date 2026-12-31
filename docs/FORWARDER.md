# Starting a game from a home screen forwarder

A forwarder is a separate small app with its own home screen tile (its own title ID, icon and
name). When it is opened, it launches Tengu (`PPSA73648`) with launch arguments, and
Tengu starts that game directly instead of opening its launcher.

## Arguments

| Argument | Meaning |
| --- | --- |
| `--rom <file>` or `--rom=<file>` | The game to start. An absolute path (`/mnt/usb0/eden/roms/Game.nsp`), or a path inside the game files folder's `roms/` (`Game.nsp`, `rpg/Game.xci`). A relative path may not contain `..`. |
| `--exit-after-game` | When that game ends normally, close Tengu so the console returns to the home screen. Without it, the library opens. |

Unknown arguments are ignored. Parsing is in `headless/forwarded_launch.h`; `headless/main.cpp`
uses it after filesystem access is set up, so `roms/` resolves against the folder chosen in
**Settings > Game files**.

## Behaviour

- The forwarded game starts once. Quitting it (Touchpad + L1) opens the library, or, with
  `--exit-after-game`, ends Tengu.
- If the file is missing (or filesystem access was not granted, so the path cannot be read), the
  launcher opens and shows `The game of this home screen tile was not found: <path>`.
- If the game fails before its first picture (it stops with an error, ends itself or its code
  crashes), the loading screen says so (`headless/boot_monitor.h`), with the hints
  "✕ PS5 Home · 60 s   □ Try again   ○ Stay": Cross, or the 60 s without a button, closes
  Tengu, with or without `--exit-after-game` (the reason is in `stderr.log`); Square
  starts the game again with the same arguments; Circle stops the countdown. A start that only
  seems stuck asks the same way, and Circle ("Keep waiting") keeps waiting there. (A game started from
  Tengu's own Library or Home goes back to that page instead, with the reason as the
  launcher's notice; Triangle always closes Tengu.)
- After a crash, Tengu restarts without arguments and shows the crash notice; the
  forwarded game is not started again.
- After a game, Tengu carries on in a fresh process (`headless/fresh_start.h`, `EDEN_FRESH_START`):
  the launcher, "Try again" and a start that faulted early come up in a new process that the app
  asks the system for itself. What that process is to do is a note in the logs folder
  (`fresh-start.txt`: the game, where it was started from, `--exit-after-game`), not arguments, so
  a forwarded game's "✕ PS5 Home" and its end still close Tengu. A game that ends with
  `--exit-after-game` closes the app without that step.
- Arguments only reach a new Tengu process. If Tengu is already running, the
  system brings it to the front and `main` does not run again; a forwarder should close it
  first.

## Home screen tiles

Tengu makes the forwarders itself: **Settings > PS5 home screen** gives every game of the
library a tile on the PS5's home screen (also the games added later; off by default), and a
game's **Game settings > PS5 home screen** row adds or removes that game's tile alone. A game's own
choice stays whatever the setting for every game says afterwards. Turning the setting off asks
once, then removes the tiles it made; games added one by one keep theirs.

The code is `headless/home_tiles.h` (the tiles and their list, checked on a PC by
`headless/home_tiles_check.cpp`), `headless/home_forwarder/` (the tile's two programs, built by
`tools/build-forwarder.sh` into the app's `forwarder/` folder) and the launcher's rows
(`pe/ui/settings.cpp`, `pe/ui/library.cpp`).

### A tile

A folder in `/data/homebrew`, which ShadowMountPlus scans and registers like any other app:

```text
/data/homebrew/PPSA96123 - Some Game/
    eboot.bin             the forwarder, the same file in every tile (9 KB)
    forward-launch.elf    its launch helper
    forward.txt           rom=<path>, exit-after-game=1, id=<the tile's ID>, app=PPSA73648
    sce_module/libc.prx   the runtime every native app carries
    sce_sys/param.json    the tile's title ID, the game's name as titleName
    sce_sys/icon0.png     the game's square picture as a 512x512 PNG
    sce_sys/pic0.dds      the game's background, 3840x2160 in BC7 (8.3 MB); only when it has one
```

- **The square picture** (`headless/tile_art.h`) is the first of: your own picture, beside the game
  with its name (`Some Game.png` or `.jpg` next to `Some Game.nsp`; for a game that is a folder also
  `cover.*` or `icon.*` in it); the icon inside the game; one from iiDB or SteamGridDB. The last is asked for
  only when the first two are missing, the game is on the PS5's home screen and art downloads are on.
  Until it is there the tile shows Tengu's icon.
- **The background** is the one the launcher shows behind the game: your own (`<title
  ID>-background.jpg` in the covers folder, or sent from a phone), else the downloaded one
  (docs/BACKGROUND-ART.md). Its left is darkened a little for the console's text. The blurred
  stand-ins are not used: a game without a background keeps the console's plain one. A tile that was
  made earlier gets its background when it is there, and again when the picture changes; one that the
  launcher merely no longer keeps stays on the tile.
- **The console's own copies.** The console shows copies it made when it registered the tile, in
  `/user/appmeta/<ID>` and `/user/app/<ID>`. It takes in a *first* background (or that there is none any
  more), like a new name, only when it registers the tile again: ShadowMountPlus takes it off the home
  screen once Tengu is closed, and its scan puts it back. Any later picture is copied over the
  console's copies by the page helper (`headless/page_helper`), which writes `icon0.png` and `pic0.dds` of
  the tiles' own IDs and nothing else; the home screen shows it the next time it reads its pictures.
- **Cost.** One background is made at a time, below everything else, never while a game runs. With the
  console's two copies a tile takes 25 MB. With less than 64 MB free none is made. A tile's files go with it.

- **Title IDs** are `PPSA96000` to `PPSA97999`: far from the store's games and from
  Tengu's `PPSA73648`. A game's ID starts at a hash of its file name and moves past IDs
  that another tile has, that the console already has a title of (`/user/app/<ID>`) or that a
  folder in `/data/homebrew` is named after. It is kept in
  `/data/Tengu/config/home-tiles.txt` with the game's choice, so a game keeps its tile.
- **Rights.** The console starts an app only when everyone may read and run its files (mode 0777,
  as a folder copied over FTP has them), and an app may not change a file's rights (chmod and
  chown end it). A tile's files are made with those rights (`open` with mode 0777; the log line
  `home tiles: tile written; eboot.bin mode ...` says what came out). Only when that is not 0777
  with owner 0 does Tengu send `forward-launch.elf` to the ELF loader on port 9021 with
  `open=<folder>`, for the helper to set them from outside the sandbox.
- **In step with the library.** After every reading of the library (when the app opens, and
  whenever the list is read again) missing tiles are made, a tile whose game changed its name,
  pictures or path is written again, and the tiles of games that left the library are removed. A
  games folder that could not be read removes nothing. An update of the app brings its new
  forwarder to every tile.
- **ShadowMountPlus** is told over its HTTP API on the console itself (port 10101, or `[api] port`
  of `/data/shadowmount/config.ini`): `POST /api/v1/games/uninstall` for a tile that was removed
  (or whose name changed or that got its first background: a registered tile keeps what it was
  registered with, so it is taken off and found again), then `POST /api/v1/scan`. Without the API it still finds new tiles by
  its own scan; a removed tile then stays on the home screen until it is deleted there (Options >
  Delete), or until ShadowMountPlus removes it (`[library] remove_missing`).
- **Taking a tile off while the app is open.** ShadowMountPlus answers 409 (`game_active`) to an
  uninstall while an app runs. The IDs it refused are written to
  `/data/Tengu/config/home-tiles-unregister.txt` and the helper is sent to the loader with
  `unregister=`: it outlives the app, waits until Tengu has closed, asks again for each ID
  (every 5 s while the answer is busy, two hours at most, one helper at a time) and then for a scan (kernel log:
  `[eglantine-forward] unregister PPSA96xxx 0x000000c8`). The IDs that are done go into
  `home-tiles-taken-off.txt` beside it, so the next run of the app asks for them no more.
- ShadowMountPlus registers a folder once it has not changed for ten seconds, and it may hold its
  scans while an app is open (its answer to the scan request says so): new tiles show within a
  minute, or once Tengu is closed.

### Opening a tile

1. The PS5 starts the tile's `eboot.bin` (closing Tengu first when it is open, as for any
   other game).
2. The forwarder reads `/app0/forward.txt` and sends `/app0/forward-launch.elf` to the console's
   ELF loader on loopback port 9021, followed by `forward.txt` and a line `go` on the same
   connection. A title cannot start another title itself; a payload can.
3. The helper answers `ok`; the forwarder closes. The helper waits until the tile's app is gone
   (and Tengu, when the console is still closing it), then starts `PPSA73648` with
   `--rom=<path> --exit-after-game` (`sceLncUtilLaunchApp`, as `a test tool of the author's` does).
4. Without a loader on port 9021 the forwarder asks the system directly
   (`sceLncUtilLaunchApp`, `sceSystemServiceLaunchApp`), and posts a notification when nothing
   worked.

A game started from its tile skips what the launcher does before a game: its save data is not
synced first. A game on an NFS share gets no tile: the shares are connected by the launcher, after
a forwarded game has been looked for.
