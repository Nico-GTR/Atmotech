// Atmotech - website settings. Copy this file to config.js and fill it in.
// url: the Supabase project URL (Project Settings > API), no trailing /
// key: the "publishable" key (sb_publishable_...) or the legacy "anon" key (eyJ...).
//      It can be public: with this key the database only allows READING.
// station: leave empty to show the most recent station automatically.
// lat / lon (optional): position used for the outdoor weather (Open-Meteo).
//      Can also be set per station in the station_config table.
// While url is empty (or config.js is missing), the site shows demo data.
window.ATMOTECH = {
  url: "",
  key: "",
  station: "",
  lat: null,
  lon: null
};
