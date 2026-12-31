# Building Tengu

Tengu builds on Linux (Ubuntu 26.04; WSL works). One command builds the release:

```bash
make
```

The releases are built with `EDEN_CPU_PRESET=zen2 EDEN_NVN_DIRECT=ON EDEN_PGO=shipped make release` (the console's own processor, and the direct
renderer that second-generation games use); without the first two the app is built for any x86-64 and without that renderer.

The first run fetches every dependency at its pinned revision, builds the RADV driver and
the emulator for the PS5, and writes the release files to `dist/`:

- `Tengu-vX.Y.Z.zip`: the `PPSA73648` folder to copy to `/data/homebrew/PPSA73648`;
- `Tengu-update-vX.Y.Z.zip`: the same file, which the app downloads for its own updates;
- `SHA256SUMS` (the ZIP's checksum) and `release-notes.md`.

The app package includes an exact-title one-shot helper built from the pinned upstream
[PS5-Lapy-JB-Daemon](https://github.com/mpereiraesaa/PS5-Lapy-JB-Daemon) source. Its generated
manifest, ELF hash, protocol hash, title and required retry feature are checked before packaging.
At runtime a resident Lapy service gets the first bounded opportunity; otherwise Tengu
sends the packaged helper to the local ELF loader on TCP port 9021. Without that loader or a
resident service, Tengu has no access to its data and says so; it keeps no second copy of it in its sandbox.

The first build takes a while (RADV and the core are large). Later builds reuse everything that
already exists: the dependencies, this checkout's build cache in
`~/.cache/ps5-eden-headless.<hash>`, and ccache.

## Make targets

| Target | What it does |
|---|---|
| `make` / `make release` | Release files in `dist/` |
| `make package` | Only the app folder, `build/release/PPSA73648` |
| `make install PS5_HOST=<address>` | Build the app, then copy `build/release/PPSA73648` to a console over FTP (only what changed is sent; the app may be open) |
| `make dev DEV_TITLE=<title ID>` | Development build, `build/dev/PPSA73648` (or `EDEN_DEV_PACKAGE_DIR`): profiling counters, `dev-settings.txt` switches, boots the given title |
| `make test` | Host (Linux) test suites of the port's code (no desktop emulator is built; only the PS5 app is) |
| `make deps` | Fetch missing dependencies at their pinned revisions |
| `make deps-status` | List the dependencies, where they live and whether they match their pins |
| `make prepare` | Everything besides the emulator itself: build cache, FFmpeg, packaging tool, driver stub, RADV |
| `make toolchain` | Check the host tools |
| `make clean` | Remove `build/` and `dist/` |
| `make distclean` | Also remove the fetched `.deps` and this checkout's build cache |

`JOBS=<n>` sets the number of parallel compile jobs (default: all cores).

`python tools/run-checks` tells whether a change broke something: it runs the project's checks one after the other, at
low priority, from Windows (in WSL) or Linux, with a line for each. `--changed` runs only those whose files changed since
they last passed on that PC, `--since <ref>` those a git diff concerns. `tools/checks.json` names every check, how it is
run and what it guards; a check file that is not in it is an error.

The download sources and the save sync can be checked against real RomM servers and
ftpsrv, the console's FTP server, in Docker (`ROMM_CHECK=1 tools/check-romm.py`, or `ROMM_CHECK=1 make
test`; it is not part of a plain `make test`, since it pulls several server images and, while it
runs, an FTP server without a sign-in listens on the computer's network): for each version (default: the oldest the save sync takes, `kMinimumVersion` in
`headless/remote/romm/romm_saves.h`, the newest it was checked with, and one older than the oldest,
which has to be refused) it starts a RomM with fake games (`tools/romm-test/`), scans them,
downloads them as a download source (a game of 400 MB stopped part way and gone on with, compared
byte for byte; updates and DLC, a cancel, two sources, the queue kept), plays a second console and
a phone against its save sync, and takes it down again. It needs Docker with Compose (without it,
it is skipped); the first run of a version downloads its image (about 1.2 GB on disk, MariaDB's
0.5 GB once; ftpsrv's is built once). ftpsrv runs on the host's network while the check runs (its
passive mode needs it). `tools/check-remote.py` has what needs no server, and against stand-ins
(`tools/romm-mock-server.py`, `tools/ftp-mock-server.py`) only what a real RomM and ftpsrv do not
show on demand: a server that caps its pages or cannot resume, games told apart by metadata ids
and title IDs, another file name on a second source, and a full drive. Raise
`kMinimumVersion` only to a version this check passes with.

## Dependencies

Every input is pinned in `tools/deps.json` and fetched by `make deps` (`tools/deps.py`) only when
it is missing: archives are checked against their SHA-256/SHA-512 before use and git
repositories are fetched at their pinned commit. Nothing that already exists is modified, so a
checkout you work in stays at whatever revision it has (`make deps-status` shows it).
Downloads are cached in `~/.cache/eglantineps5-deps` (`EGLANTINEPS5_DEPS_CACHE`).

Inside this repository, in `.deps/`:

- **Eglantine** (`Eglantine/`, a second-generation capable fork of Eden) is part of this repository: it was
  imported once from Zortos's fork (nx2 babdb6bb75) and is our code since, changed directly in
  ordinary commits; upstream changes are brought over by hand where we want them
  (`Eglantine/UPSTREAM.md`). The build copies it into its cache (`tools/sync-eden-source.sh`) and
  uses Eden's own hash-pinned packages, which its configure step downloads. The PS5 frontend in
  `headless/` builds around it (`headless/inject.cmake`); the PS5 changes to the core itself are
  written in `Eglantine/`, behind `#if` conditionals where the host's test build or a build switch
  needs other code (`Eglantine/UPSTREAM.md`).
- Console comparison builds can set `env=EDEN_DEV_CAPTURE_EARLY=1` in
  `dev-settings.txt` to honour an explicit `capture-once.txt` request during the
  first minute. This requires a DEV Vulkan build; production builds do not read
  this switch or capture frames automatically.
- **FFmpeg** at the commit Eden pins, built with only the decoders games use.
- **PS5 OpenGL 4.6 SDK 1.0.2** (release archive), for the launcher and the OpenGL renderer.
- **OpenSSL, zlib, libcurl and libpsl** from pacbrew v0.40.2.
- **LLVM 18.1.8 compiler-rt** emulated-TLS sources and **fmt 12.1.0** headers.
- **PS5-Lapy-JB-Daemon** at its pinned compatibility-fork commit, its pinned **ps5log** build input,
  and the official **PS5 Payload SDK v0.42** used only to build the exact-title one-shot helper.
  Eden itself continues to use the boilerplate's Payload SDK v0.42.

Next to this repository (`../`), as git checkouts:

- **ps5-native-app-boilerplate**: the PS5 Payload SDK v0.42, the runtime `libc.prx` and the
  native packaging tool;
- **Mihawk's PS5_Vulkan, PS5_Mesa and PS5_PayloadSDK** (`../mihawk-*-review`): RADV and its
  build recipe. `make prepare` builds RADV once and isolates it beside the OpenGL Mesa
  (`tools/isolate-radv.py`). RADV's display code carries this repository's adaptation
  (`tools/patch-radv-wsi.py`: the output's lifetime, and the 120 Hz output a game session can ask
  for); when the adaptation changes, `make prepare` builds RADV again, which compiles only that
  file. The three checkouts have to be at the commits `tools/deps.json` pins; when the Mesa pin
  changes, `make prepare` builds RADV again from the new revision.

The `libSceAgcDriver` import facade both drivers link against is built from
`tools/stubs/libSceAgcDriver.c`. Small contracts from our research repositories are in
`third_party/`.

### Achievement lists

None is in this repository or in the app it builds. Those of other projects are fetched on the console, from their repositories at a fixed commit
(`third_party/trophynx/SOURCE.json`, `third_party/homenx/SOURCE.json`, `headless/achievements/list_sources.h`). The checks and the tables of the servers need them on the
PC: `tools/achievement_lists.py` fetches them into the cache of `tools/deps.py`, each checked against its pinned SHA-256. `EG_OWN_LISTS=<folder>` puts the lists of that folder
(`<title ID>.json`) into the package, for your own console; without it the check of our own lists says that it was left out.

## Launcher

The launcher (`headless/eglantineps5`) draws with OpenGL through the PS5 OpenGL SDK and plays its
sounds through the console's audio output; it needs no other library. Its font atlas, artwork
and sounds are committed in `headless/eglantineps5/ui`, so a build does not regenerate them.
The tools that made them are in `tools/launcher`:

- `assets.sh` bakes the font (`third_party/fonts/Montserrat-Medium.ttf`) and renders the art from
  the paintings in `sce_sys/art/` (`art_source.py`); it needs a host C++ compiler and Python with
  Pillow and numpy.
- `render-tile-art.py` makes the home screen's pictures in `sce_sys/` from the same photograph
  (`pic0.dds` and `pic1.dds` in BC7 through `bc7.py`); `icon0.png` is the logo's square (`ui/art/logo/`).
- The app's name, short name and logo, as the player sees them, are in `headless/app_name.h`. For another
  name, change it there and the title in `sce_sys/param.json`, and run `bake-loading-text.py`;
  `tools/check-app-name.py` fails when one of them is left behind. A square of the logo for each look
  (`ui/art/logo/square-<look>.png`) takes the place of the home screen's tile when it is there.
- `process-sfx.py` trims and levels the raw sound effects (needs `numpy`, and `ffmpeg` or the
  `soundfile` and `scipy` modules); the sources are in `headless/eglantineps5/ui/sounds/CREDITS.md`.
- `make-ui-sounds.py` synthesizes the Soft interface sounds (`headless/eglantineps5/ui/sounds/soft`)
  from sines and filtered noise; it needs Python with numpy and scipy.
- `make-retro-sounds.py` cuts the Retro interface sounds (`headless/eglantineps5/ui/sounds/retro`)
  from CC0 recordings on freesound.org, which it downloads once into `build/retro-sources` and
  checks against their SHA-256; it needs Python with numpy, scipy and soundfile, and with
  `--preview <dir>` also writes a montage of the set to listen to.
- `bake-loading-text.py` writes the lettering of the loading screen: an atlas of 8-bit distance
  fields with the lines and glyph boxes (`headless/loading_glyphs.h`, which both graphics paths
  hand to the shader at run time) and the shader's few constants (`headless/loading_text.glsl`);
  it needs Python with numpy, scipy and Pillow.
- `preview.sh` draws every launcher screen on a PC (Mesa's software renderer, sample games) to
  PNG files or a video, with the same code, shaders and font as on the console. Every picture is
  also checked for its layout (`headless/eglantineps5/host/layout_check.hpp`: overlapping text,
  text past its surface or under a dialog, rows lower than 64, padding and gaps under the spacing
  system of `pe/ui/layout.hpp`); the findings go to `layout-report.txt` beside the pictures and a
  count to the end of the output. `PE_NO_PNG=1` checks without writing pictures (a 4K run), and
  `PE_LOOK=large` checks with Larger text.
- `strings.py` keeps the translations: `extract` writes the template (`launcher.pot`) from the
  text in the code, `new <tag>` starts a catalog in `headless/eglantineps5/ui/lang`, and `check`
  fails on missing or stale text, changed placeholders and characters the font does not have.
- `text-check.sh` compares the launcher's right-to-left text code with ICU on generated lines
  and on every translation (needs `libicu-dev`).

What the PS5's home screen shows for the app is in `sce_sys/`, as it goes into the package:
`param.json` (title, ID, version, and the 120 Hz output declaration), `icon0.png`, `pic0.dds`,
`pic1.dds` and `snd0.at9`. The pictures come from `sce_sys/art/tree-house.jpg` (credits and its
licence in `sce_sys/art/CREDITS.md`); the app puts the chosen background's in the console's own
copies of them.

`tools/at9/` makes the home screen's music (`snd0.at9`) from a 48 kHz stereo WAV, with an ATRAC9
encoder of its own: `tools/at9/build.sh`, then `build/at9/at9enc music.wav sce_sys/snd0.at9`. The
whole file loops; `--loop START END` (in samples, `END` not included) repeats a part of it. The
package takes at most 2 MB, 87 seconds. `tools/at9/check.py build/at9 sce_sys/snd0.at9` measures
the encoder on test sounds and on a file given, with LibAtrac9 as the decoder.

`tools/launcher/make-music.py SOURCES OUT` cuts the launcher's music and that WAV (`tile.wav`) from
the pieces named in `headless/eglantineps5/ui/music/CREDITS.md`, and `encode-music.sh OUT DIR` makes
the OGG files with their comments.

## Host tools

`make toolchain` checks them: `clang-18`, `lld-18` and the LLVM 18 tools, `cmake`, `ninja`,
`ccache`, `make`, `nasm`, `meson`, `rsync`, `git`, `glslangValidator`, `spirv-val`, `bison`,
`flex`, `curl`, `wget`, `unzip`, and Python 3.11 or later with `venv`, `mako` and `yaml`.

**Nix shell.** With the [Nix](https://nixos.org/download/) package manager, `shell.nix` provides all of these tools (LLVM 18 and 21, Meson, CMake, Ninja and the rest): `nix-shell shell.nix --run "make"`.

RADV's host tools (`mesa_clc`, `vtn_bindgen2`) are built against the host's LLVM 21: its
development files, Clang 21 libraries, libclc and the SPIR-V LLVM translator. The Payload SDK's
`prospero-*` wrappers (the RADV build and the final link) use `$LLVM_CONFIG`, else the newest of
LLVM 21 to 15 that is installed: the releases are linked with LLD 21. On Ubuntu 26.04 every
package the release build needs is listed in `tools/ci/ubuntu-packages.txt`:

```bash
sudo apt install --no-install-recommends $(grep -v '^#' tools/ci/ubuntu-packages.txt)
```

## Crash reports

When the app crashes it writes `crash-YYYYMMDD-HHMMSS.txt` to its logs folder
(`/data/Tengu/logs`), starts again and says on the home screen where the report is
(`headless/crash_report.h`). At the next start that run's logs are moved beside the report
(`-stderr.log`, `-heap.log`, `-eden_log.txt`); the five newest reports are kept.

The report lists addresses as `eboot+0x...`. To get function names, files and lines:

```bash
python3 tools/symbolize-crash.py crash-20261001-121314.txt build/symbols/Tengu-v1.000.004.elf
```

The second argument is the unstripped executable of the build that wrote the report:
`build/headless-native/llvm-pie.elf` right after a build. `make release` copies it to
`build/symbols/Tengu-vX.Y.Z.elf`; keep that file with the release, it is not published.

The `-stderr.log` beside a report also holds the memory measurement lines `EDEN_HEAP_SITE` (what
keeps the heap) and `EDEN_CRAM_WRITER` (what writes guest memory). The program's code cannot be read
on the console, so these are raw addresses; `python3 -I tools/symbolize-sites.py REPORT-stderr.log
build/headless-native/llvm-pie.elf` turns them into function names.

`make test` checks the report on the host (`tools/check-crash-report.py`). A development build
crashes on request, to try it on a console: write `segv`, `thread`, `abort` or `throw` to
`crash-app.txt` in the app folder.

## Release workflow

`.github/workflows/release.yml` runs `tools/ci/build-release.sh` (`make release`) on a
GitHub-hosted runner (`ubuntu-24.04`), without a container. Ubuntu 24.04 lacks part of what the
build needs, so `tools/ci/setup-ubuntu-24.04.sh` installs the packages in
`tools/ci/ubuntu-24.04-packages.txt` with LLVM 21 from apt.llvm.org (the same LLVM versions as a
build on your own machine), Meson from PyPI, and builds the SPIR-V LLVM translator for LLVM 21
from source (kept in a cache); CMake is the runner's own. The workflow first deletes SDKs the
runner image carries (.NET, Android, GHC, parts of the tool cache) for
disk space, and builds with as many jobs as the runner has cores (`JOBS`, and `RADV_BUILD_JOBS`
for RADV, whose build otherwise runs 24).

Between runs it caches the downloads (`EGLANTINEPS5_DEPS_CACHE`, keyed on `tools/deps.json`),
ccache, and the built RADV driver with the SDK it is linked with (keyed on its pins and build
scripts), so a later run compiles mostly what changed and takes about ten minutes. A run without
these caches builds everything on four cores and takes about an hour. Should a build ever reach
the build step's limit (315 minutes), ccache is still saved, and running the workflow again
continues from there.

GitHub drops a cache that nobody used for a week, and `main` is only built by hand, so ccache has
a second source: `ccache-u24.tar`, a file of the `build-cache` release. A run that finds no ccache
downloads it. To replace it, start the workflow on `main` by hand with "snapshot" ticked;
`.github/workflows/build-cache.yml` then publishes that run's ccache.

`tools/ci/build-release.sh` still accepts `EDEN_DEV_CHECKOUT` (a development checkout whose
dependencies are reused instead of fetched) for a build on your own machine.

- **Manual run** (Actions > Release build > Run workflow): builds the release files, checks the ZIP
  (intact, `eboot.bin` present, every entry stored as 0777) and keeps `dist/` (the ZIP, `SHA256SUMS`
  and `release-notes.md`) as a 7-day artifact named `Tengu`. Nothing is published. A push to `main`
  and a pull request build nothing by themselves.
- **Tag `vX.Y.Z`** (by itself, when the tag is pushed): builds and checks them the same way, checks that the tag matches the package
  version, and publishes a pre-release with the ZIP and `SHA256SUMS` (a second job). The release notes come from the README's "Changes in vX.Y.Z" section.
- Every run also keeps `build/symbols/` as an artifact with `-symbols` after the name: 90 days
  for a tag, 7 days otherwise.
- A tag's or a manual run's ZIP is attested (signed build provenance): a release ZIP built by
  the workflow can be checked with
  `gh attestation verify Tengu-vX.Y.Z.zip -R Feowlo/Tengu` (GitHub
  CLI).

A release is made by pushing the tag: the workflow builds, attests and publishes the ZIP and
`SHA256SUMS`. Do not attach files to a release by hand. With no release for the tag, the workflow
creates it. A release that already exists without a ZIP (notes written in advance, or a draft)
gets the workflow's ZIP and `SHA256SUMS`, and keeps its title and notes. A release that already
has a ZIP keeps its files (consoles may be downloading it, so a published ZIP is never replaced): the run ends successfully with a warning that those files
were not published by it and may have no attestation.

What the app's update check needs (`headless/update_check/README.md`):

- the release is in the repository named in `headless/update_check/update_check.h` and is not a draft;
- its tag is the version, `vX.YYY.ZZZ` (`v1.000.004`), higher than the one installed;
- it has one asset named `Tengu-vX.YYY.ZZZ.zip`, with the tag's version (the workflow's name);
  other assets are ignored;
- GitHub makes the asset's SHA-256 `digest` itself when the file is uploaded; an asset without one
  (uploaded before GitHub did that) is not offered.

**Beta and Stable.** The workflow publishes every tag as a pre-release: that is the **Beta**
channel, and consoles on it (the default for now) are offered it at once. A release becomes
**Stable** when it is tested: on GitHub, open the release, **Edit**, untick **Set as a
pre-release**, tick **Set as the latest release**, and save. Consoles on Stable are then offered it
if its version is higher than theirs. Until the first release is marked that way, Stable cannot
be chosen; consoles find the first one by themselves at a later opening.

To cut a release:

1. Bump `contentVersion` in `sce_sys/param.json` (the launcher is built with it, and the package
   carries the file).
2. Add the "Changes in" section to the README.
3. Test the build on a console.
4. Push a `vX.Y.Z` tag.
5. Keep `build/symbols/Tengu-vX.Y.Z.elf` from the build that was published (crash reports
   are read with it): download the tag run's `Tengu-symbols` artifact before it expires.

## Profile-guided optimisation (PS5)

The emulator can be built with a profile recorded on the console. An adventure game, running through
the forest village with the camera turning, measured 31.4 to 32.9 FPS with one against 30.2 to 30.8
without (standard PS5, 1x, 600-frame blocks).

Record a profile:

1. Fetch `compiler-rt/lib/profile` (the `InstrProfiling*` sources) and `compiler-rt/include/profile`
   of LLVM 18.1.8 into `.deps/compiler-rt-18.1.8/profile` (the `.inc` files in a `profile/` folder
   next to the sources).
2. Build in a fresh build directory with `EDEN_PGO=generate` (the flags are cached at the first
   configure, as `EDEN_CPU_PRESET`'s).
3. Set `EDEN_PGO_DUMP_AT=<seconds>` in `/data/Tengu/env.txt`, play, and take
   `logs/default.profraw` before the session ends (it is written again every 30 s).
4. The console's runtime (`headless/pgo_runtime.c`) writes counters only: zero the four
   `NumValueSites` bytes at offset 52 of each 64-byte data record, then
   `llvm-profdata-18 merge -o game.profdata default.profraw`.

Build with it, again in a fresh build directory:

```bash
EDEN_CPU_PRESET=zen2 EDEN_PGO=/path/to/game.profdata make package
```

A profile names the build's source paths (functions with internal linkage are keyed by their
file), so it is only fully used by a build in the same location. The one the releases are built
with is kept as text with placeholders for the two folders, `headless/pgo/profile.proftext.xz`:
`EDEN_PGO=shipped` puts this checkout's paths in and builds with it.
