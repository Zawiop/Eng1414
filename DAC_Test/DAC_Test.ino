/*
  DAC test — plays a beeping 440 Hz tone through the PCM5102A to the aux jack.
  No SD card, IO expander or game code involved, so it shows whether the
  DAC + aux wiring works on its own.

  Same pins as DJBopIt_ESP32: BCK 25, LCK 32, DIN 33, SCK 26 (held low).
  Serial Monitor at 115200 shows whether I2S started.

  Hear the beeps  -> the DAC and aux jack work; the problem is elsewhere
                     (SD card, files, or a setting in the game sketch).
  Silence         -> it's the DAC / aux wiring or the DAC board's jumpers.
*/

#include <ESP_I2S.h>

const uint8_t PIN_I2S_BCK  = 25;
const uint8_t PIN_I2S_LRCK = 32;
const uint8_t PIN_I2S_DIN  = 33;
const uint8_t PIN_DAC_SCK  = 26;
const uint32_t SAMPLE_RATE = 22050;

I2SClass i2s;

void setup() {
  Serial.begin(115200);
  delay(500);
  pinMode(PIN_DAC_SCK, OUTPUT);
  digitalWrite(PIN_DAC_SCK, LOW);

  i2s.setPins(PIN_I2S_BCK, PIN_I2S_LRCK, PIN_I2S_DIN);
  if (i2s.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
    Serial.println("I2S started OK: you should hear a beep every second.");
  } else {
    Serial.println("I2S FAILED to start: check the ESP32 board package is version 3.x.");
  }
}

void loop() {
  static int16_t buf[256 * 2];
  static float phase = 0;
  static uint32_t samples = 0;

  for (int i = 0; i < 256; i++) {
    bool on = (samples % SAMPLE_RATE) < SAMPLE_RATE / 2;  // half a second on, half off
    int16_t v = on ? (int16_t)(10000 * sinf(phase)) : 0;
    buf[i * 2] = buf[i * 2 + 1] = v;  // left and right
    phase += 2 * PI * 440 / SAMPLE_RATE;
    if (phase > 2 * PI) phase -= 2 * PI;
    samples++;
  }
  i2s.write((uint8_t *)buf, sizeof(buf));

  static unsigned long lastPrint = 0;
  if (millis() - lastPrint > 2000) {
    lastPrint = millis();
    Serial.println("playing...");
  }
}
