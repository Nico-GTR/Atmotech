// =====================================================================
//  Atmotech - indoor air-quality station                firmware 1.2.x
//  ESP32-WROOM-32D (HW-394) - BME280, MQ135, KY-037, HC-SR501,
//  SSD1306 128x64 yellow/blue OLED, RGB LED, 3 buttons, power switch.
//
//  Buttons: LEFT / RIGHT = previous / next screen
//           DOWN = screen action (back to home, change chart,
//                  enter settings, confirm)
//           LEFT + RIGHT held 5 s = WiFi configuration portal
//
//  New in 1.2: reboot cause sent to the database, automatic rollback
//  to the previous firmware after repeated crashes, self-heating
//  compensation, MQ135 temperature/humidity compensation with a rolling
//  72 h reference, sound relative to the room noise floor, remote
//  settings (Supabase table station_config), always-on home screen
//  + night mode, WiFi power saving.
// =====================================================================
#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoOTA.h>
#include <Update.h>
#include <Preferences.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Adafruit_BME280.h>
#include <esp_timer.h>
#include <esp_system.h>
#include <esp_ota_ops.h>
#include <math.h>
#include <time.h>

#include "config.h"
#include "secrets.h"

#ifndef ATMOTECH_WRITE_KEY
#define ATMOTECH_WRITE_KEY ""
#endif

// Main task stack: 16 KB (the HTTPS update connections run in it;
// the 8 KB default was a likely cause of crashes in 1.1)
SET_LOOP_TASK_STACK_SIZE(16 * 1024);

// ---------------------------------------------------------------------
//  Hardware
// ---------------------------------------------------------------------
Adafruit_SSD1306 oled(128, 64, &Wire, -1);
Adafruit_BME280 bme;
Preferences prefs;
WiFiManager wm;

bool oledOk = false;
bool bmeOk = false;

// Seconds since boot (64-bit: no overflow after 49 days)
uint32_t uptimeS() { return (uint32_t)(esp_timer_get_time() / 1000000ULL); }

// ---------------------------------------------------------------------
//  Boot: reset cause, cold or warm boot
// ---------------------------------------------------------------------
char resetReason[32] = "unknown";
bool coldBoot = true;  // power-on: enclosure and MQ135 are cold

const char* resetName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "power_on";
    case ESP_RST_EXT:       return "external";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "int_wdt";
    case ESP_RST_TASK_WDT:  return "task_wdt";
    case ESP_RST_WDT:       return "wdt";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_SDIO:      return "sdio";
    default:                return "unknown";
  }
}

// Intentional restart: store the reason so it can be read back at next boot
void restartWithReason(const char* why) {
  prefs.begin("atmo", false);
  prefs.putString("rstwhy", why);
  prefs.end();
  delay(200);
  ESP.restart();
}

// Boot cause + safety net: 5 crashes in a row (each less than 30 min
// after boot) -> boot the other OTA partition, which holds the
// previous firmware version.
void bootGuard() {
  esp_reset_reason_t r = esp_reset_reason();
  bool crash = (r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT);
  coldBoot = (r == ESP_RST_POWERON || r == ESP_RST_UNKNOWN);

  prefs.begin("atmo", false);
  String why = prefs.getString("rstwhy", "");
  if (why.length()) prefs.remove("rstwhy");
  uint8_t bad = crash ? (uint8_t)(prefs.getUChar("bad", 0) + 1) : 0;
  prefs.putUChar("bad", bad);
  prefs.end();

  if (why.length()) snprintf(resetReason, sizeof(resetReason), "%s:%s", resetName(r), why.c_str());
  else strlcpy(resetReason, resetName(r), sizeof(resetReason));
  Serial.printf("Boot: %s (%s), consecutive crashes: %u\n", resetReason, coldBoot ? "cold" : "warm", bad);

  if (bad >= 5) {
    const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
    if (other && esp_ota_set_boot_partition(other) == ESP_OK) {  // refused if the image is not valid
      Serial.println("Crash loop: rolling back to the previous version");
      prefs.begin("atmo", false);
      prefs.putUChar("bad", 0);
      prefs.end();
      restartWithReason("rollback");
    }
  }
}

bool badCleared = false;
void clearBootGuardWhenStable() {
  if (badCleared || uptimeS() < 1800) return;
  prefs.begin("atmo", false);
  prefs.putUChar("bad", 0);
  prefs.end();
  badCleared = true;
}

// ---------------------------------------------------------------------
//  Persistent settings (NVS namespace "atmo"), partly overridable
//  remotely (Supabase table station_config wins when a value is set)
// ---------------------------------------------------------------------
enum NightScreen : uint8_t { NS_OFF = 0, NS_DIM = 1, NS_ON = 2 };

struct Settings {
  char name[33];       // station name
  int altitude;        // m, for sea-level pressure
  float tempOffset;    // manual temperature correction (degC), on top of self-heating
  float heatGain;      // steady-state self-heating of the enclosure (degC)
  float heatTau;       // self-heating time constant (min)
  uint8_t ledLevel;    // 0 off, 1 low, 2 high
  bool airManual;      // air reference set by a manual calibration
  float airR0;         // calibrated reference (compensated relative resistance)
  uint8_t nightStart;  // night start hour
  uint8_t nightEnd;    // night end hour
  uint8_t nightScreen; // NS_OFF / NS_DIM / NS_ON
  bool nightLed;       // alert LED on at night
} cfg;

void loadSettings() {
  prefs.begin("atmo", false);
  String n = prefs.getString("name", "Atmotech");
  strlcpy(cfg.name, n.c_str(), sizeof(cfg.name));
  cfg.altitude = prefs.getInt("alt", 0);
  cfg.tempOffset = prefs.getFloat("toff", 0.0f);
  cfg.heatGain = prefs.getFloat("hg", HEAT_GAIN_DEFAULT);
  cfg.heatTau = prefs.getFloat("ht", HEAT_TAU_DEFAULT);
  cfg.ledLevel = prefs.getUChar("led", 1);
  cfg.airManual = prefs.getBool("rman", false);
  cfg.airR0 = prefs.getFloat("r0", 0.0f);
  cfg.nightStart = prefs.getUChar("ns", NIGHT_START_DEFAULT);
  cfg.nightEnd = prefs.getUChar("ne", NIGHT_END_DEFAULT);
  cfg.nightScreen = prefs.getUChar("nsc", NS_OFF);
  cfg.nightLed = prefs.getBool("nl", false);
  prefs.end();
  if (cfg.ledLevel > 2) cfg.ledLevel = 1;
  if (isnan(cfg.tempOffset) || cfg.tempOffset < -8 || cfg.tempOffset > 8) cfg.tempOffset = 0;
  if (isnan(cfg.heatGain) || cfg.heatGain < 0 || cfg.heatGain > 10) cfg.heatGain = HEAT_GAIN_DEFAULT;
  if (isnan(cfg.heatTau) || cfg.heatTau < 1 || cfg.heatTau > 240) cfg.heatTau = HEAT_TAU_DEFAULT;
  if (isnan(cfg.airR0) || cfg.airR0 <= 0) { cfg.airR0 = 0; cfg.airManual = false; }
  if (cfg.nightStart > 23) cfg.nightStart = NIGHT_START_DEFAULT;
  if (cfg.nightEnd > 23) cfg.nightEnd = NIGHT_END_DEFAULT;
  if (cfg.nightScreen > NS_ON) cfg.nightScreen = NS_OFF;
}

void saveSettings() {
  prefs.begin("atmo", false);
  prefs.putString("name", cfg.name);
  prefs.putInt("alt", cfg.altitude);
  prefs.putFloat("toff", cfg.tempOffset);
  prefs.putFloat("hg", cfg.heatGain);
  prefs.putFloat("ht", cfg.heatTau);
  prefs.putUChar("led", cfg.ledLevel);
  prefs.putBool("rman", cfg.airManual);
  prefs.putFloat("r0", cfg.airR0);
  prefs.putUChar("ns", cfg.nightStart);
  prefs.putUChar("ne", cfg.nightEnd);
  prefs.putUChar("nsc", cfg.nightScreen);
  prefs.putBool("nl", cfg.nightLed);
  prefs.end();
}

// Keep letters, digits, space, - and _ (the name goes into JSON)
void sanitizeName(char* s) {
  size_t j = 0;
  for (size_t i = 0; s[i] && j < 32; i++) {
    char c = s[i];
    if (isalnum((unsigned char)c) || c == ' ' || c == '-' || c == '_') s[j++] = c;
  }
  s[j] = 0;
  if (j == 0) strlcpy(s, "Atmotech", 33);
}

char stationId[24] = "atmotech";

// ---------------------------------------------------------------------
//  Analog sensor task (core 0): continuous microphone sampling + MQ135
// ---------------------------------------------------------------------
portMUX_TYPE adcMux = portMUX_INITIALIZER_UNLOCKED;
volatile uint16_t soundLive = 0;      // peak-to-peak amplitude of the last 250 ms window
volatile float soundSmooth = NAN;     // same value smoothed (~1 s) for the quiet / activity label
volatile float mqLiveMv = 0;          // MQ135 AO voltage, smoothed (mV)
volatile float soundFloorLive = NAN;  // current noise floor (used to count events)
uint32_t soundSum = 0, soundN = 0;    // per-minute sums (protected by adcMux)
uint16_t soundMax = 0;
uint16_t soundEvents = 0;
float mqSum = 0;
uint32_t mqN = 0;

// MQ135 pin voltage in mV, with the best possible attenuation
// (0 dB while the pin stays below ~0.9 V: much more accurate around 0.2 V).
float readMqPinMv() {
  analogSetPinAttenuation(PIN_MQ, ADC_0db);
  int raw = analogRead(PIN_MQ);
  if (raw > 3700) analogSetPinAttenuation(PIN_MQ, ADC_11db);
  uint32_t mv = 0;
  for (int i = 0; i < 8; i++) mv += analogReadMilliVolts(PIN_MQ);
  return mv / 8.0f;
}

void sensorTask(void*) {
  analogSetPinAttenuation(PIN_MIC, ADC_11db);
  for (;;) {
    int mn = 4095, mx = 0;
    uint32_t t0 = millis();
    while (millis() - t0 < 250) {
      int v = analogRead(PIN_MIC);
      if (v < mn) mn = v;
      if (v > mx) mx = v;
      delayMicroseconds(150);
    }
    uint16_t pp = (mx >= mn) ? (uint16_t)(mx - mn) : 0;
    float ao = readMqPinMv() * MQ_DIVIDER;
    float floorNow = soundFloorLive;
    bool event = !isnan(floorNow) && pp > floorNow + SON_MARGE_EVENT;

    portENTER_CRITICAL(&adcMux);
    soundLive = pp;
    soundSmooth = isnan(soundSmooth) ? pp : soundSmooth * 0.8f + pp * 0.2f;
    soundSum += pp;
    soundN++;
    if (pp > soundMax) soundMax = pp;
    if (event && soundEvents < 0xFFFF) soundEvents++;
    mqSum += ao;
    mqN++;
    portEXIT_CRITICAL(&adcMux);

    float prev = mqLiveMv;
    mqLiveMv = (prev <= 0) ? ao : prev * 0.9f + ao * 0.1f;

    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

// ---------------------------------------------------------------------
//  RGB LED (own task: it keeps blinking during the WiFi portal)
// ---------------------------------------------------------------------
enum LedMode : uint8_t { LED_OFF, LED_CONNECT, LED_PORTAL, LED_OK, LED_ATTENTION, LED_AERER, LED_OTA };
volatile LedMode ledMode = LED_CONNECT;

void setRgb(uint8_t r, uint8_t g, uint8_t b) {
  float k = cfg.ledLevel == 2 ? 1.0f : (cfg.ledLevel == 1 ? 0.18f : 0.0f);
  int R = (int)(r * k), G = (int)(g * k), B = (int)(b * k);
#if LED_COMMON_ANODE
  R = 255 - R; G = 255 - G; B = 255 - B;
#endif
  static int lastR = -1, lastG = -1, lastB = -1;
  if (R != lastR) { ledcWrite(0, R); lastR = R; }
  if (G != lastG) { ledcWrite(1, G); lastG = G; }
  if (B != lastB) { ledcWrite(2, B); lastB = B; }
}

void initLed() {
  // PWM channels 0/1/2 at 5 kHz, 8-bit
  ledcSetup(0, 5000, 8); ledcAttachPin(PIN_LED_R, 0);
  ledcSetup(1, 5000, 8); ledcAttachPin(PIN_LED_G, 1);
  ledcSetup(2, 5000, 8); ledcAttachPin(PIN_LED_B, 2);
}

void ledTask(void*) {
  for (;;) {
    uint32_t t = millis();
    switch (ledMode) {
      case LED_CONNECT:   if ((t / 250) % 2) setRgb(0, 0, 255); else setRgb(0, 0, 0); break;    // blue, fast blink
      case LED_PORTAL:    if ((t / 800) % 2) setRgb(160, 0, 255); else setRgb(0, 0, 0); break;  // purple, slow blink
      case LED_OK:        setRgb(0, 255, 0); break;                                             // green
      case LED_ATTENTION: setRgb(255, 70, 0); break;                                            // orange
      case LED_AERER:     if ((t / 500) % 2) setRgb(255, 0, 0); else setRgb(0, 0, 0); break;    // red, blinking
      case LED_OTA:       setRgb(120, 0, 255); break;                                           // solid purple
      default:            setRgb(0, 0, 0); break;
    }
    vTaskDelay(pdMS_TO_TICKS(25));
  }
}

// ---------------------------------------------------------------------
//  Time, night
// ---------------------------------------------------------------------
bool timeValid() { return time(nullptr) > 1700000000; }

bool isNight() {
  if (cfg.nightStart == cfg.nightEnd || !timeValid()) return false;
  struct tm ti;
  if (!getLocalTime(&ti, 0)) return false;
  int h = ti.tm_hour;
  if (cfg.nightStart > cfg.nightEnd) return h >= cfg.nightStart || h < cfg.nightEnd;  // e.g. 22:00 -> 06:00
  return h >= cfg.nightStart && h < cfg.nightEnd;
}

// ---------------------------------------------------------------------
//  Measurements and state
// ---------------------------------------------------------------------
enum AirLevel : uint8_t { AIR_INCONNU, AIR_BON, AIR_MOYEN, AIR_AERER };

struct Live {
  float t = NAN, h = NAN, p = NAN;  // corrected
  float tRaw = NAN, hRaw = NAN;     // raw BME280 values (air inside the enclosure)
  float airRatio = NAN;             // R0 / Rs (1 = reference air), smoothed
  AirLevel air = AIR_INCONNU;
} live;

float accT = 0, accH = 0, accP = 0, accTr = 0, accHr = 0;  // per-minute sums
uint16_t accN = 0;
uint16_t motionsMinute = 0;

uint32_t lastMotionMs = 0;
bool motionSeen = false;  // at least one motion since boot
bool pirPrev = false;

float minuteSoundAvg = NAN;
float lastMinuteRs = NAN;   // compensated relative resistance of the last minute
float soundFloor = NAN;     // noise floor (lowest 1-min average of the last hour)

// On-screen history: 1 point per minute, 120 minutes
#define HIST_N 120
float histT[HIST_N], histH[HIST_N], histAir[HIST_N], histSon[HIST_N];
uint8_t histMov[HIST_N];
uint16_t histHead = 0, histCount = 0;  // histHead = next slot to write

void histPush(float t, float h, float a, float s, uint8_t m) {
  histT[histHead] = t; histH[histHead] = h; histAir[histHead] = a; histSon[histHead] = s; histMov[histHead] = m;
  histHead = (histHead + 1) % HIST_N;
  if (histCount < HIST_N) histCount++;
}
int histIndex(uint16_t i) { return (histHead + HIST_N - histCount + i) % HIST_N; }  // i = 0: oldest

// The MQ135 needs to warm up after power-on (not after a mere ESP32
// reboot: its heater is powered directly from 5 V).
bool airShowable() { return uptimeS() >= (coldBoot ? MQ_SHOW_COLD_S : MQ_WARMUP_WARM_S); }
bool airRefUsable() { return uptimeS() >= (coldBoot ? MQ_WARMUP_COLD_S : MQ_WARMUP_WARM_S); }

// Saturation vapour pressure (Magnus), to fix humidity when temperature is corrected
float satVap(float tc) { return 6.112f * expf(17.62f * tc / (243.12f + tc)); }

// Self-heating: exponential rise after a cold boot
float heatNow() {
  if (!coldBoot) return cfg.heatGain;
  float m = uptimeS() / 60.0f;
  return cfg.heatGain * (1.0f - expf(-m / cfg.heatTau));
}

uint32_t bmeRetryMs = 0;
void initBme() {
  bmeOk = bme.begin(0x76, &Wire) || bme.begin(0x77, &Wire);
  if (bmeOk) {
    // forced mode: one measurement on demand, the sensor does not heat up
    bme.setSampling(Adafruit_BME280::MODE_FORCED,
                    Adafruit_BME280::SAMPLING_X1, Adafruit_BME280::SAMPLING_X1, Adafruit_BME280::SAMPLING_X1,
                    Adafruit_BME280::FILTER_OFF);
  }
  bmeRetryMs = millis();
}

void readBme() {
  if (!bmeOk) {
    if (millis() - bmeRetryMs > 30000) initBme();
    return;
  }
  bme.takeForcedMeasurement();
  float tRaw = bme.readTemperature();
  float hRaw = bme.readHumidity();
  float pRaw = bme.readPressure() / 100.0f;
  if (isnan(tRaw) || isnan(hRaw) || isnan(pRaw) || pRaw < 300 || pRaw > 1200) {
    bmeOk = false;
    bmeRetryMs = millis();
    live.t = live.h = live.p = live.tRaw = live.hRaw = NAN;
    return;
  }
  float t = tRaw - heatNow() + cfg.tempOffset;
  float h = hRaw * satVap(tRaw) / satVap(t);  // same amount of water vapour, different temperature
  if (h > 100) h = 100;
  if (h < 0) h = 0;
  live.t = t; live.h = h; live.p = pRaw; live.tRaw = tRaw; live.hRaw = hRaw;
  accT += t; accH += h; accP += pRaw; accTr += tRaw; accHr += hRaw; accN++;
}

float seaLevel(float p) {
  if (isnan(p) || cfg.altitude == 0) return p;
  return p / powf(1.0f - cfg.altitude / 44330.0f, 5.255f);
}

// ---------------------------------------------------------------------
//  MQ135: relative resistance Rs (proportional to Vc/V - 1), compensated for
//  temperature / humidity (datasheet curves), compared with a reference
//  R0 = the best hour (highest mean Rs) of the last 72 hours.
//  Index = R0 / Rs x 100 (100 = reference air, rises with pollution).
// ---------------------------------------------------------------------
float mqRs(float aoMv) {
  if (isnan(aoMv) || aoMv < 5) return NAN;
  return (MQ_VC_MV - aoMv) / aoMv;
}

float mqCompFactor(float t, float h) {
  if (isnan(t) || isnan(h)) return 1.0f;
  if (t < 20) return 0.00035f * t * t - 0.02718f * t + 1.39538f - (h - 33.0f) * 0.0018f;
  return -0.003333333f * t - 0.001923077f * h + 1.130128205f;
}

float mqRsComp(float aoMv, float tRaw, float hRaw) {
  float rs = mqRs(aoMv);
  float f = mqCompFactor(tRaw, hRaw);
  if (isnan(rs) || f < 0.3f) return NAN;
  return rs / f;
}

#define AIR_RING_MAGIC 0xA1E0C072UL
#define AIR_RING_N 72  // 3 days of hours: at least one "clean" hour (room empty, window open)
struct AirRing {
  uint32_t magic;
  uint8_t head;      // next slot to write
  float v[AIR_RING_N];  // mean compensated Rs of each hour (NAN = incomplete hour)
} airRing;

float hourRsSum = 0;
uint16_t hourRsN = 0;
uint16_t minutesInHour = 0;

void airRingSave() {
  prefs.begin("atmo", false);
  prefs.putBytes("airh", &airRing, sizeof(airRing));
  prefs.end();
}

void airRingLoad() {
  prefs.begin("atmo", false);
  size_t n = prefs.getBytes("airh", &airRing, sizeof(airRing));
  prefs.end();
  if (n != sizeof(airRing) || airRing.magic != AIR_RING_MAGIC || airRing.head >= AIR_RING_N) {
    // First boot of 1.2: seed = voltage measured in an empty room, at 24 degC / 45 %
    airRing.magic = AIR_RING_MAGIC;
    for (int i = 0; i < AIR_RING_N; i++) airRing.v[i] = NAN;
    airRing.v[0] = mqRs(MQ_SEED_MV) / mqCompFactor(24.0f, 45.0f);
    airRing.head = 1;
    airRingSave();
  }
}

void airRingPush(float v) {
  airRing.v[airRing.head] = v;
  airRing.head = (airRing.head + 1) % AIR_RING_N;
  airRingSave();
}

float airR0() {
  if (cfg.airManual && cfg.airR0 > 0) return cfg.airR0;
  float best = NAN;
  for (int i = 0; i < AIR_RING_N; i++) {
    float v = airRing.v[i];
    if (!isnan(v) && v > 0 && (isnan(best) || v > best)) best = v;
  }
  // current hour cleaner than the best recorded hour
  if (hourRsN >= 15) {
    float cur = hourRsSum / hourRsN;
    if (isnan(best) || cur > best) best = cur;
  }
  return best;
}

void updateAir() {
  float r0 = airR0();
  float rs = mqRsComp(mqLiveMv, live.tRaw, live.hRaw);
  if (!airShowable() || isnan(r0) || isnan(rs) || rs <= 0) {
    live.airRatio = NAN;
    live.air = AIR_INCONNU;
    return;
  }
  float r = r0 / rs;
  live.airRatio = isnan(live.airRatio) ? r : live.airRatio * 0.8f + r * 0.2f;
  float x = live.airRatio;
  AirLevel target = x >= AIR_SEUIL_AERER ? AIR_AERER : (x >= AIR_SEUIL_MOYEN ? AIR_MOYEN : AIR_BON);
  AirLevel a = live.air;
  if (a == AIR_INCONNU || target > a) {
    a = target;  // getting worse: immediate
  } else if (target < a) {  // improving: only below the threshold minus hysteresis
    if (a == AIR_AERER && x < AIR_SEUIL_AERER - AIR_HYSTERESIS) a = AIR_MOYEN;
    if (a == AIR_MOYEN && x < AIR_SEUIL_MOYEN - AIR_HYSTERESIS) a = AIR_BON;
  }
  live.air = a;
}

const char* airLabel(AirLevel a) {
  switch (a) {
    case AIR_BON: return "GOOD";
    case AIR_MOYEN: return "FAIR";
    case AIR_AERER: return "VENTILATE";
    default: return "...";
  }
}

// Sound level relative to the room noise floor (heater, PC, street...)
const char* soundLabel(float v) {
  if (isnan(v)) return "...";
  float base = isnan(soundFloor) ? 20.0f : soundFloor;
  if (v < base + SON_MARGE_ACTIVITE) return "quiet";
  if (v < base + SON_MARGE_FORT) return "activity";
  return "loud";
}

bool statusOk() {
  if (live.air == AIR_MOYEN || live.air == AIR_AERER) return false;
  if (!isnan(live.h) && (live.h < HUM_MIN || live.h > HUM_MAX)) return false;
  return true;
}

void pollPir() {
  bool v = digitalRead(PIN_PIR) == HIGH;
  if (uptimeS() >= PIR_IGNORE_S) {
    if (v && !pirPrev) motionsMinute++;
    if (v) { lastMotionMs = millis(); motionSeen = true; }
  }
  pirPrev = v;
}

// ---------------------------------------------------------------------
//  Remote settings (Supabase, table station_config)
// ---------------------------------------------------------------------
struct RemoteCfg {
  bool hasTempOffset, hasHeatGain, hasHeatTau, hasAltitude, hasNightStart, hasNightEnd, hasNightScreen, hasNightLed, hasLed;
  float tempOffset, heatGain, heatTau;
  int altitude, nightStart, nightEnd, nightScreen, nightLed, led;
};
RemoteCfg remoteCfg;
volatile bool remotePending = false;
volatile uint32_t remoteOkMs = 0;
volatile bool remoteOkSeen = false;
volatile int remoteLastCode = 0;

// Minimal JSON reader: "key": number | "text" | null
bool jsonValueStart(const String& body, const char* key, int* pos) {
  String k = String("\"") + key + "\"";
  int i = body.indexOf(k);
  if (i < 0) return false;
  i = body.indexOf(':', i + k.length());
  if (i < 0) return false;
  i++;
  while (i < (int)body.length() && (body[i] == ' ' || body[i] == '\t')) i++;
  if (body.startsWith("null", i)) return false;
  *pos = i;
  return true;
}

bool jsonNumber(const String& body, const char* key, float* out) {
  int i;
  if (!jsonValueStart(body, key, &i)) return false;
  const char* s = body.c_str() + i;
  if (*s == '"') s++;  // numbers are sometimes returned as strings (numeric type)
  char* end = nullptr;
  float v = strtof(s, &end);
  if (end == s || isnan(v)) return false;
  *out = v;
  return true;
}

bool jsonText(const String& body, const char* key, char* out, size_t n) {
  int i;
  if (!jsonValueStart(body, key, &i) || body[i] != '"') return false;
  int e = body.indexOf('"', i + 1);
  if (e < 0) return false;
  String v = body.substring(i + 1, e);
  strlcpy(out, v.c_str(), n);
  return true;
}

void parseRemoteConfig(const String& body, RemoteCfg& rc) {
  memset(&rc, 0, sizeof(rc));
  float f;
  char txt[8];
  if (jsonNumber(body, "temp_offset", &f) && f >= -8 && f <= 8) { rc.hasTempOffset = true; rc.tempOffset = f; }
  if (jsonNumber(body, "heat_gain", &f) && f >= 0 && f <= 10) { rc.hasHeatGain = true; rc.heatGain = f; }
  if (jsonNumber(body, "heat_tau", &f) && f >= 1 && f <= 240) { rc.hasHeatTau = true; rc.heatTau = f; }
  if (jsonNumber(body, "altitude", &f) && f >= -500 && f <= 9000) { rc.hasAltitude = true; rc.altitude = (int)lroundf(f); }
  if (jsonNumber(body, "night_start", &f) && f >= 0 && f <= 23) { rc.hasNightStart = true; rc.nightStart = (int)f; }
  if (jsonNumber(body, "night_end", &f) && f >= 0 && f <= 23) { rc.hasNightEnd = true; rc.nightEnd = (int)f; }
  if (jsonNumber(body, "led_level", &f) && f >= 0 && f <= 2) { rc.hasLed = true; rc.led = (int)f; }
  if (jsonText(body, "night_screen", txt, sizeof(txt))) {
    if (!strcmp(txt, "off")) { rc.hasNightScreen = true; rc.nightScreen = NS_OFF; }
    else if (!strcmp(txt, "dim")) { rc.hasNightScreen = true; rc.nightScreen = NS_DIM; }
    else if (!strcmp(txt, "on")) { rc.hasNightScreen = true; rc.nightScreen = NS_ON; }
  }
  if (jsonText(body, "night_led", txt, sizeof(txt))) {
    if (!strcmp(txt, "off")) { rc.hasNightLed = true; rc.nightLed = 0; }
    else if (!strcmp(txt, "on")) { rc.hasNightLed = true; rc.nightLed = 1; }
  }
}

// Called from the main loop (the only writer of the settings)
void applyRemoteConfig() {
  if (!remotePending) return;
  RemoteCfg rc = remoteCfg;
  remotePending = false;
  bool changed = false;
  if (rc.hasTempOffset && fabsf(rc.tempOffset - cfg.tempOffset) > 0.001f) { cfg.tempOffset = rc.tempOffset; changed = true; }
  if (rc.hasHeatGain && fabsf(rc.heatGain - cfg.heatGain) > 0.001f) { cfg.heatGain = rc.heatGain; changed = true; }
  if (rc.hasHeatTau && fabsf(rc.heatTau - cfg.heatTau) > 0.001f) { cfg.heatTau = rc.heatTau; changed = true; }
  if (rc.hasAltitude && rc.altitude != cfg.altitude) { cfg.altitude = rc.altitude; changed = true; }
  if (rc.hasNightStart && rc.nightStart != cfg.nightStart) { cfg.nightStart = rc.nightStart; changed = true; }
  if (rc.hasNightEnd && rc.nightEnd != cfg.nightEnd) { cfg.nightEnd = rc.nightEnd; changed = true; }
  if (rc.hasNightScreen && rc.nightScreen != cfg.nightScreen) { cfg.nightScreen = rc.nightScreen; changed = true; }
  if (rc.hasNightLed && (bool)rc.nightLed != cfg.nightLed) { cfg.nightLed = rc.nightLed; changed = true; }
  if (rc.hasLed && rc.led != cfg.ledLevel) { cfg.ledLevel = rc.led; changed = true; }
  if (changed) {
    saveSettings();
    Serial.println("[config] remote settings applied");
  }
}

// ---------------------------------------------------------------------
//  Upload queue to Supabase
// ---------------------------------------------------------------------
struct Meas {
  uint32_t seq;
  time_t ts;
  float t, h, p, p0, airIdx, aoV, sAvg;
  float tRaw, hRaw, rs, r0, sFloor;
  uint16_t sMax, motions, sEvents;
  int32_t lastMotionS;  // -1 = no motion since boot
  int8_t rssi;
  uint32_t up, heapMin, stackMin;
};

#define QCAP 240  // 4 h of measurements kept if the network goes down
Meas q[QCAP];
uint16_t qHead = 0, qCount = 0;
uint32_t qSeq = 0;
SemaphoreHandle_t qMutex;
TaskHandle_t netTaskHandle = nullptr;

volatile uint32_t cloudLastOkMs = 0;
volatile bool cloudOkSeen = false;  // at least one successful upload
volatile uint32_t cloudOkCount = 0;
volatile uint32_t cloudErrCount = 0;
volatile int cloudLastCode = 0;
volatile uint32_t loopStackMin = 0;

// If the database does not have the 1.2 columns yet (migration not run),
// send the old format rather than losing data; retry every hour.
volatile bool legacyPayload = false;
uint32_t legacySinceMs = 0;

bool cloudConfigured() { return strlen(SUPABASE_URL) > 8 && strlen(SUPABASE_KEY) > 10; }

String supabaseUrl(const char* path) {
  String url = SUPABASE_URL;
  while (url.endsWith("/")) url.remove(url.length() - 1);
  return url + path;
}

void addAuthHeaders(HTTPClient& http) {
  http.addHeader("apikey", SUPABASE_KEY);
  // legacy JWT keys (eyJ...): also in Authorization; sb_publishable_ keys: apikey only
  if (strncmp(SUPABASE_KEY, "eyJ", 3) == 0) http.addHeader("Authorization", String("Bearer ") + SUPABASE_KEY);
}

void queuePush(const Meas& m) {
  xSemaphoreTake(qMutex, portMAX_DELAY);
  if (qCount == QCAP) {  // queue full: drop the oldest
    qHead = (qHead + 1) % QCAP;
    qCount--;
  }
  q[(qHead + qCount) % QCAP] = m;
  qCount++;
  xSemaphoreGive(qMutex);
}

uint16_t queueCount() {
  xSemaphoreTake(qMutex, portMAX_DELAY);
  uint16_t n = qCount;
  xSemaphoreGive(qMutex);
  return n;
}

void jsonNum(String& s, const char* key, float v, int dec) {
  s += '"'; s += key; s += "\":";
  if (isnan(v) || isinf(v)) s += "null"; else s += String(v, (unsigned int)dec);
  s += ',';
}
void jsonInt(String& s, const char* key, long v) {
  s += '"'; s += key; s += "\":"; s += String(v); s += ',';
}
void jsonStr(String& s, const char* key, const char* v) {
  s += '"'; s += key; s += "\":\""; s += v; s += "\",";
}

// All rows in one request must have exactly the same keys (API rule).
// Timestamp: the measurement time if it was known, otherwise rebuilt from the time
// elapsed since boot (measurements taken before NTP sync).
void appendMeas(String& s, const Meas& m, time_t nowT, uint32_t nowUp) {
  time_t ts = m.ts > 1700000000 ? m.ts : nowT - (time_t)(nowUp - m.up);
  struct tm g;
  gmtime_r(&ts, &g);
  char b[24];
  strftime(b, sizeof(b), "%Y-%m-%dT%H:%M:%SZ", &g);
  s += '{';
  jsonStr(s, "ts", b);
  jsonStr(s, "station", stationId);
  jsonStr(s, "name", cfg.name);
  jsonNum(s, "temp", m.t, 2);
  jsonNum(s, "hum", m.h, 1);
  jsonNum(s, "press", m.p, 1);
  jsonNum(s, "press_sl", m.p0, 1);
  jsonNum(s, "air_idx", m.airIdx, 0);
  jsonNum(s, "air_v", m.aoV, 3);
  jsonNum(s, "sound_avg", m.sAvg, 1);
  jsonInt(s, "sound_max", m.sMax);
  jsonInt(s, "motion_count", m.motions);
  if (m.lastMotionS >= 0) jsonInt(s, "last_motion_s", m.lastMotionS);
  else { s += "\"last_motion_s\":null,"; }
  jsonInt(s, "rssi", m.rssi);
  jsonInt(s, "uptime_s", (long)m.up);
  jsonStr(s, "fw", FW_VERSION);
  if (legacyPayload) {
    s.remove(s.length() - 1);
    s += '}';
    return;
  }
  jsonNum(s, "temp_raw", m.tRaw, 2);
  jsonNum(s, "hum_raw", m.hRaw, 1);
  jsonNum(s, "air_rs", m.rs, 3);
  jsonNum(s, "air_r0", m.r0, 3);
  jsonNum(s, "sound_floor", m.sFloor, 1);
  jsonInt(s, "sound_events", m.sEvents);
  jsonStr(s, "reset_reason", resetReason);
  jsonInt(s, "heap_min", (long)m.heapMin);
  jsonInt(s, "stack_min", (long)m.stackMin);
  s.remove(s.length() - 1);  // last comma
  s += '}';
}

int postBody(const String& body) {
  WiFiClientSecure client;
  client.setInsecure();  // certificate not verified (hobby project, non-sensitive data)
  HTTPClient http;
  http.setTimeout(15000);
  if (!http.begin(client, supabaseUrl("/rest/v1/measurements"))) return -100;
  addAuthHeaders(http);
  if (strlen(ATMOTECH_WRITE_KEY)) http.addHeader("x-atmotech-key", ATMOTECH_WRITE_KEY);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Prefer", "return=minimal");
  int code = http.POST(body);
  if (code >= 300) {
    String err = http.getString();
    Serial.printf("[cloud] HTTP %d : %s\n", code, err.substring(0, 200).c_str());
    if (code == 400 && !legacyPayload && err.indexOf("PGRST204") >= 0) {  // unknown column
      legacyPayload = true;
      legacySinceMs = millis();
      code = -204;  // neither success nor rejected batch: resend the same batch in the old format
    }
  }
  http.end();
  return code;
}

uint32_t lastCfgFetchMs = 0;
bool cfgFetchedOnce = false;

void fetchRemoteConfig() {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(10000);
  String path = String("/rest/v1/station_config?select=*&station=eq.") + stationId;
  if (!http.begin(client, supabaseUrl(path.c_str()))) return;
  addAuthHeaders(http);
  int code = http.GET();
  remoteLastCode = code;
  if (code == 200) {
    String body = http.getString();
    if (body.indexOf('{') >= 0) {  // a row exists for this station
      RemoteCfg rc;
      parseRemoteConfig(body, rc);
      remoteCfg = rc;
      remotePending = true;
    }
    remoteOkMs = millis();
    remoteOkSeen = true;
  } else {
    Serial.printf("[config] HTTP %d\n", code);
  }
  http.end();
}

void netTask(void*) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(30000));
    if (!cloudConfigured() || WiFi.status() != WL_CONNECTED) continue;
    if (legacyPayload && millis() - legacySinceMs > 3600000UL) legacyPayload = false;  // migration done?
    time_t nowT = time(nullptr);
    if (nowT < 1700000000) continue;  // wait for the time (NTP) to timestamp measurements
    uint32_t nowUp = uptimeS();

    String body;
    uint32_t lastSeq = 0;
    uint16_t n = 0;
    xSemaphoreTake(qMutex, portMAX_DELAY);
    n = qCount < 20 ? qCount : 20;
    if (n) {
      body.reserve(n * 520 + 4);
      body = "[";
      for (uint16_t i = 0; i < n; i++) {
        const Meas& m = q[(qHead + i) % QCAP];
        if (i) body += ',';
        appendMeas(body, m, nowT, nowUp);
        lastSeq = m.seq;
      }
      body += ']';
    }
    xSemaphoreGive(qMutex);

    if (n) {
      int code = postBody(body);
      body = String();  // free memory before going on
      cloudLastCode = code;
      bool ok = code >= 200 && code < 300;
      // 400/409/413/422: data rejected by the database. Drop this batch so the queue is not stuck.
      bool poison = code == 400 || code == 409 || code == 413 || code == 422;
      if (ok || poison) {
        xSemaphoreTake(qMutex, portMAX_DELAY);
        while (qCount && (int32_t)(q[qHead].seq - lastSeq) <= 0) {
          qHead = (qHead + 1) % QCAP;
          qCount--;
        }
        bool more = qCount > 0;
        xSemaphoreGive(qMutex);
        if (ok) {
          cloudLastOkMs = millis();
          cloudOkSeen = true;
          cloudOkCount += n;
          if (more) xTaskNotifyGive(netTaskHandle);  // flush the queue as soon as the network is back
        } else {
          cloudErrCount++;
        }
      } else {
        cloudErrCount++;
        if (code == -204) xTaskNotifyGive(netTaskHandle);  // immediate resend in the old format
      }
    }

    // Remote settings: after the first successful upload, then every hour
    if (cloudOkSeen && (!cfgFetchedOnce || millis() - lastCfgFetchMs > CONFIG_PERIOD_S * 1000UL)) {
      cfgFetchedOnce = true;
      lastCfgFetchMs = millis();
      fetchRemoteConfig();
    }
  }
}

// ---------------------------------------------------------------------
//  Every minute: averages, air reference, noise floor, history, upload
// ---------------------------------------------------------------------
float sAvgRing[60];
uint8_t sAvgHead = 0, sAvgCount = 0;

void soundFloorPush(float v) {
  if (isnan(v)) return;
  sAvgRing[sAvgHead] = v;
  sAvgHead = (sAvgHead + 1) % 60;
  if (sAvgCount < 60) sAvgCount++;
  if (sAvgCount >= 5) {
    float mn = sAvgRing[0];
    for (uint8_t i = 1; i < sAvgCount; i++) mn = fminf(mn, sAvgRing[i]);
    soundFloor = mn;
    soundFloorLive = mn;
  }
}

void doMinute() {
  uint32_t sSum, sN;
  float mSum;
  uint32_t mN;
  uint16_t sMax, sEv;
  portENTER_CRITICAL(&adcMux);
  sSum = soundSum; sN = soundN; sMax = soundMax; sEv = soundEvents; mSum = mqSum; mN = mqN;
  soundSum = soundN = 0; soundMax = 0; soundEvents = 0; mqSum = 0; mqN = 0;
  portEXIT_CRITICAL(&adcMux);

  float sAvg = sN ? (float)sSum / sN : NAN;
  float ao = mN ? mSum / mN : NAN;  // mV on the MQ135 AO output

  float t = accN ? accT / accN : NAN;
  float h = accN ? accH / accN : NAN;
  float p = accN ? accP / accN : NAN;
  float tr = accN ? accTr / accN : NAN;
  float hr = accN ? accHr / accN : NAN;
  accT = accH = accP = accTr = accHr = 0; accN = 0;
  uint16_t mov = motionsMinute;
  motionsMinute = 0;

  // MQ135: compensated resistance of the minute, hourly sum for the reference
  float rs = mqRsComp(ao, tr, hr);
  lastMinuteRs = rs;
  if (airRefUsable() && !isnan(rs) && rs > 0) { hourRsSum += rs; hourRsN++; }
  if (++minutesInHour >= 60) {
    airRingPush(hourRsN >= 45 ? hourRsSum / hourRsN : NAN);
    hourRsSum = 0; hourRsN = 0; minutesInHour = 0;
  }
  float r0 = airR0();
  float airIdx = (airShowable() && !isnan(rs) && !isnan(r0) && rs > 0) ? r0 / rs * 100.0f : NAN;

  // Noise floor: lowest 1-min average of the last hour
  soundFloorPush(sAvg);
  minuteSoundAvg = sAvg;

  histPush(t, h, airIdx, sAvg, mov > 255 ? 255 : mov);

  UBaseType_t st = uxTaskGetStackHighWaterMark(nullptr);
  if (loopStackMin == 0 || st < loopStackMin) loopStackMin = st;

  Serial.printf("[min] T=%.2f (raw %.2f) H=%.1f P=%.1f AO=%.0fmV Rs=%.2f R0=%.2f idx=%.0f snd=%.0f/%u floor=%.0f ev=%u mot=%u queue=%u wifi=%d heap=%u stack=%u\n",
                t, tr, h, p, ao, rs, r0, airIdx, sAvg, sMax, soundFloor, sEv, mov, qCount,
                (int)(WiFi.status() == WL_CONNECTED), ESP.getMinFreeHeap(), (unsigned)loopStackMin);

  if (!cloudConfigured()) return;
  Meas m;
  m.seq = ++qSeq;
  m.ts = time(nullptr);
  m.t = t; m.h = h; m.p = p; m.p0 = seaLevel(p);
  m.tRaw = tr; m.hRaw = hr;
  m.airIdx = airIdx;
  m.aoV = isnan(ao) ? NAN : ao / 1000.0f;
  m.rs = rs; m.r0 = r0;
  m.sAvg = sAvg; m.sMax = sMax; m.sFloor = soundFloor; m.sEvents = sEv;
  m.motions = mov;
  m.lastMotionS = motionSeen ? (int32_t)((millis() - lastMotionMs) / 1000) : -1;
  m.rssi = WiFi.status() == WL_CONNECTED ? (int8_t)WiFi.RSSI() : 0;
  m.up = uptimeS();
  m.heapMin = ESP.getMinFreeHeap();
  m.stackMin = loopStackMin;
  queuePush(m);
  if (netTaskHandle) xTaskNotifyGive(netTaskHandle);
}

// ---------------------------------------------------------------------
//  Display (yellow band = rows 0 to 15, blue below)
// ---------------------------------------------------------------------
enum Screen : uint8_t { SCR_HOME, SCR_CLIMAT, SCR_AIR, SCR_SON, SCR_PRESENCE, SCR_GRAPH, SCR_RESEAU, SCR_REGLAGES, SCR_COUNT };

uint8_t screen = SCR_HOME;
uint32_t lastInputMs = 0;
uint32_t nightWakeUntil = 0;
bool displayOn = true;
uint8_t contrastNow = 0xFF;  // 0xFF = unknown
uint8_t graphMetric = 0;     // 0 temperature, 1 humidity, 2 air, 3 sound
const char* graphNames[4] = { "Temperature", "Humidity", "Air index", "Mean sound" };
int ox = 0, oy = 0;          // home screen offset (burn-in protection)

enum SetItem : uint8_t { SET_CALIB, SET_AIRAUTO, SET_TMINUS, SET_TPLUS, SET_LED, SET_UPDATE, SET_WIFI, SET_QUIT, SET_COUNT };
bool setEdit = false;
uint8_t setSel = 0;
uint8_t confirmItem = 255;
uint32_t confirmUntil = 0;
String toastMsg;
uint32_t toastUntil = 0;

void drawCentered(const char* s, int y, uint8_t size, int dx = 0) {
  oled.setTextSize(size);
  int16_t x1, y1;
  uint16_t w, h;
  oled.getTextBounds(s, 0, y, &x1, &y1, &w, &h);
  int x = (128 - (int)w) / 2 + dx;
  oled.setCursor(x < 0 ? 0 : x, y);
  oled.print(s);
}

void drawWifiIcon(int x, int y) {
  if (WiFi.status() != WL_CONNECTED) {
    oled.drawLine(x, y + 1, x + 6, y + 7, SSD1306_WHITE);
    oled.drawLine(x, y + 7, x + 6, y + 1, SSD1306_WHITE);
    return;
  }
  int r = WiFi.RSSI();
  int bars = r > -60 ? 3 : (r > -72 ? 2 : 1);
  for (int i = 0; i < 3; i++) {
    int hgt = 3 + i * 2;
    if (i < bars) oled.fillRect(x + i * 3, y + 8 - hgt, 2, hgt, SSD1306_WHITE);
    else oled.drawPixel(x + i * 3, y + 7, SSD1306_WHITE);
  }
}

// Title on the left; on the right: WiFi + time
void drawHeader(const char* title) {
  oled.setTextSize(1);
  oled.setCursor(0, 4);
  oled.print(title);
  drawWifiIcon(84, 3);
  struct tm ti;
  char b[6] = "--:--";
  if (timeValid() && getLocalTime(&ti, 0)) strftime(b, sizeof(b), "%H:%M", &ti);
  oled.setCursor(98, 4);
  oled.print(b);
}

void printDeg() { oled.write((uint8_t)248); }  // degree symbol (CP437 font)

void drawBar(int x, int y, int w, int h, float frac) {
  if (isnan(frac) || frac < 0) frac = 0;
  if (frac > 1) frac = 1;
  oled.drawRect(x, y, w, h, SSD1306_WHITE);
  oled.fillRect(x + 1, y + 1, (int)((w - 2) * frac), h - 2, SSD1306_WHITE);
}

String agoShort(uint32_t s) {
  char b[12];
  if (s < 60) snprintf(b, sizeof(b), "%lu s", (unsigned long)s);
  else if (s < 3600) snprintf(b, sizeof(b), "%lu min", (unsigned long)(s / 60));
  else if (s < 86400) snprintf(b, sizeof(b), "%luh%02lu", (unsigned long)(s / 3600), (unsigned long)((s % 3600) / 60));
  else snprintf(b, sizeof(b), "%lu d", (unsigned long)(s / 86400));
  return String(b);
}

const char* JOURS[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
const char* MOIS[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

// Home screen, always on (shifted by 1 pixel every minute)
void drawHome() {
  char title[16];
  strlcpy(title, cfg.name, sizeof(title));  // 15 characters max before the icons
  oled.setTextSize(1);
  oled.setCursor(0 + ox, 4 + oy);
  oled.print(title);
  drawWifiIcon(107 + ox, 3 + oy);
  oled.setCursor(121 + ox, 4 + oy);
  oled.print(statusOk() ? "v" : "!");
  struct tm ti;
  if (timeValid() && getLocalTime(&ti, 0)) {
    char b[6];
    strftime(b, sizeof(b), "%H:%M", &ti);
    drawCentered(b, 19 + oy, 3, ox);
    char d[24];
    snprintf(d, sizeof(d), "%s %d %s", JOURS[ti.tm_wday], ti.tm_mday, MOIS[ti.tm_mon]);
    drawCentered(d, 45 + oy, 1, ox);
  } else {
    drawCentered("--:--", 19 + oy, 3, ox);
    drawCentered(WiFi.status() == WL_CONNECTED ? "getting time..." : "time: WiFi needed", 45 + oy, 1, ox);
  }
  oled.setTextSize(1);
  oled.setCursor(0 + ox, 56 + oy);
  if (!isnan(live.t)) { oled.print(live.t, 1); printDeg(); oled.print("C "); }
  else oled.print("--.-C ");
  if (!isnan(live.h)) { oled.print((int)roundf(live.h)); oled.print("% "); }
  oled.print("Air:");
  oled.print(live.air == AIR_INCONNU ? "..." : (live.air == AIR_BON ? "good" : (live.air == AIR_MOYEN ? "fair" : "bad")));
}

void drawClimat() {
  drawHeader("CLIMATE");
  oled.setTextSize(1);
  oled.setCursor(0, 18);
  oled.print("Temperature");
  oled.setCursor(84, 18);
  oled.print("Humidity");
  oled.setTextSize(2);
  oled.setCursor(0, 28);
  if (isnan(live.t)) oled.print("--.-"); else oled.print(live.t, 1);
  oled.setTextSize(1);
  printDeg();
  oled.print("C");
  oled.setTextSize(2);
  oled.setCursor(84, 28);
  if (isnan(live.h)) oled.print("--"); else oled.print((int)roundf(live.h));
  oled.setTextSize(1);
  oled.print("%");
  oled.setCursor(0, 47);
  oled.print("Pressure ");
  float p0 = seaLevel(live.p);
  if (isnan(p0)) oled.print("----"); else oled.print((int)roundf(p0));
  oled.print(" hPa");
  oled.setCursor(0, 56);
  if (!bmeOk) oled.print("BME280 missing!");
  else { oled.print("Case -"); oled.print(heatNow(), 1); oled.print(" alt."); oled.print(cfg.altitude); oled.print("m"); }
}

void drawAir() {
  drawHeader("AIR");
  if (!airShowable()) {
    uint32_t total = coldBoot ? MQ_SHOW_COLD_S : MQ_WARMUP_WARM_S;
    uint32_t r = total - uptimeS();
    drawCentered("Warming up", 20, 2);
    char b[12];
    snprintf(b, sizeof(b), "%lu:%02lu", (unsigned long)(r / 60), (unsigned long)(r % 60));
    drawCentered(b, 40, 1);
    drawBar(4, 52, 120, 8, (float)uptimeS() / total);
    return;
  }
  if (isnan(live.airRatio)) {
    drawCentered("Measuring", 28, 2);
    return;
  }
  drawCentered(airLabel(live.air), 18, 2);
  oled.setTextSize(1);
  oled.setCursor(0, 36);
  oled.print("Index ");
  oled.print((int)roundf(live.airRatio * 100));
  oled.print(" (ref.100)");
  // bar from 100 to 250, marks at both thresholds
  drawBar(0, 47, 128, 7, (live.airRatio - 1.0f) / 1.5f);
  int xm = (int)((AIR_SEUIL_MOYEN - 1.0f) / 1.5f * 127);
  int xa = (int)((AIR_SEUIL_AERER - 1.0f) / 1.5f * 127);
  oled.drawFastVLine(xm, 45, 2, SSD1306_WHITE);
  oled.drawFastVLine(xa, 45, 2, SSD1306_WHITE);
  oled.setCursor(0, 57);
  if (coldBoot && !airRefUsable()) oled.print("Stabilising...");
  else oled.print(cfg.airManual ? "Ref:manual" : "Ref:3 days");
  oled.print(" AO:");
  oled.print(mqLiveMv / 1000.0f, 2);
  oled.print("V");
}

void drawSon() {
  drawHeader("SOUND");
  uint16_t s = soundLive;
  drawCentered(soundLabel(soundSmooth), 18, 2);
  float base = isnan(soundFloor) ? 0 : soundFloor;
  drawBar(0, 38, 128, 10, (s - base) / 400.0f);
  oled.setTextSize(1);
  oled.setCursor(0, 54);
  oled.print("Now ");
  oled.print(s);
  oled.print("  Floor ");
  if (isnan(soundFloor)) oled.print("--"); else oled.print((int)roundf(soundFloor));
}

void drawPresence() {
  drawHeader("PRESENCE");
  if (uptimeS() < PIR_IGNORE_S) {
    drawCentered("Settling", 22, 2);
    drawCentered("PIR warm-up (1 min)", 44, 1);
    return;
  }
  if (digitalRead(PIN_PIR) == HIGH) {
    drawCentered("Motion", 20, 2);
    drawCentered("detected", 40, 1);
  } else if (!motionSeen) {
    drawCentered("No motion", 24, 1);
    drawCentered("since boot", 36, 1);
  } else {
    oled.setTextSize(1);
    oled.setCursor(0, 18);
    oled.print("Last motion:");
    drawCentered(agoShort((millis() - lastMotionMs) / 1000).c_str(), 30, 2);
  }
  uint16_t occ = 0;
  uint16_t n = histCount < 60 ? histCount : 60;
  for (uint16_t i = histCount - n; i < histCount; i++) if (histMov[histIndex(i)] > 0) occ++;
  oled.setTextSize(1);
  oled.setCursor(0, 56);
  oled.print("Occupancy 1 h: ");
  oled.print(n ? (int)roundf(occ * 100.0f / n) : 0);
  oled.print("%");
}

void drawGraph() {
  drawHeader("CHART 2H");
  float* data = graphMetric == 0 ? histT : (graphMetric == 1 ? histH : (graphMetric == 2 ? histAir : histSon));
  oled.setTextSize(1);
  oled.setCursor(0, 17);
  oled.print(graphNames[graphMetric]);
  float mn = 1e9, mx = -1e9;
  uint16_t valid = 0;
  for (uint16_t i = 0; i < histCount; i++) {
    float v = data[histIndex(i)];
    if (isnan(v)) continue;
    if (v < mn) mn = v;
    if (v > mx) mx = v;
    valid++;
  }
  if (valid < 2) {
    drawCentered("Not enough data", 36, 1);
    drawCentered("yet (1 point/min)", 46, 1);
    return;
  }
  int dec = graphMetric == 0 ? 1 : 0;
  char b[22];
  snprintf(b, sizeof(b), "%.*f-%.*f", dec, mn, dec, mx);
  int16_t x1, y1;
  uint16_t w, h;
  oled.getTextBounds(b, 0, 17, &x1, &y1, &w, &h);
  oled.setCursor(128 - w, 17);
  oled.print(b);
  float span = mx - mn;
  float minSpan = graphMetric == 0 ? 1.0f : (graphMetric == 1 ? 5.0f : 10.0f);
  if (span < minSpan) { float c = (mx + mn) / 2; mn = c - minSpan / 2; mx = c + minSpan / 2; span = minSpan; }
  const int top = 27, bottom = 63;
  int px = -1, py = -1;
  for (uint16_t i = 0; i < histCount; i++) {
    float v = data[histIndex(i)];
    if (isnan(v)) { px = -1; continue; }
    int x = 127 - (int)((long)(histCount - 1 - i) * 127 / (HIST_N - 1));  // most recent point on the right
    int y = bottom - (int)((v - mn) / span * (bottom - top));
    if (px >= 0) oled.drawLine(px, py, x, y, SSD1306_WHITE);
    else oled.drawPixel(x, y, SSD1306_WHITE);
    px = x; py = y;
  }
}

void drawReseau() {
  drawHeader("NETWORK");
  oled.setTextSize(1);
  oled.setCursor(0, 17);
  if (WiFi.status() == WL_CONNECTED) {
    String ssid = WiFi.SSID();
    if (ssid.length() > 21) ssid = ssid.substring(0, 21);
    oled.print(ssid);
    oled.setCursor(0, 26);
    oled.print(WiFi.localIP());
    oled.setCursor(0, 35);
    oled.print("Signal ");
    oled.print(WiFi.RSSI());
    oled.print(" dBm");
  } else {
    oled.print("WiFi disconnected");
    oled.setCursor(0, 26);
    oled.print("Settings > WiFi setup");
  }
  oled.setCursor(0, 45);
  if (!cloudConfigured()) oled.print("Cloud not set up");
  else if (cloudOkSeen) { oled.print("Last upload: "); oled.print(agoShort((millis() - cloudLastOkMs) / 1000)); }
  else if (cloudErrCount) { oled.print("Cloud: error "); oled.print(cloudLastCode); }
  else if (WiFi.status() == WL_CONNECTED && !timeValid()) oled.print("Cloud: waiting time");
  else oled.print("Cloud: waiting");
  oled.setCursor(0, 55);
  oled.print("v");
  oled.print(FW_VERSION);
  oled.print(remoteOkSeen ? " cfg.OK" : "");
  oled.print(" Q");
  oled.print(queueCount());
}

const char* setItemLabel(uint8_t i, char* buf, size_t n) {
  if (i == confirmItem && millis() < confirmUntil) return "Confirm? (Down)";
  switch (i) {
    case SET_CALIB: return "Calibrate air";
    case SET_AIRAUTO: return "Air ref: auto";
    case SET_TMINUS: snprintf(buf, n, "Temp. -0.1 (%+.1f)", cfg.tempOffset); return buf;
    case SET_TPLUS: snprintf(buf, n, "Temp. +0.1 (%+.1f)", cfg.tempOffset); return buf;
    case SET_LED: return cfg.ledLevel == 2 ? "LED: high" : (cfg.ledLevel == 1 ? "LED: low" : "LED: off");
    case SET_UPDATE: return "Update";
    case SET_WIFI: return "WiFi setup";
    default: return "Exit";
  }
}

void drawReglages() {
  drawHeader("SETTINGS");
  oled.setTextSize(1);
  if (!setEdit) {
    drawCentered("Down: enter", 24, 1);
    drawCentered("Left/Right: choose", 36, 1);
    drawCentered("Down: confirm", 48, 1);
    return;
  }
  uint8_t first = setSel > 4 ? setSel - 4 : 0;
  char buf[24];
  for (uint8_t k = 0; k < 5 && first + k < SET_COUNT; k++) {
    uint8_t i = first + k;
    int y = 18 + k * 9;
    if (i == setSel) {
      oled.fillRect(0, y - 1, 128, 9, SSD1306_WHITE);
      oled.setTextColor(SSD1306_BLACK);
    }
    oled.setCursor(2, y);
    oled.print(setItemLabel(i, buf, sizeof(buf)));
    oled.setTextColor(SSD1306_WHITE);
  }
}

void toast(const char* s, uint32_t ms = 2500) {
  toastMsg = s;
  toastUntil = millis() + ms;
}

void drawToast() {
  oled.fillRect(4, 22, 120, 26, SSD1306_BLACK);
  oled.drawRect(4, 22, 120, 26, SSD1306_WHITE);
  drawCentered(toastMsg.c_str(), 31, 1);
}

void draw() {
  if (!oledOk || !displayOn) return;
  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  switch (screen) {
    case SCR_HOME: drawHome(); break;
    case SCR_CLIMAT: drawClimat(); break;
    case SCR_AIR: drawAir(); break;
    case SCR_SON: drawSon(); break;
    case SCR_PRESENCE: drawPresence(); break;
    case SCR_GRAPH: drawGraph(); break;
    case SCR_RESEAU: drawReseau(); break;
    default: drawReglages(); break;
  }
  if ((int32_t)(toastUntil - millis()) > 0) drawToast();
  oled.display();
}

void setDisplayPower(bool on) {
  if (!oledOk || on == displayOn) return;
  oled.ssd1306_command(on ? SSD1306_DISPLAYON : SSD1306_DISPLAYOFF);
  displayOn = on;
}

void setContrast(uint8_t c) {
  if (!oledOk || c == contrastNow) return;
  oled.ssd1306_command(SSD1306_SETCONTRAST);
  oled.ssd1306_command(c);
  contrastNow = c;
}

void showMessage(const char* l1, const char* l2, const char* l3 = "", const char* l4 = "") {
  if (!oledOk) return;
  setDisplayPower(true);
  setContrast(0xCF);
  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  oled.setTextSize(1);
  oled.setCursor(0, 4);  oled.print(l1);
  oled.setCursor(0, 22); oled.print(l2);
  oled.setCursor(0, 34); oled.print(l3);
  oled.setCursor(0, 46); oled.print(l4);
  oled.display();
}

// Display management: always-on home screen, dimmed without input,
// off (or very dim) at night except 2 min after a button press
void manageDisplay(uint32_t now) {
  bool active = now - lastInputMs < SCREEN_IDLE_S * 1000UL;
  if (!active && (screen != SCR_HOME || setEdit)) {
    screen = SCR_HOME;
    setEdit = false;
    confirmItem = 255;
  }
  bool night = isNight();
  bool woken = (int32_t)(nightWakeUntil - now) > 0;
  bool on = !(night && cfg.nightScreen == NS_OFF && !woken);
  setDisplayPower(on);
  if (!on) return;
  if (active || woken) setContrast(0xCF);
  else if (night && cfg.nightScreen != NS_ON) setContrast(0x00);
  else setContrast(0x30);
  // shift by one pixel every minute (4 positions) against OLED burn-in
  static const int8_t DX[4] = { 0, 1, 1, 0 }, DY[4] = { 0, 0, 1, 1 };
  uint32_t m = uptimeS() / 60;
  ox = DX[m % 4];
  oy = DY[m % 4];
}

// ---------------------------------------------------------------------
//  WiFi, time, local WiFi updates (OTA)
// ---------------------------------------------------------------------
WiFiManagerParameter pName("name", "Station name", "Atmotech", 32);
WiFiManagerParameter pAlt("alt", "Altitude in metres (for pressure)", "0", 6);

bool wifiWasConnected = false;
bool otaStarted = false;
volatile bool otaActive = false;
uint32_t wifiRetryMs = 0;
uint32_t okLedUntil = 0;
uint32_t lastCloudCheckMs = 0;

void onPortalStart(WiFiManager*) {
  ledMode = LED_PORTAL;
  showMessage("WIFI SETUP", "WiFi: " PORTAL_SSID, "then open", "192.168.4.1");
}

void applyPortalParams() {
  char n[33];
  strlcpy(n, pName.getValue(), sizeof(n));
  sanitizeName(n);
  int alt = atoi(pAlt.getValue());
  if (alt < -500 || alt > 9000) alt = 0;
  if (strcmp(n, cfg.name) != 0 || alt != cfg.altitude) {
    strlcpy(cfg.name, n, sizeof(cfg.name));
    cfg.altitude = alt;
    saveSettings();
  }
}

void prepPortalParams() {
  char a[8];
  snprintf(a, sizeof(a), "%d", cfg.altitude);
  pName.setValue(cfg.name, 32);
  pAlt.setValue(a, 6);
}

void setupOta() {
  ArduinoOTA.setHostname(HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.onStart([]() {
    otaActive = true;
    ledMode = LED_OTA;
    showMessage("UPDATE", "Do not switch off", "the station...");
  });
  ArduinoOTA.onProgress([](unsigned int done, unsigned int total) {
    if (!oledOk || total == 0) return;
    static uint8_t lastPct = 255;
    uint8_t pct = (uint8_t)(done * 100ULL / total);
    if (pct == lastPct) return;
    lastPct = pct;
    oled.fillRect(0, 52, 128, 12, SSD1306_BLACK);
    drawBar(0, 53, 128, 10, pct / 100.0f);
    oled.display();
  });
  ArduinoOTA.onEnd([]() {
    showMessage("UPDATE", "Done,", "restarting...");
    prefs.begin("atmo", false);
    prefs.putString("rstwhy", "ota_local");
    prefs.end();
  });
  ArduinoOTA.onError([](ota_error_t e) {
    otaActive = false;
    Serial.printf("[ota] error %u\n", (unsigned)e);
  });
  ArduinoOTA.begin();
  otaStarted = true;
}

void onWifiConnected() {
  Serial.printf("[wifi] connected to %s, IP %s\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
  configTzTime(TZ_INFO, "pool.ntp.org", "time.google.com");
  if (!otaStarted) setupOta();
  if (!isNight() || cfg.nightLed) okLedUntil = millis() + 3000;
  if (netTaskHandle) xTaskNotifyGive(netTaskHandle);
}

void resyncButtons();

void startPortal() {
  prepPortalParams();
  wm.setConfigPortalTimeout(PORTAL_TIMEOUT_S);
  bool ok = wm.startConfigPortal(PORTAL_SSID);
  applyPortalParams();
  ledMode = LED_OFF;
  if (!ok && WiFi.status() != WL_CONNECTED) WiFi.begin();  // back to the saved network
  wifiWasConnected = false;  // manageWifi() will call onWifiConnected() again if needed
  wifiRetryMs = millis();
  lastInputMs = millis();
  screen = SCR_HOME;
  resyncButtons();
}

void setupWifi() {
  WiFi.setHostname(HOSTNAME);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(true);  // power saving (less current and less heat)
  prepPortalParams();
  wm.addParameter(&pName);
  wm.addParameter(&pAlt);
  wm.setAPCallback(onPortalStart);
  wm.setSaveParamsCallback(applyPortalParams);
  wm.setConnectTimeout(20);
  wm.setHostname(HOSTNAME);
  wm.setTitle("Atmotech");

  ledMode = LED_CONNECT;
  bool ok;
  if (wm.getWiFiIsSaved()) {
    showMessage("ATMOTECH", "Connecting to WiFi...");
    wm.setEnableConfigPortal(false);  // known network but not available: start offline
    ok = wm.autoConnect(PORTAL_SSID);
    wm.setEnableConfigPortal(true);
  } else {
    wm.setConfigPortalTimeout(PORTAL_TIMEOUT_S);
    ok = wm.autoConnect(PORTAL_SSID);  // first boot: configuration portal
    applyPortalParams();
  }
  ledMode = LED_OFF;
  wifiWasConnected = ok && WiFi.status() == WL_CONNECTED;
  if (wifiWasConnected) onWifiConnected();
  else Serial.println("[wifi] offline, retrying every 30 s");
  wifiRetryMs = millis();
}

void manageWifi() {
  bool c = WiFi.status() == WL_CONNECTED;
  if (c && !wifiWasConnected) onWifiConnected();
  if (!c && wifiWasConnected) Serial.println("[wifi] connection lost");
  wifiWasConnected = c;
  if (!c && millis() - wifiRetryMs > 30000) {
    wifiRetryMs = millis();
    if (wm.getWiFiIsSaved()) WiFi.reconnect();
  }
  // Safety net: WiFi up but no successful upload for 6 h because of
  // network errors (not configuration errors) -> restart.
  if (c && cloudConfigured() && millis() - lastCloudCheckMs > 60000) {
    lastCloudCheckMs = millis();
    uint64_t sixH = 6ULL * 3600ULL;
    bool longFail = cloudOkSeen ? (millis() - cloudLastOkMs) / 1000 > sixH : uptimeS() > sixH;
    if (longFail && cloudLastCode <= 0 && queueCount() > 0) {
      Serial.println("[cloud] no upload for 6 h, restarting");
      restartWithReason("cloud6h");
    }
  }
}

void updateLed() {
  if (otaActive) { ledMode = LED_OTA; return; }
  if ((int32_t)(okLedUntil - millis()) > 0) { ledMode = LED_OK; return; }
  if (isNight() && !cfg.nightLed) { ledMode = LED_OFF; return; }  // night: alert LED off
  if (live.air == AIR_AERER) ledMode = LED_AERER;
  else if (live.air == AIR_MOYEN) ledMode = LED_ATTENTION;
  else ledMode = LED_OFF;
}

// ---------------------------------------------------------------------
//  Over-the-internet update: the station downloads its firmware from
//  Supabase Storage (public bucket "firmware": version.txt + firmware.bin).
//  Works on any WiFi, without knowing the station's address.
//  Checked 2 min after connecting, then every 6 h,
//  or immediately from Settings > Update.
// ---------------------------------------------------------------------
bool updCheckArmed = false;
uint32_t nextUpdCheckMs = 0;
volatile bool updForce = false;

String storageUrl(const char* file) {
  String u = SUPABASE_URL;
  while (u.endsWith("/")) u.remove(u.length() - 1);
  return u + "/storage/v1/object/public/firmware/" + file;
}

String fetchRemoteVersion(int* httpCode) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(10000);
  String v;
  *httpCode = -100;
  if (http.begin(client, storageUrl("version.txt") + "?t=" + String(esp_random()))) {
    *httpCode = http.GET();
    if (*httpCode == 200) v = http.getString();
    http.end();
  }
  v.trim();
  if (v.length() == 0 || v.length() > 16) return "";
  for (unsigned i = 0; i < v.length(); i++) {
    char c = v[i];
    if (!(isalnum((unsigned char)c) || c == '.' || c == '-' || c == '_')) return "";
  }
  return v;
}

// Receives the file and writes it to the update partition, with a progress bar
class UpdateWriter : public Stream {
 public:
  size_t total = 0, done = 0;
  int lastPct = -1;
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t* b, size_t n) override {
    size_t w = Update.write((uint8_t*)b, n);
    done += w;
    int pct = total ? (int)(done * 100ULL / total) : (int)((done / 20000) % 100);
    if (oledOk && pct != lastPct) {
      lastPct = pct;
      oled.fillRect(0, 52, 128, 12, SSD1306_BLACK);
      drawBar(0, 53, 128, 10, pct / 100.0f);
      oled.display();
    }
    return w;
  }
};

void doCloudUpdate(const String& ver) {
  otaActive = true;
  ledMode = LED_OTA;
  String l2 = "Version " + ver;
  showMessage("UPDATE", l2.c_str(), "Do not switch off...");
  Serial.printf("[update] downloading version %s\n", ver.c_str());

  bool ok = false;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(20000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (http.begin(client, storageUrl("firmware.bin") + "?v=" + ver)) {
    int code = http.GET();
    int len = http.getSize();
    if (code != 200) {
      Serial.printf("[update] HTTP %d\n", code);
    } else if (len > 0 && len > (int)ESP.getFreeSketchSpace()) {
      Serial.println("[update] file too large");
    } else if (!Update.begin(len > 0 ? (size_t)len : UPDATE_SIZE_UNKNOWN)) {
      Serial.printf("[update] Update.begin: %s\n", Update.errorString());
    } else {
      UpdateWriter w;
      w.total = len > 0 ? (size_t)len : 0;
      int n = http.writeToStream(&w);
      bool complete = n > 0 && (len <= 0 || n == len);
      // end() checks the image (header + checksum) before making it active
      ok = complete && Update.end(len <= 0);
      if (!ok) {
        Serial.printf("[update] failed (%d bytes received): %s\n", n, Update.errorString());
        Update.abort();
      }
    }
    http.end();
  }
  if (ok) {
    Serial.println("[update] OK, restarting");
    showMessage("UPDATE", "Done,", "restarting...");
    delay(1500);
    restartWithReason("update");
  }
  otaActive = false;
  showMessage("UPDATE", "Failed: keeping", "version " FW_VERSION);
  delay(2500);
}

void manageCloudUpdate() {
  if (!cloudConfigured() || WiFi.status() != WL_CONNECTED || otaActive) return;
  uint32_t now = millis();
  bool forced = updForce;
  if (!forced) {
    if (!updCheckArmed) { updCheckArmed = true; nextUpdCheckMs = now + 120000UL; return; }
    if ((int32_t)(now - nextUpdCheckMs) < 0) return;
  }
  updForce = false;
  nextUpdCheckMs = now + 6UL * 3600000UL;
  if (forced) { toast("Checking...", 8000); draw(); }

  int code;
  String v = fetchRemoteVersion(&code);
  Serial.printf("[update] online version: '%s' (HTTP %d), installed: %s\n", v.c_str(), code, FW_VERSION);
  if (v.length() == 0) { if (forced) toast(code == 200 ? "invalid version.txt" : "No version online"); return; }

  prefs.begin("atmo", false);
  String tried = prefs.getString("updtry", "");
  uint8_t tries = prefs.getUChar("updn", 0);
  if (v == FW_VERSION) {
    if (tried.length()) { prefs.remove("updtry"); prefs.remove("updn"); }
    prefs.end();
    if (forced) { String t = String("Up to date ") + FW_VERSION; toast(t.c_str()); }
    return;
  }
  // Anti-loop: at most 3 automatic attempts for the same version
  // (e.g. firmware published without bumping FW_VERSION). After that, only on demand.
  if (v != tried) tries = 0;
  if (!forced && tries >= 3) { prefs.end(); return; }
  prefs.putString("updtry", v);
  prefs.putUChar("updn", tries + 1);
  prefs.end();
  doCloudUpdate(v);
}

// ---------------------------------------------------------------------
//  Buttons (the top button, GPIO 16, is no longer used)
// ---------------------------------------------------------------------
enum { B_GAUCHE, B_BAS, B_DROITE, B_COUNT };
enum BtnEvent : uint8_t { EV_SHORT, EV_LONG };

struct Btn {
  uint8_t pin;
  bool stable, raw;
  uint32_t tRaw, tDown;
  bool longFired, suppress;
};
Btn btns[B_COUNT] = {
  { PIN_BTN_GAUCHE, false, false, 0, 0, false, false },
  { PIN_BTN_BAS, false, false, 0, 0, false, false },
  { PIN_BTN_DROITE, false, false, 0, 0, false, false },
};
uint32_t comboSince = 0;
bool comboOn = false;

void handleEvent(uint8_t b, BtnEvent ev);

void pollButtons() {
  uint32_t now = millis();
  for (uint8_t i = 0; i < B_COUNT; i++) {
    Btn& k = btns[i];
    bool r = digitalRead(k.pin) == LOW;
    if (r != k.raw) { k.raw = r; k.tRaw = now; }
    if (now - k.tRaw > 30 && k.stable != k.raw) {
      k.stable = k.raw;
      if (k.stable) {
        k.tDown = now;
        k.longFired = false;
      } else {
        if (!k.longFired && !k.suppress) handleEvent(i, EV_SHORT);
        k.suppress = false;
      }
    }
    if (k.stable && !k.longFired && !k.suppress && now - k.tDown > 900) {
      k.longFired = true;
      handleEvent(i, EV_LONG);
    }
  }
  // left + right held 5 s: WiFi portal
  if (btns[B_GAUCHE].stable && btns[B_DROITE].stable) {
    btns[B_GAUCHE].suppress = btns[B_DROITE].suppress = true;
    if (!comboOn) { comboOn = true; comboSince = now; }
    if (now - comboSince > 5000) {
      comboOn = false;
      startPortal();
    }
  } else {
    comboOn = false;
  }
}

// After a blocking phase (WiFi portal), restart from the real button state:
// a button still pressed will not trigger anything when released.
void resyncButtons() {
  uint32_t now = millis();
  for (uint8_t i = 0; i < B_COUNT; i++) {
    bool r = digitalRead(btns[i].pin) == LOW;
    btns[i].raw = btns[i].stable = r;
    btns[i].tRaw = btns[i].tDown = now;
    btns[i].longFired = false;
    btns[i].suppress = r;
  }
  comboOn = false;
}

bool askConfirm(uint8_t item, const char* question) {
  if (confirmItem == item && millis() < confirmUntil) {
    confirmItem = 255;
    return true;
  }
  confirmItem = item;
  confirmUntil = millis() + 8000;
  toast(question, 2000);
  return false;
}

void settingsAction() {
  switch (setSel) {
    case SET_CALIB:
      if (!askConfirm(SET_CALIB, "Window open?")) break;
      if (!airShowable() || isnan(lastMinuteRs)) { toast("Still warming up"); break; }
      cfg.airR0 = lastMinuteRs;
      cfg.airManual = true;
      live.airRatio = NAN;
      live.air = AIR_INCONNU;
      saveSettings();
      toast("Reference OK");
      break;
    case SET_AIRAUTO:
      if (!askConfirm(SET_AIRAUTO, "Auto reference?")) break;
      cfg.airManual = false;
      live.airRatio = NAN;
      live.air = AIR_INCONNU;
      saveSettings();
      toast("Auto ref (3 days)");
      break;
    case SET_TMINUS:
      cfg.tempOffset = roundf((cfg.tempOffset - 0.1f) * 10) / 10;
      if (cfg.tempOffset < -8.0f) cfg.tempOffset = -8.0f;
      saveSettings();
      break;
    case SET_TPLUS:
      cfg.tempOffset = roundf((cfg.tempOffset + 0.1f) * 10) / 10;
      if (cfg.tempOffset > 8.0f) cfg.tempOffset = 8.0f;
      saveSettings();
      break;
    case SET_LED:
      cfg.ledLevel = (cfg.ledLevel + 2) % 3;  // high -> low -> off -> high
      saveSettings();
      okLedUntil = millis() + 1500;  // green preview
      break;
    case SET_UPDATE:
      if (!cloudConfigured()) { toast("Cloud not set up"); break; }
      if (WiFi.status() != WL_CONNECTED) { toast("WiFi needed"); break; }
      updForce = true;
      break;
    case SET_WIFI:
      setEdit = false;
      startPortal();
      break;
    default:
      setEdit = false;
      break;
  }
}

void handleEvent(uint8_t b, BtnEvent ev) {
  uint32_t now = millis();
  lastInputMs = now;
  if (!displayOn) {  // at night, the first press only wakes the screen
    nightWakeUntil = now + NIGHT_WAKE_S * 1000UL;
    return;
  }
  if (isNight()) nightWakeUntil = now + NIGHT_WAKE_S * 1000UL;

  if (screen == SCR_REGLAGES && setEdit) {
    if (ev == EV_LONG) { if (b == B_BAS) setEdit = false; return; }
    if (b == B_GAUCHE) setSel = (setSel + SET_COUNT - 1) % SET_COUNT;
    else if (b == B_DROITE) setSel = (setSel + 1) % SET_COUNT;
    else settingsAction();
    if (b != B_BAS) confirmItem = 255;
    return;
  }
  if (ev != EV_SHORT) return;
  if (b == B_GAUCHE) screen = (screen + SCR_COUNT - 1) % SCR_COUNT;
  else if (b == B_DROITE) screen = (screen + 1) % SCR_COUNT;
  else {  // down
    if (screen == SCR_GRAPH) graphMetric = (graphMetric + 1) % 4;
    else if (screen == SCR_REGLAGES) { setEdit = true; setSel = 0; confirmItem = 255; }
    else screen = SCR_HOME;
  }
}

// ---------------------------------------------------------------------
//  Setup / loop
// ---------------------------------------------------------------------
uint32_t tSensor = 0, tMinute = 0, tDraw = 0;

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n=== Atmotech " FW_VERSION " ===");
  bootGuard();

  pinMode(PIN_PIR, INPUT);
  pinMode(PIN_BTN_BAS, INPUT_PULLUP);
  pinMode(PIN_BTN_GAUCHE, INPUT_PULLUP);
  pinMode(PIN_BTN_DROITE, INPUT_PULLUP);

  loadSettings();
  airRingLoad();
  initLed();
  setRgb(0, 0, 0);

  uint8_t mac[6];
  WiFi.macAddress(mac);
  snprintf(stationId, sizeof(stationId), "atmotech-%02x%02x%02x", mac[3], mac[4], mac[5]);
  Serial.printf("Station %s (%s)\n", stationId, cfg.name);

  Wire.begin(PIN_SDA, PIN_SCL);
  oledOk = oled.begin(SSD1306_SWITCHCAPVCC, 0x3C);
  if (oledOk) {
    oled.cp437(true);
    oled.setTextWrap(false);
    showMessage("ATMOTECH", "Starting...", "v" FW_VERSION);
  } else {
    Serial.println("OLED display missing!");
  }
  initBme();
  if (!bmeOk) Serial.println("BME280 missing!");

  qMutex = xSemaphoreCreateMutex();
  xTaskCreatePinnedToCore(ledTask, "led", 2048, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(sensorTask, "adc", 4096, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(netTask, "net", 16384, nullptr, 1, &netTaskHandle, 0);

  setupWifi();

  lastInputMs = millis();
  tSensor = tDraw = tMinute = millis();
}

void loop() {
  uint32_t now = millis();

  pollButtons();
  pollPir();
  if (otaStarted) ArduinoOTA.handle();
  if (otaActive) { delay(1); return; }

  if (now - tSensor >= 2000) {
    tSensor = now;
    readBme();
    updateAir();
  }
  if (now - tMinute >= SEND_PERIOD_S * 1000UL) {
    tMinute += SEND_PERIOD_S * 1000UL;
    if (now - tMinute >= SEND_PERIOD_S * 1000UL) tMinute = now;  // after a long block (WiFi portal)
    doMinute();
  }

  applyRemoteConfig();
  manageWifi();
  manageCloudUpdate();
  updateLed();
  clearBootGuardWhenStable();
  manageDisplay(now);

  uint32_t period = (displayOn && screen == SCR_SON) ? 150 : 500;
  if (now - tDraw >= period) {
    tDraw = now;
    draw();
  }
  delay(5);
}
