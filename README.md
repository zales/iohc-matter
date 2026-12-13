# Somfy Matter Bridge

Control up to **16 Somfy io-homecontrol 2W blinds, shades, awnings and curtains** from Apple Home or Home Assistant. A Heltec Wireless Paper talks to the motors over 868 MHz radio and presents each one as a separate Matter window covering over Wi-Fi.

**[Install via USB](https://zales.github.io/iohc-matter/)** · [Download firmware](https://github.com/zales/iohc-matter/releases) · [Button controls](#button-controls) · [Build from source](#build-from-source)

![Heltec Wireless Paper bridge in its desktop enclosure with an antenna, alongside an enlarged E-Ink dashboard showing six blinds](docs/bridge-dashboard.webp)

*Enclosure render with the 250 × 122 dashboard drawn by the [firmware](src/heltec_matter_ui.cpp) using sample data. The enlarged view shows the same pixels.*

## What you need

- **Heltec Wireless Paper v1.1, v1.1.1 or v1.2** with an 868 MHz antenna. The firmware detects the 2.13-inch E-Ink panel at boot.
- **Somfy io-homecontrol 2W motors.** The bridge supports lift and tilt profiles for Venetian and louvre blinds, and lift profiles for shutters, screens, awnings and curtains. Compatibility depends on the motor model.
- **2.4 GHz Wi-Fi** and a Matter controller such as Apple Home or Home Assistant.
- **USB-C data cable** and desktop Chrome, Edge or Brave for installation. No source edits or serial console required.

## Install and pair

1. **Flash the board.** Connect it over USB, open the [web installer](https://zales.github.io/iohc-matter/), choose **Install via USB** and select the board's serial port. Leave it connected until it restarts.
2. **Join the setup network.** Scan the **Wi-Fi QR code** on the E-Ink display with your phone. If the portal doesn't open, visit [192.168.4.1](http://192.168.4.1/) while connected to `SomfyBridge-XXXX`.
3. **Configure the bridge.** Save your home Wi-Fi, configure your Somfy 2W system key and add at least one motor. Name each motor and test its controls in the portal. If any of these three settings is missing, the bridge starts in setup mode again.
4. **Pair once with Matter.** Select **Finish & Start Matter Bridge**. Reconnect your phone to your home Wi-Fi. In Apple Home or Home Assistant, add a Matter device and scan the **new Matter QR code** on the display. The bridge exposes all configured motors together.

### Discovery and motor profiles

Use **Find Paired** for motors that already share your system key. For **Pair with Remote**, put only the intended motor in pairing mode with its own controller. If you have no remote, see [experimental direct discovery](#adding-a-motor-without-a-remote-experimental).

A full search takes about nine seconds, plus time to check new motors. Allow up to 30 seconds for pairing. Both pairing methods require a status reply before saving. If confirmation, verification or saving fails, try **Find Paired** before pairing again. An optional configuration warning means the motor answered a status request but may not send updates on its own.

| Discovered motor (io type) | Default portal profile |
| --- | --- |
| Interior or exterior Venetian blind (1, 17), louvre blind (18) | Lift + Tilt |
| Roller shutter (2), interior blind (10) | Lift only, unless the motor reports tilt |
| Vertical exterior shade (3) | Exterior shade |
| Horizontal awning (16) | Horizontal awning — extending means opening |
| Curtain track (19) | Curtain track |

Discovery excludes non-covering devices and dual-section shutters. A short status reply does not disable a known tilt capability.

**Battery / solar (experimental):** Discovery checks for a sleeping receiver. You can also select **Battery / solar** in the motor editor for a longer wake-up signal and fewer idle polls. Leave always-listening motors on **Mains**. The portal shows low, normal or full charge when reported, not a percentage. Battery operation and the new covering profiles still need physical validation.

### Adding a motor without a remote (experimental)

If the motor already belongs to your 2W system, keep the existing key and use **Find Paired**. A lost remote does not mean the motor is unassigned.

For an **already adjusted motor with no controller assigned**, try the following in the setup portal:

1. Keep the bridge's working key. Only for a fresh installation, choose **New Key** and generate **one** key for all motors.
2. In step 3, expand **No remote?** and select **Find Motors Without Remote**. This sends a discovery request only. It does not move, pair or save anything.
3. Within 60 seconds, select **Pair** only for a motor you can positively identify as yours. A reply does not prove that it is unassigned or calibrated. The bridge looks for that same ID, type and manufacturer again, then pairs it and checks for a status reply before saving. If verification or saving fails, use **Find Paired** before trying again.

This reuses the existing pairing discovery protocol. [Somfy's Nina io guide, pp. 53–54](https://asset.somfy.com/Document/b66e40a3-cee2-4537-9e61-5b70f888c6ad_5126991D_Nina_io-FR.pdf#page=53) describes discovery without a previous controller, but compatibility with this bridge has not been verified on an unassigned motor. If nothing responds, consult the motor's installation guide. The bridge cannot set travel limits, direction or slat calibration. Do not reset a working installation to try this.

## Reading the display

The dashboard shows six motors per page. A longer bar means a more open blind: **0% is closed, 100% is open**. For Venetian blinds, `75/50` means 75% open with the slats at 50% tilt. `MOVE` marks a motor in motion, and `--` means the value is unknown.

The bars in the top right show **Wi-Fi** strength. The footer shows how many motors have reported a status and, on a single page, the last **radio** signal level in dBm when available. With more than six motors it shows the page number instead.

## Button controls

Use **PRG** (GPIO 0) on the Heltec board. After Matter pairing, a short press advances through the dashboard pages, then the four Quick Control choices, then Diagnostics.

| Gesture | Action |
| --- | --- |
| Press once | Advance to the next page or choice. In setup mode, restart to try Matter mode. |
| Press twice on the dashboard or Diagnostics | Request fresh positions from all motors. |
| Press twice in Quick Control | Run the selected scene for **all motors**: Open, Shade, Close or Stop. |
| Hold until the LED blinks twice (about 2 seconds), then release | Restart in setup mode **without removing Matter pairing**. |
| Hold for 6 seconds (five blinks) | **Remove Matter pairing.** You'll need to pair the bridge again. |

**Shade** closes all coverings and sets tilt to 50% on Venetian blinds. Quick Control and Diagnostics return to the dashboard after 45 seconds of inactivity.

## Firmware updates

| Method | What to use |
| --- | --- |
| First install over USB | [Web installer](https://zales.github.io/iohc-matter/) or `firmware.factory.bin` at address `0x0` |
| Manual update in the setup portal | **Update from Web** or upload `firmware.bin`, **not** the factory image |
| Matter OTA provider | The `.ota` image and matching JSON descriptor from the [release](https://github.com/zales/iohc-matter/releases) |

**Nightly web updates are enabled by default.** The bridge checks the [HTTPS manifest](https://zales.github.io/iohc-matter/manifest.json) once a day between 01:00 and 01:10 (Europe/Prague). The start time varies by up to three minutes. The bridge waits for Wi-Fi, a synchronized clock, idle motors and no active Matter OTA transfer. If the window passes, it skips that day. During a Matter download or while a verified image awaits application, serial commands that would reboot the bridge return `ota_busy`.

The check briefly restarts the bridge in update mode, even if no update is available. For a newer version it writes the image to the inactive slot and verifies its SHA-256 before switching slots. To disable automatic checks, clear the nightly update checkbox in the setup portal. Clearing the manifest URL disables web updates across restarts until you set a URL again.

**Upgrading to v2.2.0 (build 220):** Existing settings and Matter pairings carry over. Motors appear unreachable until their first valid status after a restart. Earlier records default to **Mains** and keep their previous covering type. Rescanning does not overwrite saved profiles or names. If a motor needs battery wake-up, tilt control or reversed awning travel, edit its profile in the setup portal instead of pairing it again.

Older firmware does not understand the new battery, horizontal awning and curtain profiles. If you downgrade to a version older than v2.0.3, you may also need to re-enter Wi-Fi and radio settings.

## Serial console

The optional USB console runs at **115200 baud**. In setup mode, motor list edits apply immediately. In Matter mode, `scan`, `pair`, `add_dev` and `del_dev` save changes for the **next reboot**. Until then, `devs`, Matter endpoints and queued commands use the active list.

`devs` reports `low_power` and `battery` (0 = not reported, 1 = low, 2 = normal, 3 = full).

| Purpose | Commands |
| --- | --- |
| Status and modes | `status`, `devs`, `poll`, `setup`, `matter`, `reboot`, `decommission` |
| Wi-Fi | `wifi <ssid> <pass>`, `wifi_clear` |
| Somfy configuration | `set_key <32hex> [6hex]`, `gen_key`, `extract`, `scan`, `pair` |
| Motor list | `add_dev <6hex> <tilt\|lift\|awning\|horizontal\|curtain> <label>`, `del_dev <6hex>` |
| Web updates | `ota_url <url>`, `ota_url clear`, `auto_ota on`, `auto_ota off`, `ota_update`, `ota_force` |
| Matter OTA | `ota_query` |

## Build from source

Use PlatformIO Core **6.2.0** to match CI. The [`heltec_paper` environment](platformio.ini) pins pioarduino **61.04.00** (Arduino-ESP32 **4.0.0**), RadioLib **8.0.0** and Heltec E-Ink **4.6.0**. The platform selects the matching compiler and flashing tools.

[Dependabot](.github/dependabot.yml) checks GitHub Actions weekly. Check PlatformIO packages separately with `pio pkg outdated -e heltec_paper`.

Run these commands from the repository root:

```bash
# Host C++17 unit tests (macOS / Linux)
clang++ -std=c++17 -Wall -Wextra -Werror -Isrc \
  test/test_core.cpp src/iohc_crypto.cpp src/iohc_frame.cpp -o /tmp/test_iohc && /tmp/test_iohc

# Build without flashing
pio run -e heltec_paper

# Optional: upload to a connected board over USB
pio run -e heltec_paper -t upload
```

The host suite includes a deterministic 120-day simulation with 16 motors, intermittent lost replies and two `millis()` rollovers. It replays anonymized tilt measurements from the [home_io_control capture corpus](https://github.com/laberning/home_io_control/tree/c59b9c2281ab87244f790555fe8a300145e6d16b/tests/corpus/captures) and exercises discovery retries, power profiles, radio startup failures, Matter reachability writes, competing OTA requests and PRG gestures. This tests the portable firmware logic, not physical radio timing, the Matter stack or flash writes.

### Package the installer

After building, read the same version identifiers as CI, package the Web and Matter OTA images, and copy the installer assets:

```bash
FW_VER=$(sed -nE 's/^inline constexpr uint32_t FW_VERSION_NUM = ([0-9]+);$/\1/p' src/firmware_version.h)
SEMVER=$(sed -nE 's/^#define FW_SEMVER "([0-9]+\.[0-9]+\.[0-9]+)"$/\1/p' src/firmware_version.h)
FW_STR="iohc-matter-$SEMVER"
python3 scripts/make_ota_release.py \
  --input .pio/build/heltec_paper/firmware.bin \
  --factory .pio/build/heltec_paper/firmware.factory.bin \
  --version "$FW_VER" --version-string "$FW_STR" \
  --base-url https://zales.github.io/iohc-matter \
  --out-dir dist/site
cp docs/index.html docs/heltec-paper.webp docs/assembly.webp dist/site/
python3 scripts/make_matter_ota.py \
  --input .pio/build/heltec_paper/firmware.bin \
  --version "$FW_VER" --version-string "$FW_STR" \
  --out-dir dist/matter-ota
```

For a new release, update `FW_SEMVER` and increment `FW_VERSION_NUM` in [`src/firmware_version.h`](src/firmware_version.h). The firmware, E-Ink display, portal and release workflow use that header. Pushing a `vX.Y.Z` tag runs the [release workflow](.github/workflows/release.yml), publishes the binaries and Matter OTA files, and deploys `dist/site` to GitHub Pages. A push to `main` builds and tests without deploying.

## How it works

The ESP32-S3FN8 has 8 MB of flash and no PSRAM. To conserve RAM, the WPA2 setup portal and the Matter stack run in separate boot modes. In Matter mode the bridge uses an `Aggregator` with a `BridgedNode` and `WindowCovering` endpoint for each motor. The SX1262 radio runs in its own FreeRTOS task, independent of display initialization. A 30-second watchdog monitors both the main loop and the radio task.

The bridge loads configured motors before initializing the radio. A radio fault does not switch a configured bridge into setup mode. Check `rf_ready` in serial `status` or the 868 MHz indicator in the setup portal. The bridge retries failed radio startup at five-second intervals once the worker is allowed to start. On a runtime radio fault it marks motors unreachable and discards stale movement commands, retaining priority stops.

The command queue accepts a whole scene or rejects it. A 16-motor Shade scene fits behind 16 startup polls. Stop takes priority after the current radio transaction and cancels older queued movements for that motor.

Command acknowledgements are not position reports. After a command, the bridge requests status and schedules further reads using the reported remaining travel time. If that countdown is missing or stalls, the bridge checks again after 3.5 seconds on mains or 8 seconds on battery.

Each motor starts unreachable in Matter until its first valid status. When idle, the bridge checks at most one stale motor every 30 seconds, skipping motors seen or polled in the last three minutes (30 minutes on battery). A missed poll of a previously reachable motor schedules two retries, five seconds apart on mains or after 10 and 20 seconds on battery. Three failed polls, or 75 seconds of motion without a fresh response, clear the cached positions and mark the motor unreachable. A fresh status restores reachability.

| Area | Source |
| --- | --- |
| Boot, Wi-Fi and serial commands | [main.cpp](src/main.cpp), [wifi_station.cpp](src/wifi_station.cpp), [serial_console.cpp](src/serial_console.cpp) |
| Matter endpoints and contact status | [matter_bridge.cpp](src/matter_bridge.cpp), [reachability.h](src/reachability.h) |
| Setup and persistent settings | [setup_portal.cpp](src/setup_portal.cpp), [setup_page.h](src/setup_page.h), [iohc_store.cpp](src/iohc_store.cpp) |
| Display and PRG button | [heltec_matter_ui.cpp](src/heltec_matter_ui.cpp), [prg_button.h](src/prg_button.h) |
| Radio, pairing, scenes and motion recovery | [radio_startup.h](src/radio_startup.h), [radio_driver.cpp](src/radio_driver.cpp), [iohc_rf.cpp](src/iohc_rf.cpp), [pairing_candidates.h](src/pairing_candidates.h), [iohc_jobs.h](src/iohc_jobs.h) |
| Protocol, cryptography and host tests | [iohc_frame.cpp](src/iohc_frame.cpp), [iohc_codec.h](src/iohc_codec.h), [iohc_crypto.cpp](src/iohc_crypto.cpp), [test_core.cpp](test/test_core.cpp) |
| Web and Matter OTA | [http_ota.cpp](src/http_ota.cpp), [matter_ota.cpp](src/matter_ota.cpp), [ota_gate.h](src/ota_gate.h) |
| Release packaging | [make_ota_release.py](scripts/make_ota_release.py), [make_matter_ota.py](scripts/make_matter_ota.py) |
