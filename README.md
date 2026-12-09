# iohc-matter (v2.0.2) — Native Matter Bridge for Somfy io-homecontrol 2W (Heltec Wireless Paper)

A native Matter-over-Wi-Fi Bridge for **Heltec Wireless Paper v1.1 / v1.1.1 / v1.2** (ESP32-S3FN8 + SX1262 + 2.13" E-Ink) that exposes up to **16 Somfy io-homecontrol 2W devices** (exterior venetian blinds with tilt, roller/screen shades, awnings) as a **native Matter Bridge** (`Aggregator` + dynamic `BridgedNode` + `WindowCovering`) — **with zero source-code editing and no USB console required**.

## One-Click Browser Installation (USB Web Flasher)
👉 **[https://zales.github.io/iohc-matter/](https://zales.github.io/iohc-matter/)** (Google Chrome / Edge / Brave — plug in your Heltec over USB-C and click *Install Firmware via USB*).

The firmware ships with the public HTTPS OTA manifest pre-configured (`https://zales.github.io/iohc-matter/manifest.json`) and automatic nightly update checks at **01:00**.

## Architecture
- **Dual-mode boot tailored for PSRAM-less ESP32-S3:**
  - **Setup Mode:** WPA2-PSK Captive Portal AP (`SomfyBridge-XXXX` with a random 8-character password encoded in the E-Ink Wi-Fi QR code) + mobile setup wizard. Matter is not started → ~200 KB free RAM.
  - **Matter Bridge Mode:** Captive Portal and web server are never instantiated (0 B RAM), BLE memory is reclaimed right after startup, and `WIFI_PS_NONE` keeps Matter latency low.
- **Dedicated FreeRTOS RF Task (`iohc_rf`):** 868 MHz retransmissions and polling never block the `PRG` button, E-Ink UI, or serial console; SX1262 access and state snapshots are protected by a mutex and spinlock.
- **Hardware Task Watchdog (30 s TWDT):** monitors both `loopTask` and `iohc_rf`.
- **Zero `String` allocations in the main loop:** steady heap without fragmentation.
- **Automatic E-Ink panel detection:** `LCMEN2R13EFC1` (v1.1) vs. `E0213A367` (v1.1.1 / v1.2) is detected automatically at boot.

## Source Layout
- `src/iohc_codec.h` — pure portable helpers with zero Arduino dependencies (UTF-8 transliteration, hex, JSON escaping, Somfy `0x04`/`0x71` status parser, OTA manifest parser).
- `src/iohc_crypto.{h,cpp}` — CRC-16 (`0x8408`), UART air codec, AES-128 2W HMAC / Key Transfer + boot self-test.
- `src/iohc_store.{h,cpp}` — NVS persistence (Wi-Fi credentials, 2W system key, device list, OTA settings).
- `src/iohc_rf.{h,cpp}` — SX1262 868 MHz engine, FreeRTOS task, command queue, passive sniffer, and periodic background polling.
- `src/setup_portal.{h,cpp}` — WPA2 Captive Portal + mobile web setup wizard + local `.bin` OTA upload.
- `src/heltec_matter_ui.{h,cpp}` — 2.13" E-Ink UI, OTA progress bar, and `PRG` button gestures.
- `src/http_ota.{h,cpp}` — public HTTP/HTTPS OTA updater running in a dedicated lightweight OTA boot mode (~147 KB free RAM, Mozilla CA bundle, GitHub 302 redirects, SHA-256 verification, automatic bootloader rollback).
- `src/matter_ota.{h,cpp}` — native Matter OTA Software Update Requestor (`0x002A` / `0x0029`, BDX, SHA-256 verification).
- `src/main.cpp` — Matter Aggregator/BridgedNode integration, Wi-Fi STA with exponential backoff, SNTP nightly OTA scheduler, and serial console.
- `scripts/make_ota_release.py` — generates `firmware.bin`, `manifest.json`, `firmware.factory.bin`, and `esp-web-manifest.json` for public HTTPS OTA + ESP Web Tools.
- `scripts/make_matter_ota.py` — packs `firmware.bin` into a standard Matter `.ota` image + `.json` descriptor for a local Home Assistant Matter Server.
- `test/test_core.cpp` — host C++17 unit tests covering protocol framing, cryptography, codecs, and OTA manifest parsing.

## Build, Test & Flash

```bash
# Host C++17 unit tests (macOS / Linux)
clang++ -std=c++17 -Wall -Wextra -Werror -Isrc \
  test/test_core.cpp src/iohc_crypto.cpp -o /tmp/test_iohc && /tmp/test_iohc

# Build and upload over USB
pio run -e heltec_paper -t upload

# Package a public HTTP/HTTPS OTA + ESP Web Tools release bundle
python3 scripts/make_ota_release.py \
  --input .pio/build/heltec_paper/firmware.bin \
  --factory .pio/build/heltec_paper/firmware.factory.bin \
  --version 202 --version-string iohc-matter-2.0.2 \
  --base-url https://zales.github.io/iohc-matter \
  --out-dir dist/site
```

## Public HTTP/HTTPS OTA Updates
1. A default manifest URL is baked into `platformio.ini` via `-DDEFAULT_OTA_MANIFEST_URL=\"https://zales.github.io/iohc-matter/manifest.json\"` (and can be overridden per device in the Setup Portal or via `ota_url <url>`).
2. To ship a new release, bump `FW_VERSION_NUM` and `FW_VERSION` in `src/main.cpp`, tag `vX.Y.Z`, and push — GitHub Actions (`.github/workflows/release.yml`) automatically runs unit tests, builds `firmware.bin` + `firmware.factory.bin`, publishes the GitHub Release, and updates GitHub Pages (`gh-pages`).
3. **Automatic Nightly Update at 01:00 (`Europe/Prague` via SNTP):** when `ota_url` is set and `auto_ota` is enabled (on by default), the bridge wakes once per day between `01:00` and `01:03` (with per-MAC jitter, NVS `last_ota_day` anti-loop guard, and only when no blinds are moving), reboots into lightweight OTA mode, checks `manifest.json`, downloads `firmware.bin` over HTTPS if a newer version exists, verifies **SHA-256**, flashes the inactive OTA slot, and reboots back into Matter mode. Updates can also be triggered manually from the Setup Portal (**Update from Web** or local `.bin` upload) or via USB serial (`ota_update`).

## `PRG` Button Controls (GPIO 0)
- **1× short press:** cycle screens (`Overview` → `Quick Control` tile selection → `Diagnostics & Status` → back to `Overview`; auto-returns to `Overview` after 45 s).
- **2× fast press:** poll all blinds on `Overview` / `Diagnostics`, or execute the highlighted scene in `Quick Control`.
- **Hold 2 s (LED blinks 2×):** reboot into **Setup Mode** (WPA2 Captive Portal — Matter pairing is preserved).
- **Hold 6 s (LED blinks 5×):** decommission Matter pairing (`Matter.decommission()`).

## Serial Console (115200 baud)
`status`, `setup`, `matter`, `wifi <ssid> <pass>`, `wifi_clear`, `set_key <32hex> [6hex]`, `gen_key`, `extract`, `scan`, `pair`, `devs`, `add_dev <6hex> <tilt|lift|awning> <label>`, `del_dev <6hex>`, `poll`, `ota_url <url|clear>`, `auto_ota <on|off>`, `ota_update`, `ota_force`, `ota_query`, `decommission`, `reboot`.
