# DJ Bop-It

A Bop-It style game built like a DJ turntable. ENG 1414, Team 5.

The game calls out a command ("Spin it right!", "Volume up!", "Echo!"). You have a few seconds to do it on the controller. Every correct move also changes the music that's playing: the echo button echoes the song out, the tempo slider speeds it up, the drums button cuts the beat and drops it back in. Every 10 moves the game calls "Next track!", which switches the song and makes the time limit shorter. A wrong move or running out of time ends the game and reads out your score.

## Controls

| Control | Command | What it does to the music |
|---|---|---|
| Turntable (rotary encoder) | Spin it right / left | Scratch sound |
| Volume slider | Volume up / down | Music volume |
| Tempo slider | Tempo up / down | Song speed (±12%) |
| Switch | Flip it | Vocals on / off |
| Drums button | Drums | Drums and bass cut out, then drop back in |
| Echo button | Echo | Song echoes out and comes back |
| Clap button | Clap | Clap sound |
| Next track button | Next track (every 10 moves) | Switches song, level up |

Three LEDs show the level, and a 4-digit display shows the score and high score. The high score is saved when the power is off.

## Hardware

- ESP32 Dev Module
- PCF8575 I/O expander (buttons, switch, encoder)
- 2 slide potentiometers, rotary encoder, toggle switch, 4 push buttons
- PCM5102A I2S DAC → aux jack → speaker
- Micro SD card reader
- TM1637 4-digit display, 3 LEDs

| Part | ESP32 pins |
|---|---|
| Volume / tempo slider | GPIO 35 / 34 |
| PCF8575 | SDA 21, SCL 22, INT 4 |
| SD card | CS 5, MOSI 23, CLK 18, MISO 19 |
| DAC | BCK 25, LCK 32, DIN 33, SCK 26 (held low) |
| Display | CLK 16, DIO 17 |
| LEDs | 13, 14, 27 |

PCF8575 pins: P07 Echo, P06 Clap, P05 Next track, P04 Drums, P03 switch, P10/P11 encoder.

## How the code works

The ESP32 uses both of its cores:

- **Core 1, game:** picks commands, reads the controls, checks moves, keeps score, runs the LEDs and display.
- **Core 0, audio engine:** reads each song's 4 stems (drums, bass, music, vocals) off the SD card, mixes them live with the voice lines and sound effects, applies the effects (echo, drum drop, tempo, transitions, ducking, limiter), and streams the result to the DAC.

The game sends sound requests to the audio engine through a FreeRTOS queue.

## Repo layout

```
firmware/
  DJBopIt_ESP32/      final game (ESP32)
  DAC_Test/           plays a test tone to check the DAC and aux wiring
tools/
  make_sd_card_esp32.py   builds sd_card/: converts the song stems, makes sound effects
  laptop_audio_esp32.py   plays the game audio on a laptop instead of the DAC
  normalize_voice.py      evens out the loudness of the voice recordings
sd_card/              contents of the micro SD card (voice/, num/, sfx/, music/)
prototype/            first version on an Arduino Nano with a DFPlayer Mini
  DJBopIt/              prototype game
  InputTest/            prints every control to the Serial Monitor
  make_sd_card.py       builds the DFPlayer SD card (SD_CARD/)
  laptop_audio.py       laptop audio for the prototype
```

## Setup

1. **Arduino IDE:** install the "esp32" board package by Espressif (3.x) and the "TM1637" library by Avishay Orpaz. Select **ESP32 Dev Module**.
2. **Songs:** the songs aren't in the repo (too big). Put each song's 4 stem files (names containing [drums], [bass], [music], [vocals]) in `Songs_src/DJ_ Song_Catalog/SongN/`, then run:
   ```bash
   python3 tools/make_sd_card_esp32.py
   ```
   This step overwrites the voice lines with computer-voice versions, so back up `sd_card/voice` and `sd_card/num` first.
3. **SD card:** format a micro SD card as FAT32 and copy everything *inside* `sd_card/` to the card's root.
4. **Upload:** open `firmware/DJBopIt_ESP32/DJBopIt_ESP32.ino`. Set `LAPTOP_AUDIO` to `0` and upload.

On the first run, set `INPUT_TEST_MODE` to `1`. The game then asks for each control by voice, so you can check the wiring. Set it back to `0` afterwards.

## Laptop audio mode

Laptop audio mode plays the sound on a Mac instead of the DAC. You don't need the SD card or the DAC in this mode.

1. Set `LAPTOP_AUDIO` to `1` and upload.
2. Close the Serial Monitor.
3. Run:
   ```bash
   python3 tools/laptop_audio_esp32.py
   ```

Press **P** while it runs to switch to presentation mode, which plays a single demo song. This needs only the Python standard library and macOS's `afconvert`.

## Audio files

All files are 16-bit mono WAV at 22,050 Hz.

- `voice/`: command and announcer lines (recorded by the team)
- `num/`: numbers for reading out the score
- `sfx/`: sound effects
- `music/songNN/`: `drums.wav`, `bass.wav`, `music.wav`, `vocals.wav`

After adding new recordings, run `python3 tools/normalize_voice.py` so they all play at the same volume.
