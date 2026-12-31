# Sound credits

Settings > Audio > Interface sounds chooses between three sets: **Classic** (this folder, the
default), **Soft** (`soft/`) and **Retro** (`retro/`).

## Classic

The launcher's Classic sounds come from **Interface Sounds** by Kenney (https://kenney.nl/assets/interface-sounds),
released under **CC0 1.0** (public domain: free to use, change and share, no attribution required;
credited here with thanks). The files were taken from the pack's unmodified copies in
OpenGamepadUI (https://github.com/ShadowBlip/OpenGamepadUI, `assets/audio/interface`), then
trimmed, faded, resampled to 48 kHz and levelled by `tools/launcher/process-sfx.py` (quiet:
-36 dBFS RMS for ticks, -30 for interface sounds, -28 for the few longer ones).

| Cue file | From the pack |
|---|---|
| `focus_01.wav`, `slider_02.wav` | `click_002.ogg` |
| `slider_03.wav` | `click_003.ogg` |
| `slider_01.wav` | `click_005.ogg` |
| `select_01.wav` | `select_002.ogg` |
| `back_01.wav` | `back_002.ogg` |
| `page_01.wav` | `drop_001.ogg` |
| `toggle_01.wav` | `switch_002.ogg` |
| `open_01.wav` | `glass_002.ogg` |
| `modal_open_01.wav` | `maximize_008.ogg` |
| `modal_close_01.wav` | `minimize_008.ogg` |
| `error_01.wav` | `error_006.ogg` |
| `saved_01.wav` | `confirmation_001.ogg` |
| `notify_01.wav` | `question_002.ogg` |
| `launch_01.wav` | `confirmation_004.ogg` |
| `resume_01.wav` | `maximize_006.ogg` |
| `welcome_01.wav` | `bong_001.ogg` |

The highlight's move (`focus`) has one recording only, so every move between items, in a list,
a row of tiles or a pair of buttons, sounds the same.

The sounds these replace were generated with ElevenLabs.

## Soft

Made from nothing but sine partials, filtered noise and a synthetic room by
`tools/launcher/make-ui-sounds.py` (run it to write them again; the result is the same each
time). No recording is used, so the set is this project's own work, under its licence. It is in
the spirit of calm TV home screens (very short soft ticks, a rounder select, airy swells for
screens and dialogs) without copying or sampling any of their sounds. The move has four takes
(`focus_01`..`04`) and the level step three; the end of a list has a bump of its own
(`boundary_01.wav`, which Classic does not have and so stays silent there).

## Retro

Old hardware handled by hand, from real recordings: what a cassette radio's piano keys, tape door
and slide switches, a rotary selector, a reel-to-reel deck and an old top-loading console's power
button, lid and disc drive actually sound like when used. No tones, chimes or bells. Every recording is from
freesound.org and was released by its author under **CC0 1.0** (public domain: free to use, change
and share, no attribution required; credited here with thanks). Each page was checked to show the
CC0 licence. Freesound's original files need an account to download, so the public high-quality
previews (Ogg Vorbis, the original's sample rate) are used.

`tools/launcher/make-retro-sounds.py` downloads them (checked against their SHA-256), and cuts
every cue the same way: mono, 48 kHz, light de-noising against the recording's own background (at
most -10 dB), a cut from just before the onset with short fades, a high-pass and a warm top (a
low-pass and a shelf down above 3.5 kHz), a little of one shared small room, and the loudness of
the other sets (the loudest 50 ms, A-weighted, as `make-ui-sounds.py` measures it). It writes the
same files every time.

| Recording (freesound.org) | Author | Licence |
|---|---|---|
| [Rotary Selector Ticks](https://freesound.org/people/loganzsound/sounds/877301/) (877301) | loganzsound | CC0 1.0 |
| [Tape Deck Buttons and Switches](https://freesound.org/people/Nekkowe/sounds/403247/) (403247), a Sony CFD-9 | Nekkowe | CC0 1.0 |
| [Casio AS-51R Cassette Player Play Button](https://freesound.org/people/OneKellyOrdered/sounds/624637/) (624637) | OneKellyOrdered | CC0 1.0 |
| [Casio AS-51R Cassette Player Stop Button](https://freesound.org/people/OneKellyOrdered/sounds/624634/) (624634) | OneKellyOrdered | CC0 1.0 |
| [Casio AS-51R Cassette Player Tape Door](https://freesound.org/people/OneKellyOrdered/sounds/624639/) (624639) | OneKellyOrdered | CC0 1.0 |
| [Casio AS-51R Cassette Player FM/AM Switch](https://freesound.org/people/OneKellyOrdered/sounds/624632/) (624632) | OneKellyOrdered | CC0 1.0 |
| [Casio AS-51R Cassette Player BBS Switch](https://freesound.org/people/OneKellyOrdered/sounds/624633/) (624633) | OneKellyOrdered | CC0 1.0 |
| [Casio AS-51R Cassette Player Tape/Radio Switch](https://freesound.org/people/OneKellyOrdered/sounds/624638/) (624638) | OneKellyOrdered | CC0 1.0 |
| [08-24-PlayStation-1-button-sounds-internal-mechanics](https://freesound.org/people/DanielHren/sounds/751930/) (751930) | DanielHren | CC0 1.0 |
| [reel to reel tape machine start stop play ffwd rewind button switch latch mechanism +motor hum.flac](https://freesound.org/people/kyles/sounds/635688/) (635688) | kyles | CC0 1.0 |

| Cue file | Made from |
|---|---|
| `focus_01`..`04` | the rotary selector clicking into a detent (877301) |
| `slider_01`..`03` | lighter detents of the same selector (877301) |
| `select_01`, `_02` | the Sony's piano key pressed down to its latch (403247) |
| `back_01`, `_02` | the same key let up (403247) |
| `toggle_01`, `_02` | the Casio's bass boost slide switch, over and back (624633) |
| `boundary_01`, `_02` | the selector's knob bumping its end stop: only its dull body (877301) |
| `page_01`, `_02` | the Casio's band switch thrown over two positions (624632) |
| `open_01`, `modal_open_01` | the Casio's cassette door swinging open (624639) |
| `modal_close_01` | the door pushed shut onto its catch (624639) |
| `error_01` | the Casio's stop key, which will not latch: pressed and springing straight back (624634) |
| `saved_01` | record: two piano keys pushed down together, the Sony's (403247) and the Casio's play key (624637) |
| `notify_01` | the Casio's tape/radio switch flicked over and back (624638) |
| `launch_01` | a disc set onto the PlayStation's spindle, its lid shut, and the drive spinning the disc up, fading away (751930) |
| `welcome_01` | the PlayStation's power button pushed in, and its mechanism settling (751930) |
| `resume_01` | the reel-to-reel deck's play key going down and its mechanism catching (635688) |

It replaces a Retro set synthesized from sines and noise, which did not sound like real machines,
and then one with a typewriter and bells, which sounded like old sound effects rather than objects.
