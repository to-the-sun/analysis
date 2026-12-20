#!/usr/bin/env python3
"""Combine every group of colliding WAV stems beside this script into one mono WAV per
member, summing their samples with no fades. Put the script in a [stems] folder and
double-click it."""

import os
import time

import numpy as np
import soundfile as sf

AUDIO, SAMPLES, SYNTH = range(3)


def stem_parts(name):
    name = name.rsplit('\\', 1)[-1]
    number = at = 0
    while at < len(name) and '0' <= name[at] <= '9':
        number = number * 10 + int(name[at])
        at += 1
    if name[at:at + 1] == ' ':
        at += 1
    return number, name[at:]


def kind_mode(name):
    if ' drum samples' in name:
        return SAMPLES
    if name.startswith('VST '):
        return SYNTH
    return AUDIO


def stem_device(name):
    return stem_parts(name)[1].rsplit('.', 1)[0]


def device_base(device):
    space = device.rfind(' ')
    tail = device[space + 1:]
    if space < 0 or not tail or not all('0' <= c <= '9' for c in tail):
        return device
    return device[:space]


def same_audio_device(a, b):
    if a.lower() == b.lower():
        return True
    base_a, base_b = device_base(a), device_base(b)
    return base_a.lower() == b.lower() or a.lower() == base_b.lower() or base_a.lower() == base_b.lower()


# The app's stem collision rule: drum sets with every drum set, VST presets with the
# same sound number, audio takes with the same device input.
def stems_collide(a, b):
    number_a, name_a = stem_parts(a)
    number_b, name_b = stem_parts(b)
    mode = kind_mode(name_a)
    if mode != kind_mode(name_b):
        return False
    if mode == SAMPLES:
        return True
    if number_a != number_b:
        return False
    if mode == SYNTH:
        return True
    return same_audio_device(stem_device(name_a), stem_device(name_b))


def is_wav(name):
    return name.lower().endswith('.wav')


def load_audio(path):
    try:
        data, rate = sf.read(path, dtype='float32', always_2d=True)
    except (sf.SoundFileError, OSError, RuntimeError):
        return None
    return (data, rate) if rate else None


def to_mono(data):
    mono = data[:, 0].copy()
    for channel in range(1, data.shape[1]):
        mono += data[:, channel]
    mono /= np.float32(data.shape[1])
    return mono


def write_wav(path, samples, rate):
    try:
        sf.write(path, samples, rate, subtype='PCM_16', format='WAV')
        return True
    except (sf.SoundFileError, OSError, RuntimeError):
        return False


def retry(action):
    for _ in range(20):
        try:
            action()
            return True
        except PermissionError:
            time.sleep(0.01)
        except OSError:
            return False
    return False


def shorter_name(a, b):
    return len(a) < len(b) if len(a) != len(b) else a.lower() < b.lower()


def combine_group(folder, files, group):
    target = 0
    for i in range(1, len(group)):
        if shorter_name(files[group[i]], files[group[target]]):
            target = i

    target_path = os.path.join(folder, files[group[target]])
    target_name = files[group[target]]
    loaded = load_audio(target_path)
    if loaded is None:
        print(f'{target_name}: could not read; skipped')
        return
    data, rate = loaded
    mix = to_mono(data)

    joined = [False] * len(group)
    joined[target] = True
    joined_count = 1
    for i in range(len(group)):
        if i == target:
            continue
        name = files[group[i]]
        loaded = load_audio(os.path.join(folder, name))
        if loaded is None:
            print(f'{name}: could not read; kept apart')
            continue
        old, file_rate = loaded
        if file_rate != rate:
            print(f'{name}: different sample rate; kept apart')
            continue
        mono = to_mono(old)
        if len(mono) > len(mix):
            mix = np.concatenate((mix, np.zeros(len(mono) - len(mix), dtype=np.float32)))
        mix[:len(mono)] += mono
        joined[i] = True
        joined_count += 1

    if joined_count > 1:
        temp = target_path + '.tmp'
        if write_wav(temp, mix, rate) and retry(lambda: os.replace(temp, target_path)):
            print(f'{target_name} <- {joined_count} combined stems')
            for i in range(len(group)):
                if i == target or not joined[i]:
                    continue
                name = files[group[i]]
                if not retry(lambda: os.remove(os.path.join(folder, name))):
                    print(f'{name}: could not delete')
        else:
            try:
                os.remove(temp)
            except OSError:
                pass
            print(f'{target_name}: could not write; group unchanged')


def main():
    folder = os.path.dirname(os.path.abspath(__file__)) + os.sep
    files = sorted((name for name in os.listdir(folder)
                    if is_wav(name) and os.path.isfile(os.path.join(folder, name))), key=str.lower)

    done = [False] * len(files)
    for i in range(len(files)):
        if done[i]:
            continue
        group = []
        for j in range(len(files)):
            if not done[j] and stems_collide(files[i], files[j]):
                done[j] = True
                group.append(j)
        if len(group) > 1:
            combine_group(folder, files, group)

    print('\nPress Enter to exit...', flush=True)
    try:
        input()
    except EOFError:
        pass


if __name__ == '__main__':
    main()
