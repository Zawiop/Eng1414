#!/usr/bin/env python3
"""
Evens out the loudness of every voice line and number on the SD card.

Run:  python3 tools/normalize_voice.py [folder ...]     (default: sd_card/voice and /num)

Each file is brought to the same speech loudness (TARGET_DB, measured on the
spoken parts only, not the silence). Loud spikes that would otherwise clip are
rounded off by a soft limiter instead of holding the whole line back, so the
quiet recordings come up to match the rest. Files are rewritten in place as
16-bit mono WAV at their own sample rate.
"""
import array
import glob
import math
import os
import sys
import wave

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # repo root
TARGET_DB = -16.0   # speech loudness, dBFS
CEILING = 0.93      # highest sample after limiting (about -0.6 dBFS)
KNEE = 0.6          # the limiter starts rounding peaks off above this


def loudness(samples, rate):
    """RMS of the spoken parts (10 ms windows above 10% of the loudest)."""
    win = rate // 100
    rms = [math.sqrt(sum(x * x for x in samples[i:i + win]) / win)
           for i in range(0, len(samples) - win, win)]
    if not rms or max(rms) == 0:
        return 0.0
    loud = [r for r in rms if r > max(rms) * 0.1]
    return math.sqrt(sum(r * r for r in loud) / len(loud))


def limit(x):
    a = abs(x)
    if a <= KNEE:
        return x
    room = CEILING - KNEE
    return math.copysign(KNEE + room * math.tanh((a - KNEE) / room), x)


def normalize(path):
    with wave.open(path) as w:
        rate, ch, width = w.getframerate(), w.getnchannels(), w.getsampwidth()
        a = array.array("h")
        a.frombytes(w.readframes(w.getnframes()))
    if ch != 1 or width != 2:
        print(f"  skipped {path}: not 16-bit mono")
        return
    src = [x / 32768 for x in a]
    target = 10 ** (TARGET_DB / 20)
    gain = target / max(1e-9, loudness(src, rate))
    for _ in range(4):  # the limiter takes a little off, so nudge the gain until it lands
        out = [limit(x * gain) for x in src]
        got = loudness(out, rate)
        if got == 0 or abs(20 * math.log10(got / target)) < 0.2:
            break
        gain *= target / got
    before = 20 * math.log10(max(1e-9, loudness(src, rate)))
    after = 20 * math.log10(max(1e-9, loudness(out, rate)))
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(array.array("h", [int(round(x * 32767)) for x in out]).tobytes())
    print(f"  {os.path.relpath(path, HERE):34s} {before:6.1f} -> {after:6.1f} dBFS")


def main():
    folders = sys.argv[1:] or [os.path.join(HERE, "sd_card", "voice"),
                               os.path.join(HERE, "sd_card", "num")]
    for folder in folders:
        for path in sorted(glob.glob(os.path.join(folder, "*.wav"))):
            normalize(path)


if __name__ == "__main__":
    main()
