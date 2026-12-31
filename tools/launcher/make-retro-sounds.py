#!/usr/bin/env python3
# EglantinePS5 - Cuts the launcher's "Retro" interface sounds from public-domain recordings.
# Copyright (C) 2026 BlackBearReloaded
# SPDX-License-Identifier: GPL-3.0-or-later
"""make-retro-sounds.py [--sources DIR] [out dir]       the Retro set
make-retro-sounds.py --preview DIR [--old DIR]        the set, one file per cue and a montage
                                                       (and, with --old, a montage old vs new)

Writes the "Retro" set (Settings > Audio > Interface sounds) as <cue>_NN.wav, 48 kHz 16-bit, to
headless/eglantineps5/ui/sounds/retro unless another folder is given. Every cue is cut from real
recordings released under CC0 1.0 (public domain) on freesound.org, listed in SOURCES with their
pages, authors and checksums (and in headless/eglantineps5/ui/sounds/CREDITS.md). They are
fetched once into --sources (default build/retro-sources, not committed) and checked against
their SHA-256; the same sources always give the same files.

Old hardware handled by hand, no tones or chimes: a cassette radio's piano keys, tape door,
band and tone switches (a Casio AS-51R and a Sony CFD-9), a rotary selector's detents, a
reel-to-reel deck's play key and motor, and an old top-loading console's power button, lid and
disc drive (a PlayStation). Each piece goes through the same chain so that they sound like one
room: mono, 48 kHz, light de-noising (spectral subtraction against the recording's own background,
at most -10 dB), a cut from just before the onset with a short fade, a high-pass, a warm top (a
low-pass and a shelf down above 3.5 kHz: the phone-recorded pieces need more of it), a little of
the same small dark room, and the loudness of the other sets (make-ui-sounds.py's loudest 50 ms,
A-weighted).
Needs numpy, scipy and soundfile (with Ogg Vorbis, libsndfile 1.0.29 or later).
"""

import hashlib
import importlib.util
import sys
import urllib.request
from pathlib import Path

import numpy as np
import soundfile
from scipy import signal

HERE = Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location("make_ui_sounds", HERE / "make-ui-sounds.py")
ui = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(ui)

RATE = ui.RATE
ROOT = ui.ROOT

# ---------------------------------------------------------------- the recordings
# Freesound's original files need an account to download; its high-quality previews (Ogg Vorbis,
# about 200 kb/s, the original's sample rate) are public and are what is used here.
# Every one was checked to be marked "Creative Commons 0" on its page.
SOURCES = {
    "selector": dict(id=877301, author="loganzsound", title="Rotary Selector Ticks",
                     note="a rotary selector switch turned through its detents",
                     sha256="a73c9c8ec3ed4b111a44c23aa6439bf2e07877cc66fa48d3844df2d462551070",
                     preview="https://cdn.freesound.org/previews/877/877301_16682330-hq.ogg"),
    "deck": dict(id=403247, author="Nekkowe", title="Tape Deck Buttons and Switches",
                 note="a Sony CFD-9 radio cassette player's keys, pressed and let up",
                 sha256="582ee74e3b12ae54e98dd425f16ce16cafc4e47b387d65ba39b17f1a917da8e4",
                 preview="https://cdn.freesound.org/previews/403/403247_4497285-hq.ogg"),
    "play": dict(id=624637, author="OneKellyOrdered", title="Casio AS-51R Cassette Player Play Button",
                 note="a Casio cassette player's play key, latched down and popping up",
                 sha256="0d0d5ee15346efbca1d778389edb81d3ff9f099ac13d5be05eb8530f79090b1a",
                 preview="https://cdn.freesound.org/previews/624/624637_8687888-hq.ogg"),
    "stop": dict(id=624634, author="OneKellyOrdered", title="Casio AS-51R Cassette Player Stop Button",
                 note="its stop key, which springs back instead of latching",
                 sha256="7bb9e5085864c0bc22fc8c3d944c71c8f8866ba37a2e3fa12574e621ccb6c12c",
                 preview="https://cdn.freesound.org/previews/624/624634_8687888-hq.ogg"),
    "door": dict(id=624639, author="OneKellyOrdered", title="Casio AS-51R Cassette Player Tape Door",
                 note="its tape door opened and shut with a cassette inside",
                 sha256="e0dda13024f05ddf7bb4364acea90c5b372686a326a1fee666c248d329e5cefc",
                 preview="https://cdn.freesound.org/previews/624/624639_8687888-hq.ogg"),
    "band": dict(id=624632, author="OneKellyOrdered", title="Casio AS-51R Cassette Player FM/AM Switch",
                 note="its three-position band switch",
                 sha256="30206679a157b33e626d5f9320acb4a7e23ba8fc7dbd136da982e834f0113550",
                 preview="https://cdn.freesound.org/previews/624/624632_8687888-hq.ogg"),
    "bbs": dict(id=624633, author="OneKellyOrdered", title="Casio AS-51R Cassette Player BBS Switch",
                note="its bass boost slide switch",
                sha256="71a8519a8997a85b19461b2035b2661cc59ef6e69b3fcdd910944502b719de7f",
                preview="https://cdn.freesound.org/previews/624/624633_8687888-hq.ogg"),
    "source_sw": dict(id=624638, author="OneKellyOrdered",
                      title="Casio AS-51R Cassette Player Tape/Radio Switch",
                      note="its tape/radio slide switch",
                      sha256="9b443073658e5fa78ec1381f40ef154c9fe178baf353f638a74d836b23dcd485",
                      preview="https://cdn.freesound.org/previews/624/624638_8687888-hq.ogg"),
    "console": dict(id=751930, author="DanielHren",
                    title="08-24-PlayStation-1-button-sounds-internal-mechanics",
                    note="a PlayStation's lid, power and reset buttons and its drive spinning up",
                    sha256="42eeb30d33c4eea421bd0a30d54e8fa4fde58b893a1fb6762819840fb6ac3837",
                    preview="https://cdn.freesound.org/previews/751/751930_15094574-hq.ogg"),
    "reel": dict(id=635688, author="kyles",
                 title="reel to reel tape machine start stop play ffwd rewind button switch latch "
                       "mechanism +motor hum.flac",
                 note="a reel-to-reel deck's play key and its mechanism and motor taking up",
                 sha256="4704ce98b022f949a53a5d2df7c172b0bd612ddf0870bca27bd43d21381b0b01",
                 preview="https://cdn.freesound.org/previews/635/635688_612689-hq.ogg"),
}


def page_url(name):
    s = SOURCES[name]
    return f"https://freesound.org/people/{s['author']}/sounds/{s['id']}/"


def fetch(folder):
    folder.mkdir(parents=True, exist_ok=True)
    for name, s in SOURCES.items():
        path = folder / f"{s['id']}.ogg"
        if not path.exists() or hashlib.sha256(path.read_bytes()).hexdigest() != s["sha256"]:
            print(f"fetching {s['preview']}")
            request = urllib.request.Request(s["preview"], headers={"User-Agent": "Mozilla/5.0"})
            data = urllib.request.urlopen(request, timeout=60).read()
            if hashlib.sha256(data).hexdigest() != s["sha256"]:
                sys.exit(f"{name}: {s['preview']} is not the file this script was made with")
            path.write_bytes(data)


# ---------------------------------------------------------------- reading and cleaning

_cache = {}


def denoise(x, rate, max_cut_db=10.0):
    """Light spectral subtraction: the background's spectrum is each bin's 15th percentile over
    the recording's non-silent frames; a bin is lowered by what that background explains, by at
    most max_cut_db, and the gains are smoothed over time so nothing warbles."""
    n = 1024 if rate <= 48000 else 2048
    f, t, z = signal.stft(x, rate, nperseg=n, noverlap=3 * n // 4)
    power = np.abs(z) ** 2
    frame = power.sum(axis=0)
    live = frame > frame.max() * 1e-9
    if live.sum() < 8:
        return x
    background = np.percentile(power[:, live], 15, axis=1)[:, None]
    gain = np.sqrt(np.clip(1.0 - 1.5 * background / np.maximum(power, 1e-20), 0.0, 1.0))
    gain = np.maximum(gain, 10 ** (-max_cut_db / 20))
    gain = signal.lfilter([0.5], [1, -0.5], gain, axis=1)  # a little hold after each frame
    _, y = signal.istft(z * gain, rate, nperseg=n, noverlap=3 * n // 4)
    return y[: len(x)]


def source(name, folder):
    """The recording as mono at 48 kHz, lightly de-noised."""
    if name not in _cache:
        x, rate = soundfile.read(folder / f"{SOURCES[name]['id']}.ogg", always_2d=True)
        x = denoise(x.mean(axis=1), rate)
        if rate != RATE:
            g = np.gcd(rate, RATE)
            x = signal.resample_poly(x, RATE // g, rate // g)
        _cache[name] = x
    return _cache[name]


def onset(x, near, window=0.015):
    """Where the strongest click within window of near starts: from its peak (above 1.5 kHz),
    back to where the sound was last 24 dB under it, at most 6 ms back (a click in a noisy
    passage never gets that quiet)."""
    lo = max(int((near - window - 0.05) * RATE), 0)
    hi = int((near + window) * RATE)
    env = np.abs(signal.hilbert(ui.highpass(x[lo:hi], 1500)))
    env = np.convolve(env, np.ones(24) / 24, "same")
    search = max(int((near - window) * RATE) - lo, 0)
    peak = search + int(np.argmax(env[search:]))
    back = max(peak - int(0.006 * RATE), 0)
    quiet = np.nonzero(env[back:peak] < env[peak] * 10 ** (-24 / 20))[0]
    return (lo + back + (quiet[-1] if len(quiet) else 0)) / RATE


def cut(name, folder, near, length, fade=0.3, pre=0.0015, snap=True, gain_db=0.0, window=0.015):
    """length seconds of a recording from pre seconds before the onset nearest near (or before
    near itself without snap), faded in over pre and out by a cosine over its last share fade."""
    x = source(name, folder)
    start = (onset(x, near, window) if snap else near) - pre
    i = int(start * RATE)
    piece = x[i:i + int(length * RATE)].copy()
    k = int(pre * RATE)
    piece[:k] *= np.linspace(0, 1, k)
    piece *= ui.end_fade(len(piece), fade)
    return piece * 10 ** (gain_db / 20)


def place(parts, length):
    """(seconds, samples) pairs mixed into a buffer of length seconds."""
    out = np.zeros(int(length * RATE))
    for when, x in parts:
        i = int(when * RATE)
        n = min(len(x), len(out) - i)
        out[i:i + n] += x[:n]
    return out


def tone(x, low=70, high=11000, dark=0.0, order=2):
    """The shared voicing: a high-pass, a low-pass (order 4 is steeper, for the phone-recorded
    pieces' hiss and edge), and a shelf dark dB down above 3.5 kHz (zero-phase, so it does not
    smear the click)."""
    y = ui.highpass(x, low)
    if high:
        y = ui.lowpass(y, high, order)
    if dark:
        sos = signal.butter(2, 3500, "highpass", fs=RATE, output="sos")
        y = y - (1 - 10 ** (-dark / 20)) * signal.sosfiltfilt(sos, y)
    return y


def finished(x, target, wet=0.05, tail=0.12, seed=1, stereo=False):
    return ui.room(x, tail, wet, seed, stereo), target


# ---------------------------------------------------------------- the cues
# Each takes (take index, sources folder) and returns (samples (n, channels), loudness target).
# The small cues keep the other sets' targets; the big ones are a little lower than for chimes,
# since a clunk feels heavier than a chime at the same loudness.

WARM = dict(high=6000, dark=6.0, order=4)  # for the phone-recorded Casio pieces


def r_focus(v, src):
    # A rotary selector clicking into its next detent.
    x = cut("selector", src, [0.261, 0.492, 2.973, 4.166][v], 0.06, fade=0.5)
    return finished(tone(x, 180, 7000, dark=4.0), -45.5, wet=0.04, seed=10 + v)


def r_slider(v, src):
    # A finer, lighter detent of the same selector.
    x = cut("selector", src, [3.276, 3.457, 3.898][v], 0.04, fade=0.55)
    return finished(tone(x, 200, 6500, dark=5.0), -47.0, wet=0.03, seed=20 + v)


def r_select(v, src):
    # A cassette radio's piano key pressed down to its latch.
    x = cut("deck", src, [2.866, 4.203][v], 0.075, fade=0.6)
    return finished(tone(x, 70, 7000, dark=6.0), -37.0, wet=0.06, seed=30 + v)


def r_back(v, src):
    # The key let up: it pops back.
    x = cut("deck", src, [3.058, 4.362][v], 0.07, fade=0.55)
    return finished(tone(x, 80, 7000, dark=6.0), -38.0, wet=0.06, seed=40 + v)


def r_toggle(v, src):
    # A slide switch flicked over, then back.
    x = cut("bbs", src, [8.65, 13.335][v], 0.08, fade=0.5, window=0.04)
    return finished(tone(x, 80, **WARM), -38.0, wet=0.05, seed=50 + v)


def r_boundary(v, src):
    # A dull bump: the selector's knob against its end stop, only its body.
    x = cut("selector", src, [1.924, 2.558][v], 0.06, fade=0.5)
    return finished(tone(x, 60, 1200), -46.0, wet=0.05, seed=60 + v)


def r_page(v, src):
    # The band switch thrown over two positions: two quick detents.
    x = cut("band", src, [10.35, 16.17][v], 0.1, fade=0.45, window=0.04)
    return finished(tone(x, 80, **WARM), -35.0, wet=0.06, seed=70 + v)


def r_open(v, src):
    # The cassette door swinging open.
    x = cut("door", src, 4.565, 0.17, fade=0.35, window=0.03)
    return finished(tone(x, 70, **WARM), -33.0, wet=0.08, tail=0.16, seed=80, stereo=True)


def r_modal_open(v, src):
    x = cut("door", src, 8.825, 0.16, fade=0.35, window=0.03)
    return finished(tone(x, 70, **WARM), -35.0, wet=0.08, tail=0.16, seed=90, stereo=True)


def r_modal_close(v, src):
    # The door pushed shut onto its catch.
    x = cut("door", src, 2.435, 0.09, fade=0.45, window=0.03)
    return finished(tone(x, 70, **WARM), -36.0, wet=0.08, tail=0.16, seed=100, stereo=True)


def r_error(v, src):
    # A key that will not latch: the stop key pressed and springing straight back.
    down = cut("stop", src, 3.2, 0.06, fade=0.5, window=0.03)
    up = cut("stop", src, 3.48, 0.07, fade=0.5, window=0.03)
    x = place([(0.0, down), (0.085, up)], 0.16)
    return finished(tone(x, 70, 4500, dark=4.0, order=4), -40.0, wet=0.06, seed=110)


def r_saved(v, src):
    # Record: two piano keys pushed down together and latching.
    a = cut("deck", src, 1.578, 0.09, fade=0.6)
    b = cut("play", src, 4.468, 0.08, fade=0.5, window=0.03, gain_db=-6)
    x = place([(0.0, a), (0.012, tone(b, 70, **WARM))], 0.14)
    return finished(tone(x, 70, 7000, dark=6.0), -35.0, wet=0.07, tail=0.16, seed=120, stereo=True)


def r_notify(v, src):
    # A slide switch flicked over and back: a short double click.
    a = cut("source_sw", src, 0.535, 0.05, fade=0.5, window=0.03)
    b = cut("source_sw", src, 2.43, 0.06, fade=0.5, window=0.03, gain_db=-2)
    x = place([(0.0, a), (0.11, b)], 0.18)
    return finished(tone(x, 80, **WARM), -36.0, wet=0.06, tail=0.14, seed=130, stereo=True)


def r_launch(v, src):
    # A disc set onto the console's spindle, the lid shut, and the drive spinning it up: the
    # rotation's soft ticks, then a steadier spin that fades away.
    disc = cut("console", src, 3.14, 0.2, fade=0.5, window=0.03)
    lid = cut("console", src, 4.705, 0.16, fade=0.5, window=0.03)
    ticks = cut("console", src, 19.74, 0.34, fade=0.25, snap=False, pre=0.03, gain_db=10)
    spin = cut("console", src, 20.85, 0.78, fade=0.75, snap=False, pre=0.06, gain_db=16)
    x = place([(0.0, disc), (0.34, lid), (0.62, ticks), (0.9, spin)], 1.7)
    return finished(tone(x, 60, 7000, dark=5.0), -30.0, wet=0.1, tail=0.25, seed=140, stereo=True)


def r_welcome(v, src):
    # The console's power button pushed in, and its mechanism settling.
    press = cut("console", src, 6.215, 0.12, fade=0.5, window=0.03)
    latch = cut("console", src, 6.46, 0.12, fade=0.6, window=0.03, gain_db=-4)
    x = place([(0.0, press), (0.16, latch)], 0.3)
    return finished(tone(x, 60, 7000, dark=5.0), -31.0, wet=0.1, tail=0.25, seed=150, stereo=True)


def r_resume(v, src):
    # A tape deck's play key going down and its mechanism catching.
    x = cut("reel", src, 21.912, 0.2, fade=0.5, window=0.03)
    return finished(tone(x, 60, 7000, dark=6.0), -32.0, wet=0.08, tail=0.2, seed=160, stereo=True)


# name -> (maker, takes)
CUES = {
    "focus": (r_focus, 4), "slider": (r_slider, 3), "select": (r_select, 2), "back": (r_back, 2),
    "toggle": (r_toggle, 2), "boundary": (r_boundary, 2), "page": (r_page, 2), "open": (r_open, 1),
    "modal_open": (r_modal_open, 1), "modal_close": (r_modal_close, 1), "error": (r_error, 1),
    "saved": (r_saved, 1), "notify": (r_notify, 1), "launch": (r_launch, 1),
    "welcome": (r_welcome, 1), "resume": (r_resume, 1),
}


def build(src):
    """cue -> list of finished takes."""
    return {name: [ui.finish(*make(v, src)) for v in range(takes)] for name, (make, takes) in CUES.items()}


def write_set(made, out_dir):
    out_dir.mkdir(parents=True, exist_ok=True)
    for old in out_dir.glob("*_[0-9][0-9].wav"):
        old.unlink()
    for name, takes in made.items():
        for v, audio in enumerate(takes):
            path = out_dir / f"{name}_{v + 1:02d}.wav"
            ui.write(path, audio)
            peak = 20 * np.log10(max(float(np.abs(audio).max()), 1e-9))
            print(f"{path.name}: {len(audio) / RATE * 1000:.0f} ms, loudness {ui.loudness(audio):.1f}, "
                  f"peak {peak:.1f} dBFS, {'stereo' if audio.shape[1] == 2 else 'mono'}")


# ---------------------------------------------------------------- listening files

def read_set(folder):
    made = {}
    for name in CUES:
        takes = []
        for path in sorted(folder.glob(f"{name}_[0-9][0-9].wav")):
            x, rate = soundfile.read(path, always_2d=True)
            if rate != RATE:
                g = np.gcd(rate, RATE)
                x = signal.resample_poly(x, RATE // g, rate // g, axis=0)
            takes.append(x)
        made[name] = takes
    return made


def montage(made, rng_seed=3):
    """A walk through the launcher with natural pacing: welcome, moves along a row, a choice, a
    page, a dialog, the level steps, a switch, the end of a list, back, saved, a message, an error,
    a game started and come back from."""
    rng = np.random.default_rng(rng_seed)
    buffer = np.zeros((int(30 * RATE), 2))
    t = 0.3
    count = {}

    def play(cue, gap):
        nonlocal t
        takes = made.get(cue) or []
        if takes:
            k = count.get(cue, 0)
            count[cue] = k + 1
            x = ui.as_stereo(takes[k % len(takes)])
            x = ui.jitter(x, rng.uniform(0.98, 1.02)) if cue in ("focus", "slider") else x
            ui.mono_at(x, t, buffer)
        t += gap

    play("welcome", 2.2)
    for gap in (0.32, 0.26, 0.22, 0.3, 0.7):
        play("focus", gap)
    play("select", 0.6)
    play("open", 0.9)
    for gap in (0.28, 0.24, 0.6):
        play("focus", gap)
    play("page", 0.8)
    play("focus", 0.3)
    play("focus", 0.6)
    play("modal_open", 0.8)
    for gap in (0.12, 0.11, 0.12, 0.13, 0.6):
        play("slider", gap)
    play("toggle", 0.55)
    play("toggle", 0.7)
    play("focus", 0.25)
    play("focus", 0.22)
    play("boundary", 0.35)
    play("boundary", 0.7)
    play("modal_close", 0.7)
    play("saved", 1.3)
    play("back", 0.7)
    play("notify", 1.6)
    play("focus", 0.3)
    play("error", 0.9)
    play("back", 0.8)
    play("focus", 0.5)
    play("select", 0.5)
    play("launch", 2.4)
    play("resume", 1.4)
    return buffer[: int((t + 0.3) * RATE)]


def preview(out_dir, made, old_dir=None):
    write_set(made, out_dir)
    new = montage(made)
    name = f"montage-{out_dir.name}.wav"
    ui.write(out_dir / name, new)
    print(f"{name}: {len(new) / RATE:.1f} s")
    if old_dir is not None:
        old = montage(read_set(old_dir))
        t = np.arange(int(0.12 * RATE)) / RATE
        beep = np.sin(2 * np.pi * 660 * t) * np.sin(np.pi * t / t[-1]) ** 2 * 10 ** (-30 / 20)
        gap = np.zeros((int(1.0 * RATE), 2))
        one = ui.as_stereo(beep[:, None])
        two = np.concatenate([one, np.zeros((int(0.1 * RATE), 2)), one])
        both = np.concatenate([one, gap, old, gap, two, gap, new])
        name = f"montage-{old_dir.name}-vs-{out_dir.name}.wav"
        ui.write(out_dir / name, both)
        print(f"{name}: {len(both) / RATE:.1f} s (one beep: {old_dir.name}, two beeps: {out_dir.name})")


if __name__ == "__main__":
    args = sys.argv[1:]
    sources = ROOT / "build/retro-sources"
    if "--sources" in args:
        i = args.index("--sources")
        sources = Path(args[i + 1])
        del args[i:i + 2]
    fetch(sources)
    made = build(sources)
    if args and args[0] == "--preview":
        old = Path(args[args.index("--old") + 1]) if "--old" in args else None
        preview(Path(args[1]), made, old)
    else:
        write_set(made, Path(args[0]) if args else ROOT / "headless/eglantineps5/ui/sounds/retro")
