#!/usr/bin/env python3
"""Trim leading and trailing silence from audio files dragged onto this script."""

import os
import shutil
import subprocess
import sys
import tempfile

import numpy as np
import soundfile as sf

BLOCK = 0.01
THRESHOLD_DB = -50.0
MARGIN = 0.05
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


def trim(path):
    x, sr = read_audio(path)
    start, end = silence_bounds(x, sr)
    stem, ext = os.path.splitext(path)
    ext = ext.lower()
    out = f'{stem}_trimmed{ext if ext in WRITABLE else ".wav"}'
    sf.write(out, x[start:end], sr, subtype=sf.info(path).subtype if ext in WRITABLE else None)
    print(f'{os.path.basename(path)}: {len(x) / sr:.2f}s -> {len(x[start:end]) / sr:.2f}s  ({out})')


def main():
    paths = sys.argv[1:]
    if not paths:
        try:
            paths = [input('Drag an audio file here and press Enter: ').strip().strip('"')]
        except EOFError:
            return
    for path in filter(None, paths):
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
