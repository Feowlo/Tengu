#!/usr/bin/env python3
# EglantinePS5 - checks the ATRAC9 encoder: encodes test sounds, decodes them with LibAtrac9, compares.
# Copyright (C) 2026 BlackBearReloaded
# SPDX-License-Identifier: GPL-3.0-or-later
"""usage: check.py <directory of at9enc and at9dec> [music.wav or music.at9 ...]

Needs numpy. For each sound: the SNR in each octave, how far the noise is from a masking threshold
(NMR, by a model of its own: a 2048-point FFT and Bark bands), the alignment to the sample, the
seam of the loop, clipping. An .at9 given is decoded, moved by 97 samples (its frames must not fall
on ours, or its own quantized values come back) and coded again.
"""
import os, pathlib, struct, subprocess, sys, tempfile
import numpy as np

RATE, DELAY = 48000, 256
TOOLS = pathlib.Path(sys.argv[1]).resolve()
OCTAVES = [0, 125, 250, 500, 1000, 2000, 4000, 8000, 16000, 24000]


def tool(name, *args):
    # On Windows the tools are WSL's: relative paths mean the same on both sides.
    args = [os.path.relpath(a, TOOLS).replace(os.sep, '/') if isinstance(a, pathlib.Path) else str(a) for a in args]
    run = ['wsl.exe', '-e'] if os.name == 'nt' else []
    result = subprocess.run([*run, f'./{name}', *args], capture_output=True, text=True, cwd=TOOLS)
    assert result.returncode == 0, result.stderr
    return result.stdout.strip()


def write_wav(path, x, bits=16):
    scaled = np.asarray(x, np.float64)
    if bits == 16:
        body, tag = np.clip(np.round(scaled), -32768, 32767).astype('<i2').tobytes(), 1
    elif bits == 24:
        whole = np.clip(np.round(scaled * 256), -2**23, 2**23 - 1).astype('<i4')
        body, tag = whole.view(np.uint8).reshape(-1, 4)[:, :3].tobytes(), 1
    else:
        body, tag = (scaled / 32768).astype('<f4').tobytes(), 3
    head = struct.pack('<4sI4s4sIHHIIHH4sI', b'RIFF', 36 + len(body), b'WAVE', b'fmt ', 16, tag, 2, RATE,
                       RATE * bits // 4, bits // 4, bits, b'data', len(body))
    pathlib.Path(path).write_bytes(head + body)


def read_wav(path):
    return np.frombuffer(pathlib.Path(path).read_bytes()[44:], '<i2').reshape(-1, 2).astype(np.float64)


def fields(path):
    b = pathlib.Path(path).read_bytes()
    chunks, at = {}, 12
    while at + 8 <= len(b):
        name, size = struct.unpack_from('<4sI', b, at)
        chunks[name] = b[at + 8:at + 8 + size]
        at += 8 + size
    assert at == len(b) and struct.unpack_from('<I', b, 4)[0] == len(b) - 8
    length, delay = struct.unpack_from('<I4xI', chunks[b'fact'])
    start, end = struct.unpack_from('<II', chunks[b'smpl'], 44)
    return length, delay, start, end + 1, chunks[b'fmt '], len(b) - len(chunks[b'data'])


def octave_snr(x, y):
    s, n = np.abs(np.fft.rfft(x, axis=0))**2, np.abs(np.fft.rfft(x - y, axis=0))**2
    hz, out = np.fft.rfftfreq(len(x), 1 / RATE), []
    for low, high in zip(OCTAVES, OCTAVES[1:]):
        band = (hz >= low) & (hz < high)
        signal, noise = s[band].sum(), n[band].sum()
        out.append('   -' if signal <= 1e-9 * s.sum() else '%4.0f' % (10 * np.log10(signal / max(noise, 1e-9))))
    return ' '.join(out)


def nmr(x, y):
    """Mean noise-to-mask ratio (dB), and the share of bands with audible noise (above 0 dB)."""
    size, window = 2048, np.hanning(2048)
    x, y = (np.pad(z, ((0, max(0, size + 1 - len(z))), (0, 0))) for z in (x, y))
    hz = np.fft.rfftfreq(size, 1 / RATE)
    bark = 13 * np.arctan(.00076 * hz) + 3.5 * np.arctan((hz / 7500)**2)
    band = np.minimum(bark.astype(int), 24)
    k = np.maximum(hz, 30) / 1000
    quiet = 3.64 * k**-.8 - 6.5 * np.exp(-.6 * (k - 3.3)**2) + 1e-3 * k**4
    quiet = np.array([(10**(quiet[band == b].min() / 10)) for b in range(25)])
    gain = (4 / size / 32768)**2 * 10**9.6 / 1.5  # full scale: 96 dB
    d = np.arange(25)[None, :] - np.arange(25)[:, None]
    spread = 10**(-(np.where(d < 0, -27 * d, 12 * d) + 14) / 10)
    ratios = []
    for c in range(2):
        for part in range(0, len(x) - size, 1 << 19):
            def bands(z):
                z = z[part:part + (1 << 19) + size, c]
                frames = np.lib.stride_tricks.sliding_window_view(z, size)[::1024]
                power = np.abs(np.fft.rfft(frames * window))**2 * gain
                return np.stack([power[:, band == b].sum(1) for b in range(25)], 1)
            ratios.append(bands(x - y) / np.maximum(bands(x) @ spread, quiet))
    ratios = np.concatenate(ratios)
    return 10 * np.log10(ratios.mean() + 1e-12), 100 * (ratios > 1).mean()


def lag(x, y):
    size = 1 << int(np.ceil(np.log2(2 * len(x))))
    a, b = np.fft.rfft(x.sum(1), size), np.fft.rfft(y.sum(1), size)
    at = int(np.argmax(np.fft.irfft(np.conj(a) * b, size)))
    return at if at < size // 2 else at - size


def check(name, x, folder, bits=16, loop=None, extra=()):
    wav, at9, back = folder / 'in.wav', folder / 'out.at9', folder / 'back.wav'
    write_wav(wav, x, bits)
    x = np.clip(x, -32768, 32767)
    said = tool('at9enc', *(['--loop', *loop] if loop else []), *extra, wav, at9)
    coded = tool('at9dec', at9, back).split('(dB):')[-1]
    length, delay, start, end, _, _ = fields(at9)
    first, last = loop or (0, len(x))
    assert (length, delay, start, end) == (len(x), DELAY, first + DELAY, last + DELAY)
    whole = read_wav(back)
    assert len(whole) >= length + delay and len(whole) % 1024 == 0
    y = whole[delay:delay + length]
    error = x - y
    # The seam: what is heard around the jump from the loop's last sample to its first, against
    # the source's own; an error there no larger than elsewhere is no click.
    seam = np.r_[error[last - 64:last], error[first:first + 64]]
    around = np.r_[error[max(first, last - 9600):last], error[first:min(first + 9600, last)]]
    clipped = int(((np.abs(y) >= 32767) & (np.abs(x) < 32000)).sum())
    mean, audible = nmr(x, y)
    snr = 10 * np.log10((x**2).sum() / max((error**2).sum(), 1e-9)) if x.any() else 0
    print(f'{name:22} {snr:6.1f} | {octave_snr(x, y)} | {mean:6.1f} {audible:5.2f}% | {lag(x, y) if x.any() else 0:3} '
          f'| {np.sqrt((seam**2).mean()):6.1f} {np.sqrt((around**2).mean()):6.1f} | {clipped:3} | '
          f'{said.split(", ")[-3].split(" super")[0]}')
    return coded


def main():
    n = RATE * 4
    t = np.arange(n) / RATE
    noise = np.random.default_rng(1).standard_normal((n, 2))
    def both(v, scale=1.0): return np.stack([v, v * scale], 1)
    sweep = np.sin(2 * np.pi * 20 * 4 / np.log(1000) * (np.exp(t / 4 * np.log(1000)) - 1))
    impulses = np.zeros((n, 2))
    impulses[::4801] = 20000
    bursts = noise * 6000 * ((t * 4) % 1 < .3)[:, None]
    pink = np.fft.irfft(np.fft.rfft(noise, axis=0) / np.sqrt(np.arange(n // 2 + 1) + 1)[:, None], n, axis=0)
    square = np.sign(np.sin(2 * np.pi * 220 * t))
    chord = sum(np.sin(2 * np.pi * f * t) * np.exp(-((t * 2) % 1) * 4) for f in (220, 277.25, 329.75, 440, 1760))
    sounds = {
        'sine 1000': both(16000 * np.sin(2 * np.pi * 1000 * t), .5), 'sine 100': both(16000 * np.sin(2 * np.pi * 100 * t)),
        'sine 10000': both(16000 * np.sin(2 * np.pi * 10000 * t)), 'sine 1000, -80 dB': both(3.2 * np.sin(2 * np.pi * 1000 * t)),
        'sine full scale': both(32767 * np.sin(2 * np.pi * 997.25 * t)), 'sweep 20-20000': both(16000 * sweep),
        'chord, struck': both(4000 * chord, .7), 'impulses': impulses, 'noise bursts': bursts,
        'white noise': noise * 4000, 'pink noise': pink / pink.std() * 4000, 'square full scale': both(32767 * square),
        'left only': noise * [4000, 0], 'silence': np.zeros((n, 2)),
        '130 samples': noise[:130] * 4000,
    }
    print(f'{"sound":22} {"SNR":>6} | {" ".join("%4s" % (str(o // 1000) + "k" if o >= 1000 else o) for o in OCTAVES[1:])} '
          '| NMR dB, audible | lag | error at seam, around | clipped | full superframes')
    with tempfile.TemporaryDirectory(dir=TOOLS) as name:
        folder = pathlib.Path(name)
        for name, x in sounds.items():
            check(name, x, folder)
        check('pink, 24 bits', sounds['pink noise'], folder, 24)
        check('pink, float', sounds['pink noise'], folder, 32)
        check('pink, loop 30001-150000', sounds['pink noise'], folder, loop=(30001, 150000))
        for path in (pathlib.Path(a).resolve() for a in sys.argv[2:]):
            if path.suffix == '.at9':
                said = tool('at9dec', path, folder / 'given.wav')
                length, delay, start, end, form, header = fields(path)
                x = np.roll(read_wav(folder / 'given.wav')[delay:delay + length], 97, axis=0)
            else:
                x, said = read_wav(path), None
            coded = check(path.name, x, folder)
            if said:
                made = fields(folder / 'out.at9')
                print('  the same "fmt " chunk and header size as the file given:', made[4] == form and made[5] == header)
                print('  signal / quantizer noise, given:', said.split('(dB):')[-1])
                print('  signal / quantizer noise, ours: ', coded)


main()
