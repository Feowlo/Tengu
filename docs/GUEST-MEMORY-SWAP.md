# The swap store

A game's memory, its graphics memory and the emulator's own share one pool (about 12 GB on a PS5, somewhat more on a PS5 Pro). When a game fills it, Tengu first compresses memory that the game has not touched for a while. What does not compress can go to a small store on the console's storage, and is read back when the game touches it.

The store is `store.bin` and `index.bin` in `/data/Tengu/cache/swap/`. It is written to as little as possible, because storage wears with writes:

- A game that fits writes nothing: something is written only after memory has run out.
- The store is found by its contents and kept between sessions, so data that it already holds is not written again.
- A place in the store is never written twice, and its size is limited.
- Everything read back is checked against a hash.

**To turn it off:** `"swap_file": false` under `"performance"` in the settings file (`config/eglantineps5.json`), or `EDEN_SWAP=0` in `env.txt`. Deleting `cache/swap/` while no game runs is always safe.

The code is `src/guest_memory_service.inc`. The idea and the form of the store come from PS5_Lichii (on [Codeberg](https://codeberg.org/mihawk), its page is no longer online) by Mihawk.
