# Third-party notices

Tengu is licensed under GPL-3.0-or-later (see [LICENSE](LICENSE)). It
builds on the following projects, each under its own license.

The project's own characters are not under the GPL: they are proprietary and may be used only in this
emulator and its forks (see [art/characters/LICENSE.md](art/characters/LICENSE.md)). The same goes for its logo
(see [headless/eglantineps5/ui/art/logo/LICENSE.md](headless/eglantineps5/ui/art/logo/LICENSE.md)).

## Emulator

- **[Eglantine](https://github.com/Djihads80/Eglantine)**, GPL-3.0-or-later, a fork of
  **[Eden](https://github.com/eden-emulator/mirror)**. The emulator core, kept in this repository as
  `Eglantine/` (Eglantine/UPSTREAM.md), together with the dependencies Eden
  fetches and pins itself: Dynarmic, Boost, fmt, xbyak, zstd, lz4, Opus, SDL3,
  simpleini, sirit, SPIRV-Headers, Vulkan-Headers, Vulkan-Utility-Libraries,
  Vulkan Memory Allocator, ENet, frozen, cpp-httplib, nlohmann/json, and the time
  zone data. Each keeps its upstream license.
- **[Zortos Eglantine fork](https://github.com/zortos293/Eglantine)**,
  GPL-3.0-or-later. `Eglantine/` was imported from its nx2 branch (babdb6bb75) and
  is changed here directly, including its core, native shader, readback, service, runtime and
  test changes. A maintained
  performance patch also carried later core adaptations/backports;
  upstream source retains its GPL-3.0-or-later notices.
- **[Lichii](https://lichii.zortos.me)**, Copyright 2026 Lichii Project, GPL-3.0-or-later, the emulator that Zortos's
  Eglantine fork became. The direct NVN renderer (its PR #1944), parts of the core that came with it and later changes
  taken over by hand; the files keep their notices. Among these: scalar floats in XMM registers (#3756), branches and selects
  on the host's floating-point compare (#3675, #3679, #3682) and the faster global memory pass (#3652).
- **[Headchii](https://github.com/NNHeadPOV/Headchii)** by NNHeadPOV, GPL-3.0-or-later. The floating-point compare changes above
  are its author's, by way of Lichii; adapted by hand in `Eglantine/src/dynarmic/src/dynarmic/backend/x64`.
- **PS5_Lichii** (on [Codeberg](https://codeberg.org/mihawk), its page is no longer online) by mihawk, the PS5 port of Lichii. The swap store and the memory
  passes of this port follow its work (docs/GUEST-MEMORY-SWAP.md, README.md).
- **[Catch2](https://github.com/catchorg/Catch2)**, BSL-1.0. Used by the focused
  host regression check at the version and source hash pinned by the core.
- **[dav1d](https://code.videolan.org/videolan/dav1d)** by VideoLAN, BSD-2-Clause.
  Built for the PS5 and linked into FFmpeg's libavcodec as its AV1 decoder.
- **[FFmpeg](https://ffmpeg.org)**, LGPL-2.1-or-later. Built from Eden's pinned
  source with only the H.264, VP8 and VP9 decoders, plus AV1 through dav1d.
- **[OpenSSL](https://www.openssl.org)**, Apache-2.0, and
  **[zlib](https://zlib.net)**, zlib license. Taken from the
  [pacbrew](https://github.com/ps5-payload-dev/pacbrew-repo) PS5 packages.
- **[curl](https://curl.se)** (libcurl), curl license, and
  **[libpsl](https://github.com/rockdaboot/libpsl)**, MIT. From the same pacbrew
  packages; the update check uses them.
- **[PS5 Native App Boilerplate](https://github.com/drakmor/ps5-native-app-boilerplate)**
  by BlackBearReloaded (the link is a copy of it; the original is no longer online),
  GPL-3.0-or-later. Its update check and self-update kit (`headless/update_check`),
  its self-update helper (`headless/self_update_helper`, built into `self-updater.elf`)
  and `tools/validate-loader-elf.py`.
- **[libarchive](https://libarchive.org)** 3.8.12, BSD, the sources for reading zip, 7z, rar and rar5,
  unmodified in `third_party/libarchive` with its `COPYING`; the configuration header there is this
  port's. No UnRAR code. It reads downloaded mods, and links zlib, liblzma, libbz2 and zstd.
- **[miniz](https://github.com/richgel999/miniz)** 3.0.2, MIT, unmodified in
  `third_party/miniz` with its `LICENSE`. The self-update helper reads release
  ZIPs with it; the app packs and unpacks save data for the save sync with it.
- **[TrophyNX](https://github.com/Imp3r1us/TrophyNX)** by Imp3r1us, GPL-2.0-or-later (used here under
  GPL-3.0-or-later). Its rule engine, its save readers and its memory rules are in `headless/achievements`, unmodified in
  `third_party/trophynx` with its `LICENSE` (pinned in `SOURCE.json`). Its achievement lists are neither here nor in the app: the
  console fetches those of the player's games from its repository, at a fixed commit, with its licence.
  None of TrophyNX's GPL-2.0-only files is used. The lists build on work TrophyNX credits:
  [Marc Robledo's savegame editors](https://github.com/marcrobledo/savegame-editors), with the names datamined
  by MrCheeze and the hashes compiled by MacSpazzy, MrCheeze, savage13 and others;
  [Ultimate-Smasher](https://github.com/CapitanRetraso/Ultimate-Smasher) by CapitanRetraso; and the
  [EdiZon configs](https://github.com/WerWolv/EdiZon_CheatsConfigsAndScripts) by Ac_K.
- **[HomeNX-Legacy](https://github.com/ad3333m/HomeNX-Legacy)** by ad3333m, GPL-3.0. The format of its achievement packs, in
  `third_party/homenx` with its `LICENSE`; none of its code. The packs themselves are neither here nor in the app: the console fetches them
  as it does TrophyNX's lists (pinned in `SOURCE.json`). The packs, and
  TrophyNX's drafts beside them, know where a game keeps a value from the cheat codes collected in
  [switch-cheats-db](https://github.com/HamletDuFromage/switch-cheats-db), the work of the cheats' authors (each draft
  names its own). Nothing is copied from that collection here.
- **[sloperina](https://github.com/PracticeROM/sloperina)** by the Practice ROM team, GPL-3.0. The names of the save fields
  and quests of one game in our own list for it, which is not in this repository.
- **Knowledge of saves** in our own achievement lists, which are not in this repository: names of save fields and what they mean, with
  none of these projects' files. Licences and pinned commits are in `third_party/save-knowledge`.
  - [dkb-pc-recomp](https://github.com/Lucas-blip-png/dkb-pc-recomp) by Lucas-blip-png, GPL-3.0: what the fields of a save mean.
  - [mario-kart-world-save-editor](https://github.com/Ca1nM/mario-kart-world-save-editor) by Ca1nM, MIT: which lists of a save hold which unlocked things.
  - [SavageWindRecomp](https://github.com/Revivedx/SavageWindRecomp) by Revivedx, MIT: names of save flags.
  - [hyrule-tracker](https://github.com/jv-prado/hyrule-tracker) by jv-prado, MIT: names of save flags by kind of thing.
  - [totk-launcher](https://github.com/FurkanAnc/totk-launcher) by FurkanAnc, MIT: names of save fields, enemies and quests.
  - [savegame-editors](https://github.com/marcrobledo/savegame-editors) by marcrobledo, MIT: flag lists, as totk-launcher has them.
  - [Ludonimbus](https://github.com/Shupian0510/Ludonimbus) by Shupian0510, MIT: names of save fields.
  - [trirod](https://github.com/Azrapha3l/trirod) by Azrapha3l, MIT: the player's block of a save.
  - [ReTri](https://github.com/peiikai/ReTri) by peiikai, MIT: the same block and the save's files.
  - [Metroid-Dread-Recomp](https://github.com/yozander2009-stack/Metroid-Dread-Recomp), Apache-2.0: which values of a save say what.
    It includes software developed by MZ Labs: **SwitchRecomp by MZ Labs**, Copyright 2026 MZ Labs (its notice is `third_party/save-knowledge/NOTICE.Metroid-Dread-Recomp`).
  - [MercuryEngine.Data](https://github.com/ArcanoxDragon/MercuryEngine.Data) by Arcanox, MIT: the layout of a save.
- **[cJSON](https://github.com/DaveGamble/cJSON)** by Dave Gamble and contributors, MIT. TrophyNX's copy, in
  `third_party/trophynx/source/cJSON.c`, which keeps the notice.
- **[QR Code generator library](https://github.com/nayuki/QR-Code-generator)** (C), MIT,
  unmodified in `third_party/qrcodegen` with its `LICENSE`. The launcher draws the QR code
  of a save sync's pairing with it.
- **[libnfs](https://github.com/sahlberg/libnfs)** 18.0.0 by Ronnie Sahlberg, LGPL-2.1-or-later (its
  protocol files BSD-2-Clause), in `third_party/libnfs` with its licenses, with the console configuration and
  fixes of [tutifrutas/SwanStationPS5](https://github.com/tutifrutas/SwanStationPS5) (itself from
  [PS5SX2](https://github.com/Swordpdf/PS5SX2) by Swordpdf). The NFS client for games on NFS servers; the
  app's layer over it (`headless/nfs`) is from SwanStationPS5 too.
- **[PS5-NTFS-BROWSER](https://github.com/abcde6543/PS5-NTFS-BROWSER)** by abcde6543, GPL-3.0-or-later. Its
  read-only NTFS reader (`ntfs.c`, `bdev.c`, `part.c`, `utf.c` and their headers, without its writing part) is in
  `headless/ntfs`, with the layer over it (`ntfsfs.cpp`) from SwanStationPS5. It reads the games of an NTFS disk.
- **LLVM compiler-rt** `emutls.c`, Apache-2.0 WITH LLVM-exception.

## Graphics

- **[Granite](https://github.com/Themaister/Granite)** by Hans-Kristian Arntzen, MIT. Its
  compute ASTC decoder (`astc.comp`, as Mesa carries it in `src/compiler/glsl/astc_decoder.glsl`,
  with Intel's changes) and the tables it reads (Mesa: `src/util/texcompress_astc_luts.cpp`) are
  `Eglantine/src/video_core/host_shaders/astc_decoder_texel.comp` and
  `Eglantine/src/video_core/textures/astc_luts.cpp`; both files keep the notice.
- **Banana Native** by hugorosario (no longer online at its first address), the Android port of
  **[nxnative](https://github.com/seedds/nxnative)** by seedds, MIT. The NVN front end and Vulkan replay of the direct
  renderer, by way of Lichii, in `Eglantine/src/video_core/nvn_direct/bananative` with its `LICENSE` and a README.
- **[bc7enc](https://github.com/richgel999/bc7enc_rdo)** by Richard Geldreich, Jr., MIT or public
  domain. The BC7 mode 6 and mode 5 block layouts, endpoint and p-bit quantization and index
  weights of `Eglantine/src/video_core/host_shaders/bc7_encode.glsl` follow its `bc7enc.c` and
  `rgbcx.h`; the file keeps the notice.
- **[PS5_MihawkGen](https://github.com/mihawk-99/PS5_MihawkGen)** (c57232a),
  GPL-3.0-or-later. Its frame generator (`framegen/`: interface, compute
  shaders as SPIR-V, and the trained network `network.fgw`) is in
  `Eglantine/externals/mihawkgen`, used by the "MihawkGen" frame generation
  type; `eden/` there is ours (Vulkan entry points and the network's embedding).
- **[ProsperoEden](https://github.com/Swordpdf/ProsperoEden)**,
  GPL-3.0-or-later. The shared pipeline-build wait implementation
  (`headless/striped_wait.h`) and elevated-console disk-cache policy were
  backported and adapted to this port's pinned core and Mesa build. Native
  MME equivalents and their differential checks (`headless/macro_native*`,
  `tools/check-macro-native*`) are also adapted from ProsperoEden; uploaded
  instruction streams are represented only by SHA-256 signatures.
  The RADV driver adaptation that keeps dropped geometry-shader compute draws
  off null pointers (`tools/patch-radv-gs-compute.py`) is backported from
  ProsperoEden.
  The FPS overlay's selectable fields, its size and corner settings and the
  machine numbers it shows (busiest emulated core, GPU busy share from the
  scheduler's timestamps, free memory) are adapted from ProsperoEden's overlay
  (`headless/hud.h`, `headless/hud_gpu_time.h`, `headless/gpu_time_probe.inc`).
- **[PS5 Mesa](https://github.com/mihawk-99/PS5_Mesa)** and
  **[PS5 Vulkan](https://github.com/mihawk-99/PS5_Vulkan)** by Mihawk. The
  RADV Vulkan driver (Mesa, mainly MIT) and its PS5 link recipe and platform
  layer (GPL-3.0-or-later).
- **[ps5-vulkan](https://github.com/mpereiraesaa/ps5-vulkan)** by mpereiraesaa,
  an experimental Vulkan graphics and compute API for native PS5 homebrew.
- **[ps5-opengl](https://github.com/darkxex/ps5-opengl)** by BlackBearReloaded
  (the link is a copy of it; the original is no longer online),
  GPL-3.0-or-later, which includes Mesa components under their own licenses.
  `third_party/app_heap.c` comes from it.

## Platform and interface

- **[PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk)** by John
  Törnblom (ps5-payload-dev).
- **[PS5 Native App Boilerplate](https://github.com/drakmor/ps5-native-app-boilerplate)**
  by BlackBearReloaded (the link is a copy of it; the original is no longer online),
  GPL-3.0-or-later. The native app runtime and packaging tool. Its packaging
  tool translates parts of SvenGDK's
  [SharpProspero](https://github.com/SvenGDK/SharpProspero).
- **[PS5-Lapy-JB-Daemon](https://github.com/ArkSama/PS5-Lapy-JB-Daemon)** by
  ArkSama, with the cooperative owned-root design from
  **[mpereiraesaa's fork](https://github.com/mpereiraesaa/PS5-Lapy-JB-Daemon)** and the pinned
  compatibility fork by BlackBearReloaded (no longer online).
  Lapy is MIT licensed; its shared protocol header is LGPL-2.1-or-later.
  Tengu pins the fork, invokes its unmodified exact-title helper build,
  verifies its generated manifest and bundles the helper ELF with its license.
- **[ps5log](https://github.com/mpereiraesaa/ps5-agc-gears/tree/1ae1f9182abd2770c131b97419034fb85173c2dc/native/ps5log)**,
  GPL-3.0-or-later. The pinned single-header logging client used as an upstream
  Lapy helper build input.
- **[ProsperoEden](https://github.com/Swordpdf/ProsperoEden)**,
  GPL-3.0-or-later. The DualSense HD rumble through audio haptics with its
  motor fallback (`headless/pad_haptics.*`, its wiring in `headless/pad.cpp`
  and its host checks), the vibration strength setting, and the decoding of
  the Switch 2 vibration batches (HID command 214; in the earlier pinned core's
  patch series as 0039, not yet carried into `Eglantine/`) are adapted from
  ProsperoEden.
- **ProsperoPuzzles** by BlackBearReloaded (no longer online),
  GPL-3.0-or-later. The launcher's drawing, text, animation and sound code
  (`headless/eglantineps5/pe`) started there.
- **[ProsperoEden](https://github.com/Swordpdf/ProsperoEden)**,
  GPL-3.0-or-later. The launcher's themes as data, their built-in Canopy and
  Slate palettes and accent presets (`headless/eglantineps5/pe/ui/theme.*`), and
  the check that the screens name colour roles (`tools/check-launcher-theme.py`)
  are adapted from ProsperoEden's launcher.
- **Montserrat** by Julieta Ulanovsky and contributors, SIL Open Font License
  1.1 (`third_party/fonts`). The launcher's font is baked from Montserrat Medium.
- **[HarfBuzz](https://github.com/harfbuzz/harfbuzz)**, "Old MIT" license (its
  `COPYING` file). Shapes the launcher's text in the scripts that need it, such
  as Thai and Arabic. Fetched at the release pinned in `tools/deps.json`.
- **[stb](https://github.com/nothings/stb)** by Sean Barrett, MIT or public
  domain (`tools/launcher/stb`). `stb_truetype` bakes the launcher's font and,
  in the app, reads the console's system fonts for the scripts Montserrat does
  not have. `stb_image_write` saves the PC previews and is not part of the app.
- **[libwebp](https://chromium.googlesource.com/webm/libwebp)** 1.6.0 by Google, BSD-3-Clause, its decoder only,
  unmodified in `third_party/libwebp` with its `COPYING` and `PATENTS` (pinned in `SOURCE.json`). Decodes the pictures
  of mods from Nexus Mods.
- **[stb_vorbis](https://github.com/nothings/stb)** 1.25 by Sean Barrett, public domain or MIT,
  unmodified in `third_party/stb_vorbis` with its `LICENSE` (pinned in `SOURCE.json`). Decodes a
  player's own Home music in OGG Vorbis (`headless/eglantineps5/pe/audio/music.cpp`).
- **[LibAtrac9](https://github.com/Thealexbarney/LibAtrac9)** (its C port, commit efca2e3) by
  Alex Barney, MIT, unmodified in `third_party/libatrac9` with its `LICENSE` (pinned in
  `SOURCE.json`). Decodes ATRAC9 for the launcher's music (`headless/eglantineps5/pe/audio/at9.cpp`):
  the PS5's own Settings music, which the launcher reads from the console's system files while
  it runs. No Sony audio is part of the app or of this repository.
  The ATRAC9 encoder for the home screen's music (`tools/at9`) is linked with its tables, codebooks
  and gradient code, and follows its codebook choice.

  > Copyright (c) 2018 Alex Barney
  >
  > Permission is hereby granted, free of charge, to any person obtaining a copy of this software
  > and associated documentation files (the "Software"), to deal in the Software without
  > restriction, including without limitation the rights to use, copy, modify, merge, publish,
  > distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the
  > Software is furnished to do so, subject to the following conditions:
  >
  > The above copyright notice and this permission notice shall be included in all copies or
  > substantial portions of the Software.
  >
  > THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
  > BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
  > NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
  > DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
  > OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
- **[playstation-5-online-simulator](https://github.com/edalgrin/playstation-5-online-simulator)**
  by Eduardo Allegrini, MIT. The focus glint's "shine" variant (P1, `headless/eglantineps5/pe/ui`
  widgets.cpp `port_frame()`, tokens.hpp `kShine..`, the `shine` shader shape in
  `pe/gfx/gl_batch.cpp`) ports its `.ps5-shine` focus frame (`src/index.scss`): the ring 4 px
  outside the item with a 2 px border, its fade and growth on focus, and its -45 degree gradient
  band and 7 s cycle. No code or files of it are part of this repository.

  > Copyright (c) 2020-Present Eduardo Allegrini
  >
  > Permission is hereby granted, free of charge, to any person obtaining a copy of this software
  > and associated documentation files (the "Software"), to deal in the Software without
  > restriction, including without limitation the rights to use, copy, modify, merge, publish,
  > distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the
  > Software is furnished to do so, subject to the following conditions:
  >
  > The above copyright notice and this permission notice shall be included in all copies or
  > substantial portions of the Software.
  >
  > THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
  > BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
  > NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
  > DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
  > OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
- **[PS5ish](https://github.com/davidkgriggs/PS5ish)** by davidkgriggs, MIT. The focus glint's
  "halo" variants (P2, P3; widgets.cpp `port_frame()`, tokens.hpp `kHalo..`, the `halo_ring`
  shader shape) port its `AnimatedCoverBrush` (`source/Constants.xaml`, used by
  `source/DerivedStyles/ListGameItemStyle.xaml`): the 3 px ring of a turning three-stop gradient,
  its colours, its 4 s turn, and its growth and fade on focus. No code or files of it are part of
  this repository.

  > Copyright (c) 2021 davidkgriggs
  >
  > Permission is hereby granted, free of charge, to any person obtaining a copy of this software
  > and associated documentation files (the "Software"), to deal in the Software without
  > restriction, including without limitation the rights to use, copy, modify, merge, publish,
  > distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the
  > Software is furnished to do so, subject to the following conditions:
  >
  > The above copyright notice and this permission notice shall be included in all copies or
  > substantial portions of the Software.
  >
  > THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
  > BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
  > NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
  > DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
  > OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
- **Interface Sounds** by [Kenney](https://kenney.nl/assets/interface-sounds),
  CC0 1.0 (public domain). The launcher's sound effects
  (`headless/eglantineps5/ui/sounds`) are cut and levelled from it
  (`tools/launcher/process-sfx.py`); which file each cue came from is in
  `headless/eglantineps5/ui/sounds/CREDITS.md`. The Soft set
  (`headless/eglantineps5/ui/sounds/soft`) is synthesized by
  `tools/launcher/make-ui-sounds.py` and uses no third-party material.
- **Freesound recordings**, each released under CC0 1.0 (public domain) by its
  author: "Rotary Selector Ticks" by
  [loganzsound](https://freesound.org/people/loganzsound/sounds/877301/), "Tape
  Deck Buttons and Switches" by
  [Nekkowe](https://freesound.org/people/Nekkowe/sounds/403247/), six recordings
  of a Casio AS-51R cassette player by
  [OneKellyOrdered](https://freesound.org/people/OneKellyOrdered/) (624632,
  624633, 624634, 624637, 624638, 624639), the PlayStation's buttons and
  mechanics by [DanielHren](https://freesound.org/people/DanielHren/sounds/751930/),
  and a reel-to-reel deck's keys and motor by
  [kyles](https://freesound.org/people/kyles/sounds/635688/). The Retro set
  (`headless/eglantineps5/ui/sounds/retro`) is cut, cleaned and levelled from
  them by `tools/launcher/make-retro-sounds.py`; each recording's page and which
  cue comes from which are in `headless/eglantineps5/ui/sounds/CREDITS.md`.
- **The launcher's music** (`headless/eglantineps5/ui/music`, `sce_sys/snd0.at9`), cut into
  loops and levelled by `tools/launcher/make-music.py`: "Cylinder Two" and "Cylinder
  Four" by [Chris Zabriskie](https://chriszabriskie.com/cylinders/) and the hi-tech smile
  music collection by
  [Lovely_YT](https://opengameart.org/content/hi-tech-smile-music-collection), both
  [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/); Happy Dance by HoliznaCC0,
  Rhythm Garden by congusbongus and Up in the Sky by Memoraphile, CC0 1.0 (public
  domain). Sources and changes are in `headless/eglantineps5/ui/music/CREDITS.md`.
- **Paintings by [David Revoy](https://www.davidrevoy.com)**, each "CC-BY 4.0"
  ([licence](https://creativecommons.org/licenses/by/4.0/)) and "AI derivation prohibited":
  [Tree house](https://www.peppercarrot.com/en/viewer/misc__2012-08-24_Tree-house_by-David-Revoy.html);
  [Village in the Air](https://www.peppercarrot.com/en/viewer/misc__2006-01-17_Village-in-the-Air_by-David-Revoy.html);
  [An islands you can visit at low tide](https://www.peppercarrot.com/en/viewer/misc__2021-02-15_An-islands-you-can-visit-at-low-tide_by-David-Revoy.html);
  [Fantasy Landscape](https://www.peppercarrot.com/en/viewer/misc__2007-01-30_Fantasy-Landscape_by-David-Revoy.html).
  Cropped, scaled, blurred and darkened for the app's backgrounds, its icon and its pictures on
  the PS5 home screen; no AI tool was used, and none may be. Details in `sce_sys/art/CREDITS.md`.
- `third_party/ps5_pad.hpp` and `third_party/native_audio.hpp` are this
  project's own platform declarations, GPL-3.0-or-later.

## Downloads through the PS5's browser

`headless/browser_download` finds the address of a file the player downloads in the PS5's own
browser. Its `link.h`, `watch.h`, `watch_ps5.c`, `helper.c` and `browser_metadata.h` contain or are
adapted from (GPL-3.0-or-later):

- PS5 React — created by half144 and PS5 React contributors.
  https://github.com/half144/ps5-react
  (its browser payload; additional attribution term in
  `headless/browser_download/LICENSE-ATTRIBUTION`)
- [Orbit Store](https://github.com/saawant12/orbit-store-ps5) by saawant12, which that payload is
  itself adapted from.

Mega's public links are read as [Mega](https://mega.nz/doc) documents them, with the public source of
the [MEGA SDK](https://github.com/meganz/sdk) (BSD-2-Clause) as the reference; none of its code is
included. Tengu is not connected with Mega or any other file host.

## Thanks

Tengu grew from [EglantinePS5](https://github.com/heydemoura/EglantinePS5) (GPL-3.0-or-later). Thanks to heydemoura, who made it, BlackBearReloaded, whose ProsperoEden it is based on, the yuzu, Eden,
Eglantine and Lichii maintainers and contributors, seedds and hugorosario, Mihawk,
mpereiraesaa, John Törnblom, SvenGDK, and the whole PS5 homebrew community.
