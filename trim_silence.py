#!/usr/bin/env python3
"""Trim leading and trailing silence from audio files dragged onto this script."""
# Several files are treated as stems of one song: the trim points come from their
# summed mix, so every stem gets the same cut and they all end up the same length.

import os
import shutil
import subprocess
import sys
import tempfile

import numpy as np
import soundfile as sf
from send2trash import send2trash

BLOCK = 0.01
THRESHOLD_DB = -50.0
MARGIN = 0.05
FADE = 0.01
WRITABLE = {'.wav', '.flac', '.ogg', '.aif', '.aiff'}


def read_audio(path):
    try:
        return sf.read(path, always_2d=True, dtype='float32')
    except Exception:
        if not shutil.which('ffmpeg'):
            raise RuntimeError('cannot decode this format without ffmpeg on PATH')
        tmp = tempfile.NamedTemporaryFile(suffix='.wav', delete=False)
        tmp.close()
        subprocess.run(['ffmpeg', '-v', 'error', '-y', '-i', path, tmp.name], check=True)
        try:
            return sf.read(tmp.name, always_2d=True, dtype='float32')
        finally:
            os.remove(tmp.name)


def silence_bounds(x, sr):
    size = max(1, int(sr * BLOCK))
    if len(x) < size:
        return 0, len(x)
    blocks = np.abs(x[:len(x) - len(x) % size]).reshape(-1, size, x.shape[1]).max(axis=(1, 2))
    loud = np.flatnonzero(blocks > 10 ** (THRESHOLD_DB / 20))
    if not loud.size:
        return 0, len(x)
    margin = int(sr * MARGIN)
    return max(0, loud[0] * size - margin), min(len(x), (loud[-1] + 1) * size + margin)


def fade_edges(y, sr, start, end, total):
    n = min(int(sr * FADE), len(y) // 2)
    if not n:
        return y
    ramp = (0.5 - 0.5 * np.cos(np.pi * np.arange(n) / n))[:, None]
    if start:
        y[:n] *= ramp
    if end < total:
        y[-n:] *= ramp[::-1]
    return y


def write_audio(path, y, sr):
    ext = os.path.splitext(path)[1].lower()
    mode = os.stat(path).st_mode
    tmp = tempfile.NamedTemporaryFile(dir=os.path.dirname(os.path.abspath(path)), suffix=ext, delete=False)
    tmp.close()
    try:
        if ext in WRITABLE:
            sf.write(tmp.name, y, sr, subtype=sf.info(path).subtype)
        else:
            raw = tempfile.NamedTemporaryFile(suffix='.wav', delete=False)
            raw.close()
            try:
                sf.write(raw.name, y, sr)
                subprocess.run(['ffmpeg', '-v', 'error', '-y', '-i', raw.name, tmp.name], check=True)
            finally:
                os.remove(raw.name)
        send2trash(path)
        os.chmod(tmp.name, mode)
        os.replace(tmp.name, path)
    finally:
        if os.path.exists(tmp.name):
            os.remove(tmp.name)


def trim(path):
    x, sr = read_audio(path)
    start, end = silence_bounds(x, sr)
    if start == 0 and end == len(x):
        print(f'{os.path.basename(path)}: no silence to trim')
        return
    y = fade_edges(x[start:end].copy(), sr, start, end, len(x))
    write_audio(path, y, sr)
    print(f'{os.path.basename(path)}: {len(x) / sr:.2f}s -> {len(y) / sr:.2f}s')


def trim_stems(paths):
    stems = [read_audio(path) for path in paths]
    sr = stems[0][1]
    if any(rate != sr for _, rate in stems):
        raise RuntimeError('stems must share a sample rate')
    mix = np.zeros((max(len(x) for x, _ in stems), stems[0][0].shape[1]), dtype='float32')
    for x, _ in stems:
        mix[:len(x)] += x
    start, end = silence_bounds(mix, sr)
    end = min(end, *(len(x) for x, _ in stems))
    for path, (x, _) in zip(paths, stems):
        if start == 0 and end == len(x):
            print(f'{os.path.basename(path)}: no silence to trim')
            continue
        y = fade_edges(x[start:end].copy(), sr, start, end, len(x))
        write_audio(path, y, sr)
        print(f'{os.path.basename(path)}: {len(x) / sr:.2f}s -> {len(y) / sr:.2f}s')


def main():
    paths = sys.argv[1:]
    if not paths:
        try:
            paths = [input('Drag an audio file here and press Enter: ').strip().strip('"')]
        except EOFError:
            return
    paths = list(filter(None, paths))
    try:
        if len(paths) > 1:
            trim_stems(paths)
            return
    except Exception as exc:
        print(f'Error: {exc}')
        return
    for path in paths:
        try:
            trim(path)
        except Exception as exc:
            print(f'{os.path.basename(path)}: {exc}')


if __name__ == '__main__':
    try:
        main()
    except Exception as exc:
        print(f'Error: {exc}')
    finally:
        try:
            input('\nPress Enter to exit...')
        except EOFError:
            pass
