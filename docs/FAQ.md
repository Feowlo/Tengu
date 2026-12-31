# Questions and answers

**Which PS5 do I need?**
One that can already run homebrew. We do not help with that part. Most of our testing was on a launch model (the first, large one).

**What else do I need?**
Your own games, dumped from your own console, and for `.nsp` and `.xci` files your own keys and firmware. None of this is included. Please do not ask where to find it.

**Does a certain game work?**
Look it up in the community database: <https://compat.feowlo.workers.dev> ([copy](https://feowlo.github.io/game-reports)). Players fill it in and keep it up to date. We do not check anything in it, so an entry can be wrong or out of date. A game that is not there may still work: try it, and add what you find. We do not answer questions about specific games here.

**Why does the picture stop for a moment?**
Tengu has to prepare anything that appears for the first time, such as a new area. The next time is usually faster.

**Why does the screen stay black when a game starts?**
The first start has a lot to prepare, so give it a moment. If nothing appears, press Touchpad + L1 to go back to the library.

**Where are my saves?**
In `/data/Tengu/user` on the console. Updates keep them, but make a copy now and then.

**How can I save room on the storage?**
In the settings of a game, **Storage** can make one file of the game and its updates. Every update in it can still be chosen. Mods can be compressed and still work. Tengu says how much that saves and how long it takes, and compares the result with the original before it replaces anything. The old files of a game stay until you delete them. An update that comes out later cannot be added to such a file yet, so keep your own copies of the old files somewhere else.

Only Tengu can use these files. Another emulator cannot play a game that was made one file, or read compressed mods, so keep the old files of the game and unpack the mods before you copy them. Tengu puts a text file that says this into the folders. A built-in manual of the game is not part of the one file.

**What does the check for damaged files do?**
It runs while the menu is open and pauses while you play. If it finds a damaged file, it tells you which one. Some faults in mod tracks can be repaired if you say so. That changes the file of the mod and cannot be undone, so install the mod again if you want the old file back. You can turn the check off or start it yourself in **Settings > Game files**.

**Is my data sent anywhere?**
There is no account. For pictures, the app sends a random number that is new at every start; our server uses it only to limit the number of requests. It asks GitHub for updates, and the project's servers for pictures, achievement packs and confirmed achievements. When you earn an achievement that is not confirmed yet, it sends which game (its title ID and version), which achievement and its rule, and nothing about you. As with every connection, a server sees the address it comes from. Without a network, nothing is sent. What you set up yourself, such as mod sites or your own server, is contacted when you use it. To stop sending achievements, turn off **Settings > Achievements > Help confirm achievements**.

**What are game reports?**
The entries of the community database, where players say how well games run: <https://compat.feowlo.workers.dev>. They come from players and their consoles, not from us, and we do not check them. After a game crashed, Tengu asks once whether it may send crash reports. If you say yes, each holds the game and its version, Tengu's version, the mods that were on, what went wrong (such as running out of memory) and where in Tengu's code, and how long you played. To turn it off, use **Settings > Diagnostics > Send crash reports**. In a game's settings, under **How it runs**, you can send a report of your own; it holds what you choose there. Everyone can read these reports. They have no name, and never saves, files, keys or pictures. The menu shows all this only while the site takes reports in; to find that out, Tengu asks the site for its notice now and then. All of it: [REPORTS.md](REPORTS.md).

**What is the marketplace?**
A place for achievement lists that players make and publish without their names: <https://market.feowlo.workers.dev>, with a copy at <https://feowlo.github.io/trophy-packs>. The project does not check every list and is not responsible for them.

**What happens when a site of the project is down or full?**
Each has a copy on GitHub that is renewed every hour. Tengu and the pages read from the copy until the site answers again. What you want to send (a crash report, your own report, an earned achievement) waits on the console and goes later. When a site is missing something that its copy still has, and it was not deleted, you see it all the same, marked **only in the copy**.

**How do I update? How do I go back?**
Tengu offers a new version when it opens (**Settings > Updates**), installs it and opens again by itself. The version before is kept in `/data/Tengu/previous-version/PPSA73648-backup`: close Tengu and copy its contents over the app's folder to go back.

**I used EglantinePS5, ProsperoEden or Mariachii. Can I take my saves and games with me?**
Yes. At the first start, Tengu asks whether to copy your saves (they stay in the other emulator too) and whether to move your games over. Moved games are no longer in the other emulator. Saves are only copied while Tengu has none of its own. Later you find the same page in **Settings > Setup guide**.

**Can I use Tengu in my own project?**
The code is GPL-3.0-or-later. The logo and the characters are not: see their licences.
