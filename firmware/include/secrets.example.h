#pragma once
// ---------------------------------------------------------------
// Station secrets. Copy this file to include/secrets.h and fill it in.
// include/secrets.h is git-ignored: never commit it.
// ---------------------------------------------------------------

// Supabase: Project Settings > API (or Data API)
//   SUPABASE_URL: https://<project-ref>.supabase.co   (no trailing /)
//   SUPABASE_KEY: the "publishable" key (sb_publishable_...) or the legacy "anon" key (eyJ...)
// Leave empty: the station works offline and does not upload anything.
#define SUPABASE_URL ""
#define SUPABASE_KEY ""

// Write key: only a station that knows it can insert measurements.
// Must be the same value as in supabase/setup.sql (change both together).
// Use a long random string, e.g. `openssl rand -hex 16`.
#define ATMOTECH_WRITE_KEY "change-me"

// Password for local WiFi (ArduinoOTA) updates.
// Must match "password" in secrets.ini.
#define OTA_PASSWORD "change-me-too"
