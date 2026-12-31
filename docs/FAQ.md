# Questions and answers

**Which PS5 do I need?**
Any PS5 that already runs homebrew. We can't help you get to that point. We did most of our testing on a launch model, the first big one.

**What else do I need?**
Games you dumped from your own console. For `.nsp` and `.xci` files you also need your own keys and firmware. None of that comes with Tengu, so please don't ask where to get it.

**Does a certain game work?**
See what other players say in the [community-maintained database](https://compat.feowlo.workers.dev) ([copy](https://feowlo.github.io/game-reports)). We don't check what's in there. If your game isn't listed, just try it, and add it if you like. Please don't ask us about specific games on GitHub.

**Why does the picture stop for a moment?**
Whenever something shows up for the first time, like a new area, Tengu has to prepare it. It's usually faster the next time.

**The screen stays black when I start a game. What now?**
Give it a moment, the first start takes the longest. Still black? Touchpad + L1 takes you back to the library.

**Where are my saves?**
On the console, in `/data/Tengu/user`. Updates don't touch them, but make a copy now and then anyway.

**My storage is full. Can I make games smaller?**
Yes. Open the game's settings and go to **Storage**. There you can pack a game and its updates into one file, and compress its mods. You can still pick any of the updates afterwards, and the mods keep working. Tengu tells you beforehand how much you save and how long it takes, and it compares the result with the original before replacing anything. The game's old files stay until you delete them.

Before you delete them, though:

- Only Tengu can read the packed files. Other emulators can't use them, or the compressed mods. Tengu leaves a text file in the folders that says so.
- You can't add a later update to a packed game yet, so keep the originals somewhere.
- If the game has a built-in manual, it isn't packed.

**What does the check for damaged files do?**
It goes through your files while you're in the menu, pauses while you play, and tells you if one is broken. It can repair some faults in mod tracks, but only if you say yes. That changes the mod's file for good, so to get the old one back you'd have to install the mod again. You can start the check yourself or turn it off in **Settings > Game files**.

**Is my data sent anywhere?**
There's no account, and without a network nothing is sent. With one, Tengu contacts:

- GitHub, to look for updates.
- Our servers, for pictures, achievement packs and confirmed achievements. Picture requests carry a random number that changes every time you start Tengu. We only use it to limit the number of requests.
- Our servers again when you earn an achievement nobody has confirmed yet. That sends the game (title ID and version), the achievement and its rule, and nothing about you. You can turn it off in **Settings > Achievements > Help confirm achievements**.
- Whatever you set up yourself, like mod sites or your own server, when you use it.

Like any server, ours see the address a connection comes from. Crash reports have their own answer below.

**What are game reports?**
What players and their consoles add to the [community-maintained database](https://compat.feowlo.workers.dev). Anyone can read them. They have no name on them, and never include saves, files, keys or pictures.

You can write one in a game's settings, under **How it runs**. Tengu can also send crash reports, but it asks you first, once, after a game has crashed. A crash report says which game and version it was, which Tengu version and mods you had, what went wrong (say, it ran out of memory), where in Tengu's code, and how long you'd been playing. Changed your mind? Turn it off in **Settings > Diagnostics > Send crash reports**.

Tengu asks the site now and then whether it's taking reports, and only shows these options while it is. The details are in [REPORTS.md](REPORTS.md).

**What is the marketplace?**
Achievement lists made by players, published without their names: <https://market.feowlo.workers.dev> ([copy](https://feowlo.github.io/trophy-packs)). We don't check every list and aren't responsible for them.

**What if one of your sites is down?**
Each one has a copy on GitHub that's renewed every hour, and Tengu reads from that until the site is back. Anything you wanted to send waits on your console and goes out later. If you see **only in the copy** next to something, the site itself is missing it at the moment.

**How do I update? How do I go back?**
Tengu tells you about a new version when you open it, installs it if you want, and opens again by itself. You can also look in **Settings > Updates**. To go back, close Tengu and copy everything in `/data/Tengu/previous-version/PPSA73648-backup` over the app's folder.

**I used EglantinePS5, ProsperoEden or Mariachii. Can I take my saves and games with me?**
Yes, Tengu offers that the first time you start it. Saves are copied, so the other emulator keeps its own. Games are moved, so they'll be gone from there. Saves are only copied while Tengu doesn't have any yet. You can get back to that page in **Settings > Setup guide**.

**Can I use Tengu in my own project?**
Yes, the code is GPL-3.0-or-later. The logo and the characters aren't, so check their licences.
