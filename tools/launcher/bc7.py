#!/usr/bin/env python3
# EglantinePS5 - A small BC7 codec for the home screen's pictures (sce_sys/pic0.dds, pic1.dds).
# Copyright (C) 2026 BlackBearReloaded
# SPDX-License-Identifier: GPL-3.0-or-later
"""BC7 in mode 6 only (one subset, RGBA endpoints of 7 bits and a shared bit each, 4-bit indexes):
enough for an opaque photograph, and simple enough to need nothing but numpy. The decoder reads
every block it writes (and mode 6 blocks from elsewhere); it is here to check the encoder.

    encode(rgba uint8 HxWx4) -> bytes      decode(bytes, width, height) -> rgba uint8
    write_dds(path, rgba)                  read_dds(path) -> rgba (mode 6 blocks only)
"""

import struct

import numpy as np

WEIGHTS = np.array([0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64], np.int32)
CHUNK = 16384  # blocks encoded at once
# Endpoint error weights: alpha counts most, so opaque pictures keep alpha 255 (the shared bit 1).
ALPHA_FIRST = np.array([1.0, 1.0, 1.0, 64.0])


def _blocks(rgba):
    h, w, _ = rgba.shape
    assert h % 4 == 0 and w % 4 == 0, "BC7 needs sides that are multiples of 4"
    return rgba.reshape(h // 4, 4, w // 4, 4, 4).transpose(0, 2, 1, 3, 4).reshape(-1, 16, 4)


def _unblocks(blocks, w, h):
    return blocks.reshape(h // 4, w // 4, 4, 4, 4).transpose(0, 2, 1, 3, 4).reshape(h, w, 4)


def _quantize(endpoint):
    """Best 7-bit value and shared bit for each endpoint (N x 4 floats): (N x 4 codes, N bits)."""
    best_code, best_bit, best_err = None, None, None
    for bit in (0, 1):
        code = np.clip(np.rint((endpoint - bit) / 2.0), 0, 127)
        err = ((((code * 2 + bit) - endpoint) ** 2) * ALPHA_FIRST).sum(1)
        if best_err is None:
            best_code, best_bit, best_err = code, np.zeros(len(code), np.int64), err
        else:
            take = err < best_err
            best_code[take] = code[take]
            best_bit[take] = 1
            best_err = np.minimum(err, best_err)
    return best_code.astype(np.int64), best_bit


def _encode_chunk(px):
    """px: N x 16 x 4 uint8 -> N x 2 uint64 (low, high words of each block)."""
    p = px.astype(np.float64)
    mean = p.mean(1, keepdims=True)
    centred = p - mean
    cov = np.einsum("npi,npj->nij", centred, centred)
    axis = np.ones((len(p), 4)) / 2.0
    for _ in range(8):  # power iteration for the principal axis
        axis = np.einsum("nij,nj->ni", cov, axis)
        norm = np.linalg.norm(axis, axis=1, keepdims=True)
        axis = np.where(norm > 1e-9, axis / np.maximum(norm, 1e-12), 0.5)
    t = np.einsum("npi,ni->np", centred, axis)
    e0 = np.clip(mean[:, 0] + t.min(1, keepdims=True) * axis, 0, 255)
    e1 = np.clip(mean[:, 0] + t.max(1, keepdims=True) * axis, 0, 255)
    c0, p0 = _quantize(e0)
    c1, p1 = _quantize(e1)
    v0 = (c0 * 2 + p0[:, None]).astype(np.int32)
    v1 = (c1 * 2 + p1[:, None]).astype(np.int32)
    palette = ((64 - WEIGHTS)[None, :, None] * v0[:, None, :] + WEIGHTS[None, :, None] * v1[:, None, :] + 32) >> 6
    dist = ((px[:, :, None, :].astype(np.int32) - palette[:, None, :, :]) ** 2).sum(3)
    index = dist.argmin(2).astype(np.int64)
    # The first pixel's index has no top bit: where it would, swap the ends and flip the indexes.
    swap = index[:, 0] >= 8
    c0[swap], c1[swap] = c1[swap].copy(), c0[swap].copy()
    p0[swap], p1[swap] = p1[swap].copy(), p0[swap].copy()
    index[swap] = 15 - index[swap]
    # Pack: mode (7 bits: 1 << 6), R0 R1 G0 G1 B0 B1 A0 A1 (7 bits each), P0, P1, indexes.
    fields = [(np.full(len(px), 1 << 6, np.int64), 7)]
    for channel in range(4):
        fields += [(c0[:, channel], 7), (c1[:, channel], 7)]
    fields += [(p0, 1), (p1, 1), (index[:, 0], 3)]
    fields += [(index[:, i], 4) for i in range(1, 16)]
    lo = np.zeros(len(px), np.uint64)
    hi = np.zeros(len(px), np.uint64)
    at = 0
    for value, bits in fields:
        value = value.astype(np.uint64)
        for b in range(bits):  # bit by bit: fields cross the 64-bit boundary
            bit = (value >> np.uint64(b)) & np.uint64(1)
            pos = at + b
            if pos < 64:
                lo |= bit << np.uint64(pos)
            else:
                hi |= bit << np.uint64(pos - 64)
        at += bits
    assert at == 128
    return np.stack([lo, hi], 1)


def encode(rgba):
    blocks = _blocks(np.ascontiguousarray(rgba, np.uint8))
    out = [_encode_chunk(blocks[i:i + CHUNK]) for i in range(0, len(blocks), CHUNK)]
    return np.concatenate(out).astype("<u8").tobytes()


def decode(data, width, height):
    words = np.frombuffer(data, "<u8").reshape(-1, 2)
    lo, hi = words[:, 0], words[:, 1]

    def bits(pos, count):
        value = np.zeros(len(lo), np.int64)
        for b in range(count):
            p = pos + b
            word = lo if p < 64 else hi
            value |= (((word >> np.uint64(p % 64)) & np.uint64(1)).astype(np.int64)) << b
        return value

    assert (bits(0, 7) == 1 << 6).all(), "only mode 6 blocks are read"
    c = [bits(7 + 7 * i, 7) for i in range(8)]
    p0, p1 = bits(63, 1), bits(64, 1)
    v0 = np.stack([c[0], c[2], c[4], c[6]], 1) * 2 + p0[:, None]
    v1 = np.stack([c[1], c[3], c[5], c[7]], 1) * 2 + p1[:, None]
    index = np.stack([bits(65, 3)] + [bits(68 + 4 * (i - 1), 4) for i in range(1, 16)], 1)
    w = WEIGHTS[index][:, :, None]
    px = ((64 - w) * v0[:, None, :] + w * v1[:, None, :] + 32) >> 6
    return _unblocks(px.astype(np.uint8), width, height)


def _header(width, height):
    # DDS_HEADER with a DX10 extension: BC7_UNORM (98), one mip, a 2D texture, opaque: the same
    # header as the pictures this replaced.
    flags = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000  # caps, height, width, format, mips, size
    pixel_format = struct.pack("<II4s5I", 32, 0x4, b"DX10", 0, 0, 0, 0, 0)
    header = struct.pack("<4s7I44x", b"DDS ", 124, flags, height, width, width * height, 1, 1)
    header += pixel_format + struct.pack("<5I", 0x1000, 0, 0, 0, 0)
    return header + struct.pack("<5I", 98, 3, 0, 1, 3)  # BC7, 2D, -, one, opaque


def write_dds(path, rgba):
    height, width, _ = rgba.shape
    with open(path, "wb") as f:
        f.write(_header(width, height))
        f.write(encode(rgba))


def read_dds(path):
    data = open(path, "rb").read()
    height, width = struct.unpack("<II", data[12:20])
    assert data[84:88] == b"DX10" and struct.unpack("<I", data[128:132])[0] == 98, "not BC7"
    return decode(data[148:], width, height)
