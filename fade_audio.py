#!/usr/bin/env python3
"""Fade in from silence at the start of every audio file in this script's folder,
and fade out to silence at the end, over the length each edge's peak asks for.

The fade is analysis/crossfade.c's ramp_process, the one the analyzer uses on
stems: long for a loud edge, short for a quiet one.
"""

import os
import sys

import numpy as np
import soundfile as sf

AUDIO = {'.wav', '.flac', '.aiff', '.aif', '.ogg', '.oga', '.mp3', '.caf', '.w64', '.au'}
LOW = 999.0  # 999000 / rate ms, as low_ms works out in the analyzer
HIGH_MS = 4999.0


def gains(peaks, sr):
    """The gain ramp_process gives each sample when it fades in from silence."""
    high = sr * HIGH_MS / 1000.0
    length, last, out = high, 0.0, np.empty(len(peaks))
    for age, s in enumerate(peaks):
        amp = abs(s)
        if amp <= last:
            amp = last + (amp - last) / LOW
        last = amp
        length = min(max(amp * high, LOW), length)
        out[age] = min(age / length, 1.0)
    return out


def fade(x, sr):
    """Return `x` faded in at its first frame and out, backwards, at its last."""
    width = min(len(x), int(sr * HIGH_MS / 1000.0) + 1)
    if not width:
        return x
    x[:width] *= gains(np.abs(x[:width]).max(axis=1), sr)[:, None]
    x[-width:] *= gains(np.abs(x[-width:][::-1]).max(axis=1), sr)[::-1, None]
    return x


def fade_file(path):
    x, sr = sf.read(path, always_2d=True, dtype='float32')
    if not len(x):
        return False
    info = sf.info(path)
    tmp = path + '.fading'
    try:
        sf.write(tmp, fade(x, sr), sr, subtype=info.subtype, format=info.format)
        os.replace(tmp, path)
    finally:
        if os.path.exists(tmp):
            os.remove(tmp)
    return True


def main():
    folder = os.path.dirname(os.path.abspath(__file__))
    for name in sorted(os.listdir(folder)):
        path = os.path.join(folder, name)
        if os.path.splitext(name)[1].lower() not in AUDIO or not os.path.isfile(path):
            continue
        try:
            print(f'{name}: faded' if fade_file(path) else f'{name}: empty')
        except Exception as exc:
            print(f'{name}: {exc}')


if __name__ == '__main__':
    try:
        main()
    finally:
        try:
            input('\nPress Enter to exit...')
        except EOFError:
            pass
