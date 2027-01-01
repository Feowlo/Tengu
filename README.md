<h1 align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/logo-dark.png">
    <source media="(prefers-color-scheme: light)" srcset="docs/images/logo-light.png">
    <img src="docs/images/logo-light.png" width="560" alt="It takes two to Tengu">
  </picture>
</h1>

<p align="center">
  <strong>An unofficial emulator for PS5 homebrew</strong><br>
  <a href="#install">Install</a> · <a href="docs/FAQ.md">Questions and answers</a> · <a href="CHANGELOG.md">What is new</a> · <a href="CONTRIBUTING.md">Contributing</a>
</p>

Tengu plays games you own and dumped yourself on a PS5 that can run homebrew. It is a port of
[Eglantine](https://github.com/zortos293/Eglantine) and [Lichii](https://lichii.zortos.me), two forks of
[Eden](https://github.com/eden-emulator/mirror), and the emulator core is the work of those projects and the people before them.

It is free software (GPL-3.0-or-later). This is an early version, so releases are marked as pre-releases.

## Features

- Vulkan renderer on Mihawk's PS5 Mesa (RADV) driver, with an OpenGL renderer as a second choice
- Rendering from 0.5x to 4x, several upscaling filters, output at 1080p, 1440p or 2160p, 120 Hz on displays that have it, and optional frame generation
- A library with covers and recently played games
- A menu in 29 languages, with themes, music, larger text, high contrast and reduced motion
- Users with their own saves and settings, and separate settings for each game
- Up to four controllers, with rumble, motion and your own button mapping
- Save import and export, and sync with your own [RomM](https://github.com/rommapp/romm) server
- Your own servers on the home network as a source for the library
- Achievements, mods, updates and add-on content
- Games packed into one smaller file with their updates, and compressed mods. Tengu asks before it deletes a game's old files
- An automatic check for damaged games and mods that tells you what it found
- [Achievement packs](https://market.feowlo.workers.dev) made by players ([mirror](https://feowlo.github.io/trophy-packs))
- Experimental local multiplayer through rooms: [docs/MULTIPLAYER.md](docs/MULTIPLAYER.md)
- Updates from the menu, and crash reports saved on the console
- A community-maintained database of how games run, and optional crash reports: [how it works and how to turn it off](#reports-on-how-games-run)

## Install

You need a PS5 that runs homebrew, with [ShadowMountPlus](https://github.com/drakmor/ShadowMountPlus) 1.7beta4 or newer.
Some extras, like updating from the menu or adding pictures from your phone, also need an ELF loader on port 9021. Most setups have one.

1. Download the ZIP of the newest release and extract it.
2. Copy the whole folder `PPSA73648` into `/data/homebrew` on the PS5.
3. Start **Tengu** once. It makes its folder `/data/Tengu`, and a short guide goes through the first settings. If you used another
   emulator, it can copy your saves and move your games over.
4. Close Tengu and put your own files in that folder (below). To use a folder you already have, choose it in the guide or in
   **Settings > Game files**.
5. Open Tengu again. Your games are in the **Library**.

A release built by GitHub Actions can be checked with `gh attestation verify <ZIP> -R Feowlo/Tengu`.

### The files folder

```text
<your folder>/
├── keys/         prod.keys, and title.keys if you have it   (only for .nsp and .xci)
├── firmware/     *.nca                                      (only for .nsp and .xci)
├── roms/         .nsp, .xci, .nup, or extracted folders
├── updates/      updates and add-on content                 (optional)
├── mods/         <title ID>/<name>/exefs, romfs or cheats   (optional)
└── save-import/  saves to import, a folder for each title ID (optional)
```

All of this has to come from your own console and your own games. None of it is included, and we won't help you find it.

Tengu keeps its own data in `/data/Tengu`: `config/` (settings), `user/` (saves), `logs/`, `covers/` and `cache/`.
Copy `user/` to keep a backup of your saves. What the app writes to the storage while a game runs, and how to turn it off, is in
[docs/GUEST-MEMORY-SWAP.md](docs/GUEST-MEMORY-SWAP.md).

In a game, Touchpad + R1 shows the performance overlay and Touchpad + L1 goes back to the library.

## What to expect

On our launch-model PS5 (the first, big one), the games we tried ran at or very close to full speed.

There are short pauses, mostly the first time something new appears, such as a new area. In our tests they stayed under one second during play, and most were much shorter. Starting and loading take longer. Your results depend on your console, its system software and your settings. For a certain game, check the [community-maintained database](https://compat.feowlo.workers.dev).

## Issues and reports

Please open an issue for ideas and for problems with the app itself: the menu, settings, sound, controllers, saves, downloads or crashes.

> [!IMPORTANT]
> **We do not read reports about specific games and may delete them.** Please do not name games or post their title IDs, pictures or videos here. There's a [community-maintained database](#reports-on-how-games-run) for how games run.

Tell us the app version, the PS5 model and system software version, what the console runs (kstuff-lite or etaHEN, and the ShadowMountPlus version), and how to make the problem happen. A log helps: turn on **Settings > Diagnostics > Logs**, make the problem happen again, then choose **Make a report to share** on the same page and attach `/data/Tengu/logs/report-to-share.txt`. Tengu takes game names, title IDs, users and network addresses out of it. Read it before you post it: something a game wrote itself may still be in it.

**No piracy.** Do not ask for, post or link to game files, keys or firmware, and do not ask where to find them. We remove such posts.

### Reports on how games run

To see if a certain game works, check the [community-maintained database](https://compat.feowlo.workers.dev) ([mirror](https://feowlo.github.io/game-reports)). We don't check what people write there. You can send your own report from the game's settings, under **How it runs**.

Tengu can also send crash reports. It asks you once, after a game has crashed, and sends nothing unless you say yes. A crash report has the game and its version, your Tengu version, the mods you had on, what went wrong if Tengu can tell (such as running out of memory) and how long you played. It never includes your name, saves, files or pictures, and nothing is sent while you play.

You can turn it off in **Settings > Diagnostics > Send crash reports**. Reports that are still waiting are then deleted. [docs/REPORTS.md](docs/REPORTS.md) lists everything that is sent.

Please report security problems privately: [SECURITY.md](SECURITY.md).

## Contributing

We're happy to take code that makes the emulator more correct or faster in general, but no fixes, improvements, settings or patches made for one game. See [CONTRIBUTING.md](CONTRIBUTING.md).

Parts of Tengu were written with the help of AI tools.

## Building

Run `make` on Linux (WSL works). It fetches every dependency at a fixed version and writes the release to `dist/`: [docs/BUILDING.md](docs/BUILDING.md).
A build of your own has no picture service of the project (you can use your own SteamGridDB key) and sends no achievements to it.

## Changes in v1.000.004

The first public version of Tengu, released as a beta. On a launch-model PS5, the games we tested ran at or close to full speed.

- A menu in 29 languages, with themes, music, characters, larger text and reduced motion
- Users with their own saves and settings, separate settings for each game, and your own button mapping
- Your games as tiles on the PS5 home screen
- Achievements read from your saves, and a marketplace for lists made by players
- A community-maintained database of how games run
- Mods, cheats, updates and add-on content
- Room on the storage: a game and its updates as one file, and compressed mods
- A check for damaged game files, and a repair for some mod tracks
- Save import and export, and sync with your own server
- A guide for the first start, which can take over saves and games from another emulator
- Updates from the menu

Short pauses can happen the first time something new appears. Local multiplayer is experimental. Please keep a copy of your saves (`/data/Tengu/user`).

## Credits

Tengu exists because of the work of many others:

- **[EglantinePS5](https://github.com/heydemoura/EglantinePS5)** by heydemoura, the port this app grew from, and
  **[ProsperoEden](https://github.com/Swordpdf/ProsperoEden)** by BlackBearReloaded, which that port is based on.
- **[Eden](https://github.com/eden-emulator/mirror)**, **[Eglantine](https://github.com/Djihads80/Eglantine)**, **[Zortos's fork of it](https://github.com/zortos293/Eglantine)**, **[Lichii](https://lichii.zortos.me)**, and yuzu before them: the emulator core.
- **[nxnative](https://github.com/seedds/nxnative)** by seedds and **Banana Native** by hugorosario: the direct renderer.
- **Mihawk**: [PS5 Mesa](https://github.com/mihawk-99/PS5_Mesa), [PS5 Vulkan](https://github.com/mihawk-99/PS5_Vulkan), [PS5_MihawkGen](https://github.com/mihawk-99/PS5_MihawkGen) and PS5_Lichii (on [Codeberg](https://codeberg.org/mihawk), its page is no longer online).
- **[PS5 Native App Boilerplate](https://github.com/drakmor/ps5-native-app-boilerplate)** and **[ps5-opengl](https://github.com/darkxex/ps5-opengl)** by BlackBearReloaded, **[ps5-vulkan](https://github.com/mpereiraesaa/ps5-vulkan)** by mpereiraesaa.
- **[PS5-Lapy-JB-Daemon](https://github.com/ArkSama/PS5-Lapy-JB-Daemon)** by ArkSama, with [mpereiraesaa's helper](https://github.com/mpereiraesaa/PS5-Lapy-JB-Daemon).
- **[PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk)** by John Törnblom.
- **[TrophyNX](https://github.com/Imp3r1us/TrophyNX)** by Imp3r1us: the engine of the achievements.
- **[David Revoy](https://www.davidrevoy.com)** for the paintings (CC BY 4.0), and the musicians and sound makers named in the app.
- **[SteamGridDB](https://www.steamgriddb.com)** and **[iiDB](https://iidb.iisu.network)**, and their communities: the art of your games on Home.

Every component, author and licence is in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Thanks

**The people below worked on EglantinePS5, the app Tengu grew from. They did not work on Tengu or test it**, but much of what they did for EglantinePS5 is still in here. So thank you!

They tested EglantinePS5 on their own consoles:

- **Jones** ([X](https://x.com/Jonesskulls), [GitHub](https://github.com/AgentJonesy))
- **Phronesis**
- **szampan** ([GitHub](https://github.com/heni0xyz))
- **BunkinBacon**
- **Cold** ([GitHub](https://github.com/JMUtechnologies))
- **Bauls Deep** ([GitHub](https://github.com/bawsdeep))
- **OverkillLabs**

They contributed code to EglantinePS5:

- **Mihawk** ([GitHub](https://github.com/mihawk-99)), besides the driver the Vulkan renderer runs on: cheats that can be chosen one by one, the fix for the crash when a game with cheats stops, the driver's shader cache working on the console, a fix for games that come without control data, and the driver build reading its versions from one place.
- **quatrixone** ([GitHub](https://github.com/quatrixone)), for the Performance settings and their seven switches, also per game, and for a much faster first compilation of a game's code.
- **Martin Pham** ([GitHub](https://github.com/MartinPham)), for starting a game straight from its path, which is what forwarders on the home screen use.
- **matschi95** ([GitHub](https://github.com/matschi95)), for the RomM integration (browsing, downloading and playing games from your own server, and save sync) and for finding and fixing the stutter that log writes caused every few seconds.
- **v0ltfault** ([GitHub](https://github.com/v0ltfault)), for tracking down why every game ended at its first picture on system software 7.40, with a fix and a write-up of the findings.
- **gyn7561** ([GitHub](https://github.com/gyn7561)), for bringing frame generation to the PS5, with its settings, and for the log lines that say why it is or is not running.
- **Bauls Deep** ([GitHub](https://github.com/bawsdeep)), for the Nix shell that sets up the whole build environment with one command.
- **lunar-me** ([GitHub](https://github.com/lunar-me)), for a correction to the README.
- **EIREXE** ([GitHub](https://github.com/EIREXE)), for the RNG seed per game, which lets mods that tell an emulator from a console by where the game is loaded work.

## License

Copyright © 2026 Feowlo. Based on EglantinePS5, Copyright © 2026 heydemoura, and on ProsperoEden, Copyright © 2026 BlackBearReloaded. Licensed under
GPL-3.0-or-later; see [LICENSE](LICENSE). Third-party components keep their own licenses.

The characters and the logo are not under the GPL: they may be used only in this emulator and its forks. See
[art/characters/LICENSE.md](art/characters/LICENSE.md) and [the logo's license](headless/eglantineps5/ui/art/logo/LICENSE.md). The program runs without them.

## Disclaimer

- **No affiliation.** This is an independent homebrew project. It is not
  affiliated with, endorsed by, or sponsored by Sony Interactive Entertainment.
  "PlayStation", "PS5" and related marks are trademarks of Sony Interactive
  Entertainment Inc. It is
  also not affiliated with or endorsed by Nintendo, or by the Eden, Eglantine and Lichii projects.
- **No proprietary material.** No Sony SDK, firmware, encryption keys or
  decrypted system modules are included.
- **No warranty.** This project is provided "as is", without warranty of any
  kind, to the extent permitted by law. See sections 15 and 16 of the GPL.
- **Use at your own risk.** Running homebrew requires a modified console, which
  may void its warranty, breach the platform's terms of service, or cause data
  loss.
- **Legal use only.** Use it only with hardware, accounts and content you own.
  This project does not support or enable piracy.
