# Reports on how games run

Tengu can tell a public community database how well a game runs, so that players see what to expect: <https://compat.feowlo.workers.dev>
(a copy for when it is down: <https://feowlo.github.io/game-reports>). There are two kinds of report. Both are without a name, and
**neither is ever sent before you say so**.

**The database is maintained by the community.** Everything in it comes from players and their consoles, not from us. We do not check any
of it, and it can be wrong.

## Turning it off

**Settings > Diagnostics > Send crash reports**: off. Nothing more is sent by itself, and crash reports that still wait are deleted.
You can also answer **No** when Tengu asks after the first crash. It asks only once.

A report of your own is only sent when you press **Send the report**.

The row in Settings and the page for your own report show only while the site takes reports in. To find that out, Tengu asks the site
for its notice while the menu is open, every few hours at most. That question holds nothing about you or your games, and it is asked
also with crash reports off.

## Crash reports

After a yes, a crash is reported at the next start of Tengu, from the menu. The report holds:

| What | Example |
| --- | --- |
| The game's ID, name and version | `0100000000001000`, 1.2.0 |
| Tengu's version | 1.0.1 |
| The mods that were on | their names |
| The cause, as far as Tengu can tell | see below |
| Where in Tengu's code it happened | `app+1a2b3c` |
| How long you had played | sent in seconds; the site keeps and shows only a step, such as "after 5 to 15 minutes" |

It does not matter how long the game had run: a crash after two hours is reported like one at the start.

| Cause | When |
| --- | --- |
| Out of memory | a request for memory failed, or less than 16 MB were free when it crashed |
| Graphics error | the graphics chip stopped, or its driver gave up |
| The game closed itself with an error | the game's own code failed, and Tengu went back to the menu |
| It stopped answering | no new picture for 45 seconds, until you left the game or closed Tengu |
| The game crashed | none of these: Tengu cannot tell why |

A game that you close from the PS5's menu while it runs is not a crash and is not reported. When the PS5 itself ends Tengu without a
word, Tengu cannot tell that from closing it, so that is not reported either.

The same crash is sent once a day at most. The full report with the details stays on the console, in `/data/Tengu/logs`, and is never sent.

## Your own report

In a game's settings, under **How it runs**: how well it runs, what is wrong, when it first happened (optional), the game's version, the
mods that were on, and a few words (optional). Without a network it waits and is sent later.

## What is never sent

Saves, files and where they are, what was in memory, keys, pictures, logs, your name, or a number of the console. Each report has a random
number of its own, which says nothing about another report. As with every connection, the site sees the address a report comes from. It
keeps only a hash of it, so that one address counts once for a game.

## While you play

Reports cost no speed. As a game starts, Tengu writes two small files that say which game runs. After that nothing is written, collected
or sent until the game ends, unless it stops answering. The part that sends belongs to the menu and is stopped before a game starts.

## For developers

What is sent, and the queue: `headless/game_reports.h`. How a crash gets its cause: `headless/game_reports_session.h`. A build without the app's secret sends nothing.
