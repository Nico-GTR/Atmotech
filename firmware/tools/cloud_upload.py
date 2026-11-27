#!/usr/bin/env python3
"""Atmotech - publishes the firmware to Supabase Storage (over-the-internet update).

Called by PlatformIO: env "cloud" -> Upload.
Uploads firmware.bin then version.txt to the public bucket "firmware".
The station checks version.txt 2 min after connecting, then every 6 h
(or immediately: Settings > Update) and installs it if the version differs.

Reads:
  include/secrets.h  -> SUPABASE_URL
  include/config.h   -> FW_VERSION
  secrets.ini        -> [cloud] secret_key  (Supabase secret key, never leaves your PC)
"""
import configparser
import json
import os
import re
import sys
import urllib.error
import urllib.request

BUCKET = "firmware"


def die(msg):
    print("\n*** ERROR: " + msg + "\n")
    sys.exit(1)


def read_define(path, name):
    with open(path, encoding="utf-8") as f:
        m = re.search(r'#define\s+' + name + r'\s+"([^"]*)"', f.read())
    return m.group(1).strip() if m else ""


def request(method, url, key, data=None, ctype=None, extra=None):
    headers = {"apikey": key}
    if key.startswith("eyJ"):  # legacy service_role key (JWT)
        headers["Authorization"] = "Bearer " + key
    if ctype:
        headers["Content-Type"] = ctype
    headers.update(extra or {})
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=120) as r:
            return r.status, r.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode("utf-8", "replace")
    except urllib.error.URLError as e:
        die("cannot reach Supabase (%s)" % e.reason)


def main():
    if len(sys.argv) < 2:
        die("usage: cloud_upload.py path/to/firmware.bin")
    bin_path = sys.argv[1]
    proj = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

    base = read_define(os.path.join(proj, "include", "secrets.h"), "SUPABASE_URL").rstrip("/")
    version = read_define(os.path.join(proj, "include", "config.h"), "FW_VERSION")
    ini_path = os.path.join(proj, "secrets.ini")
    ini = configparser.ConfigParser(inline_comment_prefixes=(";", "#"))
    ini.read(ini_path, encoding="utf-8-sig")
    key = ini.get("cloud", "secret_key", fallback="").strip().strip('"').strip("'")

    if not base.startswith("https://"):
        die("SUPABASE_URL empty or invalid in include/secrets.h")
    if not version:
        die("FW_VERSION not found in include/config.h")
    if not key or key.startswith("sb_publishable") or "PASTE" in key:
        if not ini.has_section("cloud"):
            why = "no [cloud] section (is the file saved?)"
        elif not key:
            why = "secret_key is empty"
        elif key.startswith("sb_publishable"):
            why = "this is the publishable key, the SECRET key is needed (sb_secret_...)"
        else:
            why = "the key has not been pasted"
        die("invalid Supabase secret key in %s: %s" % (ini_path, why))
    if not re.fullmatch(r"[0-9A-Za-z._-]{1,16}", version):
        die("FW_VERSION must be at most 16 characters (digits, letters, . - _)")

    with open(bin_path, "rb") as f:
        firmware = f.read()
    if len(firmware) < 100000 or firmware[0] != 0xE9:
        die("%s does not look like an ESP32 firmware" % bin_path)

    print("Atmotech: publishing version %s (%d KB)" % (version, len(firmware) // 1024))

    # 1. public bucket "firmware" (created on first upload)
    code, body = request("POST", base + "/storage/v1/bucket", key,
                         json.dumps({"id": BUCKET, "name": BUCKET, "public": True}).encode(), "application/json")
    if code not in (200, 201) and "exist" not in body.lower() and "duplicate" not in body.lower():
        die("cannot create the bucket (HTTP %d): %s" % (code, body[:300]))

    # 2. firmware first, then version.txt: a station never sees a version without its file
    up = {"x-upsert": "true", "cache-control": "max-age=30"}
    code, body = request("POST", "%s/storage/v1/object/%s/firmware.bin" % (base, BUCKET), key,
                         firmware, "application/octet-stream", up)
    if code not in (200, 201):
        die("firmware.bin upload refused (HTTP %d): %s" % (code, body[:300]))
    print("  firmware.bin uploaded")
    code, body = request("POST", "%s/storage/v1/object/%s/version.txt" % (base, BUCKET), key,
                         version.encode(), "text/plain", up)
    if code not in (200, 201):
        die("version.txt upload refused (HTTP %d): %s" % (code, body[:300]))
    print("  version.txt = %s" % version)

    # 3. check through the public URL (the one the station uses)
    try:
        with urllib.request.urlopen("%s/storage/v1/object/public/%s/version.txt?t=%d" % (base, BUCKET, os.getpid()),
                                    timeout=30) as r:
            online = r.read().decode().strip()
    except Exception as e:  # noqa: BLE001
        online = "? (%s)" % e
    print("  online check: %s" % online)
    print("\nOK. The station will install version %s within 6 h (or right away:" % version)
    print("Settings > Update, or power-cycle it). During the install the screen shows")
    print("\"MISE A JOUR\" and the LED is purple, then it reboots. The Network screen shows the version.\n")


if __name__ == "__main__":
    main()
