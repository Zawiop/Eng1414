/*
  DJ Bop-It  —  Team 5, ESP32 version
  Board: ESP32 Dev Module (Arduino core 3.x, "esp32" by Espressif)

  A song plays from the SD card as four separate stems (drums, bass, music,
  vocals) mixed live by the ESP32, so the controls really DJ the track:
    Volume slider  -> music volume          Tempo slider -> music speed
    Switch         -> vocals on / off       Echo button   -> DJ echo on the song
    Drums button   -> drums + bass cut out, then slam back in with a boom
    Clap button    -> a clap on top         Next track    -> skips to the next song
  On top of that the game calls out commands ("Volume up!"). Do it in time
  and you get that control's effect (echo, scratch...) and a point.
  Every 10 moves the game calls "Next track!": pressing it switches the song
  and levels up, so every command after that has less time. Next track is
  never asked for otherwise. The three LEDs show the level.
  A wrong move or running out of time ends the game,
  the score is read out and shown on the display. When a song ends the next
  one starts. The high score survives power-off.

  Wiring (matches the hand-drawn schematic with the IO expander):
    GPIO35 slider "Volume"   GPIO34 slider "Tempo"  (wipers; sliders on 3V3/GND)
    PCF8575 IO expander: SDA 21, SCL 22, INT 4 (10k pull-up to 3V3), VCC 3V3, GND
      P10 encoder CLK      P11 encoder DT       (encoder SW not used)
      P07 button "Echo"            P06 button "Clap"
      P05 button "Next track"      P04 button "Drums"
      P03 switch                   (buttons and switch to GND)
    LEDs:            GPIO 13, 14, 27 (each through a resistor to GND)
    SD card reader:  CS 5, MOSI 23, CLK 18, MISO 19, 3V3, GND
    TM1637 display:  CLK 16, DIO 17, VCC 3V3, GND
    PCM5102A DAC:    BCK 25, LCK 32, DIN 33, SCK 26 (held low), VIN 3V3, GND
                     L / R / G outputs -> aux jack

  Libraries (Library Manager): "TM1637" by Avishay Orpaz.
  SD, SPI, Wire, Preferences and ESP_I2S come with the ESP32 board package
  (version 3.x).

  SD card: made by make_sd_card_esp32.py (FAT32). Every file is 16-bit mono
  22,050 Hz WAV:
    /music/song01/drums.wav bass.wav music.wav vocals.wav  (song02, song03...)
    /voice/ (voice lines)  /num/ (score numbers)  /sfx/ (sound effects)

  Laptop audio: set LAPTOP_AUDIO to 1 to play the sound through the laptop
  instead of the DAC (no SD card or DAC needed). Close the Serial Monitor and
  run  python3 laptop_audio_esp32.py  from the Eng1414 folder.

  First run: set INPUT_TEST_MODE to 1. The voice asks for each control in
  turn and plays its sound when it works. Progress is printed at 115200 baud.
  Flip the *_REVERSE settings if anything is backwards, then set it back to 0.
*/

#include <SPI.h>
#include <SD.h>
#include <Wire.h>
#include <ESP_I2S.h>
#include <Preferences.h>
#include <TM1637Display.h>

// ------------------------------- Settings -------------------------------

#define INPUT_TEST_MODE 0      // 1 = guided voice test of every input
#define LAPTOP_AUDIO 1        // 1 = play the sound on the laptop via laptop_audio_esp32.py

const bool ENCODER_REVERSE   = false;  // swap "spin right" / "spin left"
const bool SLIDER_A_REVERSE  = false;  // swap "volume up" / "volume down"
const bool SLIDER_B_REVERSE  = false;  // swap "tempo up" / "tempo down"
const bool VOCALS_OFF_WHEN_SWITCH_ON = true;  // false = vocals off when the switch is off instead

const int SPIN_STEPS         = 8;     // encoder steps (4 per click on most encoders)
// The turntable keeps coasting after a spin. After a correct "spin it" the
// game waits until it has been still for SPIN_SETTLE_MS (at most
// SPIN_SETTLE_MAX_MS) before the next command, so the coasting doesn't count.
const unsigned long SPIN_SETTLE_MS     = 500;
const unsigned long SPIN_SETTLE_MAX_MS = 4000;
const int SLIDE_THRESHOLD_A  = 1200;  // how far the volume slider must move (0..4095)
const int SLIDE_THRESHOLD_B  = 1800;  // how far the tempo slider must move (0..4095)
// A slide only counts once it has stayed past the threshold this long, so a
// noise spike on the slider wire can't trigger a command on its own.
const unsigned long SLIDER_CONFIRM_MS = 60;
const unsigned long DEBOUNCE_MS = 25;

// Levels: every LEVEL_EVERY moves the game calls "Next track!"; pressing it
// switches the song and levels up. Time allowed per command starts at START,
// drops by STEP each level, never below MIN (5.0, 4.2, 3.4, 2.6, 1.8, 1.0 s).
const int LEVEL_EVERY                   = 10;
const unsigned long TIME_LIMIT_START_MS = 5000;
const unsigned long TIME_LIMIT_STEP_MS  = 800;
const unsigned long TIME_LIMIT_MIN_MS   = 1000;
const unsigned long SUCCESS_GAP_MS      = 450;  // pause after a correct move
const unsigned long DROP_BREAK_MS       = 800;  // Drums: drums + bass cut out for a snare build-up, then the boom
const float DROP_BREAK_MUSIC            = 0.45; // rest of the song during the build-up (1 = unchanged)

// For a button that isn't working: while its setting is true, that command
// passes on its own after BROKEN_BUTTON_AUTO_PASS_MS if nothing is pressed
// (doing something else is still a wrong move). Set to false once it's fixed.
const bool DRUMS_BUTTON_BROKEN      = false;
const bool ECHO_BUTTON_BROKEN       = false;
const bool CLAP_BUTTON_BROKEN       = false;
const bool NEXT_TRACK_BUTTON_BROKEN = false;
const unsigned long BROKEN_BUTTON_AUTO_PASS_MS = 1500;

// Echo button: a DJ "echo out". The echo grabs a moment of the song, the song
// drops away so only the repeats are heard fading out, then the song comes back.
const unsigned long ECHO_CAPTURE_MS = 400;   // how much of the song the echo grabs
const unsigned long ECHO_MS  = 2200;  // total length, until the song comes back
constexpr float ECHO_DELAY_S = 0.375; // time between repeats
const float ECHO_FEEDBACK    = 0.65;  // how much each repeat keeps (0..0.9)
const float ECHO_WET         = 1.0;   // how loud the repeats are
const float ECHO_DRY         = 0.04;  // how loud the song is while it echoes out (almost silent)
const float ECHO_THIN        = 0.17;  // repeats lose their bass so they sound "far away" (0 = off)

// Song transition (Next track): the old song slows down and echoes out, then
// the new one fades in under the last echoes. A song that ends on its own
// just fades the next one in.
const unsigned long TRANSITION_OUT_MS = 700;   // old song slowing + echoing out
const unsigned long TRANSITION_IN_MS  = 1200;  // new song fading in
const float TRANSITION_BRAKE          = 0.5;   // old song's speed at the end (1 = no slow-down)

// Mixer
const float MUSIC_GAIN      = 1.0;   // overall music level
const float MUSIC_MIN_VOL   = 0.4;   // volume slider at the bottom (0.4 = still clearly heard)
const float TEMPO_RANGE     = 0.12;  // tempo slider changes speed by up to +/-12%
const float VOICE_GAIN      = 1.0;
const float SFX_GAIN        = 0.8;
const float VOICE_DUCK      = 0.5;   // music level while the announcer talks
const unsigned long COMMAND_DUCK_LEAD_MS = 300;  // music dips this long before each command is called
const float OUTPUT_GAIN     = 0.8;   // overall level into the aux jack (lower if it distorts)
const float LIMIT_KNEE      = 22000; // the soft limiter starts rounding off peaks above this

// --------------------------------- Pins ---------------------------------

const uint8_t PIN_SLIDER_A = 35;  // volume
const uint8_t PIN_SLIDER_B = 34;  // tempo
const uint8_t PIN_I2C_SDA  = 21;
const uint8_t PIN_I2C_SCL  = 22;
const uint8_t PIN_EXP_INT  = 4;
const uint8_t PIN_SD_CS    = 5;
const uint8_t PIN_SD_MOSI  = 23;
const uint8_t PIN_SD_SCK   = 18;
const uint8_t PIN_SD_MISO  = 19;
const uint8_t PIN_DISP_CLK = 16;
const uint8_t PIN_DISP_DIO = 17;
const uint8_t PIN_I2S_BCK  = 25;
const uint8_t PIN_I2S_LRCK = 32;
const uint8_t PIN_I2S_DIN  = 33;
const uint8_t PIN_DAC_SCK  = 26;  // held low so the DAC makes its own clock
const uint8_t LED_PINS[3]  = {13, 14, 27};

// IO expander (PCF8575). Bits 0-7 are P00-P07, bits 8-15 are P10-P17.
const uint8_t EXPANDER_ADDR = 0x20;  // A0-A2 not connected / all low
const uint8_t EXP_BTN_ECHO  = 7;     // P07
const uint8_t EXP_BTN_CLAP  = 6;     // P06
const uint8_t EXP_BTN_TRACK = 5;     // P05
const uint8_t EXP_BTN_DRUMS = 4;     // P04
const uint8_t EXP_SWITCH    = 3;     // P03
const uint8_t EXP_ENC_CLK   = 8;     // P10
const uint8_t EXP_ENC_DT    = 9;     // P11

// ------------------------------- Commands -------------------------------

enum CommandId : uint8_t {
  CMD_DRUMS,        // button P04
  CMD_ECHO,         // button P07
  CMD_FLIP_IT,      // switch
  CMD_SPIN_RIGHT,   // encoder
  CMD_SPIN_LEFT,
  CMD_VOLUME_UP,    // volume slider (GPIO35)
  CMD_VOLUME_DOWN,
  CMD_TEMPO_UP,     // tempo slider (GPIO34)
  CMD_TEMPO_DOWN,
  CMD_CLAP,         // button P06
  CMD_NEXT_TRACK,   // button P05, only called every LEVEL_EVERY moves, as the level up (keep it last)
  NUM_COMMANDS,
  CMD_NONE = 255
};

const char *const COMMAND_NAMES[NUM_COMMANDS] = {
  "Drums", "Echo", "Flip it", "Spin right", "Spin left",
  "Volume up", "Volume down", "Tempo up", "Tempo down", "Clap", "Next track"
};

const char *const COMMAND_VOICE[NUM_COMMANDS] = {
  "/voice/drums.wav", "/voice/echo.wav", "/voice/flip_it.wav",
  "/voice/spin_right.wav", "/voice/spin_left.wav", "/voice/volume_up.wav",
  "/voice/volume_down.wav", "/voice/tempo_up.wav", "/voice/tempo_down.wav",
  "/voice/clap.wav", "/voice/next_track.wav"
};

// Drums, Echo and Next track have no file here: they act on the music itself
// (Drums plays /sfx/drop.wav when the beat comes back in).
const char *const COMMAND_SFX[NUM_COMMANDS] = {
  nullptr, nullptr, "/sfx/flip.wav",
  "/sfx/spin_right.wav", "/sfx/spin_left.wav", "/sfx/volume_up.wav",
  "/sfx/volume_down.wav", "/sfx/tempo_up.wav", "/sfx/tempo_down.wav",
  "/sfx/clap.wav", nullptr
};

// Volume of each control's sound effect (1.0 = normal, 0.5 = half as loud).
const float COMMAND_SFX_GAIN[NUM_COMMANDS] = {
  1.0,  // drums (the boom when the beat comes back)
  1.0,  // echo (not used)
  1.0,  // flip it
  1.0, 1.0,  // spin right / left
  1.0, 1.0,  // volume up / down
  1.0, 1.0,  // tempo up / down
  1.0,  // clap
  1.0   // next track (not used)
};

// ============================== Audio engine ==============================
//
// Runs as its own task on core 0. It owns the SD card: every file is opened
// and read here, never from loop(). loop() asks for sounds through a queue.

const uint32_t SAMPLE_RATE = 22050;
const int BLOCK_FRAMES = 256;
const int STREAM_BUF   = 2048;  // samples buffered per open file
const int NUM_STEMS    = 4;
const char *const STEM_NAMES[NUM_STEMS] = {"drums", "bass", "music", "vocals"};
enum { STEM_DRUMS, STEM_BASS, STEM_MUSIC, STEM_VOCALS };

// Streams one 16-bit mono WAV file from the SD card.
struct WavReader {
  File file;
  int16_t buf[STREAM_BUF];
  int len = 0, pos = 0;
  bool active = false;

  static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
  static uint16_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }

  bool open(const char *path) {
    close();
    file = SD.open(path);
    if (!file) {
      Serial.printf("Missing file: %s\n", path);
      return false;
    }
    uint8_t hdr[12];
    if (file.read(hdr, 12) != 12 || memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4)) {
      Serial.printf("Not a WAV file: %s\n", path);
      close();
      return false;
    }
    // Walk the chunks until the audio data, checking the format on the way.
    while (true) {
      uint8_t chunk[8];
      if (file.read(chunk, 8) != 8) {
        Serial.printf("No audio data in %s\n", path);
        close();
        return false;
      }
      uint32_t size = le32(chunk + 4);
      if (!memcmp(chunk, "data", 4)) break;
      if (!memcmp(chunk, "fmt ", 4)) {
        uint8_t fmt[16];
        file.read(fmt, 16);
        if (le16(fmt + 2) != 1 || le32(fmt + 4) != SAMPLE_RATE || le16(fmt + 14) != 16) {
          Serial.printf("%s must be 16-bit mono %u Hz WAV\n", path, SAMPLE_RATE);
          close();
          return false;
        }
        size -= 16;
      }
      file.seek(file.position() + size + (size & 1));
    }
    len = pos = 0;
    active = true;
    return true;
  }

  void close() {
    if (file) file.close();
    active = false;
    len = pos = 0;
  }

  // Next sample; returns false (and closes) at the end of the file.
  bool next(int16_t &sample) {
    if (pos >= len) {
      int bytes = file.read((uint8_t *)buf, sizeof(buf));
      len = bytes / 2;
      pos = 0;
      if (len <= 0) {
        close();
        return false;
      }
    }
    sample = buf[pos++];
    return true;
  }
};

enum AudioCmdType : uint8_t {
  AUDIO_VOICE, AUDIO_SFX, AUDIO_START_SONG, AUDIO_NEXT_SONG, AUDIO_STOP_MUSIC, AUDIO_DROP, AUDIO_ECHO,
  AUDIO_DUCK  // dip the music now, ahead of the voice line that follows
};

struct AudioCmd {
  AudioCmdType type;
  uint32_t id;     // clip id (voice/sfx) or song number
  float gain;      // sound effect volume
  char path[40];
};

I2SClass i2s;
QueueHandle_t audioQueue;

// Set by loop(), read by the audio task.
volatile float musicVolume = 1.0;
volatile float musicRate = 1.0;
volatile bool vocalsOn = true;

// Set by the audio task, read by loop().
volatile uint32_t voiceDoneId = 0;  // id of the last voice clip that finished
volatile uint32_t sfxDoneId = 0;
volatile int currentSong = 0;       // 0 = no music

int songCount = 0;

// Audio-task-only state.
WavReader stems[NUM_STEMS];
int16_t stemCur[NUM_STEMS], stemNext[NUM_STEMS];
float stemGain[NUM_STEMS];
uint32_t songPhase = 0;  // fractional position between stemCur and stemNext (16.16)
WavReader voiceClip, sfxClip;
uint32_t voiceId = 0, sfxId = 0;
float sfxClipGain = 1.0;
uint32_t breakSamplesLeft = 0;  // Drums button cut-out

// Echo: a delay line the music is fed into while the effect is on.
constexpr int ECHO_SAMPLES = (int)(ECHO_DELAY_S * SAMPLE_RATE);
float echoBuf[ECHO_SAMPLES];
int echoPos = 0;
const uint32_t ECHO_CAPTURE_SAMPLES = ECHO_CAPTURE_MS * SAMPLE_RATE / 1000;
const uint32_t ECHO_TOTAL_SAMPLES = ECHO_MS * SAMPLE_RATE / 1000;
uint32_t echoT = ECHO_TOTAL_SAMPLES;  // samples since the echo started (done = TOTAL)
float echoSend = 0;  // how much of the song goes into the echo
float echoDry = 1;   // how loud the song itself is
float echoLow = 0;   // low end taken out of what goes into the echo
float duck = 1.0;
bool duckHold = false;  // music dipped ahead of a voice line

// Song transition
const uint32_t TRANS_OUT_SAMPLES = TRANSITION_OUT_MS * SAMPLE_RATE / 1000;
const float SONG_FADE_STEP = 1000.0f / (TRANSITION_IN_MS * SAMPLE_RATE);
uint32_t transOutLeft = 0;  // samples left of the old song echoing out
int pendingSong = 0;        // song that comes in after it
float transDry = 1;         // old song's level while it echoes out
float songFade = 1;         // new song fading in (0..1)

void stopSong() {
  for (int s = 0; s < NUM_STEMS; s++) stems[s].close();
  currentSong = 0;
  transOutLeft = 0;
}

// fadeIn: fade the song in and let the old song's echoes ring on over it.
void startSong(int number, bool fadeIn = false) {
  stopSong();
  char path[40];
  for (int s = 0; s < NUM_STEMS; s++) {
    snprintf(path, sizeof(path), "/music/song%02d/%s.wav", number, STEM_NAMES[s]);
    if (!stems[s].open(path) || !stems[s].next(stemCur[s]) || !stems[s].next(stemNext[s])) {
      stopSong();
      return;
    }
    stemGain[s] = 1.0;
  }
  songPhase = 0;
  breakSamplesLeft = 0;
  echoT = ECHO_TOTAL_SAMPLES;
  echoSend = 0;
  echoDry = 1;
  if (!fadeIn) memset(echoBuf, 0, sizeof(echoBuf));
  transDry = 1;
  songFade = fadeIn ? 0 : 1;
  currentSong = number;
  Serial.printf("Now playing song %d\n", number);
}

int nextSongNumber() { return songCount > 0 ? currentSong % songCount + 1 : 0; }

void handleAudioCommand(const AudioCmd &cmd) {
  switch (cmd.type) {
    case AUDIO_VOICE:
      if (voiceClip.active) voiceDoneId = voiceId;  // the old clip is cut off
      voiceId = cmd.id;
      duckHold = false;  // the voice line keeps the music down from here
      if (!voiceClip.open(cmd.path)) voiceDoneId = voiceId;
      break;
    case AUDIO_SFX:
      if (sfxClip.active) sfxDoneId = sfxId;
      sfxId = cmd.id;
      sfxClipGain = cmd.gain;
      if (!sfxClip.open(cmd.path)) sfxDoneId = sfxId;
      break;
    case AUDIO_START_SONG:
      startSong(cmd.id);
      break;
    case AUDIO_NEXT_SONG:
      if (songCount > 0 && currentSong) {
        pendingSong = nextSongNumber();  // echo the old song out first
        transOutLeft = TRANS_OUT_SAMPLES;
        echoT = ECHO_TOTAL_SAMPLES;
      } else if (songCount > 0) {
        startSong(nextSongNumber());
      }
      break;
    case AUDIO_STOP_MUSIC:
      stopSong();
      duckHold = false;
      break;
    case AUDIO_DUCK:
      duckHold = true;
      break;
    case AUDIO_DROP:
      breakSamplesLeft = DROP_BREAK_MS * SAMPLE_RATE / 1000;
      // snare build-up over the gap, then the boom when the beat comes back
      if (sfxClip.active) sfxDoneId = sfxId;
      sfxClipGain = COMMAND_SFX_GAIN[CMD_DRUMS];
      sfxClip.open("/sfx/drum_fill.wav");
      break;
    case AUDIO_ECHO:
      echoT = 0;
      break;
  }
}

void audioTask(void *) {
  static int16_t out[BLOCK_FRAMES * 2];  // stereo: same sound left and right
  AudioCmd cmd;

  while (true) {
    while (xQueueReceive(audioQueue, &cmd, 0) == pdTRUE) handleAudioCommand(cmd);

    bool songEnded = false;
    bool transOut = transOutLeft > 0;
    float transProgress = transOut ? 1.0f - (float)transOutLeft / TRANS_OUT_SAMPLES : 0;
    float brake = 1.0f - (1.0f - TRANSITION_BRAKE) * transProgress;
    float transDryTarget = transOut ? 1.0f - transProgress : 1.0f;
    uint32_t step = (uint32_t)(musicRate * brake * 65536.0f);
    float duckTarget = (voiceClip.active || duckHold) ? VOICE_DUCK : 1.0f;
    float stemTarget[NUM_STEMS];
    bool inBreak = breakSamplesLeft > 0;
    stemTarget[STEM_DRUMS] = inBreak ? 0 : 1;
    stemTarget[STEM_BASS] = inBreak ? 0 : 1;
    stemTarget[STEM_MUSIC] = inBreak ? DROP_BREAK_MUSIC : 1;
    stemTarget[STEM_VOCALS] = vocalsOn ? (inBreak ? DROP_BREAK_MUSIC : 1) : 0;

    for (int i = 0; i < BLOCK_FRAMES; i++) {
      float mix = 0;

      if (currentSong && !songEnded) {
        duck += (duckTarget - duck) * 0.002f;
        float music = 0;
        float frac = (songPhase & 0xFFFF) / 65536.0f;
        for (int s = 0; s < NUM_STEMS; s++) {
          stemGain[s] += (stemTarget[s] - stemGain[s]) * 0.004f;  // short fade, no clicks
          float v = stemCur[s] + (stemNext[s] - stemCur[s]) * frac;  // in between two samples
          music += v * stemGain[s];
        }
        if (songFade < 1) songFade = fminf(1.0f, songFade + SONG_FADE_STEP);
        transDry += (transDryTarget - transDry) * 0.002f;
        music *= MUSIC_GAIN * musicVolume * duck * songFade;

        // Echo out: grab a moment into the echo, drop the song, let the repeats ring.
        bool capturing = echoT < ECHO_CAPTURE_SAMPLES;
        bool echoingOut = echoT >= ECHO_CAPTURE_SAMPLES && echoT < ECHO_TOTAL_SAMPLES;
        if (echoT < ECHO_TOTAL_SAMPLES) echoT++;
        echoSend += ((capturing ? 1.0f : 0.0f) - echoSend) * 0.002f;
        echoDry += ((echoingOut ? ECHO_DRY : 1.0f) - echoDry) * 0.0006f;  // ~80 ms fades
        float repeat = echoBuf[echoPos];
        echoLow += (music - echoLow) * ECHO_THIN;
        float thin = ECHO_THIN > 0 ? music - echoLow : music;
        echoBuf[echoPos] = thin * (transOut ? 1.0f : echoSend) + repeat * ECHO_FEEDBACK;
        echoPos = (echoPos + 1) % ECHO_SAMPLES;
        mix += music * echoDry * transDry + repeat * ECHO_WET;

        // Advance through the song at the tempo slider's speed.
        songPhase += step;
        for (uint32_t adv = songPhase >> 16; adv > 0; adv--) {
          for (int s = 0; s < NUM_STEMS; s++) {
            stemCur[s] = stemNext[s];
            if (!stems[s].next(stemNext[s])) songEnded = true;
          }
        }
        songPhase &= 0xFFFF;
      }

      int16_t v;
      if (voiceClip.active) {
        if (voiceClip.next(v)) mix += v * VOICE_GAIN;
        else voiceDoneId = voiceId;
      }
      if (sfxClip.active) {
        if (sfxClip.next(v)) mix += v * SFX_GAIN * sfxClipGain;
        else sfxDoneId = sfxId;
      }

      // Soft limiter: loud peaks are rounded off instead of clipping harshly.
      float sample = mix * OUTPUT_GAIN;
      float mag = fabsf(sample);
      if (mag > LIMIT_KNEE) {
        mag = LIMIT_KNEE + (32767 - LIMIT_KNEE) * tanhf((mag - LIMIT_KNEE) / (32767 - LIMIT_KNEE));
        sample = sample < 0 ? -mag : mag;
      }
      out[i * 2] = out[i * 2 + 1] = (int16_t)sample;
    }

    if (breakSamplesLeft) {
      if (breakSamplesLeft <= (uint32_t)BLOCK_FRAMES) {
        breakSamplesLeft = 0;
        // The drop: drums and bass come back with a boom.
        if (sfxClip.active) sfxDoneId = sfxId;
        sfxClipGain = COMMAND_SFX_GAIN[CMD_DRUMS];
        sfxClip.open("/sfx/drop.wav");
      } else {
        breakSamplesLeft -= BLOCK_FRAMES;
      }
    }

    if (transOutLeft) {  // Next track: once the old song has echoed out, bring in the new one
      if (transOutLeft <= (uint32_t)BLOCK_FRAMES || songEnded) startSong(pendingSong, true);
      else transOutLeft -= BLOCK_FRAMES;
    } else if (songEnded && songCount > 0) {
      startSong(nextSongNumber(), true);  // next song, wrapping around
    }

    i2s.write((uint8_t *)out, sizeof(out));
  }
}

// ---- Called from loop() ----

uint32_t nextClipId = 0;

void sendAudio(AudioCmdType type, uint32_t id = 0, const char *path = nullptr, float gain = 1.0) {
#if LAPTOP_AUDIO
  // laptop_audio_esp32.py plays it and answers when voice lines / effects finish.
  Serial.printf("@A %d %lu %.2f %s\n", (int)type, (unsigned long)id, gain, (path && path[0]) ? path : "-");
  return;
#endif
  AudioCmd cmd;
  cmd.type = type;
  cmd.id = id;
  cmd.gain = gain;
  cmd.path[0] = 0;
  if (path) strlcpy(cmd.path, path, sizeof(cmd.path));
  xQueueSend(audioQueue, &cmd, portMAX_DELAY);
}

uint32_t playVoice(const char *path) {
  uint32_t id = ++nextClipId;
  sendAudio(AUDIO_VOICE, id, path);
  return id;
}

uint32_t playSfx(const char *path, float gain = 1.0) {
  uint32_t id = ++nextClipId;
  sendAudio(AUDIO_SFX, id, path, gain);
  return id;
}

void updateLiveControls();

// Laptop audio: read the laptop's replies ("@V 12" = voice clip 12 finished,
// "@S 12" = sound effect 12 finished, "@N 9" = there are 9 songs).
void pollLaptop() {
#if LAPTOP_AUDIO
  static char line[24];
  static uint8_t len = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c != '\n' && len < sizeof(line) - 1) {
      line[len++] = c;
      continue;
    }
    line[len] = 0;
    len = 0;
    if (line[0] != '@' || !line[1] || line[2] != ' ') continue;
    uint32_t value = strtoul(line + 3, nullptr, 10);
    if (line[1] == 'V' && value > voiceDoneId) voiceDoneId = value;
    if (line[1] == 'S' && value > sfxDoneId) sfxDoneId = value;
    if (line[1] == 'N') songCount = value;
  }
#endif
}

void waitForVoice(uint32_t id) {
  unsigned long start = millis();
  while (voiceDoneId < id && millis() - start < 8000) {
    updateLiveControls();
    delay(5);
  }
}

void waitForSfx(uint32_t id) {
  unsigned long start = millis();
  while (sfxDoneId < id && millis() - start < 8000) {
    updateLiveControls();
    delay(5);
  }
}

void playVoiceAndWait(const char *path) { waitForVoice(playVoice(path)); }

// Pause while keeping the sliders and switch live.
void waitMs(unsigned long ms) {
  unsigned long start = millis();
  while (millis() - start < ms) {
    updateLiveControls();
    delay(5);
  }
}

// ================================ Display ================================

TM1637Display display(PIN_DISP_CLK, PIN_DISP_DIO);

const uint8_t SEG_PLAY[] = {
  SEG_A | SEG_B | SEG_E | SEG_F | SEG_G,          // P
  SEG_D | SEG_E | SEG_F,                          // L
  SEG_A | SEG_B | SEG_C | SEG_E | SEG_F | SEG_G,  // A
  SEG_B | SEG_C | SEG_D | SEG_F | SEG_G           // y
};
const uint8_t SEG_SD_ERR[] = {
  SEG_A | SEG_C | SEG_D | SEG_F | SEG_G,          // S
  SEG_B | SEG_C | SEG_D | SEG_E | SEG_G,          // d
  SEG_A | SEG_D | SEG_E | SEG_F | SEG_G,          // E
  SEG_E | SEG_G                                   // r
};
const uint8_t SEG_IO_ERR[] = {
  SEG_B | SEG_C,                                  // I
  SEG_C | SEG_D | SEG_E | SEG_G,                  // o
  SEG_A | SEG_D | SEG_E | SEG_F | SEG_G,          // E
  SEG_E | SEG_G                                   // r
};
const uint8_t SEG_TEST[] = {
  SEG_D | SEG_E | SEG_F | SEG_G,                  // t
  SEG_A | SEG_D | SEG_E | SEG_F | SEG_G,          // E
  SEG_A | SEG_C | SEG_D | SEG_F | SEG_G,          // S
  SEG_D | SEG_E | SEG_F | SEG_G                   // t
};

void showScore(int score) { display.showNumberDec(score, false); }

// "HI" followed by the high score (or just the number if it's 100+).
void showHighScore(int high) {
  if (high >= 100) {
    display.showNumberDec(high, false);
    return;
  }
  uint8_t segs[] = {
    SEG_B | SEG_C | SEG_E | SEG_F | SEG_G,  // H
    SEG_B | SEG_C,                          // I
    (uint8_t)(high >= 10 ? display.encodeDigit(high / 10) : 0),
    display.encodeDigit(high % 10)
  };
  display.setSegments(segs);
}

// ============================= IO expander =============================
//
// The buttons, switch and encoder are read through the PCF8575 over I2C.
// Its INT pin goes low whenever an input changes; that wakes a small task
// which reads all 16 inputs and decodes the encoder. The task also reads
// every 5 ms anyway, in case a change is missed.

volatile uint16_t expanderBits = 0xFFFF;  // 1 = high (released), 0 = pulled to GND
volatile int encoderSteps = 0;
TaskHandle_t expanderTaskHandle = nullptr;

void IRAM_ATTR expanderISR() {
  BaseType_t woken = pdFALSE;
  if (expanderTaskHandle) vTaskNotifyGiveFromISR(expanderTaskHandle, &woken);
  portYIELD_FROM_ISR(woken);
}

bool readExpander(uint16_t &bits) {
  if (Wire.requestFrom(EXPANDER_ADDR, (uint8_t)2) != 2) return false;
  uint8_t lo = Wire.read();
  uint8_t hi = Wire.read();
  bits = lo | (uint16_t)hi << 8;
  return true;
}

void expanderTask(void *) {
  // Quadrature decoder table: ignores contact bounce.
  static const int8_t table[16] = {0, -1, 1, 0, 1, 0, 0, -1, -1, 0, 0, 1, 0, 1, -1, 0};
  uint8_t encState = 0;
  while (true) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5));
    uint16_t bits;
    if (!readExpander(bits)) continue;
    expanderBits = bits;
    uint8_t clk = (bits >> EXP_ENC_CLK) & 1;
    uint8_t dt = (bits >> EXP_ENC_DT) & 1;
    encState = ((encState << 2) | (clk << 1) | dt) & 0x0F;
    encoderSteps += table[encState];
  }
}

// ================================= Inputs =================================

// Debounces any small integer reading (a button or the switch).
struct Debouncer {
  uint8_t stable;
  uint8_t lastRaw;
  unsigned long changedAt;

  void reset(uint8_t raw) {
    stable = lastRaw = raw;
    changedAt = millis();
  }

  // Returns true once when the stable value changes.
  bool update(uint8_t raw) {
    unsigned long now = millis();
    if (raw != lastRaw) {
      lastRaw = raw;
      changedAt = now;
    } else if (raw != stable && now - changedAt >= DEBOUNCE_MS) {
      stable = raw;
      return true;
    }
    return false;
  }
};

Debouncer buttonDrums, buttonEcho, buttonClap, buttonTrack, switchPos;
int sliderABase, sliderBBase;
uint8_t sliderCandidate = 255;  // slider move waiting to be confirmed (CMD_NONE)
unsigned long sliderCandidateSince = 0;

int takeEncoderSteps() { return ENCODER_REVERSE ? -encoderSteps : encoderSteps; }
void clearEncoder() { encoderSteps = 0; }

// Waits until the turntable stops coasting, then forgets those steps.
void waitForSpinToStop() {
  unsigned long start = millis(), lastMove = millis();
  int last = encoderSteps;
  while (millis() - lastMove < SPIN_SETTLE_MS && millis() - start < SPIN_SETTLE_MAX_MS) {
    updateLiveControls();
    delay(5);
    if (encoderSteps != last) {
      last = encoderSteps;
      lastMove = millis();
    }
  }
  clearEncoder();
}

// True when that expander input is pulled to GND (button pressed / switch on).
bool expanderLow(uint8_t bit) { return !((expanderBits >> bit) & 1); }
uint8_t readSwitch() { return expanderLow(EXP_SWITCH) ? 1 : 0; }

// Median of 9 readings: a single noisy reading can't pull the value off.
int readSlider(uint8_t pin, bool reverse) {
  int r[9];
  for (uint8_t i = 0; i < 9; i++) {
    int v = analogRead(pin), j = i;
    while (j > 0 && r[j - 1] > v) { r[j] = r[j - 1]; j--; }
    r[j] = v;
  }
  return reverse ? 4095 - r[4] : r[4];
}

// Sliders and switch DJ the music continuously, game or not.
void updateLiveControls() {
  pollLaptop();
  static unsigned long last = 0;
  if (millis() - last < 20) return;
  last = millis();
  float a = readSlider(PIN_SLIDER_A, SLIDER_A_REVERSE) / 4095.0f;
  float b = readSlider(PIN_SLIDER_B, SLIDER_B_REVERSE) / 4095.0f;
  musicVolume = MUSIC_MIN_VOL + (1.0f - MUSIC_MIN_VOL) * a;
  musicRate = 1.0f + TEMPO_RANGE * (2.0f * b - 1.0f);
  vocalsOn = (readSwitch() == 1) != VOCALS_OFF_WHEN_SWITCH_ON;
#if LAPTOP_AUDIO
  // Send the controls to the laptop when they change.
  static float sentVolume = -1, sentRate = -1;
  static int sentVocals = -1;
  // (small thresholds so slider jitter doesn't flood the serial line)
  if (fabsf(musicVolume - sentVolume) > 0.025f || fabsf(musicRate - sentRate) > 0.005f || vocalsOn != sentVocals) {
    sentVolume = musicVolume;
    sentRate = musicRate;
    sentVocals = vocalsOn;
    Serial.printf("@C %.3f %.4f %d\n", (float)musicVolume, (float)musicRate, (int)vocalsOn);
  }
#endif
}

// Treat the current position of every control as the new starting point,
// so anything the player did while the last command was going doesn't count.
void resetInputs() {
  buttonDrums.reset(expanderLow(EXP_BTN_DRUMS));
  buttonEcho.reset(expanderLow(EXP_BTN_ECHO));
  buttonClap.reset(expanderLow(EXP_BTN_CLAP));
  buttonTrack.reset(expanderLow(EXP_BTN_TRACK));
  switchPos.reset(readSwitch());
  sliderABase = readSlider(PIN_SLIDER_A, SLIDER_A_REVERSE);
  sliderBBase = readSlider(PIN_SLIDER_B, SLIDER_B_REVERSE);
  sliderCandidate = CMD_NONE;
  clearEncoder();
}

// Returns the command the player just performed, or CMD_NONE.
uint8_t detectInput() {
  updateLiveControls();
  if (buttonDrums.update(expanderLow(EXP_BTN_DRUMS)) && buttonDrums.stable) return CMD_DRUMS;
  if (buttonEcho.update(expanderLow(EXP_BTN_ECHO)) && buttonEcho.stable) return CMD_ECHO;
  if (buttonClap.update(expanderLow(EXP_BTN_CLAP)) && buttonClap.stable) return CMD_CLAP;
  if (buttonTrack.update(expanderLow(EXP_BTN_TRACK)) && buttonTrack.stable) return CMD_NEXT_TRACK;
  if (switchPos.update(readSwitch())) return CMD_FLIP_IT;

  int steps = takeEncoderSteps();
  if (steps >= SPIN_STEPS) return CMD_SPIN_RIGHT;
  if (steps <= -SPIN_STEPS) return CMD_SPIN_LEFT;

  // Sliders: the move has to hold for SLIDER_CONFIRM_MS before it counts.
  int a = readSlider(PIN_SLIDER_A, SLIDER_A_REVERSE);
  int b = readSlider(PIN_SLIDER_B, SLIDER_B_REVERSE);
  uint8_t slide = CMD_NONE;
  if (a - sliderABase >= SLIDE_THRESHOLD_A) slide = CMD_VOLUME_UP;
  else if (a - sliderABase <= -SLIDE_THRESHOLD_A) slide = CMD_VOLUME_DOWN;
  else if (b - sliderBBase >= SLIDE_THRESHOLD_B) slide = CMD_TEMPO_UP;
  else if (b - sliderBBase <= -SLIDE_THRESHOLD_B) slide = CMD_TEMPO_DOWN;

  if (slide == CMD_NONE) {
    if (sliderCandidate != CMD_NONE)  // it was only a blip
      Serial.printf("  [ignored slider blip: %s]\n", COMMAND_NAMES[sliderCandidate]);
    sliderCandidate = CMD_NONE;
  } else if (slide != sliderCandidate) {
    sliderCandidate = slide;
    sliderCandidateSince = millis();
  } else if (millis() - sliderCandidateSince >= SLIDER_CONFIRM_MS) {
    // Logged so a wrong trigger shows which slider moved and by how much.
    Serial.printf("  [%s: volume %d->%d, tempo %d->%d]\n", COMMAND_NAMES[slide],
                  sliderABase, a, sliderBBase, b);
    sliderCandidate = CMD_NONE;
    return slide;
  }
  return CMD_NONE;
}

// Can this command be done from where the controls are now? (A slider at the
// top can't go up.)
bool possible(uint8_t cmd) {
  const int edgeA = SLIDE_THRESHOLD_A + 100;
  const int edgeB = SLIDE_THRESHOLD_B + 100;
  switch (cmd) {
    case CMD_VOLUME_UP:   return sliderABase <= 4095 - edgeA;
    case CMD_VOLUME_DOWN: return sliderABase >= edgeA;
    case CMD_TEMPO_UP:    return sliderBBase <= 4095 - edgeB;
    case CMD_TEMPO_DOWN:  return sliderBBase >= edgeB;
    default:              return true;
  }
}

bool buttonBroken(uint8_t cmd) {
  return (cmd == CMD_DRUMS && DRUMS_BUTTON_BROKEN) ||
         (cmd == CMD_ECHO && ECHO_BUTTON_BROKEN) ||
         (cmd == CMD_CLAP && CLAP_BUTTON_BROKEN) ||
         (cmd == CMD_NEXT_TRACK && NEXT_TRACK_BUTTON_BROKEN);
}

// ================================== LEDs ==================================

// bits: 1 = LED on GPIO13, 2 = GPIO14, 4 = GPIO27
void setLeds(uint8_t bits) {
  for (uint8_t i = 0; i < 3; i++) digitalWrite(LED_PINS[i], (bits >> i) & 1);
}

// Level 1 = one LED, level 2 = two, level 3 and up = all three.
void showLevel(int level) {
  setLeds(level >= 2 ? 0b111 : level == 1 ? 0b011 : 0b001);
}

// Quick flash of all three, then show the new level.
void flashLevelUp(int level) {
  Serial.printf("Level up! Level %d\n", level + 1);
  for (int i = 0; i < 3; i++) {
    setLeds(0b111);
    waitMs(80);
    setLeds(0);
    waitMs(80);
  }
  showLevel(level);
}

// Slow chase while waiting for a player.
void ledChase() {
  static unsigned long last = 0;
  static uint8_t step = 0;
  if (millis() - last < 250) return;
  last = millis();
  setLeds(1 << (step++ % 3));
}

// ================================== Game ==================================

Preferences prefs;
int highScore = 0;
uint8_t lastCommand = CMD_NONE;

unsigned long timeLimitFor(int level) {
  unsigned long cut = (unsigned long)level * TIME_LIMIT_STEP_MS;
  if (cut > TIME_LIMIT_START_MS - TIME_LIMIT_MIN_MS) return TIME_LIMIT_MIN_MS;
  return TIME_LIMIT_START_MS - cut;
}

// "Next track!" (the level up) every LEVEL_EVERY moves; otherwise a random
// command, never Next track, never the same twice in a row, never an
// impossible slider move.
uint8_t pickCommand(int score) {
  if (score > 0 && score % LEVEL_EVERY == 0 && songCount > 1) {
    lastCommand = CMD_NEXT_TRACK;
    return CMD_NEXT_TRACK;
  }
  uint8_t cmd;
  do {
    cmd = random(CMD_NEXT_TRACK);  // every command except Next track
    if (cmd == CMD_VOLUME_UP && !possible(cmd)) cmd = CMD_VOLUME_DOWN;
    else if (cmd == CMD_VOLUME_DOWN && !possible(cmd)) cmd = CMD_VOLUME_UP;
    else if (cmd == CMD_TEMPO_UP && !possible(cmd)) cmd = CMD_TEMPO_DOWN;
    else if (cmd == CMD_TEMPO_DOWN && !possible(cmd)) cmd = CMD_TEMPO_UP;
  } while (cmd == lastCommand);
  lastCommand = cmd;
  return cmd;
}

// Reads out 0..199 by joining pieces: 142 = "one hundred" + "forty" + "two".
void sayNumber(int n) {
  char path[20];
  if (n >= 100) {
    playVoiceAndWait("/num/100.wav");
    n -= 100;
    if (n == 0) return;
  }
  if (n >= 20) {
    snprintf(path, sizeof(path), "/num/%d.wav", n / 10 * 10);
    playVoiceAndWait(path);
    n %= 10;
    if (n == 0) return;
  }
  snprintf(path, sizeof(path), "/num/%d.wav", n);
  playVoiceAndWait(path);
}

void waitForStart() {
  Serial.println(F("\nPress a button to play."));
  playVoice("/voice/press_to_play.wav");
  resetInputs();
  unsigned long shownAt = 0;
  bool showingPlay = false;
  uint8_t input;
  do {
    ledChase();
    if (millis() - shownAt > 1500) {  // alternate "PLAY" and the high score
      shownAt = millis();
      showingPlay = !showingPlay;
      if (showingPlay) display.setSegments(SEG_PLAY);
      else showHighScore(highScore);
    }
    input = detectInput();
  } while (input != CMD_DRUMS && input != CMD_ECHO && input != CMD_CLAP && input != CMD_NEXT_TRACK);
  setLeds(0);
}

void gameOver(int score, bool timedOut) {
  Serial.printf("%s Score: %d\n", timedOut ? "Too slow!" : "Wrong move!", score);
  sendAudio(AUDIO_STOP_MUSIC);
  waitForSfx(playSfx("/sfx/buzzer.wav"));
  playVoiceAndWait(timedOut ? "/voice/too_slow.wav" : "/voice/wrong_move.wav");

  playVoiceAndWait("/voice/your_score.wav");
  if (score < 200) sayNumber(score);

  if (score > highScore) {
    highScore = score;
    prefs.putInt("high", highScore);
    Serial.println(F("New high score!"));
    playVoice("/voice/high_score.wav");
  }
  for (int i = 0; i < 4; i++) {  // flash the final score and the LEDs
    display.clear();
    setLeds(0);
    waitMs(250);
    showScore(score);
    setLeds(0b111);
    waitMs(400);
  }
  setLeds(0);
  Serial.printf("High score: %d\n", highScore);
}

void playGame() {
  int score = 0, level = 0;
  lastCommand = CMD_NONE;
  showScore(0);
  showLevel(level);
  playVoiceAndWait("/voice/intro.wav");
  if (songCount > 0) sendAudio(AUDIO_START_SONG, random(songCount) + 1);
  waitMs(1500);  // let the music get going

  while (true) {
    resetInputs();
    uint8_t cmd = pickCommand(score);
    unsigned long limit = timeLimitFor(level);
    bool autoPass = buttonBroken(cmd);
    if (autoPass && limit > BROKEN_BUTTON_AUTO_PASS_MS) limit = BROKEN_BUTTON_AUTO_PASS_MS;
    Serial.printf("> %s  (level %d, %lu ms)\n", COMMAND_NAMES[cmd], level + 1, limit);

    // The timer starts once the voice line has finished, so the player always
    // gets the full time limit. Doing it early, mid-sentence, still counts.
    sendAudio(AUDIO_DUCK);  // dip the music a moment before the command is called
    waitMs(COMMAND_DUCK_LEAD_MS);
    uint32_t voice = playVoice(COMMAND_VOICE[cmd]);
    unsigned long issued = millis(), start = 0;
    bool timing = false;
    uint8_t input = CMD_NONE;
    while (input == CMD_NONE) {
      if (!timing && (voiceDoneId >= voice || millis() - issued > 5000)) {
        timing = true;
        start = millis();
      }
      if (timing && millis() - start >= limit) break;
      input = detectInput();
    }
    if (input == CMD_NONE && autoPass) input = cmd;  // broken button: counts as done

    if (input != cmd) {
      if (input != CMD_NONE) Serial.printf("  got: %s\n", COMMAND_NAMES[input]);
      gameOver(score, input == CMD_NONE);
      return;
    }

    score++;
    showScore(score);
    if (cmd == CMD_DRUMS) {
      sendAudio(AUDIO_DROP);  // Drums: drums + bass cut out, then come back with the boom
      waitMs(DROP_BREAK_MS + SUCCESS_GAP_MS);
    } else if (cmd == CMD_ECHO) {
      sendAudio(AUDIO_ECHO);
      waitMs(ECHO_MS * 2 / 3);  // let the echo be heard before the next command
    } else if (cmd == CMD_NEXT_TRACK) {
      sendAudio(AUDIO_NEXT_SONG);
      level++;  // new song, faster commands
      flashLevelUp(level);
      waitMs(TRANSITION_OUT_MS + 600);  // let the transition play
    } else {
      playSfx(COMMAND_SFX[cmd], COMMAND_SFX_GAIN[cmd]);
      waitMs(SUCCESS_GAP_MS);
      if (cmd == CMD_SPIN_RIGHT || cmd == CMD_SPIN_LEFT) waitForSpinToStop();
    }
    // With only one song there's no Next track to press, so level up anyway.
    if (songCount <= 1 && score % LEVEL_EVERY == 0) {
      level++;
      playSfx("/sfx/level_up.wav");
      flashLevelUp(level);
    }
  }
}

// =============================== Input test ===============================

// Guided test: asks for each command by voice, in order, until all are done.
const unsigned long TEST_REMIND_MS = 6000;  // repeat the prompt after this long
const uint8_t TEST_MAX_REMINDERS   = 3;     // then skip it as broken

bool testDone[NUM_COMMANDS];
bool testFailed[NUM_COMMANDS];
uint8_t testTarget = CMD_NONE;
uint8_t testReminders = 0;
unsigned long testPromptAt = 0;
bool testFinished = false;

uint8_t nextTestTarget() {
  sliderABase = readSlider(PIN_SLIDER_A, SLIDER_A_REVERSE);
  sliderBBase = readSlider(PIN_SLIDER_B, SLIDER_B_REVERSE);
  uint8_t fallback = CMD_NONE;
  for (uint8_t i = 0; i < NUM_COMMANDS; i++) {
    if (testDone[i]) continue;
    if (possible(i)) return i;
    if (fallback == CMD_NONE) fallback = i;
  }
  return fallback;
}

void announceTestTarget() {
  Serial.printf("Now do: %s\n", COMMAND_NAMES[testTarget]);
  playVoiceAndWait("/voice/next_one.wav");
  playVoiceAndWait(COMMAND_VOICE[testTarget]);
  resetInputs();
  testPromptAt = millis();
}

void printRawInputs() {
  Serial.printf("   raw: expander=0x%04X  echo(P07)=%d clap(P06)=%d track(P05)=%d drums(P04)=%d "
                "switch(P03)=%d enc=%d volume(35)=%d tempo(34)=%d\n",
                expanderBits, expanderLow(EXP_BTN_ECHO), expanderLow(EXP_BTN_CLAP),
                expanderLow(EXP_BTN_TRACK), expanderLow(EXP_BTN_DRUMS), readSwitch(),
                takeEncoderSteps(), readSlider(PIN_SLIDER_A, SLIDER_A_REVERSE),
                readSlider(PIN_SLIDER_B, SLIDER_B_REVERSE));
}

void finishTest() {
  testFinished = true;
  Serial.println(F("\n==== Input test complete ===="));
  bool allOk = true;
  for (uint8_t i = 0; i < NUM_COMMANDS; i++) {
    Serial.printf("  %s  %s\n", testFailed[i] ? "FAILED" : "ok    ", COMMAND_NAMES[i]);
    if (testFailed[i]) allOk = false;
  }
  Serial.println(allOk ? F("All inputs working!") : F("Check the wiring of the FAILED inputs."));
  Serial.println(F("Press the ESP32's EN button to run the test again."));
  playVoiceAndWait("/voice/test_complete.wav");
}

void inputTestLoop() {
  if (testFinished) return;

  if (testTarget == CMD_NONE) {
    testTarget = nextTestTarget();
    if (testTarget == CMD_NONE) {
      finishTest();
      return;
    }
    testReminders = 0;
    showScore(testTarget + 1);
    announceTestTarget();
  }

  uint8_t input = detectInput();
  if (input == testTarget) {
    Serial.println(F("  correct!"));
    testDone[testTarget] = true;
    // No music in test mode: Drums plays its boom, Echo and Next track just ding.
    const char *sound = testTarget == CMD_DRUMS ? "/sfx/drum_fill.wav"
                      : COMMAND_SFX[testTarget] ? COMMAND_SFX[testTarget] : "/sfx/ding.wav";
    waitForSfx(playSfx(sound, COMMAND_SFX_GAIN[testTarget]));
    if (testTarget == CMD_SPIN_RIGHT || testTarget == CMD_SPIN_LEFT) waitForSpinToStop();
    testTarget = CMD_NONE;
  } else if (input != CMD_NONE) {
    // Say what it actually detected, e.g. "That was... Tempo down!"
    Serial.printf("  that was: %s\n", COMMAND_NAMES[input]);
    playVoiceAndWait("/voice/that_was.wav");
    playVoiceAndWait(COMMAND_VOICE[input]);
    announceTestTarget();
  } else if (millis() - testPromptAt >= TEST_REMIND_MS) {
    printRawInputs();
    if (++testReminders > TEST_MAX_REMINDERS) {
      Serial.printf("  skipping (no response): %s\n", COMMAND_NAMES[testTarget]);
      testDone[testTarget] = testFailed[testTarget] = true;
      playVoiceAndWait("/voice/skipping.wav");
      testTarget = CMD_NONE;
    } else {
      announceTestTarget();
    }
  }
}

// ================================= Setup =================================

void setup() {
  Serial.begin(115200);
  analogReadResolution(12);

  display.setBrightness(5);
  display.setSegments(SEG_PLAY);
  for (uint8_t pin : LED_PINS) pinMode(pin, OUTPUT);
  setLeds(0);

  prefs.begin("djbopit");
  highScore = prefs.getInt("high", 0);

  // IO expander: writing all 1s makes every pin an input.
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL, 400000);
  Wire.beginTransmission(EXPANDER_ADDR);
  Wire.write(0xFF);
  Wire.write(0xFF);
  if (Wire.endTransmission() != 0) {
    Serial.println(F("IO expander not found: check SDA 21, SCL 22, 3V3 and GND (address 0x20)."));
    display.setSegments(SEG_IO_ERR);
    while (true) delay(1000);
  }
  uint16_t bits;
  if (readExpander(bits)) expanderBits = bits;
  xTaskCreatePinnedToCore(expanderTask, "expander", 4096, nullptr, 4, &expanderTaskHandle, 1);
  pinMode(PIN_EXP_INT, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(PIN_EXP_INT), expanderISR, FALLING);

#if LAPTOP_AUDIO
  // The laptop plays everything from its own copy of the files; it tells us
  // how many songs there are once it connects.
  Serial.println(F("Laptop audio mode: run laptop_audio_esp32.py on the laptop."));
#else
  SPI.begin(PIN_SD_SCK, PIN_SD_MISO, PIN_SD_MOSI, PIN_SD_CS);
  // 20 MHz keeps up with four stems at once. Drop to 10000000 if files fail to read.
  // Up to 8 open files: 4 stems + voice + sound effect, with room to spare.
  if (!SD.begin(PIN_SD_CS, SPI, 20000000, "/sd", 8)) {
    Serial.println(F("SD card not found: check the reader's wiring and that the card is FAT32."));
    display.setSegments(SEG_SD_ERR);
    while (true) delay(1000);
  }
  char path[40];
  while (true) {
    snprintf(path, sizeof(path), "/music/song%02d/drums.wav", songCount + 1);
    if (!SD.exists(path)) break;
    songCount++;
  }
  Serial.printf("Found %d songs.\n", songCount);

  // PCM5102A DAC over I2S. Its SCK pin is held low so it makes its own clock.
  pinMode(PIN_DAC_SCK, OUTPUT);
  digitalWrite(PIN_DAC_SCK, LOW);
  i2s.setPins(PIN_I2S_BCK, PIN_I2S_LRCK, PIN_I2S_DIN);
  if (!i2s.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
    Serial.println(F("I2S (DAC) failed to start."));
  }
  audioQueue = xQueueCreate(8, sizeof(AudioCmd));
  xTaskCreatePinnedToCore(audioTask, "audio", 8192, nullptr, 5, nullptr, 0);
#endif

  resetInputs();
  updateLiveControls();
  Serial.printf("DJ Bop-It ready. High score: %d\n", highScore);
#if INPUT_TEST_MODE
  display.setSegments(SEG_TEST);
#endif
}

void loop() {
#if INPUT_TEST_MODE
  inputTestLoop();
#else
  waitForStart();
  playGame();
#endif
}
