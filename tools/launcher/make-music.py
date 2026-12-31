#!/usr/bin/env python3
"""Cuts the launcher's music (headless/eglantineps5/ui/music) from the pieces its CREDITS.md names.

    make-music.py SOURCES OUT      SOURCES: the downloaded files; OUT: gets one 48 kHz WAV per piece
                                   and a .set beside it; encode-music.sh makes the OGG files.

Each piece is one file that plays alone, round and round, or before and after any other of its
place (Home, the menus): whole bars (SETLENGTH), then a tail that the launcher adds over the start
of what follows. SELFTAIL is how much of the tail it takes when it follows itself: none for Home's,
whose ends lead into their own beginnings. Needs numpy, scipy, librosa and, for the tempo changes,
ffmpeg with rubberband (encode-music.sh stretch, into SOURCES/stretched).
"""
import sys
from pathlib import Path
import librosa
import numpy as np
import soundfile as sf
from scipy.signal import lfilter, resample_poly

SR = 48000
LUFS = -20.0


def load(path):
    x, rate = sf.read(path, always_2d=True)
    if rate != SR:
        x = np.stack([librosa.resample(x[:, c], orig_sr=rate, target_sr=SR, res_type="soxr_hq") for c in range(2)], 1)
    return x


def weighted_blocks(x, block=0.4, hop=0.1):
    y = lfilter([1.53512485958697, -2.69169618940638, 1.19839281085285], [1, -1.69065929318241, 0.73248077421585], x, axis=0)
    y = lfilter([1, -2, 1], [1, -1.99004745483398, 0.99007225036621], y, axis=0)
    p = np.concatenate([[0], np.cumsum((y ** 2).sum(1))])
    n, h = int(block * SR), int(hop * SR)
    at = np.arange(0, max(1, len(x) - n + 1), h)
    return (p[np.minimum(at + n, len(x))] - p[at]) / n


def lufs(x):
    p = weighted_blocks(x)
    l = -0.691 + 10 * np.log10(p + 1e-12)
    p = p[l > -70]
    gate = -0.691 + 10 * np.log10(p.mean()) - 10
    return -0.691 + 10 * np.log10(p[-0.691 + 10 * np.log10(p) > gate].mean())


def level(x, target=LUFS):
    return x * 10 ** ((target - lufs(x)) / 20)


def limit(x, ceiling=0.84):
    """A look-ahead limiter, for the few peaks above -1.5 dBFS."""
    from scipy.ndimage import minimum_filter1d, uniform_filter1d
    g = np.minimum(1, ceiling / np.maximum(np.abs(x).max(1), 1e-9))
    w = int(0.01 * SR)
    return x * uniform_filter1d(minimum_filter1d(g, 2 * w), w)[:, None]


def join(*parts, fade=0.012):
    """Parts one after the other; each is (array, first, last): the fade is taken from before first."""
    f = int(fade * SR)
    up = np.sin(np.linspace(0, np.pi / 2, f))[:, None] ** 2
    x, a, b = parts[0]
    out = [x[int(round(a)):int(round(b))].copy()]
    for x, a, b in parts[1:]:
        a, b = int(round(a)), int(round(b))
        lead = x[max(0, a - f):a]
        lead = np.concatenate([np.zeros((f - len(lead), 2)), lead])
        out[-1][-f:] = out[-1][-f:] * (1 - up) + lead * up
        out.append(x[a:b].copy())
    return np.concatenate(out)


def save(out, name, x, length, self_tail):
    sf.write(out / f"{name}.wav", x, SR, subtype="PCM_24")
    (out / f"{name}.set").write_text(f"{length} {self_tail}\n")
    print(f"{name}: {length / SR:.1f} s and a tail of {(len(x) - length) / SR:.2f} s, {lufs(x[:length]):.1f} LUFS")


def echo_tail(x, beat, length, gain=0.35):
    """What a delay of three quarters of a beat leaves of x's last beat, dying over length."""
    d = int(beat * 0.75)
    last = x[-beat:].copy()
    last = lfilter(*high_pass(300), last, axis=0)
    last *= np.minimum(1, np.minimum(np.arange(beat), np.arange(beat)[::-1]) / (0.01 * SR))[:, None]
    out = np.zeros((length + beat, 2))
    for i in range(1, 9):
        at = i * d - beat
        a = max(0, at)
        piece = last[a - at:]
        if a + len(piece) > len(out):
            break
        out[a:a + len(piece)] += piece[:, ::-1 if i % 2 else 1] * gain * 0.6 ** (i - 1)
    return out[:length]


def high_pass(hz):
    from scipy.signal import butter
    return butter(2, hz, "highpass", fs=SR)


def main(src, out):
    out.mkdir(exist_ok=True)

    # Happy Dance (120 BPM, bars of 8 beats = 4 s): from 80 s on it is, sample for sample, what it
    # is from 8 s on.
    happy = load(src / "happy_dance.mp3")
    # The PS5's own home screen loops the whole file: the same 72 s without the opening.
    sf.write(out / "tile.wav", level(happy[8 * SR:80 * SR], -28.0), SR, subtype="PCM_24")

    # Rhythm Garden (116 BPM): bar 28 is bar 0 again.
    garden = load(src / "rhythm_garden_0.ogg")

    # Up in the Sky (136 BPM, bars of 16 beats): bars 24-27 are bars 8-11 again: after 27 comes 12.
    sky = load(src / "Memoraphile_-_Up_in_the_Sky.wav")
    bar = 16 * 60 / 136 * SR

    # Hi-tech smile (128 BPM): three loops of 32 beats, 15 s, on the same chords.
    n = 15 * SR
    title, calm, menu = (load(src / f"{f}.wav") for f in ("title_screen", "settings", "home_menu"))
    title, calm = (np.concatenate([x[:n], np.zeros((max(0, n - len(x)), 2))]) for x in (title, calm))
    title, calm, menu = level(title), level(calm), level(menu)
    # home_menu lacks the last 0.12 s of its bar: the title's own.
    cut = len(menu) - int(0.05 * SR)
    fade = np.linspace(0, 1, int(0.05 * SR))[:, None]
    menu = np.concatenate([menu, np.zeros((max(0, n - len(menu)), 2))])[:n]
    menu[cut:cut + len(fade)] = menu[cut:cut + len(fade)] * (1 - fade) + title[cut:cut + len(fade)] * fade
    menu[cut + len(fade):] = title[cut + len(fade):]
    def loops(*parts):
        return join(*[(np.concatenate([p, p]), n, 2 * n) for p in parts + parts[:1]], fade=0.008)
    smile = loops(title, menu, title, level(calm + 0.6 * menu))
    calmer = level(loops(calm, level(menu, LUFS - 1.5), calm, level(calm + 0.35 * menu)))

    # Home, at 120 BPM: whichever of Happy Dance (A), Rhythm Garden (D minor) and hi-tech smile
    # (G) the player ticks, one after another. Each file is whole bars (SETLENGTH) and then a tail
    # that the launcher adds over the next piece's start: the cut's last 12 ms and an echo.
    if not (src / "stretched/garden.wav").exists():
        (src / "stretched").mkdir(exist_ok=True)
        sf.write(src / "stretched/garden_in.wav", garden[:125 * SR], SR, subtype="PCM_24")
        sf.write(src / "stretched/smile_in.wav", level(np.concatenate([smile[:60 * SR], smile])), SR, subtype="PCM_24")
        sf.write(src / "stretched/sky_in.wav", np.concatenate([sky, sky[int(12 * bar):int(14 * bar)]]), SR, subtype="PCM_24")
        sf.write(src / "stretched/calm_in.wav", np.concatenate([calmer[:60 * SR]] * 2 + [calm]), SR, subtype="PCM_24")
        print("run encode-music.sh stretch SOURCES, then this again")
        return
    four = 4 * SR
    g = load(src / "stretched/garden.wav")
    s = load(src / "stretched/smile.wav")
    gz = int(round(0.244 * 116 / 120 * SR))
    # The garden's last bridge is loud: down 4 dB over its bars, or any piece after it sounds faint.
    t = (np.arange(len(g)) - gz) / four
    g *= 10 ** (np.interp(t, [23, 25, 28], [0, -2, -4]) / 20)[:, None]
    for name, x, a, bars, loud in (("happy-dance", happy, 2 * four, 18, LUFS), ("rhythm-garden", g, gz, 28, LUFS),
                                   ("hi-tech-smile", s, 4 * four, 16, LUFS + 1.0)):
        b = a + bars * four
        # Cut 20 ms before the beat, where it is quiet: its start is its own last 20 ms.
        early = int(0.02 * SR)
        piece = np.concatenate([x[b - early:b], x[a:b - early]])
        b -= early
        gain = 10 ** ((loud - lufs(piece)) / 20)
        f = int(0.012 * SR)
        after = np.concatenate([x[b:b + f], np.zeros((max(0, f - len(x[b:b + f])), 2))])
        tail = echo_tail(piece, SR // 2, four)
        tail[:f] += after * np.cos(np.linspace(0, np.pi / 2, f))[:, None] ** 2
        whole = limit(np.concatenate([piece, tail]) * gain, 0.75)
        save(out, name, whole, len(piece), 0)

    # The menus: Cylinders, Up in the Sky (G) and the calm hi-tech smile (G), the last two at 132 BPM.
    # Cylinder Four is in B minor; Two is raised from C to D as a tape would be: all but one of
    # their notes are G's. They have no hard beats to cut on, so each fades into the next (or its
    # own start) over 16 beats, on the beat; Four into Two over 18 s.
    def tape(x, semitones):
        ratio = 2 ** (-semitones / 12)
        return np.stack([librosa.resample(x[:, c], orig_sr=SR, target_sr=SR * ratio, res_type="soxr_hq") for c in range(2)], 1)
    def ride(x, amount=0.75, most=12.0):
        from scipy.ndimage import gaussian_filter1d
        l = -0.691 + 10 * np.log10(weighted_blocks(x, 6.0, 0.5) + 1e-9)
        l = np.maximum(l, lufs(x) - 14)
        gain = gaussian_filter1d(np.clip((LUFS - l) * amount, -most, most), 8)
        t = np.arange(len(gain)) * 0.5 + 3.0
        return x * 10 ** (np.interp(np.arange(len(x)) / SR, t, gain) / 20)[:, None]
    def trimmed(x, floor=-50):
        e = 20 * np.log10(np.sqrt((x[:len(x) // 4800 * 4800].reshape(-1, 4800, 2) ** 2).mean((1, 2))) + 1e-9)
        on = np.where(e > floor)[0]
        return x[on[0] * 4800:(on[-1] + 1) * 4800]
    o = 18 * SR
    ramp = np.linspace(0, np.pi / 2, o)[:, None]
    up, down = np.sin(ramp), np.cos(ramp)
    a = ride(trimmed(load(src / "Cylinder_Four.mp3")))
    b = ride(trimmed(tape(load(src / "Cylinder_Two.mp3"), +2))) * 10 ** (2.5 / 20)
    x = np.concatenate([a[:-o], a[-o:] * down + b[:o] * up, b[o:]])
    fade = int(round(16 * 60 / 132 * SR))
    ramp = np.linspace(0, np.pi / 2, fade)[:, None]
    for name, x, length in (("cylinders", x, len(x) - fade),
                            ("up-in-the-sky", load(src / "stretched/sky.wav"), int(round(448 * 60 / 132 * SR))),
                            ("hi-tech-settings", load(src / "stretched/calm.wav"), int(round(256 * 60 / 132 * SR)))):
        whole = x[:length + fade] * 10 ** ((LUFS - lufs(x[:length])) / 20)
        whole[:fade] *= np.sin(ramp)
        whole[length:] *= np.cos(ramp)
        save(out, name, limit(whole, 0.7), length, len(whole) - length)


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]))
