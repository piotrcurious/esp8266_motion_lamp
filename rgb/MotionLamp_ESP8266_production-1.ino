/*
 * MotionLamp ESP8266 firmware
 *
 * Production-oriented revision of MotionLamp_OS v1.6.
 * Target: ESP8266 Arduino core, ESP8266WebServer, EEPROM emulation.
 *
 * IMPORTANT HARDWARE NOTES
 * ------------------------
 * 1. PIR_WAKE_BY_EXTERNAL_RESET defaults to 0. In this mode the ESP8266 stays
 *    awake and polls the PIR input, because GPIO16 cannot wake the chip from
 *    ESP.deepSleep(0). This is functionally safe but consumes more power.
 *
 * 2. Set PIR_WAKE_BY_EXTERNAL_RESET to 1 only when external hardware generates
 *    a short, clean LOW pulse on RST when motion is detected, and the PIR output
 *    is also available on PIR_PIN. Do NOT connect a PIR output directly to RST:
 *    the reset pulse must be conditioned so RST is released promptly.
 *    GPIO16 is not a deep-sleep GPIO wake input in this configuration.
 *
 * 3. CFG_PIN is GPIO0, an ESP8266 boot-strap pin. It must be HIGH when the
 *    chip resets. To enter config mode, boot with the button released, then
 *    press/hold it (GPIO0 -> GND) during the first CFG_BUTTON_WINDOW_MS.
 *    Holding GPIO0 LOW during reset can put the ESP8266 into its ROM loader.
 *
 * 4. ADC_FULL_SCALE_VOLTS is the voltage corresponding to analogRead()==1023
 *    at the board's A0 connector. Many development boards scale A0 to 3.3 V;
 *    a bare ESP8266 ADC input is 1.0 V maximum. Set this for the actual board.
 *    v_multiplier is the additional battery-divider/calibration multiplier.
 *
 * 5. RGB outputs use GPIO5 (R), GPIO4 (G), GPIO14 (B), and are active-high
 *    by default. Drive LED loads through current-limited MOSFET/transistor stages.
 *    Set RGB_OUTPUT_ACTIVE_LOW=1 only for active-low driver inputs. GPIO16/PIR_PIN
 *    is assumed active-high and must have a defined logic level.
 */

#include <Arduino.h>
#include <EEPROM.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <errno.h>
#include <stdio.h>
#include <pgmspace.h>

// -------------------------- Hardware configuration -------------------------

#define PIR_PIN                       16  // GPIO16 / D0
#define LED_RED_PIN                    5  // GPIO5 / D1; preserves original LED output
#define LED_GREEN_PIN                  4  // GPIO4 / D2
#define LED_BLUE_PIN                  14  // GPIO14 / D5
#define NUM_COLOR_CHANNELS             3
// Set to 1 only when the external RGB driver is active-low.
#ifndef RGB_OUTPUT_ACTIVE_LOW
#define RGB_OUTPUT_ACTIVE_LOW          0
#endif
#define BATT_PIN                      A0
#define CFG_PIN                        0  // GPIO0: boot strap; see note above

// Safe default: continuous polling. Define as 1 only with external reset-pulse
// hardware; can be overridden from the build environment.
#ifndef PIR_WAKE_BY_EXTERNAL_RESET
#define PIR_WAKE_BY_EXTERNAL_RESET     0
#endif

// A0 full-scale voltage at the board connector, not necessarily the ESP8266
// silicon ADC range. Use 1.0f for a bare-module ADC pin; commonly 3.3f for
// development boards with an onboard A0 divider.
#ifndef ADC_FULL_SCALE_VOLTS
#define ADC_FULL_SCALE_VOLTS         3.3f
#endif

#define NUM_ENVELOPES                  5
#define NUM_STEPS                      60
#define EEPROM_BYTES                 4096
#define MAX_STEP_DURATION_MS  4294967294UL
#define CFG_BUTTON_WINDOW_MS         2000UL
#define CFG_BUTTON_HOLD_MS             80UL
#define CONFIG_MODE_TIMEOUT_MS     120000UL
#define CONFIG_AP_CHANNEL               1

static const uint32_t STORAGE_MAGIC = 0x4D4C4332UL; // "MLC2"
static const uint16_t STORAGE_VERSION = 3;
static const uint8_t LEGACY_INIT_FLAG = 0xAB;
static const uint8_t LOOP_DISABLED = 0xFF;

#if EEPROM_BYTES > 4096
#error "ESP8266 EEPROM emulation is limited to one 4096-byte sector"
#endif

// ------------------------------- Data model --------------------------------

// Keep the original ESP8266 EEPROM stride and 32-bit duration offset. The
// three colour bytes occupy the old brightness byte plus former padding, so
// Step remains 8 bytes and stored v2 records can be migrated in place.
struct Step {
  uint8_t rgb[NUM_COLOR_CHANNELS]; // independent red, green and blue PWM values
  uint8_t reserved;                // explicit zeroed padding; keeps legacy 8-byte stride
  uint32_t durationMs;             // milliseconds; 0 means unused/end-of-profile
};

struct DeviceConfig {
  char ssid[32];
  char pass[32];
  float v_multiplier;
  float v_ranges[NUM_ENVELOPES][2];
  uint8_t loop_points[NUM_ENVELOPES]; // 0..activeSteps-1, or 0xFF to disable
  Step envelopes[NUM_ENVELOPES][NUM_STEPS];
};

struct StoredConfig {
  uint32_t magic;
  uint16_t version;
  uint16_t payloadSize;
  uint32_t crc;
  DeviceConfig config;
};

// Layout of the original firmware on ESP8266: byte + 32-bit unsigned int
// gives an 8-byte Step due to alignment. Used only for one-time migration.
struct LegacyStep {
  uint8_t brightness;
  uint32_t duration;
};

struct LegacyDeviceConfig {
  char ssid[32];
  char pass[32];
  float v_multiplier;
  float v_ranges[NUM_ENVELOPES][2];
  uint8_t loop_points[NUM_ENVELOPES];
  LegacyStep envelopes[NUM_ENVELOPES][NUM_STEPS];
};

static_assert(sizeof(uint32_t) == 4, "This firmware requires 32-bit uint32_t");
static_assert(sizeof(unsigned int) == 4, "Legacy EEPROM migration requires 32-bit unsigned int");
static_assert(sizeof(float) == 4, "Legacy EEPROM migration requires 32-bit float");
static_assert(sizeof(LegacyStep) == 8, "Unexpected legacy ESP8266 Step layout");
static_assert(offsetof(LegacyStep, duration) == 4, "Unexpected legacy Step alignment");
static_assert(sizeof(Step) == sizeof(LegacyStep), "RGB Step must preserve the legacy EEPROM stride");
static_assert(offsetof(Step, durationMs) == offsetof(LegacyStep, duration),
              "RGB Step duration must preserve the legacy EEPROM offset");
static_assert(offsetof(DeviceConfig, envelopes) == offsetof(LegacyDeviceConfig, envelopes),
              "Legacy envelope offset changed unexpectedly");
static_assert(sizeof(DeviceConfig) == sizeof(LegacyDeviceConfig), "Legacy config layout changed unexpectedly");
static_assert(offsetof(StoredConfig, config) == 12, "Stored record header layout changed unexpectedly");
static_assert(sizeof(StoredConfig) <= EEPROM_BYTES, "Stored configuration exceeds EEPROM sector");
static_assert(sizeof(LegacyDeviceConfig) <= EEPROM_BYTES - 2, "Legacy configuration exceeds EEPROM sector");

DeviceConfig cfg;
static DeviceConfig stagedCfg;
static StoredConfig storageScratch;
static char webAuthPass[32];
static char csrfToken[17];
static ESP8266WebServer server(80);

static bool eepromReady = false;
static bool envelopeRunning = false;
static bool restartRequested = false;
static uint32_t configLastActivity = 0;
static int8_t pendingTestEnv = -1;
static uint8_t activeEnvelopeIndex = 0;
static uint8_t activeStepIndex = 0;
static uint32_t activeStepStart = 0;
static bool envelopeMotionWasHigh = false;

// ------------------------------- Utilities ---------------------------------

static bool hasTerminatedString(const char *s, size_t capacity) {
  return s && memchr(s, '\0', capacity) != NULL;
}

static size_t boundedStringLength(const char *s, size_t capacity) {
  const char *end = (const char *)memchr(s, '\0', capacity);
  return end ? (size_t)(end - s) : capacity;
}

static bool printableText(const char *s, size_t length) {
  for (size_t i = 0; i < length; ++i) {
    const uint8_t c = (uint8_t)s[i];
    if (c < 0x20 || c == 0x7F) return false;
  }
  return true;
}

static bool copyText(char *dst, size_t dstSize, const String &src,
                     size_t minLength, size_t maxLength) {
  if (!dst || dstSize == 0 || src.length() < minLength || src.length() > maxLength ||
      src.length() >= dstSize) {
    return false;
  }
  // SSIDs/passwords are byte strings for the ESP8266 softAP API.
  for (size_t i = 0; i < src.length(); ++i) {
    if (src[i] == '\0' || (uint8_t)src[i] < 0x20 || (uint8_t)src[i] == 0x7F) {
      return false;
    }
  }
  memset(dst, 0, dstSize);
  memcpy(dst, src.c_str(), src.length());
  return true;
}

static bool parseFloatStrict(const String &text, float &value) {
  if (text.length() == 0 || text.length() > 24) return false;
  const char *begin = text.c_str();
  const char *cursor = begin;
  if (*cursor == '+' || *cursor == '-') ++cursor;

  bool hasDigit = false;
  while (*cursor >= '0' && *cursor <= '9') {
    hasDigit = true;
    ++cursor;
  }
  if (*cursor == '.') {
    ++cursor;
    while (*cursor >= '0' && *cursor <= '9') {
      hasDigit = true;
      ++cursor;
    }
  }
  if (!hasDigit) return false;
  if (*cursor == 'e' || *cursor == 'E') {
    ++cursor;
    if (*cursor == '+' || *cursor == '-') ++cursor;
    const char *exponentStart = cursor;
    while (*cursor >= '0' && *cursor <= '9') ++cursor;
    if (cursor == exponentStart) return false;
  }
  if (*cursor != '\0') return false;

  errno = 0;
  char *end = NULL;
  const float parsed = strtof(begin, &end);
  if (end != cursor || errno == ERANGE || !isfinite(parsed)) return false;
  value = parsed;
  return true;
}

static bool parseUnsignedStrict(const String &text, uint32_t maximum, uint32_t &value) {
  // Numeric form controls submit ASCII decimal. Reject signs, whitespace,
  // suffixes and overflow instead of relying on permissive strtoul parsing.
  if (text.length() == 0 || text.length() > 10) return false;
  uint32_t parsed = 0;
  for (size_t i = 0; i < text.length(); ++i) {
    const char c = text[i];
    if (c < '0' || c > '9') return false;
    const uint8_t digit = (uint8_t)(c - '0');
    if (digit > maximum || parsed > (maximum - digit) / 10UL) return false;
    parsed = parsed * 10U + (uint32_t)digit;
  }
  value = parsed;
  return true;
}

static bool parseDecimalToken(const char *&cursor, char delimiter,
                              uint32_t maximum, uint32_t &value) {
  if (!cursor || *cursor < '0' || *cursor > '9') return false;
  uint32_t parsed = 0;
  while (*cursor >= '0' && *cursor <= '9') {
    const uint8_t digit = (uint8_t)(*cursor - '0');
    if (digit > maximum || parsed > (maximum - digit) / 10UL) return false;
    parsed = parsed * 10U + (uint32_t)digit;
    ++cursor;
  }
  if (*cursor != delimiter) return false;
  if (delimiter != '\0') ++cursor;
  value = parsed;
  return true;
}

static bool parseStepsStrict(const String &text, Step *destination) {
  // Each record is R,G,B,durationMs. Worst case is 3*3 digits, three commas,
  // a 10-digit duration, plus a semicolon between records.
  const size_t maxTextLength = NUM_STEPS * 22U + (NUM_STEPS - 1U);
  if (!destination || text.length() == 0 || text.length() > maxTextLength) return false;

  const char *cursor = text.c_str();
  bool terminated = false;
  uint8_t activeCount = 0;

  for (uint8_t i = 0; i < NUM_STEPS; ++i) {
    uint32_t red, green, blue, duration;
    if (!parseDecimalToken(cursor, ',', 255UL, red) ||
        !parseDecimalToken(cursor, ',', 255UL, green) ||
        !parseDecimalToken(cursor, ',', 255UL, blue)) return false;
    const char durationDelimiter = (i + 1U < NUM_STEPS) ? ';' : '\0';
    if (!parseDecimalToken(cursor, durationDelimiter, MAX_STEP_DURATION_MS, duration)) return false;

    if (duration == 0) {
      terminated = true;
      if (red || green || blue) return false;
    } else {
      if (terminated) return false; // active steps must be contiguous
      ++activeCount;
    }

    destination[i].rgb[0] = (uint8_t)red;
    destination[i].rgb[1] = (uint8_t)green;
    destination[i].rgb[2] = (uint8_t)blue;
    destination[i].reserved = 0;
    destination[i].durationMs = duration;
  }
  return activeCount > 0;
}

static uint32_t crc32(const uint8_t *data, size_t length) {
  uint32_t crc = 0xFFFFFFFFUL;
  for (size_t i = 0; i < length; ++i) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; ++bit) {
      const uint32_t mask = (uint32_t)-(int32_t)(crc & 1UL);
      crc = (crc >> 1) ^ (0xEDB88320UL & mask);
    }
  }
  return ~crc;
}

static uint8_t activeStepCount(const Step *steps) {
  uint8_t count = 0;
  while (count < NUM_STEPS && steps[count].durationMs != 0) ++count;
  return count;
}

static bool validateConfig(const DeviceConfig &candidate, String *reason = NULL) {
#define INVALID_CONFIG(msg) do { if (reason) *reason = (msg); return false; } while (0)

  if (!hasTerminatedString(candidate.ssid, sizeof(candidate.ssid)) ||
      boundedStringLength(candidate.ssid, sizeof(candidate.ssid)) == 0 ||
      boundedStringLength(candidate.ssid, sizeof(candidate.ssid)) > 31 ||
      !printableText(candidate.ssid, boundedStringLength(candidate.ssid, sizeof(candidate.ssid)))) {
    INVALID_CONFIG("SSID must contain 1..31 printable bytes");
  }
  if (!hasTerminatedString(candidate.pass, sizeof(candidate.pass))) {
    INVALID_CONFIG("Wi-Fi password is not terminated");
  }
  const size_t passLength = boundedStringLength(candidate.pass, sizeof(candidate.pass));
  if (passLength < 8 || passLength > 31 || !printableText(candidate.pass, passLength)) {
    INVALID_CONFIG("Wi-Fi password must contain 8..31 printable bytes");
  }
  if (!isfinite(candidate.v_multiplier) || candidate.v_multiplier < 0.01f ||
      candidate.v_multiplier > 20.0f) {
    INVALID_CONFIG("Voltage multiplier must be between 0.01 and 20");
  }

  for (uint8_t env = 0; env < NUM_ENVELOPES; ++env) {
    const float minimum = candidate.v_ranges[env][0];
    const float maximum = candidate.v_ranges[env][1];
    if (!isfinite(minimum) || !isfinite(maximum) || minimum < 0.0f ||
        maximum > 100.0f || minimum > maximum) {
      INVALID_CONFIG("Voltage ranges must satisfy 0 <= min <= max <= 100 V");
    }

    const uint8_t count = activeStepCount(candidate.envelopes[env]);
    if (count == 0) INVALID_CONFIG("Each envelope needs at least one active step");
    for (uint8_t step = 0; step < count; ++step) {
      if (candidate.envelopes[env][step].durationMs > MAX_STEP_DURATION_MS ||
          candidate.envelopes[env][step].reserved != 0) {
        INVALID_CONFIG("Active step contains an invalid duration or reserved byte");
      }
    }
    for (uint8_t step = count; step < NUM_STEPS; ++step) {
      if (candidate.envelopes[env][step].durationMs != 0 ||
          candidate.envelopes[env][step].rgb[0] != 0 ||
          candidate.envelopes[env][step].rgb[1] != 0 ||
          candidate.envelopes[env][step].rgb[2] != 0 ||
          candidate.envelopes[env][step].reserved != 0) {
        INVALID_CONFIG("Unused steps must be zero and follow all active steps");
      }
    }
    const uint8_t loopPoint = candidate.loop_points[env];
    if (loopPoint != LOOP_DISABLED && loopPoint >= count) {
      INVALID_CONFIG("Loop point must reference an active step, or be 255 to disable looping");
    }
  }
  return true;
#undef INVALID_CONFIG
}

// Set an RGB step. The defaults intentionally use equal channel values so
// the original monochrome effects become neutral white on an RGB fixture.
static void setStepRGB(Step &step, uint8_t red, uint8_t green, uint8_t blue,
                      uint32_t durationMs) {
  step.rgb[0] = red;
  step.rgb[1] = green;
  step.rgb[2] = blue;
  step.reserved = 0;
  step.durationMs = durationMs;
}

// ----------------------------- Default profiles ----------------------------

static void loadDefaults(DeviceConfig &out) {
  memset(&out, 0, sizeof(out));
  memcpy(out.ssid, "MotionLampAP", sizeof("MotionLampAP"));
  // Device-specific initial credential avoids shipping every unit with the
  // same public default. This is not a cryptographic secret; change it in UI.
  snprintf(out.pass, sizeof(out.pass), "ML%08lX", (unsigned long)ESP.getChipId());
  out.v_multiplier = 2.0f;

  // Env 0: warm amber fade in, hold, fade out. Loop at the hold step.
  for (uint8_t i = 0; i < 10; ++i) {
    const uint8_t red = (uint8_t)((i + 1) * 25);
    setStepRGB(out.envelopes[0][i], red, (uint8_t)(red * 96U / 255U),
               (uint8_t)(red * 12U / 255U), 100);
  }
  setStepRGB(out.envelopes[0][10], 255, 96, 12, 5000);
  for (uint8_t i = 0; i < 10; ++i) {
    const uint8_t red = (uint8_t)(255 - (i + 1) * 25);
    setStepRGB(out.envelopes[0][11 + i], red, (uint8_t)(red * 96U / 255U),
               (uint8_t)(red * 12U / 255U), 100);
  }
  out.v_ranges[0][0] = 4.0f;
  out.v_ranges[0][1] = 5.0f;
  out.loop_points[0] = 10;

  // Env 1: three cyan pulses with a slight red component.
  for (uint8_t pulse = 0; pulse < 3; ++pulse) {
    for (uint8_t i = 0; i < 5; ++i) {
      const uint8_t level = (uint8_t)((i + 1) * 51);
      setStepRGB(out.envelopes[1][pulse * 10 + i], (uint8_t)(level / 6U), level, level, 100);
    }
    for (uint8_t i = 0; i < 5; ++i) {
      const uint8_t level = (uint8_t)(255 - (i + 1) * 51);
      setStepRGB(out.envelopes[1][pulse * 10 + 5 + i], (uint8_t)(level / 6U), level, level, 100);
    }
  }
  out.v_ranges[1][0] = 3.7f;
  out.v_ranges[1][1] = 4.0f;
  out.loop_points[1] = 0;

  // Env 2: alternating red/blue double-flash strobe.
  for (uint8_t i = 0; i < 10; ++i) {
    setStepRGB(out.envelopes[2][i * 4 + 0], 255, 0, 0, 100);
    setStepRGB(out.envelopes[2][i * 4 + 1], 0, 0, 0, 100);
    setStepRGB(out.envelopes[2][i * 4 + 2], 0, 0, 255, 100);
    setStepRGB(out.envelopes[2][i * 4 + 3], 0, 0, 0, 700);
  }
  out.v_ranges[2][0] = 3.4f;
  out.v_ranges[2][1] = 3.7f;
  out.loop_points[2] = 0;

  // Env 3: very dim warm night light.
  setStepRGB(out.envelopes[3][0], 32, 8, 1, 30000);
  out.v_ranges[3][0] = 3.2f;
  out.v_ranges[3][1] = 3.4f;
  out.loop_points[3] = 0;

  // Env 4: rapid red/blue alternating alert (60 steps).
  for (uint8_t i = 0; i < NUM_STEPS; i += 2) {
    setStepRGB(out.envelopes[4][i], 255, 0, 0, 200);
    setStepRGB(out.envelopes[4][i + 1], 0, 0, 255, 200);
  }
  out.v_ranges[4][0] = 0.0f;
  out.v_ranges[4][1] = 3.2f;
  out.loop_points[4] = 0;
}

// ------------------------------- Persistence --------------------------------

static bool saveConfigToEEPROM(const DeviceConfig &source) {
  if (!eepromReady || !validateConfig(source)) return false;

  memset(&storageScratch, 0, sizeof(storageScratch));
  storageScratch.magic = STORAGE_MAGIC;
  storageScratch.version = STORAGE_VERSION;
  storageScratch.payloadSize = sizeof(DeviceConfig);
  memcpy(&storageScratch.config, &source, sizeof(DeviceConfig));
  storageScratch.crc = crc32((const uint8_t *)&storageScratch.config, sizeof(DeviceConfig));

  EEPROM.put(0, storageScratch);
  return EEPROM.commit();
}

static void expandLegacyBrightnessToRGB(DeviceConfig &destination) {
  // RGB Step deliberately preserves the old 8-byte stride and duration offset.
  // The first byte in each old step is brightness; replicate it to all three
  // channels so old monochrome profiles become neutral white on RGB hardware.
  for (uint8_t env = 0; env < NUM_ENVELOPES; ++env) {
    for (uint8_t step = 0; step < NUM_STEPS; ++step) {
      const uint8_t oldBrightness = destination.envelopes[env][step].rgb[0];
      destination.envelopes[env][step].rgb[1] = oldBrightness;
      destination.envelopes[env][step].rgb[2] = oldBrightness;
      destination.envelopes[env][step].reserved = 0;
    }
  }
}

static bool migrateVersion2Config(DeviceConfig &destination) {
  // v2 used the same field offsets and 8-byte Step stride, but only one
  // brightness byte. Validate the original payload CRC before transforming it.
  EEPROM.get(0, storageScratch);
  if (storageScratch.magic != STORAGE_MAGIC || storageScratch.version != 2 ||
      storageScratch.payloadSize != sizeof(DeviceConfig) ||
      storageScratch.crc != crc32((const uint8_t *)&storageScratch.config, sizeof(DeviceConfig))) {
    return false;
  }
  memcpy(&destination, &storageScratch.config, sizeof(destination));
  expandLegacyBrightnessToRGB(destination);
  return validateConfig(destination);
}

static bool migrateLegacyConfig(DeviceConfig &destination) {
  if (EEPROM.read(1) != LEGACY_INIT_FLAG) return false;

  // The static assertions prove that the original EEPROM layout and current
  // RGB layout have identical size/offsets. Read into static staging RAM.
  EEPROM.get(2, destination);
  expandLegacyBrightnessToRGB(destination);
  return validateConfig(destination);
}

static void loadConfiguration() {
  if (eepromReady) {
    EEPROM.get(0, storageScratch);
    if (storageScratch.magic == STORAGE_MAGIC &&
        storageScratch.version == STORAGE_VERSION &&
        storageScratch.payloadSize == sizeof(DeviceConfig) &&
        storageScratch.crc == crc32((const uint8_t *)&storageScratch.config, sizeof(DeviceConfig)) &&
        validateConfig(storageScratch.config)) {
      memcpy(&cfg, &storageScratch.config, sizeof(cfg));
      Serial.println(F("Loaded versioned configuration"));
      return;
    }

    if (migrateVersion2Config(stagedCfg)) {
      memcpy(&cfg, &stagedCfg, sizeof(cfg));
      if (saveConfigToEEPROM(cfg)) {
        Serial.println(F("Migrated version-2 RGB-compatible configuration"));
      } else {
        Serial.println(F("Version-2 configuration loaded, but migration save failed"));
      }
      return;
    }

    if (migrateLegacyConfig(stagedCfg)) {
      memcpy(&cfg, &stagedCfg, sizeof(cfg));
      if (saveConfigToEEPROM(cfg)) {
        Serial.println(F("Migrated legacy EEPROM configuration"));
      } else {
        Serial.println(F("Legacy configuration loaded, but migration save failed"));
      }
      return;
    }
  }

  loadDefaults(cfg);
  if (eepromReady && saveConfigToEEPROM(cfg)) {
    Serial.println(F("Defaults saved to EEPROM"));
  } else {
    Serial.println(F("Using defaults in RAM; EEPROM unavailable or write failed"));
  }
}

// ------------------------------- Battery ADC -------------------------------

static float readBatteryVoltage() {
  // One conversion per request. The ESP8266 core may cache ADC values when
  // analogRead() is called more often than its Wi-Fi-safe sampling interval.
  const uint16_t raw = (uint16_t)analogRead(BATT_PIN);
  return ((float)raw * ADC_FULL_SCALE_VOLTS / 1023.0f) * cfg.v_multiplier;
}

static int8_t selectEnvelopeForVoltage(float voltage) {
  if (!isfinite(voltage)) return -1;
  // Preserve the original first-match priority when ranges touch or overlap.
  for (uint8_t env = 0; env < NUM_ENVELOPES; ++env) {
    if (voltage >= cfg.v_ranges[env][0] && voltage <= cfg.v_ranges[env][1]) {
      return (int8_t)env;
    }
  }
  return -1;
}

// ------------------------------- LED engine ---------------------------------

static void writeColorPin(uint8_t pin, uint8_t level) {
#if RGB_OUTPUT_ACTIVE_LOW
  analogWrite(pin, (uint8_t)(255U - level));
#else
  analogWrite(pin, level);
#endif
}

static void setLed(uint8_t red, uint8_t green, uint8_t blue) {
  writeColorPin(LED_RED_PIN, red);
  writeColorPin(LED_GREEN_PIN, green);
  writeColorPin(LED_BLUE_PIN, blue);
}

static void setLed(const Step &step) {
  setLed(step.rgb[0], step.rgb[1], step.rgb[2]);
}

static void setLedOff() {
  setLed(0, 0, 0);
}

static bool startEnvelope(uint8_t envIndex) {
  if (envIndex >= NUM_ENVELOPES || envelopeRunning) return false;
  if (activeStepCount(cfg.envelopes[envIndex]) == 0) return false;

  activeEnvelopeIndex = envIndex;
  activeStepIndex = 0;
  activeStepStart = millis();
  envelopeMotionWasHigh = (digitalRead(PIR_PIN) == HIGH);
  envelopeRunning = true;
  setLed(cfg.envelopes[activeEnvelopeIndex][activeStepIndex]);
  return true;
}

static void stopEnvelope() {
  setLedOff();
  envelopeRunning = false;
}

// Non-blocking envelope scheduler. Time comparisons use unsigned subtraction,
// so millis() rollover is safe. If HTTP servicing delays a tick, elapsed steps
// are advanced without accumulating timing drift.
static void updateEnvelope() {
  if (!envelopeRunning) return;

  const uint32_t now = millis();
  const uint8_t stepCount = activeStepCount(cfg.envelopes[activeEnvelopeIndex]);
  const bool motionNow = (digitalRead(PIR_PIN) == HIGH);
  const uint8_t loopPoint = cfg.loop_points[activeEnvelopeIndex];

  if (motionNow && !envelopeMotionWasHigh) {
    envelopeMotionWasHigh = true;
    if (loopPoint != LOOP_DISABLED && loopPoint < stepCount) {
      activeStepIndex = loopPoint;
      activeStepStart = now;
      setLed(cfg.envelopes[activeEnvelopeIndex][activeStepIndex]);
      return;
    }
  } else if (!motionNow) {
    envelopeMotionWasHigh = false;
  }

  while (envelopeRunning) {
    const uint32_t duration = cfg.envelopes[activeEnvelopeIndex][activeStepIndex].durationMs;
    if ((uint32_t)(now - activeStepStart) < duration) return;

    activeStepStart += duration;
    ++activeStepIndex;
    if (activeStepIndex >= stepCount) {
      stopEnvelope();
      return;
    }
    setLed(cfg.envelopes[activeEnvelopeIndex][activeStepIndex]);
  }
}

// ------------------------------- Config UI ----------------------------------

static const char PAGE_HEAD[] PROGMEM = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Motion Lamp</title>
<style>
:root{color-scheme:dark}body{background:#111;color:#b8ffb8;font:14px/1.45 monospace;padding:14px;margin:0}
h1{color:#5ff;text-shadow:0 0 8px #088}h3{color:#f7f;border-bottom:1px solid #a4a;padding:5px 0}
.dash,.panel{border:1px solid #077;padding:12px;margin:12px 0;background:#00131a}
.table-wrap{overflow-x:auto}table{border-collapse:collapse;width:100%;min-width:760px;margin:10px 0}
th,td{border:1px solid #444;padding:6px;text-align:left;vertical-align:top}th{background:#222;color:#f7f}
input,textarea{box-sizing:border-box;background:#000;color:#8ff;border:1px solid #088;padding:6px;font:inherit;max-width:100%}
input[type=text],input[type=password],input[type=number]{width:100%;min-width:70px}
input[type=submit],button{background:#077;color:#fff;border:0;padding:9px 12px;margin:3px;cursor:pointer;font:inherit;font-weight:bold}
button:hover,input[type=submit]:hover{background:#0aa}.visual{white-space:normal;cursor:crosshair;min-width:250px;line-height:1}
.visual span{display:inline-block;width:7px;height:13px;margin:1px;border:1px solid #444;box-sizing:border-box;vertical-align:middle}.visual span.sel{outline:2px solid #fff;outline-offset:1px}.hint{color:#999;font-size:12px}.actions{white-space:nowrap}a{color:#5ff}
@media(max-width:600px){body{padding:8px}.panel,.dash{padding:8px}}
</style></head><body><h1>&gt; MOTION_LAMP_OS</h1>
)HTML";

static const char PAGE_SCRIPT[] PROGMEM = R"HTML(
<script>
let curEnv=-1,curStep=0;
function selStep(e,s){clearSel();curEnv=e;curStep=s;updateSel();const cell=document.getElementById('v'+e+'_'+s);if(cell)cell.focus();}
function clearSel(){if(curEnv<0)return;let el=document.getElementById('v'+curEnv+'_'+curStep);if(el)el.classList.remove('sel');}
function updateSel(){if(curEnv<0)return;let el=document.getElementById('v'+curEnv+'_'+curStep);if(el)el.classList.add('sel');}
function updateRgbCell(env,step,parts){
  const cell=document.getElementById('v'+env+'_'+step);
  if(cell)cell.style.backgroundColor='rgb('+parts[0]+','+parts[1]+','+parts[2]+')';
}
document.addEventListener('keydown',function(e){
  if(curEnv<0)return;
  const target=e.target;
  if(target&&(target.matches('input,textarea,select,button,a')||target.isContentEditable))return;
  if(!['ArrowLeft','ArrowRight','ArrowUp','ArrowDown'].includes(e.key))return;
  e.preventDefault();clearSel();
  if(e.key==='ArrowLeft')curStep=Math.max(0,curStep-1);
  else if(e.key==='ArrowRight')curStep=Math.min(59,curStep+1);
  else{
    const ta=document.getElementById('steps'+curEnv);const rows=ta.value.split(';');
    const parts=rows[curStep].split(',');
    const channel=parseInt(document.getElementById('editChannel').value,10);
    const duration=parseInt(parts[3],10)||0;
    if(duration<=0){document.getElementById('testStatus').textContent='Unused steps have no duration and cannot be colour-edited.';updateSel();return;}
    let level=parseInt(parts[channel],10)||0;
    level=e.key==='ArrowUp'?Math.min(255,level+15):Math.max(0,level-15);
    parts[channel]=String(level);rows[curStep]=parts.join(',');ta.value=rows.join(';');
    updateRgbCell(curEnv,curStep,parts);
  }
  updateSel();
});
function runTest(env){
  fetch('/test?env='+env+'&csrf='+encodeURIComponent(document.getElementById('csrfToken').value),{method:'POST'}).then(r=>r.text())
  .then(t=>{document.getElementById('testStatus').textContent=t;})
  .catch(()=>{document.getElementById('testStatus').textContent='Test request failed';});
}
function stopTest(){
  fetch('/stop?csrf='+encodeURIComponent(document.getElementById('csrfToken').value),{method:'POST'}).then(r=>r.text())
  .then(t=>{document.getElementById('testStatus').textContent=t;})
  .catch(()=>{document.getElementById('testStatus').textContent='Stop request failed';});
}
</script></body></html>
)HTML";

static void sendFlash(const char *progmemText) {
  if (!progmemText) return;
  char chunk[192];
  size_t remaining = strlen_P(progmemText);
  while (remaining) {
    const size_t count = remaining < sizeof(chunk) - 1 ? remaining : sizeof(chunk) - 1;
    memcpy_P(chunk, progmemText, count);
    chunk[count] = '\0';
    server.sendContent(String(chunk));
    progmemText += count;
    remaining -= count;
    yield();
  }
}

static String htmlEscape(const char *value) {
  String escaped;
  if (!value) return escaped;
  escaped.reserve(strlen(value) + 8);
  for (const char *p = value; *p; ++p) {
    switch (*p) {
      case '&': escaped += F("&amp;"); break;
      case '<': escaped += F("&lt;"); break;
      case '>': escaped += F("&gt;"); break;
      case '"': escaped += F("&quot;"); break;
      case '\'': escaped += F("&#39;"); break;
      default: escaped += *p; break;
    }
  }
  return escaped;
}

static bool authorizeRequest() {
  if (server.authenticate("admin", webAuthPass)) {
    configLastActivity = millis();
    return true;
  }
  server.requestAuthentication();
  return false;
}

static bool verifyCsrfToken() {
  const String &supplied = server.arg("csrf");
  if (supplied.length() != 16) return false;
  uint8_t difference = 0;
  for (uint8_t i = 0; i < 16; ++i) {
    difference |= (uint8_t)((uint8_t)supplied[i] ^ (uint8_t)csrfToken[i]);
  }
  return difference == 0;
}

static void handleRoot() {
  if (!authorizeRequest()) return;

  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("X-Content-Type-Options", "nosniff");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");
  sendFlash(PAGE_HEAD);

  String dashboard;
  dashboard.reserve(240);
  dashboard += F("<div class='dash'><h3>[SYSTEM_DASHBOARD]</h3>BATTERY: ");
  dashboard += String(readBatteryVoltage(), 2);
  dashboard += F(" V<br>UPTIME: ");
  dashboard += String((uint32_t)(millis() / 1000UL));
  dashboard += F(" s<br>FREE HEAP: ");
  dashboard += String(ESP.getFreeHeap());
  dashboard += F(" bytes</div>");
  dashboard += F("<p class='hint'>[EDIT] Click a colour swatch to select a step. Choose R, G or B below; arrow keys adjust the selected channel. ");
  dashboard += F("GPIO0 must be HIGH during reset. Within 2 seconds after boot, hold CFG to GND for at least 80 ms to enter setup. Motion takes priority over setup entry.</p>");
  server.sendContent(dashboard);

  server.sendContent(F("<form method='post' action='/config' id='cfgForm' accept-charset='utf-8'>"));
  server.sendContent(F("<input type='hidden' id='csrfToken' name='csrf' value='"));
  server.sendContent(String(csrfToken));
  server.sendContent(F("'>"));
  server.sendContent(F("<div class='panel'><h3>[WIFI_AND_CALIBRATION]</h3>"));
  server.sendContent(F("SSID: <input type='text' name='ssid' maxlength='31' required value='"));
  server.sendContent(htmlEscape(cfg.ssid));
  server.sendContent(F("'><br>AP PASSWORD: <input type='password' name='pass' maxlength='31' "));
  server.sendContent(F("autocomplete='new-password' placeholder='leave blank to keep current'><br>"));
  server.sendContent(F("V_MULT: <input type='number' name='vmult' min='0.01' max='20' step='0.01' required value='"));
  server.sendContent(String(cfg.v_multiplier, 4));
  server.sendContent(F("'><p class='hint'>Password is not displayed. Wi-Fi credentials take effect after restart. "));
  server.sendContent(F("HTTP login: admin / password currently used by this AP. Saved credentials apply after restart.</p></div>"));

  server.sendContent(F("<p>EDIT CHANNEL: <select id='editChannel'><option value='0'>RED</option><option value='1'>GREEN</option><option value='2'>BLUE</option></select></p>"));
  server.sendContent(F("<p class='hint'>Each step stores R,G,B values from 0 to 255 plus its duration. Select a swatch, choose a channel, then use Up/Down to change it; Left/Right selects the previous/next step.</p>"));
  server.sendContent(F("<div class='table-wrap'><table><tr><th>Env</th><th>Min V</th><th>Max V</th><th>Loop Pt</th><th>RGB Profile</th><th>Test</th></tr>"));
  for (uint8_t env = 0; env < NUM_ENVELOPES; ++env) {
    String row;
    row.reserve(300);
    row += F("<tr><td>"); row += String(env); row += F("</td><td><input type='number' name='vmin");
    row += String(env); row += F("' min='0' max='100' step='0.01' required value='");
    row += String(cfg.v_ranges[env][0], 3); row += F("'></td><td><input type='number' name='vmax");
    row += String(env); row += F("' min='0' max='100' step='0.01' required value='");
    row += String(cfg.v_ranges[env][1], 3); row += F("'></td><td><input type='number' name='lp");
    row += String(env); row += F("' min='0' max='255' step='1' required value='");
    row += String(cfg.loop_points[env]); row += F("'></td><td><div class='visual' onclick='selStep(");
    row += String(env); row += F(",0)' id='visCont"); row += String(env); row += F("'>");
    server.sendContent(row);

    String visualChunk;
    visualChunk.reserve(480);
    for (uint8_t step = 0; step < NUM_STEPS; ++step) {
      char spanBuffer[160];
      const Step &rgbStep = cfg.envelopes[env][step];
      snprintf(spanBuffer, sizeof(spanBuffer),
               "<span id='v%u_%u' tabindex='0' title='R:%u G:%u B:%u' style='background-color:rgb(%u,%u,%u)' onclick='selStep(%u,%u);event.stopPropagation();'></span>",
               (unsigned)env, (unsigned)step,
               (unsigned)rgbStep.rgb[0], (unsigned)rgbStep.rgb[1], (unsigned)rgbStep.rgb[2],
               (unsigned)rgbStep.rgb[0], (unsigned)rgbStep.rgb[1], (unsigned)rgbStep.rgb[2],
               (unsigned)env, (unsigned)step);
      visualChunk += spanBuffer;
      if (visualChunk.length() >= 400) {
        server.sendContent(visualChunk);
        visualChunk = "";
      }
    }
    if (visualChunk.length()) server.sendContent(visualChunk);
    server.sendContent(F("</div></td><td class='actions'><button type='button' onclick='runTest("));
    server.sendContent(String(env));
    server.sendContent(F(")'>RUN</button></td></tr>"));
  }
  server.sendContent(F("</table></div>"));

  for (uint8_t env = 0; env < NUM_ENVELOPES; ++env) {
    String name = F("<textarea name='steps");
    name += String(env); name += F("' id='steps"); name += String(env);
    name += F("' style='display:none'>");
    server.sendContent(name);

    String stepsChunk;
    stepsChunk.reserve(480);
    for (uint8_t step = 0; step < NUM_STEPS; ++step) {
      char numericBuffer[32];
      const Step &rgbStep = cfg.envelopes[env][step];
      snprintf(numericBuffer, sizeof(numericBuffer), "%u,%u,%u,%lu",
               (unsigned)rgbStep.rgb[0], (unsigned)rgbStep.rgb[1], (unsigned)rgbStep.rgb[2],
               (unsigned long)rgbStep.durationMs);
      if (step) stepsChunk += ';';
      stepsChunk += numericBuffer;
      if (stepsChunk.length() >= 400) {
        server.sendContent(stepsChunk);
        stepsChunk = "";
      }
    }
    if (stepsChunk.length()) server.sendContent(stepsChunk);
    server.sendContent(F("</textarea>"));
  }

  server.sendContent(F("<p><input type='submit' value='SAVE_CONFIGURATION'></p></form>"));
  server.sendContent(F("<div class='panel'><h3>[TEST_STATUS]</h3><span id='testStatus'>Ready</span> "));
  server.sendContent(F("<button type='button' onclick='stopTest()'>STOP TEST</button></div>"));
  sendFlash(PAGE_SCRIPT);
  server.sendContent(String()); // emits the zero-length terminal chunk
}

static void sendConfigError(uint16_t status, const __FlashStringHelper *message) {
  String response = F("<!doctype html><html><body style='background:#111;color:#f88;font-family:monospace;padding:24px'><h2>CONFIGURATION_REJECTED</h2><p>");
  response += message;
  response += F("</p><p><a style='color:#5ff' href='/'>Return to editor</a></p></body></html>");
  server.send(status, "text/html; charset=utf-8", response);
}

static void handleConfig() {
  if (!authorizeRequest()) return;
  if (!verifyCsrfToken()) {
    server.send(403, "text/plain", "Invalid CSRF token.");
    return;
  }
  if (envelopeRunning || pendingTestEnv >= 0) {
    sendConfigError(409, F("An envelope is running or queued. Wait until the test finishes, then save."));
    return;
  }

  memcpy(&stagedCfg, &cfg, sizeof(cfg));

  const String &ssid = server.arg("ssid");
  if (!copyText(stagedCfg.ssid, sizeof(stagedCfg.ssid), ssid, 1, 31)) {
    sendConfigError(400, F("SSID must contain 1..31 printable bytes."));
    return;
  }

  const String &password = server.arg("pass");
  if (password.length() != 0 &&
      !copyText(stagedCfg.pass, sizeof(stagedCfg.pass), password, 8, 31)) {
    sendConfigError(400, F("A new AP password must contain 8..31 printable bytes."));
    return;
  }

  float parsedFloat;
  if (!parseFloatStrict(server.arg("vmult"), parsedFloat)) {
    sendConfigError(400, F("V_MULT is not a valid number."));
    return;
  }
  stagedCfg.v_multiplier = parsedFloat;

  for (uint8_t env = 0; env < NUM_ENVELOPES; ++env) {
    String key;
    uint32_t parsedInteger;

    key = F("vmin"); key += String(env);
    if (!parseFloatStrict(server.arg(key), parsedFloat)) {
      sendConfigError(400, F("An envelope minimum voltage is invalid.")); return;
    }
    stagedCfg.v_ranges[env][0] = parsedFloat;

    key = F("vmax"); key += String(env);
    if (!parseFloatStrict(server.arg(key), parsedFloat)) {
      sendConfigError(400, F("An envelope maximum voltage is invalid.")); return;
    }
    stagedCfg.v_ranges[env][1] = parsedFloat;

    key = F("lp"); key += String(env);
    if (!parseUnsignedStrict(server.arg(key), 255, parsedInteger)) {
      sendConfigError(400, F("A loop point must be an integer from 0 to 255.")); return;
    }
    stagedCfg.loop_points[env] = (uint8_t)parsedInteger;

    key = F("steps"); key += String(env);
    const String &stepText = server.arg(key);
    if (!parseStepsStrict(stepText, stagedCfg.envelopes[env])) {
      sendConfigError(400, F("A step profile is malformed. Supply exactly 60 R,G,B,duration records; unused trailing steps must be 0,0,0,0."));
      return;
    }
  }

  String validationReason;
  if (!validateConfig(stagedCfg, &validationReason)) {
    String response = F("<!doctype html><html><body style='background:#111;color:#f88;font-family:monospace;padding:24px'><h2>CONFIGURATION_REJECTED</h2><p>");
    response += validationReason;
    response += F("</p><p><a style='color:#5ff' href='/'>Return to editor</a></p></body></html>");
    server.send(400, "text/html; charset=utf-8", response);
    return;
  }

  if (!saveConfigToEEPROM(stagedCfg)) {
    sendConfigError(500, F("EEPROM commit failed. The active configuration was not changed."));
    return;
  }

  memcpy(&cfg, &stagedCfg, sizeof(cfg));
  String successPage = F("<!doctype html><html><body style='background:#111;color:#0f0;font-family:monospace;padding:24px'>"
      "<h2>CONFIGURATION_SAVED</h2><p>Restart to apply the updated access-point credentials.</p>"
      "<form method='post' action='/restart'><input type='hidden' name='csrf' value='");
  successPage += csrfToken;
  successPage += F("'><button type='submit'>RESTART_SYSTEM</button></form>"
      "<p><a style='color:#5ff' href='/'>Back to editor</a></p></body></html>");
  server.send(200, "text/html; charset=utf-8", successPage);
}

static void handleTest() {
  if (!authorizeRequest()) return;
  if (!verifyCsrfToken()) {
    server.send(403, "text/plain", "Invalid CSRF token.");
    return;
  }
  if (envelopeRunning || pendingTestEnv >= 0) {
    server.send(409, "text/plain", "Busy: an envelope test is already running or queued.");
    return;
  }
  uint32_t env;
  if (!parseUnsignedStrict(server.arg("env"), NUM_ENVELOPES - 1, env)) {
    server.send(400, "text/plain", "Invalid envelope index.");
    return;
  }
  pendingTestEnv = (int8_t)env;
  String response = F("Test queued for envelope ");
  response += String(env);
  server.send(202, "text/plain", response);
}

static void handleStop() {
  if (!authorizeRequest()) return;
  if (!verifyCsrfToken()) {
    server.send(403, "text/plain", "Invalid CSRF token.");
    return;
  }
  if (pendingTestEnv >= 0 && !envelopeRunning) {
    pendingTestEnv = -1;
    server.send(200, "text/plain", "Queued test cancelled; LED is off.");
    return;
  }
  if (!envelopeRunning) {
    server.send(409, "text/plain", "No envelope is running or queued.");
    return;
  }
  stopEnvelope();
  server.send(200, "text/plain", "Envelope stopped; LED switched off.");
}

static void handleRestart() {
  if (!authorizeRequest()) return;
  if (!verifyCsrfToken()) {
    server.send(403, "text/plain", "Invalid CSRF token.");
    return;
  }
  if (envelopeRunning || pendingTestEnv >= 0) {
    server.send(409, "text/plain", "Wait for the running or queued test to finish.");
    return;
  }
  server.send(200, "text/plain", "Restarting.");
  restartRequested = true;
}

static void handleNotFound() {
  if (!authorizeRequest()) return;
  server.send(404, "text/plain", "Not found.");
}

static bool startConfigServer() {
  memcpy(webAuthPass, cfg.pass, sizeof(webAuthPass));
  WiFi.persistent(false);
  WiFi.mode(WIFI_AP);
  if (!WiFi.softAP(cfg.ssid, cfg.pass, CONFIG_AP_CHANNEL, false, 2)) {
    Serial.println(F("ERROR: softAP start failed"));
    WiFi.mode(WIFI_OFF);
    return false;
  }

  // Wi-Fi is active, so ESP.random() is backed by the ESP8266 hardware RNG.
  snprintf(csrfToken, sizeof(csrfToken), "%08lX%08lX",
           (unsigned long)ESP.random(), (unsigned long)ESP.random());

  server.on("/", HTTP_GET, handleRoot);
  server.on("/config", HTTP_POST, handleConfig);
  server.on("/test", HTTP_POST, handleTest);
  server.on("/stop", HTTP_POST, handleStop);
  server.on("/restart", HTTP_POST, handleRestart);
  server.onNotFound(handleNotFound);
  server.begin();
  configLastActivity = millis();
  Serial.print(F("Config AP IP: "));
  Serial.println(WiFi.softAPIP());
  Serial.printf("Config AP SSID: %s\n", cfg.ssid);
  Serial.printf("Config AP password (local serial only): %s\n", webAuthPass);
  if (strcmp(cfg.pass, "12345678") == 0) {
    Serial.println(F("WARNING: legacy default password is still active; change it in the editor."));
  }
  return true;
}

static void runConfigMode() {
  Serial.println(F("Config mode active"));
  setLedOff();
  if (!startConfigServer()) return;

  bool testStarted = false;
  while (((uint32_t)(millis() - configLastActivity) < CONFIG_MODE_TIMEOUT_MS ||
          testStarted || pendingTestEnv >= 0) && !restartRequested) {
    updateEnvelope();
    server.handleClient();

    if (pendingTestEnv >= 0 && !envelopeRunning) {
      const uint8_t env = (uint8_t)pendingTestEnv;
      pendingTestEnv = -1;
      testStarted = startEnvelope(env);
    }

    updateEnvelope();
    if (testStarted && !envelopeRunning) {
      configLastActivity = millis(); // do not time out immediately after a long test
      testStarted = false;
    }

    if (restartRequested) {
      delay(250); // allow the HTTP response to leave the socket
      ESP.restart();
    }
    delay(2); // bounded poll rate while leaving time for the Wi-Fi stack
  }

  server.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  Serial.println(F("Config mode ended"));
}

// ----------------------------- Boot / runtime ------------------------------

static bool configButtonRequested() {
  // GPIO0 must have been HIGH at reset. A post-boot low level is the request.
  uint32_t windowStart = millis();
  uint32_t lowStart = 0;
  bool trackingLow = false;

  while ((uint32_t)(millis() - windowStart) < CFG_BUTTON_WINDOW_MS) {
    // Do not spend the full button-detection window delaying a motion event.
    // This matters especially after an external-reset wake, where the PIR
    // output may only remain high for a finite hold time.
    if (digitalRead(PIR_PIN) == HIGH) return false;

    if (digitalRead(CFG_PIN) == LOW) {
      if (!trackingLow) {
        lowStart = millis();
        trackingLow = true;
      } else if ((uint32_t)(millis() - lowStart) >= CFG_BUTTON_HOLD_MS) {
        return true;
      }
    } else {
      trackingLow = false;
    }
    delay(5);
    yield();
  }
  return false;
}

#if PIR_WAKE_BY_EXTERNAL_RESET
static void enterDeepSleepForever() {
  setLedOff();
  Serial.println(F("Entering deep sleep; external PIR-to-RST pulse is required to wake"));
  Serial.flush();
  ESP.deepSleep(0);
}
#endif

void setup() {
  Serial.begin(115200);
  Serial.println();
  Serial.println(F("MotionLamp ESP8266 starting"));

  WiFi.mode(WIFI_OFF);
  pinMode(PIR_PIN, INPUT);
  pinMode(CFG_PIN, INPUT_PULLUP);
  pinMode(LED_RED_PIN, OUTPUT);
  pinMode(LED_GREEN_PIN, OUTPUT);
  pinMode(LED_BLUE_PIN, OUTPUT);
  analogWriteRange(255);
  analogWriteFreq(1000);
  setLedOff();

  eepromReady = EEPROM.begin(EEPROM_BYTES);
  if (!eepromReady) Serial.println(F("WARNING: EEPROM.begin failed"));
  loadConfiguration();

  if (configButtonRequested()) {
    runConfigMode();
  }

#if PIR_WAKE_BY_EXTERNAL_RESET
  // In this mode each motion event must reset the ESP8266 through external
  // hardware. The PIR level is sampled after reset and the lamp runs once.
  if (digitalRead(PIR_PIN) == HIGH) {
    const float batteryVoltage = readBatteryVoltage();
    const int8_t env = selectEnvelopeForVoltage(batteryVoltage);
    if (env >= 0 && startEnvelope((uint8_t)env)) {
      while (envelopeRunning) {
        updateEnvelope();
        delay(1);
      }
    } else {
      Serial.println(F("No envelope matches measured battery voltage"));
    }
  }
  enterDeepSleepForever();
#endif
}

void loop() {
#if PIR_WAKE_BY_EXTERNAL_RESET
  // Normally unreachable because setup() enters deep sleep forever.
  yield();
#else
  static bool previousMotion = false;
  const bool motionNow = (digitalRead(PIR_PIN) == HIGH);
  const bool motionRising = motionNow && !previousMotion;
  previousMotion = motionNow; // use the same sample; do not erase an edge between reads

  if (motionRising && !envelopeRunning) {
    const float batteryVoltage = readBatteryVoltage();
    const int8_t env = selectEnvelopeForVoltage(batteryVoltage);
    if (env >= 0) {
      Serial.printf("Motion: battery %.2f V, envelope %d\n", batteryVoltage, env);
      startEnvelope((uint8_t)env);
    } else {
      Serial.printf("Motion: battery %.2f V, no matching envelope\n", batteryVoltage);
    }
  }

  updateEnvelope();
  delay(2); // short bounded poll interval; no blocking envelope loop
#endif
}
