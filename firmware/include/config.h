#pragma once
// ---------------------------------------------------------------
// Atmotech - pinout and tuning constants
// (some identifiers are in French: BAS = down, GAUCHE = left, DROITE = right,
//  SEUIL = threshold, MOYEN = medium, AERER = "open the window", SON = sound)
// ---------------------------------------------------------------
#define FW_VERSION "1.2.0"

// I2C bus: OLED display (0x3C) + BME280 (0x76 or 0x77)
#define PIN_SDA 21
#define PIN_SCL 22

// Analog inputs (ADC1, usable while WiFi is on)
#define PIN_MQ  34   // MQ135 AO output, through a 10k / 15.1k divider
#define PIN_MIC 35   // KY-037 microphone, AO output

#define PIN_PIR 33   // HC-SR501

// Common-cathode RGB LED (HIGH = on)
#define PIN_LED_R 25
#define PIN_LED_G 26
#define PIN_LED_B 27
#define LED_COMMON_ANODE 0   // set to 1 for a common-anode LED

// Buttons to GND (internal pull-up). GPIO 16 (top button) is no longer used.
#define PIN_BTN_BAS    17
#define PIN_BTN_GAUCHE 18
#define PIN_BTN_DROITE 19

// MQ135 divider: AO voltage = GPIO voltage x (10 + 15.1) / 15.1
#define MQ_DIVIDER ((10.0f + 15.1f) / 15.1f)
// MQ135 supply voltage (used to compute its resistance Rs)
#define MQ_VC_MV 5000.0f
// Seed of the clean-air reference on the very first boot of 1.2:
// AO voltage measured in an empty room
#define MQ_SEED_MV 200.0f

// Timings (seconds)
#define MQ_WARMUP_COLD_S  1800   // cold MQ135 (power-on): reference frozen for 30 min
#define MQ_WARMUP_WARM_S  60     // warm reboot: the MQ135 heater was never switched off
#define MQ_SHOW_COLD_S    180    // index shown after 3 min (indicative until 30 min)
#define PIR_IGNORE_S      60     // the PIR calibrates itself during the first minute
#define SEND_PERIOD_S     60     // one measurement uploaded per minute
#define SCREEN_IDLE_S     120    // back to the home screen (and dimmed) without input
#define NIGHT_WAKE_S      120    // at night, a button press wakes the screen for 2 min
#define PORTAL_TIMEOUT_S  300    // max duration of the WiFi portal
#define CONFIG_PERIOD_S   3600   // remote settings refresh (Supabase)

// Enclosure self-heating (defaults, can be overridden remotely)
#define HEAT_GAIN_DEFAULT 1.8f   // degC at steady state (~2.0 with WiFi always on, ~1.4 with modem sleep)
#define HEAT_TAU_DEFAULT  20.0f  // minutes

// Air-quality thresholds: ratio to the reference air (1.00 = clean air)
#define AIR_SEUIL_MOYEN 1.30f
#define AIR_SEUIL_AERER 1.80f
#define AIR_HYSTERESIS  0.05f

// Sound: peak-to-peak amplitude over 250 ms, compared with the room noise floor
// (noise floor = lowest 1-minute average of the last hour)
#define SON_MARGE_ACTIVITE 25    // above the floor: activity
#define SON_MARGE_FORT     200   // above the floor: loud
#define SON_MARGE_EVENT    150   // one 250 ms window above this = one loud-noise event

// Comfort (status icon)
#define HUM_MIN 30.0f
#define HUM_MAX 70.0f

// Night (defaults, can be overridden remotely)
#define NIGHT_START_DEFAULT 22
#define NIGHT_END_DEFAULT   6

// Time zone (POSIX TZ string) - Central European Time here, change to yours
#define TZ_INFO "CET-1CEST,M3.5.0,M10.5.0/3"

// Name of the WiFi network created for configuration
#define PORTAL_SSID "Atmotech-Setup"
#define HOSTNAME    "atmotech"
