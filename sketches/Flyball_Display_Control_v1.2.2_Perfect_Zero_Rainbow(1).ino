#include <Arduino.h>
#include <esp_arduino_version.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <Adafruit_NeoPixel.h>

// FLYBALL DISPLAY CONTROL BOX - XIAO ESP32-C3
// Firmware v1.2.2 (2026-11-08): rainbow displays 0.00 only; LED brightness 200.
// Based on v1.2.1; preserve replacement Master MAC and ESP-NOW protocol.
// Commands 6/7 start a local 60/120-second countdown. Command 4 retained for legacy compatibility.
// Arduino-ESP32 core 2.x and 3.x supported.
// Requires Adafruit NeoPixel library.
// EJS STA MAC:     AC:27:6E:81:7E:BC (replacement XIAO)
// Display STA MAC: 44:B1:76:5E:71:80
// Both devices must use ESP-NOW channel 1.

constexpr uint8_t BLUE_PIN = 2; // XIAO D0
constexpr uint8_t RED_PIN  = 3; // XIAO D1
constexpr uint16_t LED_COUNT = 211;
constexpr uint8_t BRIGHTNESS = 200;
constexpr uint8_t ESPNOW_CHANNEL = 1;
constexpr uint32_t PROTOCOL_MAGIC = 0x464C5942UL; // 'FLYB'
constexpr uint8_t PROTOCOL_VERSION = 1;
constexpr uint8_t EJS_MAC[6] = {0xAC, 0x27, 0x6E, 0x81, 0x7E, 0xBC};

// EJS MUST use the exact same packed structure and constants.
// All numeric fields are little-endian on ESP32.
enum Command : uint8_t {
  CMD_BLANK = 1,       // lane 0=blue, 1=red, 2=both
  CMD_TIME = 2,        // value = magnitude in milliseconds, flags bit0 = negative
  CMD_NT = 3,          // lane 0 or 1
  CMD_WARMUP = 4,      // value = seconds remaining (0..120), lane 0, 1 or 2
  CMD_PERFECT = 5,     // chasing rainbow, lane 0 or 1
  CMD_WARMUP_120 = 6,  // one-shot local 120-second countdown
  CMD_WARMUP_60 = 7    // one-shot local 60-second countdown
};
constexpr uint8_t FLAG_NEGATIVE = 0x01;
constexpr uint8_t LANE_BLUE = 0;
constexpr uint8_t LANE_RED = 1;
constexpr uint8_t LANE_BOTH = 2;

struct __attribute__((packed)) DisplayMessage {
  uint32_t magic;
  uint8_t version;
  uint8_t command;
  uint8_t lane;
  uint8_t flags;
  int32_t value;
  uint32_t sequence; // Reserved for future diagnostics; not used for filtering.
};
static_assert(sizeof(DisplayMessage) == 16, "Protocol size must be 16 bytes");

Adafruit_NeoPixel blue(LED_COUNT, BLUE_PIN, NEO_GRB + NEO_KHZ800);
Adafruit_NeoPixel red(LED_COUNT, RED_PIN, NEO_GRB + NEO_KHZ800);
Adafruit_NeoPixel* strips[2] = {&blue, &red};

// Digit positions left to right: tens, units, tenths, hundredths.
constexpr uint16_t DIGIT_BASE[2][4] = {
  {159, 107, 52, 0},   // BLUE
  {0, 52, 107, 159}    // RED
};
constexpr uint16_t DECIMAL_BASE = 104; // LEDs 104,105,106 on both lanes

// Standard 7-segment names A top, B upper-right, C lower-right,
// D bottom, E lower-left, F upper-left, G middle.
enum Segment : uint8_t { A, B, C, D, E, F, G };
constexpr uint8_t BIT_A = 1 << A;
constexpr uint8_t BIT_B = 1 << B;
constexpr uint8_t BIT_C = 1 << C;
constexpr uint8_t BIT_D = 1 << D;
constexpr uint8_t BIT_E = 1 << E;
constexpr uint8_t BIT_F = 1 << F;
constexpr uint8_t BIT_G = 1 << G;

// Each digit is 52 LEDs. Sequence and lengths confirmed physically.
constexpr uint8_t SEG_ORDER[2][7] = {
  {D, E, F, A, B, C, G}, // BLUE: 8,7,7,8,7,7,8
  {E, F, A, B, C, D, G}  // RED:  7,7,8,7,7,8,8
};
constexpr uint8_t SEG_LENGTH[2][7] = {
  {8, 7, 7, 8, 7, 7, 8},
  {7, 7, 8, 7, 7, 8, 8}
};

// Standard seven-segment digits, 0-9.
constexpr uint8_t NUMBER_MASKS[10] = {
  BIT_A|BIT_B|BIT_C|BIT_D|BIT_E|BIT_F,       // 0
  BIT_B|BIT_C,                               // 1
  BIT_A|BIT_B|BIT_D|BIT_E|BIT_G,             // 2
  BIT_A|BIT_B|BIT_C|BIT_D|BIT_G,             // 3
  BIT_B|BIT_C|BIT_F|BIT_G,                   // 4
  BIT_A|BIT_C|BIT_D|BIT_F|BIT_G,             // 5
  BIT_A|BIT_C|BIT_D|BIT_E|BIT_F|BIT_G,       // 6
  BIT_A|BIT_B|BIT_C,                         // 7
  BIT_A|BIT_B|BIT_C|BIT_D|BIT_E|BIT_F|BIT_G, // 8
  BIT_A|BIT_B|BIT_C|BIT_D|BIT_F|BIT_G        // 9
};

// NT design agreed: N = C,E,G; T = D,E,F,G.
constexpr uint8_t LETTER_N = BIT_C|BIT_E|BIT_G;
constexpr uint8_t LETTER_T = BIT_D|BIT_E|BIT_F|BIT_G;

bool warmupLocalActive[2] = {false, false};
uint32_t warmupLocalStartMs[2] = {0, 0};
uint16_t warmupLocalDurationSec[2] = {0, 0};
int32_t warmupLastRenderedSec[2] = {-1, -1};

bool rainbowActive[2] = {false, false};
bool zeroFlashActive[2] = {false, false};
bool zeroFlashVisible[2] = {false, false};
uint32_t zeroFlashLastToggleMs[2] = {0, 0};
constexpr uint32_t ZERO_FLASH_HALF_PERIOD_MS = 500;
uint32_t rainbowFrame = 0;
uint32_t lastRainbowMs = 0;
constexpr uint32_t RAINBOW_FRAME_MS = 35;

// ESP-NOW receive callback runs outside Arduino loop: queue messages.
QueueHandle_t rxQueue = nullptr;

void onPacket(const uint8_t* sender, const uint8_t* data, int length) {
  if (length != (int)sizeof(DisplayMessage)) return;
  if (memcmp(sender, EJS_MAC, 6) != 0) return;
  DisplayMessage msg;
  memcpy(&msg, data, sizeof(msg));
  if (msg.magic != PROTOCOL_MAGIC || msg.version != PROTOCOL_VERSION) return;
  if (rxQueue) xQueueSend(rxQueue, &msg, 0);
}

#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onReceive(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
  if (!info || !info->src_addr) return;
  onPacket(info->src_addr, data, len);
}
#else
void onReceive(const uint8_t* mac, const uint8_t* data, int len) {
  onPacket(mac, data, len);
}
#endif

void drawSegment(uint8_t lane, uint8_t digit, uint8_t segment, uint32_t color) {
  Adafruit_NeoPixel& strip = *strips[lane];
  uint16_t offset = DIGIT_BASE[lane][digit];
  for (uint8_t i = 0; i < 7; i++) {
    if (SEG_ORDER[lane][i] == segment) {
      for (uint8_t j = 0; j < SEG_LENGTH[lane][i]; j++)
        strip.setPixelColor(offset + j, color);
      return;
    }
    offset += SEG_LENGTH[lane][i];
  }
}

void drawGlyph(uint8_t lane, uint8_t digit, uint8_t mask, uint32_t color) {
  for (uint8_t seg = A; seg <= G; seg++)
    if (mask & (1 << seg)) drawSegment(lane, digit, seg, color);
}

void drawDecimal(uint8_t lane, uint32_t color) {
  for (uint16_t p = DECIMAL_BASE; p < DECIMAL_BASE + 3; p++)
    strips[lane]->setPixelColor(p, color);
}

void blankLane(uint8_t lane) {
  warmupLocalActive[lane] = false;
  zeroFlashActive[lane] = false;
  rainbowActive[lane] = false;
  strips[lane]->clear();
  strips[lane]->show();
}

// Renders a 4-digit display as TT.UU with decimal after the units digit.
// Values are the four numeric glyphs; -1 means blank, -2 means minus sign.
void renderDigits(uint8_t lane, int8_t tens, int8_t units,
                  int8_t tenths, int8_t hundredths, bool decimal) {
  zeroFlashActive[lane] = false;
  rainbowActive[lane] = false;
  Adafruit_NeoPixel& strip = *strips[lane];
  strip.clear();
  const int8_t digits[4] = {tens, units, tenths, hundredths};
  const uint32_t white = strip.Color(255, 255, 255);
  for (uint8_t d = 0; d < 4; d++) {
    if (digits[d] >= 0 && digits[d] <= 9)
      drawGlyph(lane, d, NUMBER_MASKS[digits[d]], white);
    else if (digits[d] == -2)
      drawGlyph(lane, d, BIT_G, white);
  }
  if (decimal) drawDecimal(lane, white);
  strip.show();
}

void displayTime(uint8_t lane, int32_t milliseconds, bool negative) {
  warmupLocalActive[lane] = false;
  if (milliseconds < 0) return; // Magnitude must be nonnegative.
  const uint32_t hundredths = (uint32_t)milliseconds / 10U; // truncate, don't round
  if (hundredths > 9999U) return; // maximum 99.99 seconds
  const int8_t tens = (hundredths >= 1000U) ? (hundredths / 1000U) : -1;
  const int8_t units = (hundredths / 100U) % 10U;
  const int8_t tenths = (hundredths / 10U) % 10U;
  const int8_t hundredth = hundredths % 10U;
  // A minus sign uses the tens digit, and negative values fit within 0..9.99.
  if (negative && hundredths > 999U) return;
  renderDigits(lane, negative ? -2 : tens, units, tenths, hundredth, true);
}

void displayWarmup(uint8_t lane, int32_t secondsRemaining) {
  if (secondsRemaining < 0 || secondsRemaining > 120) return;
  const int8_t minutes = secondsRemaining / 60;
  const int8_t seconds = secondsRemaining % 60;
  // '1.59' means 1 minute, 59 seconds; decimal physically after units.
  // Positions are [blank, minutes, seconds-tens, seconds-units].
  if (secondsRemaining == 0) {
    // Repeated zero packets must not restart or interrupt the flash phase.
    if (!zeroFlashActive[lane]) {
      renderDigits(lane, -1, 0, 0, 0, true);
      zeroFlashActive[lane] = true;
      zeroFlashVisible[lane] = true;
      zeroFlashLastToggleMs[lane] = millis();
    }
    return;
  }
  renderDigits(lane, -1, minutes, seconds / 10, seconds % 10, true);
}

// Start one countdown locally. No further EJS countdown packets are needed.
void startLocalWarmup(uint8_t lane, uint16_t durationSeconds) {
  if (durationSeconds != 60 && durationSeconds != 120) return;
  warmupLocalActive[lane] = true;
  warmupLocalStartMs[lane] = millis();
  warmupLocalDurationSec[lane] = durationSeconds;
  warmupLastRenderedSec[lane] = durationSeconds;
  displayWarmup(lane, durationSeconds);
  Serial.printf("LOCAL WARMUP %s: %u seconds\n", lane == LANE_BLUE ? "BLUE" : "RED", durationSeconds);
}

void updateLocalWarmups() {
  const uint32_t now = millis();
  for (uint8_t lane = 0; lane < 2; ++lane) {
    if (!warmupLocalActive[lane]) continue;
    const uint32_t elapsed = (uint32_t)(now - warmupLocalStartMs[lane]) / 1000UL;
    const int32_t remaining = elapsed >= warmupLocalDurationSec[lane]
        ? 0 : (int32_t)(warmupLocalDurationSec[lane] - elapsed);
    if (remaining == warmupLastRenderedSec[lane]) continue;
    warmupLastRenderedSec[lane] = remaining;
    displayWarmup(lane, remaining);
    if (remaining == 0) {
      warmupLocalActive[lane] = false;
      Serial.printf("LOCAL WARMUP %s: finished, flashing 0.00\n", lane == LANE_BLUE ? "BLUE" : "RED");
    }
  }
}

void displayNT(uint8_t lane) {
  warmupLocalActive[lane] = false;
  zeroFlashActive[lane] = false;
  rainbowActive[lane] = false;
  Adafruit_NeoPixel& strip = *strips[lane];
  strip.clear();
  const uint32_t white = strip.Color(255, 255, 255);
  drawGlyph(lane, 2, LETTER_N, white);
  drawGlyph(lane, 3, LETTER_T, white);
  strip.show();
}

void startRainbow(uint8_t lane) {
  warmupLocalActive[lane] = false;
  zeroFlashActive[lane] = false;
  rainbowActive[lane] = true;
  rainbowFrame = 0;
  lastRainbowMs = 0; // draw on next loop
}

void updateZeroFlashes() {
  const uint32_t now = millis();
  for (uint8_t lane = 0; lane < 2; lane++) {
    if (!zeroFlashActive[lane]) continue;
    if ((uint32_t)(now - zeroFlashLastToggleMs[lane]) < ZERO_FLASH_HALF_PERIOD_MS)
      continue;
    zeroFlashLastToggleMs[lane] = now;
    zeroFlashVisible[lane] = !zeroFlashVisible[lane];
    if (zeroFlashVisible[lane]) {
      // renderDigits clears zeroFlashActive, so restore it for ongoing flashes.
      renderDigits(lane, -1, 0, 0, 0, true);
      zeroFlashActive[lane] = true;
    } else {
      strips[lane]->clear();
      strips[lane]->show();
    }
  }
}

void updateRainbows() {
  if (!rainbowActive[0] && !rainbowActive[1]) return;
  const uint32_t now = millis();
  if (lastRainbowMs != 0 && (uint32_t)(now - lastRainbowMs) < RAINBOW_FRAME_MS)
    return;
  lastRainbowMs = now;
  rainbowFrame++;
  for (uint8_t lane = 0; lane < 2; lane++) {
    if (!rainbowActive[lane]) continue;
    Adafruit_NeoPixel& strip = *strips[lane];
    // Animate only the glyphs forming 0.00: blank tens digit,
    // zero units/tenths/hundredths and the three decimal LEDs.
    // Every other LED remains off, so the effect cannot read 88.88.
    strip.clear();
    for (uint8_t digit = 1; digit < 4; ++digit) {
      uint16_t offset = DIGIT_BASE[lane][digit];
      for (uint8_t segmentIndex = 0; segmentIndex < 7; ++segmentIndex) {
        const uint8_t segment = SEG_ORDER[lane][segmentIndex];
        const uint8_t length = SEG_LENGTH[lane][segmentIndex];
        if (NUMBER_MASKS[0] & (1U << segment)) {
          for (uint8_t j = 0; j < length; ++j) {
            const uint16_t p = offset + j;
            const uint16_t hue = (uint16_t)((uint32_t)p * 65536UL / LED_COUNT
                                             + rainbowFrame * 850UL);
            strip.setPixelColor(p, strip.gamma32(strip.ColorHSV(hue, 255, 255)));
          }
        }
        offset += length;
      }
    }
    for (uint16_t p = DECIMAL_BASE; p < DECIMAL_BASE + 3; ++p) {
      const uint16_t hue = (uint16_t)((uint32_t)p * 65536UL / LED_COUNT
                                       + rainbowFrame * 850UL);
      strip.setPixelColor(p, strip.gamma32(strip.ColorHSV(hue, 255, 255)));
    }
    strip.show();
  }
}

void handleMessage(const DisplayMessage& msg) {
  if (msg.lane > LANE_BOTH) return;
  if (msg.command < CMD_BLANK || msg.command > CMD_WARMUP_60) return;
  if (msg.lane == LANE_BOTH && msg.command != CMD_BLANK && msg.command != CMD_WARMUP &&
      msg.command != CMD_WARMUP_120 && msg.command != CMD_WARMUP_60)
    return;

  const uint8_t first = (msg.lane == LANE_BOTH) ? 0 : msg.lane;
  const uint8_t last = (msg.lane == LANE_BOTH) ? 1 : msg.lane;
  for (uint8_t lane = first; lane <= last; lane++) {
    switch (msg.command) {
      case CMD_BLANK:   blankLane(lane); break;
      case CMD_TIME:    displayTime(lane, msg.value, (msg.flags & FLAG_NEGATIVE) != 0); break;
      case CMD_NT:      displayNT(lane); break;
      case CMD_WARMUP:  warmupLocalActive[lane] = false; displayWarmup(lane, msg.value); break;
      case CMD_WARMUP_120: startLocalWarmup(lane, 120); break;
      case CMD_WARMUP_60:  startLocalWarmup(lane, 60); break;
      case CMD_PERFECT: startRainbow(lane); break;
    }
  }
  Serial.printf("RX cmd=%u lane=%u value=%ld flags=%u seq=%lu\n",
                msg.command, msg.lane, (long)msg.value,
                msg.flags, (unsigned long)msg.sequence);
}

void setup() {
  Serial.begin(115200);
  blue.begin(); red.begin();
  blue.setBrightness(BRIGHTNESS);
  red.setBrightness(BRIGHTNESS);
  blue.clear(); red.clear();
  blue.show(); red.show();

  rxQueue = xQueueCreate(16, sizeof(DisplayMessage));
  if (!rxQueue) { Serial.println("ERROR: receive queue allocation failed"); return; }

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  if (esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE) != ESP_OK)
    Serial.println("ERROR: could not set Wi-Fi channel");
  Serial.print("Display STA MAC: "); Serial.println(WiFi.macAddress());
  if (esp_now_init() != ESP_OK) {
    Serial.println("ERROR: ESP-NOW initialisation failed");
    return;
  }
  esp_now_register_recv_cb(onReceive);
  Serial.println("Display receiver ready; both lanes blank.");
}

void loop() {
  if (rxQueue) {
    DisplayMessage msg;
    while (xQueueReceive(rxQueue, &msg, 0) == pdTRUE)
      handleMessage(msg);
  }
  updateLocalWarmups();
  updateRainbows();
  updateZeroFlashes();
  delay(1);
}
