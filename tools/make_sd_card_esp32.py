#!/usr/bin/env python3
"""
Builds the SD card for the ESP32 version of DJ Bop-It.

Run on a Mac:   python3 tools/make_sd_card_esp32.py [path/to/DJ_ Song_Catalog]
Output:         sd_card/  -> copy everything INSIDE it to the root of a
                FAT32 micro SD card (music/, voice/, num/, sfx/).

Everything is converted to 16-bit mono 22,050 Hz WAV, the one format the
ESP32 sketch reads. That keeps the SD card reads light enough to play all four
stems of a song plus a voice line plus a sound effect at the same time.

  music/song01/drums.wav bass.wav music.wav vocals.wav   (one folder per song)
  voice/<name>.wav     voice lines, made with the Mac's `say` (replace with
                       recordings of the same name, converted with
                       `afconvert -f WAVE -d LEI16@22050 -c 1 --mix in.m4a out.wav`)
  num/<n>.wav          number pieces for the score readout: 0-19, 20..90, 100
  sfx/<name>.wav       synthesized air horn, scratches, etc.

Songs: each SongN folder must hold four files whose names contain [bass],
[drums], [music] and [vocals]. Folders whose files are identical to an
earlier song are skipped.
"""
import hashlib
import math
import os
import random
import shutil
import struct
import subprocess
import sys
import wave

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # repo root
OUT = os.path.join(HERE, "sd_card")
SONGS_IN = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "Songs_src", "DJ_ Song_Catalog")
RATE = 22050
VOICE = None  # e.g. "Samantha"; None = system default. `say -v ?` lists them.
STEMS = ["drums", "bass", "music", "vocals"]  # order matters: matches the sketch

# File names here must match the tables in DJBopIt_ESP32.ino.
VOICE_LINES = {
    "drums": "Drums!",
    "echo": "Echo!",
    "clap": "Clap!",
    "next_track": "Next track!",
    "flip_it": "Flip it!",
    "spin_right": "Spin it right!",
    "spin_left": "Spin it left!",
    "volume_up": "Volume up!",
    "volume_down": "Volume down!",
    "tempo_up": "Tempo up!",
    "tempo_down": "Tempo down!",
    "press_to_play": "Press a button to play.",
    "too_slow": "Too slow!",
    "wrong_move": "Wrong move!",
    "your_score": "Your score is",
    "high_score": "New high score!",
    "intro": "D J Bop It! Let's go!",
    "next_one": "Next one:",
    "that_was": "That was",
    "skipping": "Skipping that one. Check its wiring.",
    "test_complete": "Test complete!",
}

NUMBERS = {str(n): w for n, w in enumerate(
    "zero one two three four five six seven eight nine ten eleven twelve thirteen "
    "fourteen fifteen sixteen seventeen eighteen nineteen".split())}
NUMBERS.update({str(n): w for n, w in zip(range(20, 100, 10),
                "twenty thirty forty fifty sixty seventy eighty ninety".split())})
NUMBERS["100"] = "one hundred"


# ------------------------------- Output --------------------------------

def save(samples, path):
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(RATE)
        w.writeframes(b"".join(struct.pack("<h", int(max(-1.0, min(1.0, s)) * 32767)) for s in samples))


def convert(src, dst):
    subprocess.run(["afconvert", "-f", "WAVE", "-d", f"LEI16@{RATE}", "-c", "1", "--mix", src, dst], check=True)


def say(text, path):
    tmp = path + ".aiff"
    cmd = ["say", "-o", tmp] + (["-v", VOICE] if VOICE else []) + [text]
    subprocess.run(cmd, check=True)
    convert(tmp, path)
    os.remove(tmp)


# ---------------------------- Sound effects -----------------------------

def saw(phase):
    return 2.0 * (phase % 1.0) - 1.0


def normalize(buf, peak=0.9, drive=1.0):
    m = max(abs(v) for v in buf) or 1.0
    k = math.tanh(drive)
    return [math.tanh(drive * v / m) / k * peak for v in buf]


def fade_edges(sig, ms=5):
    n = min(len(sig) // 2, int(RATE * ms / 1000))
    for i in range(n):
        sig[i] *= i / n
        sig[-1 - i] *= i / n
    return sig


def kick(dur=0.35, top=95, bottom=45):
    out, ph = [], 0.0
    for i in range(int(RATE * dur)):
        t = i / RATE
        ph += (bottom + top * math.exp(-t * 35)) / RATE
        out.append(math.sin(2 * math.pi * ph) * math.exp(-t * 7))
    return out


def air_horn():
    """Classic DJ air horn: three short blasts and a long one."""
    rng = random.Random(3)
    out = []
    for dur, on in [(0.09, 1), (0.04, 0), (0.09, 1), (0.04, 0), (0.09, 1), (0.04, 0), (0.45, 1)]:
        n = int(RATE * dur)
        p1 = p2 = p3 = 0.0
        for i in range(n):
            if not on:
                out.append(0.0)
                continue
            t = i / RATE
            f = 466 * (0.93 + 0.07 * min(1.0, t / 0.03))
            p1 += f / RATE
            p2 += f * 1.008 / RATE
            p3 += f * 0.5 / RATE
            x = saw(p1) + saw(p2) + 0.6 * saw(p3) + 0.15 * rng.uniform(-1, 1)
            env = min(1.0, i / (0.004 * RATE)) * min(1.0, (n - i) / (0.015 * RATE))
            out.append(math.tanh(2.5 * x) * env)
    return out


def bass_drop():
    """Deep 808 boom that falls in pitch."""
    rng = random.Random(4)
    out, ph = [], 0.0
    for i in range(int(RATE * 0.9)):
        t = i / RATE
        ph += (38 + 110 * math.exp(-t * 4)) / RATE
        x = math.tanh(2.2 * math.sin(2 * math.pi * ph)) * math.exp(-t * 2.8)
        x += rng.uniform(-1, 1) * math.exp(-t * 150) * 0.6
        out.append(x)
    return out


def whoosh():
    rng = random.Random(5)
    n = int(RATE * 0.35)
    out, y = [], 0.0
    for i in range(n):
        t = i / n
        y += (0.02 + 0.3 * math.sin(math.pi * t)) * (rng.uniform(-1, 1) - y)
        out.append(y * math.sin(math.pi * t) * 2.0)
    out += [math.sin(2 * math.pi * 1800 * i / RATE) * math.exp(-i / RATE * 120) for i in range(int(RATE * 0.05))]
    return out


def scratch(direction):
    rng = random.Random(6)
    src, y = [], 0.0
    for i in range(RATE):
        t = i / RATE
        y += 0.15 * (saw(220 * t) + saw(277 * t) + saw(330 * t) + rng.uniform(-1, 1) - y)
        src.append(y)
    out, pos = [], RATE / 2
    for i in range(int(RATE * 0.45)):
        rate = 3.0 * math.sin(2 * math.pi * 6.5 * i / RATE) + 1.2 * direction
        pos += rate
        out.append(src[int(pos) % RATE] * min(1.0, abs(rate) / 1.5))
    return fade_edges(out)


def riser(up):
    n = int(RATE * 0.5)
    out, ph, y = [], 0.0, 0.0
    for i in range(n):
        t = i / n
        ph += 150 * (12 ** (t if up else 1 - t)) / RATE
        y += 0.3 * (saw(ph) - y)
        out.append(y * ((0.3 + 0.7 * t) if up else (1.0 - 0.7 * t)))
    return fade_edges(out)


def drum_roll(speed_up):
    gaps = [0.16, 0.12, 0.09, 0.07, 0.055, 0.045, 0.04]
    if not speed_up:
        gaps = gaps[::-1]
    out = [0.0] * int(RATE * (sum(gaps) + 0.25))
    tom = kick(0.2, top=160, bottom=110)
    start = 0.0
    for g in gaps + [0]:
        s = int(start * RATE)
        for i, v in enumerate(tom):
            if s + i < len(out):
                out[s + i] += v
        start += g
    return out


def clap():
    """Drum-machine hand clap: three quick noise bursts, then a short band-passed tail."""
    rng = random.Random(7)
    out = [0.0] * int(RATE * 0.35)
    for start, decay, level in [(0.0, 180, 1.0), (0.011, 180, 0.9), (0.022, 180, 0.8), (0.033, 22, 0.7)]:
        s = int(start * RATE)
        for i in range(len(out) - s):
            out[s + i] += rng.uniform(-1, 1) * math.exp(-i / RATE * decay) * level
    # band-pass around 1-2 kHz: high-pass (difference) then a gentle low-pass
    y, prev, res = 0.0, 0.0, []
    for x in out:
        hp = x - prev
        prev = x
        y += 0.35 * (hp - y)
        res.append(y)
    return fade_edges(res)


def drum_fill(dur=0.8):
    """Snare build-up for the Drums button: hits speed up and get louder, then
    stop just before the beat comes back in (DROP_BREAK_MS in the sketch)."""
    rng = random.Random(8)
    out = [0.0] * int(RATE * dur)
    hits, t, gap = [], 0.0, 0.2
    while t < dur - 0.06:
        hits.append(t)
        t += gap
        gap = max(0.035, gap * 0.78)
    for h in hits:
        level = 0.35 + 0.65 * (h / dur) ** 1.3
        s = int(h * RATE)
        ph = 0.0
        for i in range(min(int(RATE * 0.12), len(out) - s)):
            tt = i / RATE
            ph += (190 + 60 * math.exp(-tt * 60)) / RATE
            body = math.sin(2 * math.pi * ph) * math.exp(-tt * 30) * 0.6
            snap = rng.uniform(-1, 1) * math.exp(-tt * 28)
            out[s + i] += (body + snap) * level
    y, prev, res = 0.0, 0.0, []
    for x in out:  # take the boom out so it sits above the song
        res.append(x - 0.7 * prev)
        prev = x
    return fade_edges(res)


def level_up():
    """Rising arpeggio with a shimmer on top: played when the level goes up
    without a Next track (one-song / presentation mode)."""
    out = []
    notes = [523.25, 659.25, 783.99, 1046.5]  # C E G C
    for j, f in enumerate(notes):
        secs = 0.09 if j < 3 else 0.5
        n = int(RATE * secs)
        for i in range(n):
            t = i / RATE
            env = min(1.0, i / (RATE * 0.004)) * ((1 - i / n) ** (1.2 if j < 3 else 2.0))
            x = math.sin(2 * math.pi * f * t) + 0.35 * math.sin(4 * math.pi * f * t) + 0.15 * saw(f * 3 * t)
            if j == 3:
                x += 0.4 * math.sin(2 * math.pi * f * 1.5 * t) * math.sin(2 * math.pi * 6 * t)
            out.append(x * env * 0.5)
    return out


def ding():
    out = []
    for freq, secs in [(1318.5, 0.12), (1975.5, 0.35)]:
        n = int(RATE * secs)
        for i in range(n):
            t = i / RATE
            env = min(1.0, i / (RATE * 0.005)) * (1 - i / n) ** 1.5
            out.append((math.sin(2 * math.pi * freq * t) + 0.3 * math.sin(4 * math.pi * freq * t)) * env * 0.6)
    return out


def buzzer():
    n = int(RATE * 0.6)
    return [(0.5 if math.sin(2 * math.pi * 110 * i / RATE) > 0 else -0.5) * (1 - i / n) ** 1.5
            for i in range(n)]


SFX = {
    "drop": bass_drop, "drum_fill": drum_fill, "flip": whoosh, "clap": clap,
    "spin_right": lambda: scratch(+1), "spin_left": lambda: scratch(-1),
    "volume_up": lambda: riser(True), "volume_down": lambda: riser(False),
    "tempo_up": lambda: drum_roll(True), "tempo_down": lambda: drum_roll(False),
    "ding": ding, "buzzer": buzzer, "level_up": level_up,
}

# Loudness of each effect, 0..1 (0.9 unless listed here). Per-effect volume
# in the game is set in the sketch (COMMAND_SFX_GAIN), so leave these at 0.9
# unless you want to change the files themselves.
SFX_LEVELS = {}


# --------------------------------- Main ---------------------------------

def song_folders():
    def key(name):
        digits = "".join(c for c in name if c.isdigit())
        return int(digits) if digits else 0
    names = sorted((d for d in os.listdir(SONGS_IN) if os.path.isdir(os.path.join(SONGS_IN, d))), key=key)
    seen, result = set(), []
    for name in names:
        folder = os.path.join(SONGS_IN, name)
        files = {}
        for f in os.listdir(folder):
            for stem in STEMS:
                if f"[{stem}]" in f:
                    files[stem] = os.path.join(folder, f)
        if len(files) != len(STEMS):
            print(f"  skipping {name}: needs [bass] [drums] [music] [vocals] files")
            continue
        digest = hashlib.md5(open(files["drums"], "rb").read()).hexdigest()
        if digest in seen:
            print(f"  skipping {name}: same audio as an earlier song")
            continue
        seen.add(digest)
        result.append((name, files))
    return result


def main():
    shutil.rmtree(OUT, ignore_errors=True)
    for d in ("music", "voice", "num", "sfx"):
        os.makedirs(os.path.join(OUT, d))

    print("Songs...")
    for i, (name, files) in enumerate(song_folders(), start=1):
        dest = os.path.join(OUT, "music", f"song{i:02d}")
        os.makedirs(dest)
        for stem, src in files.items():
            convert(src, os.path.join(dest, f"{stem}.wav"))
        print(f"  song{i:02d} <- {name}")

    print("Voice lines...")
    for name, text in VOICE_LINES.items():
        say(text, os.path.join(OUT, "voice", f"{name}.wav"))
    for n, word in NUMBERS.items():
        say(word, os.path.join(OUT, "num", f"{n}.wav"))

    print("Sound effects...")
    for name, make in SFX.items():
        save(normalize(make(), peak=SFX_LEVELS.get(name, 0.9)), os.path.join(OUT, "sfx", f"{name}.wav"))

    print(f"Done. Copy everything inside {OUT} to the root of the SD card.")


if __name__ == "__main__":
    main()
