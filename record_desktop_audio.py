"""Record Windows desktop audio until this window closes, then save a peak-normalized WAV beside this script.

Requires: pip install soundcard soundfile
"""

import ctypes
import os
import signal
import threading
from pathlib import Path

import numpy as np
import soundcard as sc
import soundfile as sf

RATE = 48000
OUTPUT = Path(__file__).resolve().with_name("desktop_audio.wav")
stop = threading.Event()
done = threading.Event()


def record_and_save():
    speaker = sc.default_speaker()
    mic = sc.get_microphone(str(speaker.name), include_loopback=True)
    chunks = []
    with mic.recorder(samplerate=RATE) as recorder:
        while True:
            chunks.append(recorder.record(numframes=RATE // 10))
            if stop.is_set():
                break
    data = np.concatenate(chunks)
    peak = float(np.max(np.abs(data)))
    if peak:
        data /= peak
    sf.write(OUTPUT, data, RATE, format="WAV", subtype="FLOAT")
    print(f"Saved {OUTPUT}")


def main():
    print("Recording desktop audio. Close this window to stop and save.")
    if os.name == "nt":
        handler_type = ctypes.WINFUNCTYPE(ctypes.c_bool, ctypes.c_uint)

        def on_console_event(event):
            stop.set()
            if event in (2, 5, 6):
                done.wait(4.5)
            return True

        handler = handler_type(on_console_event)
        ctypes.windll.kernel32.SetConsoleCtrlHandler(handler, True)
        signal.signal(signal.SIGINT, lambda *_: stop.set())
        signal.signal(signal.SIGBREAK, lambda *_: stop.set())
        signal.signal(signal.SIGTERM, lambda *_: stop.set())
    try:
        record_and_save()
    finally:
        done.set()


if __name__ == "__main__":
    main()
