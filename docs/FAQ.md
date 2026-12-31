# Questions and answers

### Which PS5 do I need?

One that already runs homebrew. We can't help you with that part. Most of our testing was on a launch model (the first, big one).

### What else do I need?

Your own games, dumped from your own console. For `.nsp` and `.xci` files you also need your own keys and firmware. Tengu comes with none of this, so please don't ask where to get it.

### Does a certain game work?

Check the [community-maintained database](https://compat.feowlo.workers.dev) ([mirror](https://feowlo.github.io/game-reports)). We don't check what people write there. If your game isn't in it, try it and send a report. Please don't open GitHub issues about specific games.

### Why does the picture stop for a moment?

Tengu has to prepare everything the first time it's shown, for example when you enter a new area. The next time is usually faster.

### Why is the screen black when I start a game?

The first start of a game takes longest, so wait a bit. If nothing happens, press Touchpad + L1 to go back to the library.

### Where are my saves?

In `/data/Tengu/user` on the console. Updates leave them alone, but back them up now and then.

### How do I save storage space?

In a game's settings, under **Storage**, you can pack the game and its updates into one file and compress its mods. You can still choose between the updates, and the mods still work. Tengu shows how much space you'd save and how long it takes, and checks everything it makes against the original.

Once a game is packed, Tengu asks if you want to delete its old files. If you'd rather wait, you can do it later under **Storage**. Compressed mods replace the originals right away, and you can unpack them again.

You have to start this yourself. In **Settings > Game files** you can compress all mods at once, and you'll see the games that still have replaced files inside.

Before you delete the old files, back them up somewhere else. Other emulators can't open packed games or compressed mods, and you can't add a newer update to a packed game yet. Built-in manuals aren't packed either.

### What does the check for damaged files do?

It runs by itself while you're in the menu and looks for damaged games and mods. If it finds something, a message pops up on Home and tells you which file it is and what's wrong. It stops while you play and carries on afterwards. Some broken mod tracks can be repaired if you allow it. The repair can't be undone, so you'd have to reinstall the mod to get the old file back. You can start the check or turn it off in **Settings > Game files**.

### Is my data sent anywhere?

There's no account. Tengu goes online for these things:

- **Updates**, from GitHub.
- **Pictures, achievement packs and confirmed achievements**, from our servers. Picture requests include a random number that's new every time Tengu starts. It's only used to limit how many requests one console can make.
- **Confirming achievements.** If you earn one that isn't confirmed yet, Tengu sends the game's title ID and version, the achievement and its rule. It sends nothing about you. Turn this off in **Settings > Achievements > Help confirm achievements**.
- **Game reports**, see the next question.
- **Anything you set up yourself**, like mod sites or your own server.

Our servers see your IP address when Tengu connects, like any website does.

### What are game reports?

Reports in the [community-maintained database](https://compat.feowlo.workers.dev). Everyone can read them. They don't have your name in them, and never include saves, files, keys or pictures.

You can send one from a game's settings, under **How it runs**.

Tengu can also send crash reports. It asks you once, after a game has crashed, and sends nothing unless you say yes. A crash report has the game and its version, your Tengu version, the mods you had on, what went wrong (such as running out of memory), where in Tengu's code it happened, and how long you played. You can turn it off in **Settings > Diagnostics > Send crash reports**.

These options only show up while the database accepts reports, so Tengu checks that now and then. Everything else is in [REPORTS.md](REPORTS.md).

### What is the marketplace?

A place to share achievement lists: <https://market.feowlo.workers.dev> ([mirror](https://feowlo.github.io/trophy-packs)). Players make them and publish them without a name. We don't check every list and aren't responsible for them.

### What if one of your sites is down?

Every site has a mirror on GitHub that updates every hour. Tengu uses the mirror until the site is back. Reports and achievements you wanted to send stay on your console and are sent later.

### How do I update, or go back to the old version?

Tengu tells you when there's a new version, and can install it and restart itself. You'll also find this in **Settings > Updates**. To go back, close Tengu and copy the contents of `/data/Tengu/previous-version/PPSA73648-backup` over the app's folder.

### Can I bring my saves and games from EglantinePS5, ProsperoEden or Mariachii?

Yes, Tengu asks about it on the first start. Your saves are copied and also stay in the other emulator. Games are moved, so the other emulator won't have them anymore. Tengu only copies saves while it has none of its own. You can open this page again in **Settings > Setup guide**.

### Can I use Tengu in my own project?

Yes, the code is GPL-3.0-or-later. The logo and the characters have their own licences and aren't included in that.
