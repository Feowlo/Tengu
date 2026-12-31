#!/usr/bin/env python3
# EglantinePS5 - Synthesizes the launcher's "Soft" interface sounds.
# Copyright (C) 2026 BlackBearReloaded
# SPDX-License-Identifier: GPL-3.0-or-later
"""make-ui-sounds.py [out dir]             the Soft set
make-ui-sounds.py --airy <dir>          the airy candidates for Soft's small cues and a listening
                                        file (see AIRY_FAMILIES)

Writes the "Soft" set (Settings > Audio > Interface sounds) as <cue>_NN.wav, 48 kHz 16-bit, to
headless/eglantineps5/ui/sounds/soft unless another folder is given (the "Retro" set is cut from
recordings by make-retro-sounds.py, with this file's loudness and finishing). Everything is made
here from sine partials, filtered noise and a small synthetic room, so the set is original and
needs no licence. The same script always writes the same files (fixed random seeds).

The character, after what TV interfaces that feel calm have in common: ticks a few tens of
milliseconds long, soft (no attack click above ~6 kHz), low in level and a little different each
time; a rounder "thock" for a choice; airy swells for screens and dialogs; chimes only for the
rare moments (saved, launch, welcome).
Levels are set by how loud a sound is to the ear, not by its RMS: the loudest 50 ms, A-weighted
(dB, full scale 0). A tick of 40 ms and one of 10 ms at the same RMS are not equally loud; this
measure makes each Soft cue a little quieter than the Classic one it replaces (measured on those
files: focus -45, select -36, open -30, launch -22).
Needs numpy and scipy.
"""

import sys
import wave
from pathlib import Path

import numpy as np
from scipy import signal

RATE = 48000
ROOT = Path(__file__).resolve().parents[2]


# ---------------------------------------------------------------- building blocks

def t_axis(seconds):
    return np.arange(int(seconds * RATE)) / RATE


def end_fade(n, share=0.3):
    """1, then a cosine to 0 over the last share of n samples: a buffer never ends on a step."""
    env = np.ones(n)
    k = max(int(n * share), 1)
    env[n - k:] = 0.5 + 0.5 * np.cos(np.linspace(0, np.pi, k))
    return env


def partial(freq, decay, seconds, attack=0.0015, glide=0.0, phase=0.0):
    """A decaying sine (one mode of a small struck body). glide: relative pitch change over the
    decay (negative falls), as a struck object's pitch settles."""
    t = t_axis(seconds)
    f = freq * (1.0 + glide * (1.0 - np.exp(-t / max(decay, 1e-4))))
    ph = 2 * np.pi * np.cumsum(f) / RATE + phase
    env = np.exp(-t / decay)
    if attack > 0:
        env *= 1.0 - np.exp(-t / (attack / 3.0))
    return np.sin(ph) * env * end_fade(len(t))


def struck(freq, ratios, decays, gains, seconds, attack=0.0015, glide=0.0):
    out = np.zeros(int(seconds * RATE))
    for r, d, g in zip(ratios, decays, gains):
        out += g * partial(freq * r, d, seconds, attack, glide)
    return out


def noise(seconds, seed):
    return np.random.default_rng(seed).standard_normal(int(seconds * RATE))


def band(x, low, high, order=2):
    sos = signal.butter(order, [low, high], "bandpass", fs=RATE, output="sos")
    return signal.sosfilt(sos, x)


def lowpass(x, freq, order=2):
    return signal.sosfilt(signal.butter(order, freq, "lowpass", fs=RATE, output="sos"), x)


def highpass(x, freq, order=2):
    return signal.sosfilt(signal.butter(order, freq, "highpass", fs=RATE, output="sos"), x)


def burst(seconds, low, high, decay, seed):
    """The contact of a soft hit: a few ms of band-limited noise."""
    t = t_axis(seconds)
    return band(noise(seconds, seed), low, high) * np.exp(-t / decay)


def sweep_noise(seconds, f0, f1, q, env, seed):
    """Noise through a resonant band-pass whose centre moves from f0 to f1 (an airy swish),
    processed in 5 ms blocks."""
    x = noise(seconds, seed)
    out = np.zeros_like(x)
    block = int(0.005 * RATE)
    zi = None
    n = len(x)
    for start in range(0, n, block):
        k = start / max(n - 1, 1)
        fc = f0 * (f1 / f0) ** k
        bw = fc / q
        sos = signal.butter(1, [max(fc - bw / 2, 20), min(fc + bw / 2, RATE / 2 - 100)], "bandpass",
                            fs=RATE, output="sos")
        if zi is None:
            zi = np.zeros((sos.shape[0], 2))
        seg, zi = signal.sosfilt(sos, x[start:start + block], zi=zi)
        out[start:start + block] = seg
    return out * env


def a_weighting():
    f1, f2, f3, f4 = 20.598997, 107.65265, 737.86223, 12194.217
    num = [(2 * np.pi * f4) ** 2 * 10 ** (1.9997 / 20), 0, 0, 0, 0]
    den = np.polymul([1, 4 * np.pi * f4, (2 * np.pi * f4) ** 2], [1, 4 * np.pi * f1, (2 * np.pi * f1) ** 2])
    den = np.polymul(np.polymul(den, [1, 2 * np.pi * f3]), [1, 2 * np.pi * f2])
    return signal.bilinear(num, den, RATE)


def loudness(audio):
    """The loudest 50 ms, A-weighted, in dB (a full-scale 1 kHz sine: about -3)."""
    b, a = a_weighting()
    x = signal.lfilter(b, a, audio.mean(axis=1))
    w = int(0.05 * RATE)
    x = np.pad(x, (0, max(0, w - len(x))))
    energy = np.convolve(x ** 2, np.ones(w) / w, "valid")
    return 10 * np.log10(float(energy.max()) + 1e-15)


def swell(seconds, attack, release, shape=2.0):
    """0 -> 1 over attack (eased), held, -> 0 over release."""
    t = t_axis(seconds)
    env = np.ones_like(t)
    a = t < attack
    env[a] = (t[a] / attack) ** shape
    r = t > seconds - release
    env[r] *= ((seconds - t[r]) / release) ** 2
    return env


def pad(freqs, seconds, attack, release, detune=0.003, seed=1):
    """A soft chord: each note two slightly detuned sines with a quiet octave, eased in and out."""
    rng = np.random.default_rng(seed)
    t = t_axis(seconds)
    out = np.zeros_like(t)
    for f in freqs:
        for d in (-detune, detune):
            ph = rng.uniform(0, 2 * np.pi)
            out += np.sin(2 * np.pi * f * (1 + d) * t + ph) + 0.18 * np.sin(4 * np.pi * f * (1 + d) * t + ph)
    return out * swell(seconds, attack, release)


def bell(freq, seconds, decay, index=1.2, ratio=3.5):
    """A small glassy bell (two-operator FM, its brightness fading faster than its body)."""
    t = t_axis(seconds)
    mod = index * np.exp(-t / (decay * 0.35)) * np.sin(2 * np.pi * freq * ratio * t)
    env = np.exp(-t / decay) * (1 - np.exp(-t / 0.002))
    return np.sin(2 * np.pi * freq * t + mod) * env * end_fade(len(t))


def at(x, seconds, length):
    """x placed at a time in a buffer of length seconds."""
    out = np.zeros(int(length * RATE))
    i = int(seconds * RATE)
    n = min(len(x), len(out) - i)
    piece = x[:n].copy()
    if n < len(x):  # cut short: faded, not stopped
        piece *= end_fade(n, min(0.3, 0.01 * RATE / max(n, 1)))
    out[i:i + n] += piece
    return out


def room(x, seconds, wet, seed, stereo):
    """A small, dark room: x convolved with decaying filtered noise (one per side in stereo, so
    the tail is wide while the hit stays centred)."""
    n = int(seconds * RATE)
    t = np.arange(n) / RATE
    sides = []
    for side in range(2 if stereo else 1):
        ir = lowpass(noise(seconds, seed + side), 4200) * np.exp(-t / (seconds / 5.0))
        ir[: int(0.006 * RATE)] = 0  # the first reflection comes a little after the sound
        ir /= np.sqrt((ir ** 2).sum())
        tail = signal.fftconvolve(x, ir)[: len(x) + n]
        dry = np.pad(x, (0, len(tail) - len(x)))
        sides.append(dry + wet * tail)
    return np.stack(sides, axis=1)


# ---------------------------------------------------------------- the cues
# Each returns (samples (n, channels), its loudness in dB as loudness() measures it).

def focus(v):
    # The highlight's move: a short, soft wooden tick. Four takes, each a little different in
    # pitch and brightness; the launcher also shifts each play by up to 3 %.
    f = [1480.0, 1540.0, 1430.0, 1590.0][v]
    s = 0.06
    x = struck(f, [1.0, 2.76, 5.4], [0.011, 0.0055, 0.0025], [1.0, 0.35 + 0.05 * v, 0.12], s, attack=0.0009)
    x += 0.5 * struck(f * 0.5, [1.0], [0.007], [1.0], s, attack=0.0012)  # body
    x += 0.25 * burst(s, 1800, 5200, 0.0012, 10 + v)  # contact
    return room(lowpass(x, 6500), 0.08, 0.10, 100 + v, False), -45.5


def slider(v):
    # A level's step: a smaller, brighter tick than the move.
    f = [2100.0, 2200.0, 2300.0][v]
    s = 0.04
    x = struck(f, [1.0, 2.4], [0.006, 0.003], [1.0, 0.3], s, attack=0.0007)
    x += 0.2 * burst(s, 2500, 6000, 0.0008, 20 + v)
    return room(lowpass(x, 7000), 0.05, 0.06, 110 + v, False), -47.0


def select(v):
    # A choice: a round, soft "thock" (low hollow body, its pitch settling a little), a dark
    # contact and a short room.
    s = 0.16
    x = struck(330.0, [1.0, 2.31, 3.9, 6.1], [0.045, 0.022, 0.011, 0.005], [1.0, 0.5, 0.22, 0.08], s,
               attack=0.0015, glide=0.03)
    x += 0.35 * struck(1240.0, [1.0], [0.008], [1.0], s, attack=0.0008)
    x += 0.3 * burst(s, 500, 3000, 0.002, 30)
    return room(lowpass(x, 5000), 0.14, 0.16, 120, False), -37.0


def back(v):
    # Going back: the select's body, lower and softer, its pitch falling.
    s = 0.15
    x = struck(262.0, [1.0, 2.31, 3.9], [0.040, 0.018, 0.008], [1.0, 0.4, 0.12], s, attack=0.003,
               glide=-0.05)
    x += 0.2 * burst(s, 400, 2200, 0.002, 40)
    return room(lowpass(x, 3800), 0.14, 0.14, 130, False), -38.0


def toggle(v):
    # A switch: tick then a lower tock, 28 ms apart (a latch closing).
    s = 0.10
    a = struck(1700.0, [1.0, 2.7], [0.008, 0.004], [1.0, 0.3], s, attack=0.0008)
    b = struck(880.0, [1.0, 2.5], [0.016, 0.006], [1.0, 0.3], s, attack=0.001)
    x = 0.6 * a + at(b, 0.028, s)
    x += 0.2 * burst(s, 1200, 4500, 0.001, 50)
    return room(lowpass(x, 6000), 0.10, 0.12, 140, False), -38.0


def layer(x, db):
    """x scaled to an RMS of db (dB, over the part above -40 dB of its peak): the layers of a
    sound are balanced by ear this way, whatever their raw levels."""
    loud = x[np.abs(x) > np.abs(x).max() * 0.01]
    return x / max(float(np.sqrt((loud ** 2).mean())), 1e-12) * 10 ** (db / 20)


def page(v):
    # A page of a list: a short airy swish that ends on a faint tick.
    s = 0.20
    x = layer(sweep_noise(s, 900, 2800, 2.5, swell(s, 0.07, 0.12, shape=1.6), 60), 0)
    x += layer(at(struck(1900.0, [1.0, 2.7], [0.007, 0.003], [1.0, 0.3], 0.05), 0.085, s), -4)
    return room(lowpass(x, 7000), 0.12, 0.12, 150, False), -35.0


def open_(v):
    # A screen opens: an airy swell rising, with a soft fifth blooming under it.
    s = 0.42
    air = layer(sweep_noise(s, 500, 2200, 3.0, swell(s, 0.16, 0.24, shape=1.5), 70), -6)
    tone = layer(pad([587.3, 880.0], s, 0.12, 0.28, seed=71), 0)
    return room(lowpass(air + tone, 6500), 0.30, 0.22, 160, True), -33.0


def modal_open(v):
    # A dialog rises: a soft two-note bloom going up, a breath of air under it.
    s = 0.34
    x = layer(at(pad([523.3], 0.30, 0.04, 0.22, seed=80), 0.0, s), 0)
    x += layer(at(pad([784.0], 0.28, 0.04, 0.20, seed=81), 0.05, s), -2)
    x += layer(sweep_noise(s, 700, 1800, 3.0, swell(s, 0.08, 0.22), 82), -12)
    return room(lowpass(x, 6000), 0.24, 0.2, 170, False), -35.0


def modal_close(v):
    # A dialog closes: the bloom in reverse, quicker.
    s = 0.28
    x = layer(at(pad([784.0], 0.22, 0.03, 0.17, seed=90), 0.0, s), -2)
    x += layer(at(pad([523.3], 0.22, 0.03, 0.18, seed=91), 0.045, s), 0)
    x += layer(sweep_noise(s, 1700, 700, 3.0, swell(s, 0.04, 0.2), 92), -12)
    return room(lowpass(x, 5500), 0.22, 0.18, 180, False), -36.0


def error(v):
    # Not available: two muted low bumps, the second lower. Felt more than heard; no buzz.
    s = 0.26
    a = struck(196.0, [1.0, 2.0, 3.0], [0.035, 0.015, 0.008], [1.0, 0.35, 0.12], 0.15, attack=0.003)
    b = struck(165.0, [1.0, 2.0, 3.0], [0.045, 0.018, 0.008], [1.0, 0.35, 0.12], 0.17, attack=0.003)
    x = at(a, 0.0, s) + 0.9 * at(b, 0.095, s)
    return room(lowpass(highpass(x, 90), 1800), 0.12, 0.1, 190, False), -40.0


def boundary(v):
    # The end of a list: one small muted bump, quieter than an error.
    s = 0.09
    x = struck(220.0, [1.0, 2.0, 3.1], [0.022, 0.010, 0.005], [1.0, 0.4, 0.15], s, attack=0.002,
               glide=-0.04)
    x += layer(burst(s, 300, 1500, 0.0015, 200), -22)
    return room(lowpass(highpass(x, 110), 1600), 0.08, 0.08, 200, False), -46.0


def saved(v):
    # Stored: two glassy notes rising a fifth, soft and short.
    s = 0.75
    x = at(bell(1046.5, 0.6, 0.16, index=0.7), 0.0, s) + 0.85 * at(bell(1568.0, 0.6, 0.2, index=0.6), 0.075, s)
    return room(lowpass(x, 6000), 0.5, 0.22, 210, True), -33.0


def notify(v):
    # A message: a warm bell dyad, the upper note a little later, a quiet octave blooming over it.
    s = 0.85
    x = bell(880.0, s, 0.26, index=0.7) + 0.7 * at(bell(1318.5, 0.7, 0.24, index=0.6), 0.11, s)
    x += layer(pad([1760.0], s, 0.18, 0.5, seed=220), -24)
    return room(lowpass(x, 6500), 0.55, 0.25, 220, True), -30.0


def launch(v):
    # A game starts: an open chord and a rising breath of air swelling together, then a soft high
    # bell on arrival.
    s = 1.3
    chord = layer(pad([293.7, 440.0, 587.3, 740.0], s, 0.45, 0.75, seed=231), 0)
    air = layer(sweep_noise(s, 300, 3200, 2.5, swell(s, 0.55, 0.7, shape=2.2), 230), -9)
    ping = layer(at(bell(1174.7, 0.8, 0.3, index=0.7), 0.48, s), -5)
    return room(lowpass(highpass(chord + air + ping, 60), 7000), 0.7, 0.3, 230, True), -25.0


def welcome(v):
    # The launcher appears: a warm chord swelling in, a shimmer of fifths over it, a hint of air.
    s = 2.1
    chord = layer(pad([146.8, 220.0, 293.7, 370.0, 440.0, 659.3], s, 0.55, 1.2, detune=0.0025, seed=240), 0)
    shimmer = layer(pad([880.0, 1318.5], s, 0.9, 1.0, detune=0.004, seed=241), -14)
    air = layer(sweep_noise(s, 400, 1600, 2.0, swell(s, 0.6, 1.2), 242), -20)
    return room(lowpass(highpass(chord + shimmer + air, 50), 6000), 1.0, 0.3, 240, True), -32.0


def resume(v):
    # Back from a game: a shorter, lighter swell, two notes going up.
    s = 0.95
    a = layer(pad([392.0, 587.3], s, 0.18, 0.6, seed=250), 0)
    b = layer(at(pad([784.0], 0.8, 0.12, 0.5, seed=251), 0.12, s), -5)
    air = layer(sweep_noise(s, 600, 2000, 2.5, swell(s, 0.2, 0.6), 252), -16)
    return room(lowpass(highpass(a + b + air, 60), 6500), 0.6, 0.28, 250, True), -31.0


# ---------------------------------------------------------------- airy small cues
# Other characters for the Soft set's small cues (move, level step, select, back, switch, end of
# list), made of the same air as its swells so they belong with them: short breaths of filtered
# noise with a soft attack, the select's faint tone on the swells' D and A. Four families, each a
# whole set of the six; --airy writes them with a listening file. AIRY picks the family the set
# uses; "" keeps focus() ... boundary() above. The cue API carries no direction, so the takes of a
# move differ a little instead (place and colour), on top of the launcher's own pitch variation.

AIRY_TARGETS = {"focus": -45.5, "slider": -47.0, "select": -37.0, "back": -38.0, "toggle": -38.0,
                "boundary": -46.0}


def breath_env(seconds, attack, decay):
    """A breath's shape: an eased rise over attack, then an exponential fall."""
    t = t_axis(seconds)
    env = np.exp(-np.maximum(t - attack, 0.0) / decay)
    rise = t < attack
    env[rise] = np.sin(0.5 * np.pi * t[rise] / attack) ** 2
    return env * end_fade(len(t))


def pan_curve(n, p0, p1):
    """Equal-power gains (left, right) for a pan moving from p0 to p1 (-1 left ... 1 right)."""
    a = (np.linspace(p0, p1, n) + 1.0) * np.pi / 4.0
    return np.cos(a) * np.sqrt(2.0), np.sin(a) * np.sqrt(2.0)


def placed(x, p0, p1, tail, wet, seed):
    """x panned (p0 -> p1 over its length) with a wide room tail that stays centred."""
    out = room(x, tail, wet, seed, True)
    gl, gr = pan_curve(len(x), p0, p1)
    out[: len(x), 0] += (gl - 1.0) * x
    out[: len(x), 1] += (gr - 1.0) * x
    return out


def wide(left, right, tail, wet, seed):
    """Two different noises left and right (air with width), each with its own room tail."""
    n = max(len(left), len(right))
    left, right = np.pad(left, (0, n - len(left))), np.pad(right, (0, n - len(right)))
    a, b = room(left, tail, wet, seed, False), room(right, tail, wet, seed + 1, False)
    return np.concatenate([a, b], axis=1)


def airy_a(cue, v):
    # "Breath": a tiny puff of air, its band rising a little, placed a touch left or right by take.
    # Select: a longer puff with the swell's fifth (D, A) faint inside; back: the select reversed.
    pan = [-0.18, 0.18, -0.08, 0.08][v % 4]
    if cue in ("focus", "slider"):
        step = cue == "slider"
        s = 0.035 if step else 0.055
        f = [1550.0, 1650.0, 1480.0, 1720.0][v % 4] * (1.4 if step else 1.0)
        x = sweep_noise(s, f * 0.8, f * 1.25, 2.2, breath_env(s, 0.006, 0.010 if step else 0.014), 400 + v + 10 * step)
        return placed(lowpass(x, 7000), pan, pan, 0.06, 0.10, 410 + v), AIRY_TARGETS[cue]
    if cue in ("select", "back"):
        s = 0.16
        x = layer(sweep_noise(s, 700, 2000, 2.5, breath_env(s, 0.014, 0.035), 420), 0)
        x += layer(pad([587.3, 880.0], s, 0.012, 0.11, seed=421), -9)
        x = lowpass(x, 6500)
        if cue == "back":
            x = lowpass(x[::-1].copy(), 5000)
        return room(x, 0.14, 0.16, 422, True), AIRY_TARGETS[cue]
    if cue == "toggle":
        s = 0.10
        a = sweep_noise(0.035, 2000, 2600, 2.4, breath_env(0.035, 0.005, 0.009), 430)
        b = sweep_noise(0.045, 1500, 1200, 2.4, breath_env(0.045, 0.005, 0.012), 431)
        x = at(layer(a, -2), 0.0, s) + at(layer(b, 0), 0.04, s)
        return room(lowpass(x, 7000), 0.08, 0.12, 432, True), AIRY_TARGETS[cue]
    # boundary: a darker, smaller puff falling, a faint low D in it.
    s = 0.08
    x = layer(sweep_noise(s, 750, 420, 1.8, breath_env(s, 0.006, 0.018), 440), 0)
    x += layer(partial(293.7, 0.025, s, attack=0.006), -10)
    return room(lowpass(highpass(x, 120), 1600), 0.07, 0.08, 441, False), AIRY_TARGETS[cue]


def airy_b(cue, v):
    # "Swish": a narrower "fff" that glides and moves across the stereo field; the takes go up and
    # down, left-to-right and back, so a run of moves sways. Select: a swish rising into a soft
    # A-D tone; back: the select reversed (the tone first, the swish falling away).
    if cue in ("focus", "slider"):
        step = cue == "slider"
        s = 0.04 if step else 0.065
        up = v % 2 == 0
        f0, f1 = (1100.0, 2600.0) if up else (2500.0, 1150.0)
        if step:
            f0, f1 = 2000.0 + 80 * v, 3000.0 + 80 * v
        x = sweep_noise(s, f0, f1, 4.5, swell(s, 0.4 * s, 0.55 * s, shape=1.5), 450 + v + 10 * step)
        p = [(-0.3, 0.3), (0.3, -0.3), (-0.2, 0.25), (0.2, -0.25)][v % 4] if not step else (0.0, 0.0)
        return placed(lowpass(x, 8000), p[0], p[1], 0.06, 0.08, 460 + v), AIRY_TARGETS[cue]
    if cue in ("select", "back"):
        s = 0.20
        x = layer(sweep_noise(0.11, 700, 2400, 4.0, swell(0.11, 0.08, 0.03, shape=1.6), 470), 0)
        x = at(x, 0.0, s)
        core = partial(880.0, 0.06, 0.13, attack=0.006) + 0.6 * partial(1174.7, 0.05, 0.13, attack=0.006)
        x += layer(at(core, 0.075, s), -6)
        x = lowpass(x, 7000)
        if cue == "back":
            x = lowpass(x[::-1].copy(), 5500)
        return room(x, 0.14, 0.14, 471, True), AIRY_TARGETS[cue]
    if cue == "toggle":
        s = 0.11
        a = sweep_noise(0.045, 1200, 2600, 4.0, swell(0.045, 0.02, 0.02), 480)
        b = sweep_noise(0.05, 2400, 1100, 4.0, swell(0.05, 0.015, 0.03), 481)
        x = at(a, 0.0, s) + at(b, 0.04, s)
        return placed(lowpass(x, 8000), -0.2, 0.2, 0.08, 0.1, 482), AIRY_TARGETS[cue]
    # boundary: a short swish falling and stopped early, a little low D under it.
    s = 0.075
    x = layer(sweep_noise(s, 1300, 450, 3.0, breath_env(s, 0.008, 0.016), 490), 0)
    x += layer(partial(293.7, 0.02, s, attack=0.006), -12)
    return room(lowpass(highpass(x, 120), 2200), 0.07, 0.08, 491, False), AIRY_TARGETS[cue]


def breathy(freq, seconds, attack, decay, q, tone_db, seed):
    """A breathed note, like the edge of a small flute: noise in a band round freq, with a faint
    sine at freq in it."""
    env = breath_env(seconds, attack, decay)
    air = layer(band(noise(seconds, seed), freq / (1 + 1 / q), freq * (1 + 1 / q)) * env, 0)
    tone = layer(np.sin(2 * np.pi * freq * t_axis(seconds)) * env, tone_db)
    return air + tone


def airy_c(cue, v):
    # "Flute breath": each cue a breathed note on the swells' chord (D, A), more air than tone. The
    # move a high D, the step a high A, the select D and A together, the back that reversed, the
    # switch A then D, the end of a list a low D.
    if cue in ("focus", "slider"):
        step = cue == "slider"
        s = 0.04 if step else 0.06
        f = 1760.0 if step else 1174.7
        x = breathy(f, s, 0.006, 0.010 if step else 0.015, 1.6, -3, 500 + v + 10 * step)
        x += 0.35 * layer(band(noise(s, 520 + v), 2500, 6000) * breath_env(s, 0.003, 0.006), 0)  # the lip
        pan = [-0.1, 0.1, 0.0, 0.05][v % 4]
        return placed(lowpass(x, 8000), pan, pan, 0.06, 0.10, 510 + v), AIRY_TARGETS[cue]
    if cue in ("select", "back"):
        s = 0.17
        x = breathy(587.3, s, 0.012, 0.04, 1.8, -2, 530) + 0.8 * breathy(880.0, s, 0.012, 0.035, 1.8, -2, 531)
        x = lowpass(x, 6500)
        if cue == "back":
            x = lowpass(x[::-1].copy(), 5000)
        return room(x, 0.16, 0.18, 532, True), AIRY_TARGETS[cue]
    if cue == "toggle":
        s = 0.11
        x = at(breathy(1760.0, 0.04, 0.005, 0.01, 1.6, -6, 540), 0.0, s)
        x += at(breathy(1174.7, 0.05, 0.005, 0.014, 1.6, -6, 541), 0.042, s)
        return room(lowpass(x, 7500), 0.08, 0.12, 542, True), AIRY_TARGETS[cue]
    s = 0.08
    x = breathy(293.7, s, 0.007, 0.02, 1.4, -4, 550)
    return room(lowpass(highpass(x, 120), 1500), 0.07, 0.08, 551, False), AIRY_TARGETS[cue]


def airy_d(cue, v):
    # "Velvet": the softest and darkest, a brush of air with width (a different noise each side), as
    # if a hand passed over fabric. Select: a round "whoomp" of air with a low D-A under it; back:
    # the select reversed.
    if cue in ("focus", "slider"):
        step = cue == "slider"
        s = 0.045 if step else 0.07
        c = [800.0, 870.0, 740.0, 920.0][v % 4] * (1.6 if step else 1.0)
        env = breath_env(s, 0.009, 0.010 if step else 0.016)
        seed = 560 + 2 * v + 20 * step
        left = band(noise(s, seed), c * 0.5, c * 2.0) * env
        right = band(noise(s, seed + 1), c * 0.5, c * 2.0) * env
        return wide(lowpass(left, 5000), lowpass(right, 5000), 0.06, 0.08, 570 + v), AIRY_TARGETS[cue]
    if cue in ("select", "back"):
        s = 0.18
        env = breath_env(s, 0.02, 0.04)
        core = layer(pad([293.7, 440.0], s, 0.015, 0.12, seed=581), -8)
        sides = []
        for side in range(2):
            x = layer(sweep_noise(s, 350, 1300, 2.0, env, 580 + side), 0) + core
            x = lowpass(x, 4500)
            if cue == "back":
                x = lowpass(x[::-1].copy(), 3500)
            sides.append(x)
        return wide(sides[0], sides[1], 0.14, 0.14, 582), AIRY_TARGETS[cue]
    if cue == "toggle":
        s = 0.12
        sides = []
        for side in range(2):
            a = band(noise(0.045, 590 + side), 500, 2000) * breath_env(0.045, 0.007, 0.010)
            b = band(noise(0.055, 592 + side), 350, 1400) * breath_env(0.055, 0.007, 0.014)
            sides.append(lowpass(at(a, 0.0, s) + at(b, 0.05, s), 5000))
        return wide(sides[0], sides[1], 0.08, 0.1, 594), AIRY_TARGETS[cue]
    s = 0.08
    x = band(noise(s, 600), 160, 600) * breath_env(s, 0.008, 0.02)
    x = layer(x, 0) + layer(partial(146.8, 0.03, s, attack=0.008), -8)
    return room(lowpass(highpass(x, 80), 1000), 0.07, 0.06, 601, False), AIRY_TARGETS[cue]


AIRY_FAMILIES = {"a": airy_a, "b": airy_b, "c": airy_c, "d": airy_d}
AIRY = ""  # the Soft set's small cues: "" (focus() ... boundary() above) or a letter of AIRY_FAMILIES


def airy_or(cue, maker):
    return lambda v: AIRY_FAMILIES[AIRY](cue, v) if AIRY else maker(v)


# name -> (maker, takes). Several takes of a frequent cue keep it from sounding mechanical.
CUES = {
    "focus": (airy_or("focus", focus), 4), "slider": (airy_or("slider", slider), 3),
    "select": (airy_or("select", select), 1), "back": (airy_or("back", back), 1),
    "toggle": (airy_or("toggle", toggle), 1), "page": (page, 1), "open": (open_, 1), "modal_open": (modal_open, 1),
    "modal_close": (modal_close, 1), "error": (error, 1), "boundary": (airy_or("boundary", boundary), 1),
    "saved": (saved, 1), "notify": (notify, 1), "launch": (launch, 1), "welcome": (welcome, 1),
    "resume": (resume, 1),
}


# ---------------------------------------------------------------- finishing

def finish(audio, target):
    """Trim the tail below -54 dB, fade to digital silence, level to the target loudness under a
    peak of -6 dBFS."""
    level = np.abs(audio).max(axis=1)
    audible = np.nonzero(level > level.max() * 10 ** (-54 / 20))[0]
    audio = audio[: audible[-1] + 1]
    n = len(audio)
    fade_in = int(0.0005 * RATE)
    fade_out = min(int(0.25 * n), int(0.3 * RATE))
    env = np.ones(n)
    env[:fade_in] = np.linspace(0, 1, fade_in)
    env[n - fade_out:] = np.linspace(1, 0, fade_out) ** 2
    audio = audio * env[:, None]
    gain = min(10 ** ((target - loudness(audio)) / 20), 10 ** (-6 / 20) / max(float(np.abs(audio).max()), 1e-12))
    return audio * gain


def write(path, audio):
    pcm = np.clip(np.round(audio * 32767), -32768, 32767).astype("<i2")
    with wave.open(str(path), "wb") as w:
        w.setnchannels(pcm.shape[1])
        w.setsampwidth(2)
        w.setframerate(RATE)
        w.writeframes(pcm.tobytes())


def write_set(cues, out_dir):
    out_dir.mkdir(parents=True, exist_ok=True)
    for name, (make, takes) in cues.items():
        for v in range(takes):
            audio, target = make(v)
            audio = finish(audio, target)
            path = out_dir / f"{name}_{v + 1:02d}.wav"
            write(path, audio)
            spectrum = np.abs(np.fft.rfft(audio.mean(axis=1)))
            centre = float((spectrum * np.fft.rfftfreq(len(audio), 1 / RATE)).sum() / max(spectrum.sum(), 1e-9))
            peak = 20 * np.log10(max(float(np.abs(audio).max()), 1e-9))
            print(f"{path.name}: {len(audio) / RATE * 1000:.0f} ms, loudness {loudness(audio):.1f}, peak {peak:.1f} dBFS, centre {centre:.0f} Hz, "
                  f"{'stereo' if audio.shape[1] == 2 else 'mono'}")


def mono_at(x, seconds, buffer):
    """x (samples, or (samples, channels)) added into buffer at a time, cut at its end."""
    i = int(seconds * RATE)
    n = max(0, min(len(x), len(buffer) - i))
    buffer[i:i + n] += x[:n] if x.ndim == buffer.ndim else x[:n, None]


def jitter(x, ratio):
    """x played ratio times faster (the launcher's pitch variation), by linear interpolation."""
    n = int(len(x) / ratio)
    pos = np.arange(n) * ratio
    return np.stack([np.interp(pos, np.arange(len(x)), x[:, c]) for c in range(x.shape[1])], axis=1)


def as_stereo(x):
    return x if x.shape[1] == 2 else np.repeat(x, 2, axis=1)


def airy_preview(out_dir):
    """Each airy family's six cues in out_dir/airy-<letter>/ (named as in a set), and
    out_dir/airy-candidates.wav: for each family its letter's count of marker beeps (a: one ...
    d: four), five moves 130 ms apart, three level steps 110 ms apart, select, back, switch, end
    of list, then the family with the Soft swells: open, three moves, select, back."""
    soft = {name: finish(*maker(0)) for name, maker in (("open", open_),)}
    rng = np.random.default_rng(7)
    t = t_axis(0.07)
    beep = np.sin(2 * np.pi * 523.25 * t) * np.sin(np.pi * t / t[-1]) ** 2 * 10 ** (-34 / 20)
    pieces = []
    for n, (letter, family) in enumerate(AIRY_FAMILIES.items(), start=1):
        folder = out_dir / f"airy-{letter}"
        folder.mkdir(parents=True, exist_ok=True)
        made = {}
        for cue, takes in (("focus", 4), ("slider", 3), ("select", 1), ("back", 1), ("toggle", 1), ("boundary", 1)):
            made[cue] = [as_stereo(finish(*family(cue, v))) for v in range(takes)]
            for v, x in enumerate(made[cue]):
                write(folder / f"{cue}_{v + 1:02d}.wav", x)
        part = np.zeros((int(7.0 * RATE), 2))
        for b in range(n):
            mono_at(beep, 0.12 * b, part)
        at_s = 0.12 * n + 0.45

        def play(cue, k, spacing):
            nonlocal at_s
            mono_at(jitter(made[cue][k % len(made[cue])], rng.uniform(0.97, 1.03)), at_s, part)
            at_s += spacing

        for k in range(5):
            play("focus", k, 0.13)
        at_s += 0.3
        for k in range(3):
            play("slider", k, 0.11)
        at_s += 0.35
        for cue in ("select", "back", "toggle", "boundary"):
            play(cue, 0, 0.55)
        at_s += 0.2
        mono_at(as_stereo(soft["open"]), at_s, part)
        at_s += 0.5
        for k in range(3):
            play("focus", k, 0.16)
        at_s += 0.15
        play("select", 0, 0.5)
        play("back", 0, 0.8)
        pieces.append(part[: int(at_s * RATE)])
        print(f"airy-{letter}: focus {len(made['focus'][0]) / RATE * 1000:.0f} ms, select "
              f"{len(made['select'][0]) / RATE * 1000:.0f} ms")
    write(out_dir / "airy-candidates.wav", np.concatenate(pieces))


if __name__ == "__main__":
    if len(sys.argv) > 2 and sys.argv[1] == "--airy":
        airy_preview(Path(sys.argv[2]))
    else:
        write_set(CUES, Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "headless/eglantineps5/ui/sounds/soft")
