#!/usr/bin/env python3
"""
Plays the ESP32 version of DJ Bop-It through the laptop's speakers.

1. In DJBopIt_ESP32.ino set  #define LAPTOP_AUDIO 1  and upload.
2. Close the Arduino Serial Monitor (only one program can use the port).
3. Run:   python3 tools/laptop_audio_esp32.py
   or:    python3 tools/laptop_audio_esp32.py /dev/cu.usbserial-XXXX   to pick the port
   add    --presentation   (or -p) to start in presentation mode

Presentation mode: press P while it's running to switch it on or off (it
takes effect from the next game). The game then plays only the instrumental
of "One More Time" from Downloads, in full 44.1 kHz quality, and never calls
"Next track!": it levels up every 10 moves on its own instead. Works with the
normal sketch, no re-upload needed (it just tells the ESP32 there is 1 song).

The ESP32 runs the game and reads every control; this script plays the sound.
It mixes the four stems of each song from sd_card/ exactly like the
ESP32 does: volume and tempo sliders, vocals switch, echo, drop and next
track. The ESP32 sends:
  @A <type> <id> <gain> <path>   a sound command (types match AudioCmdType in the sketch)
  @C <volume> <rate> <vocals>    the live slider / switch positions
and this script answers:
  @N <songs>                     how many songs there are (sent when the ESP32 starts)
  @V <id> / @S <id>              a voice line / sound effect finished
Every other line from the ESP32 (the game log) is printed as-is. Ctrl+C to quit.

Only uses the Python standard library and macOS's own audio, no installs.
"""
import array
import ctypes
import fcntl
import glob
import math
import os
import queue
import select
import struct
import subprocess
import sys
import termios
import threading
import time
import tty
import wave

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # repo root
SD_DIR = os.path.join(HERE, "sd_card")
RATE = 44100  # laptop output rate; the SD card files (22,050 Hz) are resampled on the fly
BLOCK = 2048  # samples per audio buffer (~46 ms)

# Presentation song: one track, split into a low part (kick + bass, so the
# Drums button can still cut the beat) and everything else.
PRESENTATION_SRC = os.path.expanduser("~/Downloads/DAFT PUNK - ONE MORE TIME (INSTRUMENTAL VERSION).mp3")
PRESENTATION_DIR = os.path.join(HERE, "presentation_song")
PRESENTATION_NAME = "One More Time (instrumental)"
PRESENTATION_SPLIT_HZ = 150

# Mixer settings: keep these the same as in the sketch.
MUSIC_GAIN = 1.0
VOICE_GAIN = 1.6
SFX_GAIN = 0.8
VOICE_DUCK = 0.35
OUTPUT_GAIN = 0.8
LIMIT_KNEE = 22000
PRESENTATION_GAIN = 1.5  # the presentation song is made with headroom; bring it up to match
DROP_BREAK_MS = 800
DROP_BREAK_MUSIC = 0.45
ECHO_CAPTURE_MS = 400
ECHO_MS = 2200
ECHO_DELAY_S = 0.375
ECHO_FEEDBACK = 0.65
ECHO_WET = 1.0
ECHO_DRY = 0.04
ECHO_THIN = 0.17
TRANSITION_OUT_MS = 700
TRANSITION_IN_MS = 1200
TRANSITION_BRAKE = 0.5

# AudioCmdType values from the sketch.
VOICE, SFX, START_SONG, NEXT_SONG, STOP_MUSIC, DROP, ECHO, DUCK = range(8)
STEMS = ["drums", "bass", "music", "vocals"]


def per_sample(c):
    """The sketch's smoothing amounts are per sample at 22,050 Hz; same speed at RATE."""
    return 1.0 - (1.0 - c) ** (22050 / RATE)


SMOOTH_DUCK = per_sample(0.002)
SMOOTH_STEM = per_sample(0.004)
SMOOTH_ECHO_DRY = per_sample(0.0006)
ECHO_THIN_K = per_sample(ECHO_THIN)


# ------------------------------- Files ---------------------------------

_cache = {}


def read_wav(full):
    """(samples, sample rate) of a 16-bit mono WAV, or (None, 0)."""
    try:
        with wave.open(full) as w:
            data = array.array("h")
            data.frombytes(w.readframes(w.getnframes()))
            return data, w.getframerate()
    except (FileNotFoundError, wave.Error):
        print(f"  [missing file: {full}]")
        return None, 0


def load_wav(path):
    """(samples, step) for a file on the SD card (cached), or (None, 0).
    step = how far to move through the file per output sample."""
    if path in _cache:
        return _cache[path]
    data, rate = read_wav(os.path.join(SD_DIR, path.lstrip("/")))
    result = (data, rate / RATE if data else 0)
    if not path.startswith("/music/"):  # songs are big, don't keep them all
        _cache[path] = result
    return result


def count_songs():
    n = 0
    while os.path.exists(os.path.join(SD_DIR, "music", f"song{n + 1:02d}", "drums.wav")):
        n += 1
    return n


# ------------------------- Presentation song ---------------------------

def _rms(samples, every=37):
    picked = samples[::every]
    return math.sqrt(sum(x * x for x in picked) / max(1, len(picked)))


def prepare_presentation():
    """Makes presentation_song/bass.wav + music.wav from the mp3 (once)."""
    bass_path = os.path.join(PRESENTATION_DIR, "bass.wav")
    music_path = os.path.join(PRESENTATION_DIR, "music.wav")
    if not os.path.exists(PRESENTATION_SRC):
        if os.path.exists(music_path):
            return True
        print(f"  [presentation song not found: {PRESENTATION_SRC}]")
        return False
    if os.path.exists(music_path) and os.path.getmtime(music_path) > os.path.getmtime(PRESENTATION_SRC):
        return True

    print("Preparing the presentation song (one time only, about 20 seconds)...")
    os.makedirs(PRESENTATION_DIR, exist_ok=True)
    full = os.path.join(PRESENTATION_DIR, "full.wav")
    subprocess.run(["afconvert", "-f", "WAVE", "-d", f"LEI16@{RATE}", "-c", "1", "--mix",
                    PRESENTATION_SRC, full], check=True)
    x, _ = read_wav(full)
    os.remove(full)

    # Same loudness as the game's other songs (their four stems played together).
    ref = None
    stems = [read_wav(os.path.join(SD_DIR, "music", "song01", f"{s}.wav"))[0] for s in STEMS]
    if all(stems):
        n = min(len(s) for s in stems)
        mid = n // 4
        part = [sum(s[i] for s in stems) for i in range(mid, min(n, mid + 60 * 22050), 7)]
        ref = _rms(part, 1)
    gain = (ref / _rms(x)) if ref else 1.0

    # Split at PRESENTATION_SPLIT_HZ: low = kick + bass, high = everything else.
    a = 1.0 - math.exp(-2 * math.pi * PRESENTATION_SPLIT_HZ / RATE)
    lo = array.array("f", bytes(4 * len(x)))
    hi = array.array("f", bytes(4 * len(x)))
    l1 = l2 = 0.0
    for i, v in enumerate(x):
        l1 += a * (v - l1)
        l2 += a * (l1 - l2)
        lo[i] = l2
        hi[i] = v - l2
    # No clipping: the split halves can peak higher than the song itself.
    peak = max(max(abs(v) for v in hi), max(abs(v) for v in lo)) or 1
    gain = min(gain, 32000 / peak)
    low = array.array("h", [int(v * gain) for v in lo])
    high = array.array("h", [int(v * gain) for v in hi])
    for path, data in ((bass_path, low), (music_path, high)):
        with wave.open(path, "wb") as w:
            w.setnchannels(1)
            w.setsampwidth(2)
            w.setframerate(RATE)
            w.writeframes(data.tobytes())
    print(f"  done ({len(x) / RATE / 60:.1f} min, level {20 * math.log10(gain):+.1f} dB)")
    return True


_presentation_stems = None


def presentation_stems():
    global _presentation_stems
    if _presentation_stems is None:
        bass, rate = read_wav(os.path.join(PRESENTATION_DIR, "bass.wav"))
        music, _ = read_wav(os.path.join(PRESENTATION_DIR, "music.wav"))
        if bass and music:
            _presentation_stems = ([None, bass, music, None], rate / RATE)
    return _presentation_stems


# -------------------------------- Mixer --------------------------------

class Mixer:
    """Same mixing as the ESP32's audio task, in Python."""

    def __init__(self, song_count, send):
        self.song_count = song_count
        self.presentation = False  # play only the presentation song
        self.send = send  # callback: send a line back to the ESP32
        self.commands = queue.SimpleQueue()
        self.volume, self.rate, self.vocals = 1.0, 1.0, True
        self.song = 0
        self.stems = None
        self.stem_step = 1.0
        self.song_gain = 1.0
        self.pos = 0.0
        self.stem_gain = [1.0] * 4
        self.voice = self.sfx = None  # [samples, position, id, gain, step]
        self.duck = 1.0
        self.duck_hold = False  # music dipped ahead of a voice line
        self.break_left = 0
        self.echo_buf = [0.0] * int(ECHO_DELAY_S * RATE)
        self.echo_pos = 0
        self.echo_cap = ECHO_CAPTURE_MS * RATE // 1000
        self.echo_total = ECHO_MS * RATE // 1000
        self.echo_t = self.echo_total
        self.echo_send = 0.0
        self.echo_dry = 1.0
        self.echo_low = 0.0
        # Song transition: the old song slows + echoes out, the new one fades in.
        self.trans_total = TRANSITION_OUT_MS * RATE // 1000
        self.trans_left = 0
        self.pending_song = 0
        self.trans_dry = 1.0
        self.song_fade = 1.0
        self.fade_step = 1000.0 / (TRANSITION_IN_MS * RATE)

    # ---- commands (called from the serial thread, applied in the audio thread) ----

    def command(self, kind, ident, gain, path):
        self.commands.put((kind, ident, gain, path))

    def _apply(self, kind, ident, gain, path):
        if kind == VOICE:
            if self.voice:
                self.send(f"@V {self.voice[2]}")  # the old clip is cut off
            self.duck_hold = False  # the voice line keeps the music down from here
            data, step = load_wav(path)
            self.voice = [data, 0.0, ident, 1.0, step] if data else None
            print(f"  [voice {ident}: {path}{'' if data else '  <- FAILED TO LOAD'}]")
            if not data:
                self.send(f"@V {ident}")
        elif kind == SFX:
            if self.sfx:
                self.send(f"@S {self.sfx[2]}")
            data, step = load_wav(path)
            self.sfx = [data, 0.0, ident, gain, step] if data else None
            if not data:
                self.send(f"@S {ident}")
        elif kind == START_SONG:
            self._start_song(ident)
        elif kind == NEXT_SONG:
            if self.song_count and self.stems:
                self.pending_song = self.song % self.song_count + 1  # echo the old song out first
                self.trans_left = self.trans_total
                self.echo_t = self.echo_total
            else:
                self._next_song()
        elif kind == STOP_MUSIC:
            self.stems, self.song, self.trans_left = None, 0, 0
            self.duck_hold = False
        elif kind == DUCK:
            self.duck_hold = True
        elif kind == DROP:
            self.break_left = DROP_BREAK_MS * RATE // 1000
            self._apply(SFX, 0, 1.0, "/sfx/drum_fill.wav")  # snare build-up over the gap
        elif kind == ECHO:
            self.echo_t = 0

    def _start_song(self, n, fade_in=False):
        self.trans_left = 0
        if self.presentation and presentation_stems():
            stems, step = presentation_stems()
            name = PRESENTATION_NAME
            self.song_gain = PRESENTATION_GAIN
        else:
            loaded = [load_wav(f"/music/song{n:02d}/{s}.wav") for s in STEMS]
            stems, step = [d for d, _ in loaded], loaded[0][1]
            name = f"song {n}"
            self.song_gain = 1.0
            if not all(stems):
                self.stems, self.song = None, 0
                return
        self.stems, self.stem_step, self.song, self.pos = stems, step, n, 0.0
        self.stem_gain = [1.0] * 4
        self.break_left = 0
        self.echo_t, self.echo_send, self.echo_dry = self.echo_total, 0.0, 1.0
        if not fade_in:
            self.echo_buf = [0.0] * len(self.echo_buf)
        self.trans_dry = 1.0
        self.song_fade = 0.0 if fade_in else 1.0
        print(f"  [now playing {name}]")

    def _next_song(self, fade_in=False):
        if self.song_count:
            self._start_song(self.song % self.song_count + 1, fade_in)

    # ---- audio (called from the audio thread) ----

    def render(self, n):
        while not self.commands.empty():
            self._apply(*self.commands.get())

        out = array.array("h", bytes(2 * n))
        in_break = self.break_left > 0
        rest = DROP_BREAK_MUSIC if in_break else 1.0
        target = [0.0 if in_break else 1.0, 0.0 if in_break else 1.0, rest, rest if self.vocals else 0.0]
        duck_target = VOICE_DUCK if (self.voice or self.duck_hold) else 1.0
        trans_out = self.trans_left > 0
        progress = 1.0 - self.trans_left / self.trans_total if trans_out else 0.0
        trans_dry_target = 1.0 - progress if trans_out else 1.0
        stems, pos = self.stems, self.pos
        live = [s for s in range(4) if stems and stems[s] is not None]
        rate = self.rate * (1.0 - (1.0 - TRANSITION_BRAKE) * progress) * self.stem_step
        gain = self.stem_gain
        echo_buf, echo_pos, echo_len = self.echo_buf, self.echo_pos, len(self.echo_buf)
        voice, sfx = self.voice, self.sfx
        music_level = MUSIC_GAIN * self.volume * self.song_gain
        song_ended = False
        length = len(stems[live[0]]) - 1 if live else 0

        for i in range(n):
            mix = 0.0
            if live and not song_ended:
                self.duck += (duck_target - self.duck) * SMOOTH_DUCK
                k = int(pos)
                if k >= length:
                    song_ended = True
                else:
                    frac = pos - k
                    music = 0.0
                    for s in live:
                        gain[s] += (target[s] - gain[s]) * SMOOTH_STEM
                        a = stems[s][k]
                        music += (a + (stems[s][k + 1] - a) * frac) * gain[s]
                    if self.song_fade < 1.0:
                        self.song_fade = min(1.0, self.song_fade + self.fade_step)
                    self.trans_dry += (trans_dry_target - self.trans_dry) * SMOOTH_DUCK
                    music *= music_level * self.duck * self.song_fade

                    # Echo out: grab a moment, drop the song, let the repeats ring.
                    t = self.echo_t
                    capturing = t < self.echo_cap
                    echoing_out = self.echo_cap <= t < self.echo_total
                    if t < self.echo_total:
                        self.echo_t = t + 1
                    self.echo_send += ((1.0 if capturing else 0.0) - self.echo_send) * SMOOTH_DUCK
                    self.echo_dry += ((ECHO_DRY if echoing_out else 1.0) - self.echo_dry) * SMOOTH_ECHO_DRY
                    repeat = echo_buf[echo_pos]
                    self.echo_low += (music - self.echo_low) * ECHO_THIN_K
                    thin = music - self.echo_low if ECHO_THIN > 0 else music
                    echo_buf[echo_pos] = thin * (1.0 if trans_out else self.echo_send) + repeat * ECHO_FEEDBACK
                    echo_pos = (echo_pos + 1) % echo_len
                    mix += music * self.echo_dry * self.trans_dry + repeat * ECHO_WET
                    pos += rate

            if voice:
                data, p = voice[0], voice[1]
                k = int(p)
                if k < len(data) - 1:
                    a = data[k]
                    mix += (a + (data[k + 1] - a) * (p - k)) * VOICE_GAIN
                    voice[1] = p + voice[4]
                else:
                    self.send(f"@V {voice[2]}")
                    voice = self.voice = None
            if sfx:
                data, p = sfx[0], sfx[1]
                k = int(p)
                if k < len(data) - 1:
                    a = data[k]
                    mix += (a + (data[k + 1] - a) * (p - k)) * SFX_GAIN * sfx[3]
                    sfx[1] = p + sfx[4]
                else:
                    self.send(f"@S {sfx[2]}")
                    sfx = self.sfx = None

            v = mix * OUTPUT_GAIN
            if v > LIMIT_KNEE or v < -LIMIT_KNEE:  # soft limiter, same as the sketch
                m = LIMIT_KNEE + (32767 - LIMIT_KNEE) * math.tanh((abs(v) - LIMIT_KNEE) / (32767 - LIMIT_KNEE))
                v = m if v > 0 else -m
            out[i] = int(v)

        self.pos, self.echo_pos = pos, echo_pos
        if self.break_left:
            if self.break_left <= n:
                self.break_left = 0
                self._apply(SFX, 0, 1.0, "/sfx/drop.wav")  # drums + bass come back with a boom
            else:
                self.break_left -= n
        if self.trans_left:  # Next track: once the old song has echoed out, bring in the new one
            if self.trans_left <= n or song_ended:
                self._start_song(self.pending_song, fade_in=True)
            else:
                self.trans_left -= n
        elif song_ended:
            self._next_song(fade_in=True)
        return out.tobytes()


# ----------------------------- macOS audio -----------------------------

AT = ctypes.CDLL("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox")


class ASBD(ctypes.Structure):
    _fields_ = [("mSampleRate", ctypes.c_double), ("mFormatID", ctypes.c_uint32),
                ("mFormatFlags", ctypes.c_uint32), ("mBytesPerPacket", ctypes.c_uint32),
                ("mFramesPerPacket", ctypes.c_uint32), ("mBytesPerFrame", ctypes.c_uint32),
                ("mChannelsPerFrame", ctypes.c_uint32), ("mBitsPerChannel", ctypes.c_uint32),
                ("mReserved", ctypes.c_uint32)]


class AQBuffer(ctypes.Structure):
    _fields_ = [("mAudioDataBytesCapacity", ctypes.c_uint32), ("mAudioData", ctypes.c_void_p),
                ("mAudioDataByteSize", ctypes.c_uint32), ("mUserData", ctypes.c_void_p),
                ("mPacketDescriptionCapacity", ctypes.c_uint32), ("mPacketDescriptions", ctypes.c_void_p),
                ("mPacketDescriptionCount", ctypes.c_uint32)]


CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(AQBuffer))
AT.AudioQueueNewOutput.argtypes = [ctypes.POINTER(ASBD), CALLBACK, ctypes.c_void_p, ctypes.c_void_p,
                                   ctypes.c_void_p, ctypes.c_uint32, ctypes.POINTER(ctypes.c_void_p)]
AT.AudioQueueAllocateBuffer.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.POINTER(ctypes.POINTER(AQBuffer))]
AT.AudioQueueEnqueueBuffer.argtypes = [ctypes.c_void_p, ctypes.POINTER(AQBuffer), ctypes.c_uint32, ctypes.c_void_p]
AT.AudioQueueStart.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
AT.AudioQueueStop.argtypes = [ctypes.c_void_p, ctypes.c_bool]


def start_audio(mixer):
    """Streams mixer.render() to the speakers on macOS's audio thread."""
    def fill(_user, aq, buf):
        try:
            data = mixer.render(BLOCK)
        except Exception as e:  # never let an error kill the audio thread silently
            print(f"  [audio error: {e}]")
            data = bytes(2 * BLOCK)
        ctypes.memmove(buf.contents.mAudioData, data, len(data))
        buf.contents.mAudioDataByteSize = len(data)
        AT.AudioQueueEnqueueBuffer(aq, buf, 0, None)

    callback = CALLBACK(fill)
    fmt = ASBD(float(RATE), 0x6C70636D, 0xC, 2, 1, 2, 1, 16, 0)  # 16-bit signed mono PCM
    aq = ctypes.c_void_p()
    if AT.AudioQueueNewOutput(ctypes.byref(fmt), callback, None, None, None, 0, ctypes.byref(aq)):
        sys.exit("Couldn't open the Mac's audio output.")
    for _ in range(3):
        buf = ctypes.POINTER(AQBuffer)()
        AT.AudioQueueAllocateBuffer(aq, BLOCK * 2, ctypes.byref(buf))
        fill(None, aq, buf)
    AT.AudioQueueStart(aq, None)
    return aq, callback  # keep the callback alive


# -------------------------------- Serial -------------------------------

def find_port():
    ports = []
    for pattern in ("/dev/cu.usbserial*", "/dev/cu.usbmodem*", "/dev/cu.wchusbserial*", "/dev/cu.SLAB*"):
        ports += glob.glob(pattern)
    if not ports:
        sys.exit("No ESP32 found. Plug it in (and check the USB cable carries data).")
    if len(ports) > 1:
        print(f"Several ports found, using {ports[0]}. Others: {', '.join(ports[1:])}")
    return ports[0]


def open_serial(port):
    fd = os.open(port, os.O_RDWR | os.O_NOCTTY)
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0
    attrs[1] = 0
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0
    attrs[4] = attrs[5] = termios.B115200
    attrs[6][termios.VMIN] = 1
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    return fd


def reset_board(fd):
    """Restart the ESP32 the way the Arduino IDE does: pulse EN low through RTS
    (with DTR off so it boots normally)."""
    def lines(op, mask):
        fcntl.ioctl(fd, op, struct.pack("I", mask))
    try:
        lines(termios.TIOCMBIC, termios.TIOCM_DTR)  # DTR off: GPIO0 high, normal boot
        lines(termios.TIOCMBIS, termios.TIOCM_RTS)  # RTS on: EN low, chip held in reset
        time.sleep(0.1)
        lines(termios.TIOCMBIC, termios.TIOCM_RTS)  # release: it starts up
    except OSError:
        print("  [couldn't restart the ESP32 automatically: press its EN button]")


def main():
    if not os.path.isdir(SD_DIR):
        sys.exit(f"Can't find {SD_DIR}. Run make_sd_card_esp32.py first.")
    args = [a for a in sys.argv[1:] if not a.startswith("-")]
    flags = [a for a in sys.argv[1:] if a.startswith("-")]
    port = args[0] if args else find_port()
    try:
        fd = open_serial(port)
    except OSError as e:
        sys.exit(f"Couldn't open {port}: {e}\nIs the Arduino Serial Monitor still open? Close it and retry.")

    write_lock = threading.Lock()

    def send(line):
        with write_lock:
            os.write(fd, (line + "\n").encode())

    songs = count_songs()
    have_presentation = prepare_presentation()
    if have_presentation:
        presentation_stems()  # load it now so starting the game doesn't stutter
    mixer = Mixer(songs, send)

    def set_presentation(on):
        mixer.presentation = on and have_presentation
        mixer.song_count = 1 if mixer.presentation else songs  # 1 song = no "Next track!"
        send(f"@N {mixer.song_count}")
        if mixer.presentation:
            print(f"\n*** PRESENTATION MODE ON: next game plays {PRESENTATION_NAME}, no Next track ***\n")
        else:
            print(f"\n*** Presentation mode off: next game uses the {songs} game songs ***\n")

    _aq, _keep = start_audio(mixer)
    reset_board(fd)
    print(f"Listening on {port} with {songs} songs. Restarted the ESP32.")
    if have_presentation:
        print("Press P to switch presentation mode on/off. Ctrl+C to quit.\n")
    else:
        print("Ctrl+C to quit.\n")
    if "--presentation" in flags or "-p" in flags:
        set_presentation(True)

    keys = sys.stdin if sys.stdin.isatty() else None
    old_term = None
    if keys:
        old_term = termios.tcgetattr(keys)
        tty.setcbreak(keys)  # single key presses, no Enter needed

    buf = b""
    last_count = 0.0
    try:
        while True:
            # Keep telling the ESP32 how many songs there are; without it, it never starts music.
            if time.time() - last_count > 2:
                send(f"@N {mixer.song_count}")
                last_count = time.time()
            ready, _, _ = select.select([fd] + ([keys] if keys else []), [], [], 0.2)
            if keys in ready and keys:
                key = os.read(keys.fileno(), 32).decode(errors="ignore").lower()
                if "p" in key and have_presentation:
                    set_presentation(not mixer.presentation)
                    last_count = time.time()
            if fd not in ready:
                continue
            buf += os.read(fd, 512)
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                line = raw.decode(errors="replace").replace("\x00", "").strip()
                parts = line.split(maxsplit=4)
                try:
                    if line.startswith("@A") and len(parts) == 5:
                        mixer.command(int(parts[1]), int(parts[2]), float(parts[3]), parts[4])
                        continue
                    if line.startswith("@C") and len(parts) == 4:
                        mixer.volume, mixer.rate, mixer.vocals = float(parts[1]), float(parts[2]), parts[3] == "1"
                        continue
                except ValueError:
                    continue  # a garbled line (e.g. cut off when connecting): skip it
                if "DJ Bop-It ready" in line or "laptop audio" in line.lower():
                    send(f"@N {mixer.song_count}")  # it just started: tell it right away
                    last_count = time.time()
                # Skip our own messages and the boot ROM's unreadable start-up noise.
                if line and not line.startswith("@") and "\ufffd" not in line:
                    print(line)
    except KeyboardInterrupt:
        print("\nBye.")
    finally:
        if old_term:
            termios.tcsetattr(keys, termios.TCSADRAIN, old_term)
        AT.AudioQueueStop(_aq, True)
        os.close(fd)


if __name__ == "__main__":
    main()
