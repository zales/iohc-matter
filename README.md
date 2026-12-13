# Somfy Matter Bridge

Control up to **16 Somfy io-homecontrol 2W blinds, shades and awnings** from Apple Home or Home Assistant. A Heltec Wireless Paper talks to the motors over 868 MHz radio and presents each one as a separate Matter window covering over Wi-Fi.

**[Install via USB](https://zales.github.io/iohc-matter/)** · [Download firmware](https://github.com/zales/iohc-matter/releases) · [Button controls](#button-controls) · [Build from source](#build-from-source)

![Heltec Wireless Paper bridge in its desktop enclosure with an antenna, alongside an enlarged E-Ink dashboard showing six blinds](docs/bridge-dashboard.webp)

*Enclosure render with the 250 × 122 dashboard drawn by the [firmware](src/heltec_matter_ui.cpp) using sample data. The enlarged view shows the same pixels.*

## What you need

- **Heltec Wireless Paper v1.1, v1.1.1 or v1.2** with an 868 MHz antenna. The firmware detects the 2.13-inch E-Ink panel at boot.
- **Somfy io-homecontrol 2W motors.** Exterior Venetian blinds support lift and tilt. Roller blinds, screens and awnings support lift only.
- **2.4 GHz Wi-Fi** and a Matter controller such as Apple Home or Home Assistant.
- **USB-C data cable** and desktop Chrome, Edge or Brave for installation. No source edits or serial console required.

## Install and pair

1. **Flash the board.** Connect it over USB, open the [web installer](https://zales.github.io/iohc-matter/), choose **Install via USB** and select the board's serial port. Leave it connected until it restarts.
2. **Join the setup network.** Scan the **Wi-Fi QR code** on the E-Ink display with your phone. If the portal doesn't open, visit [192.168.4.1](http://192.168.4.1/) while connected to `SomfyBridge-XXXX`.
3. **Configure the bridge.** Save your home Wi-Fi, configure your Somfy 2W system key and add at least one motor. Name each motor and test its controls in the portal. If any of these three settings is missing, the bridge starts in setup mode again.
4. **Pair once with Matter.** Select **Finish & Start Matter Bridge**. Reconnect your phone to your home Wi-Fi. In Apple Home or Home Assistant, add a Matter device and scan the **new Matter QR code** on the display. The bridge exposes all configured motors together.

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

**Nightly web updates are enabled by default.** The bridge checks the [HTTPS manifest](https://zales.github.io/iohc-matter/manifest.json) once a day between 01:00 and 01:10 (Europe/Prague). The start time varies by up to three minutes. The bridge waits for Wi-Fi, a synchronized clock and idle motors. If the window passes, it skips that day.

The check briefly restarts the bridge in update mode, even if no update is available. For a newer version it writes the image to the inactive slot and verifies its SHA-256 before switching slots. To disable automatic checks, clear the nightly update checkbox in the setup portal. Clearing the manifest URL disables web updates across restarts until you set a URL again.

**Upgrading to v2.0.4:** Existing settings carry over. Since v2.0.3, new Wi-Fi and radio settings are saved as separate profiles in nonvolatile storage. If you downgrade to a version older than v2.0.3, you may need to re-enter those settings.

## Serial console

The optional USB console runs at **115200 baud**. In setup mode, motor list edits apply immediately. In Matter mode, `scan`, `pair`, `add_dev` and `del_dev` save changes for the **next reboot**. Until then, `devs`, Matter endpoints and queued commands use the active list.

| Purpose | Commands |
| --- | --- |
| Status and modes | `status`, `devs`, `poll`, `setup`, `matter`, `reboot`, `decommission` |
| Wi-Fi | `wifi <ssid> <pass>`, `wifi_clear` |
| Somfy configuration | `set_key <32hex> [6hex]`, `gen_key`, `extract`, `scan`, `pair` |
| Motor list | `add_dev <6hex> <tilt\|lift\|awning> <label>`, `del_dev <6hex>` |
| Web updates | `ota_url <url>`, `ota_url clear`, `auto_ota on`, `auto_ota off`, `ota_update`, `ota_force` |
| Matter OTA | `ota_query` |

## Build from source

Use PlatformIO Core **6.2.0** to match CI. The [`heltec_paper` environment](platformio.ini) pins pioarduino **61.04.00** (Arduino-ESP32 **4.0.0**), RadioLib **8.0.0** and Heltec E-Ink **4.6.0**. The platform selects the matching compiler and flashing tools.

[Dependabot](.github/dependabot.yml) checks GitHub Actions weekly. Check PlatformIO packages separately with `pio pkg outdated -e heltec_paper`.

Run these commands from the repository root:

```bash
# Host C++17 unit tests (macOS / Linux)
clang++ -std=c++17 -Wall -Wextra -Werror -Isrc \
  test/test_core.cpp src/iohc_crypto.cpp -o /tmp/test_iohc && /tmp/test_iohc

# Build without flashing
pio run -e heltec_paper

# Optional: upload to a connected board over USB
pio run -e heltec_paper -t upload
```

### Package the installer

After building, package the v2.0.4 binaries and both manifests, then copy the installer assets:

```bash
python3 scripts/make_ota_release.py \
  --input .pio/build/heltec_paper/firmware.bin \
  --factory .pio/build/heltec_paper/firmware.factory.bin \
  --version 204 --version-string iohc-matter-2.0.4 \
  --base-url https://zales.github.io/iohc-matter \
  --out-dir dist/site
cp docs/index.html docs/heltec-paper.webp docs/assembly.webp dist/site/
```

For a new release, update `FW_VERSION_NUM` and `FW_VERSION` in [`src/main.cpp`](src/main.cpp) and the version labels in the setup portal and E-Ink UI. Pushing a `vX.Y.Z` tag runs the [release workflow](.github/workflows/release.yml), publishes the binaries and Matter OTA files, and deploys `dist/site` to GitHub Pages. A push to `main` builds and tests without deploying.

## How it works

The ESP32-S3FN8 has 8 MB of flash and no PSRAM. To conserve RAM, the WPA2 setup portal and the Matter stack run in separate boot modes. In Matter mode the bridge uses an `Aggregator` with a `BridgedNode` and `WindowCovering` endpoint for each motor. The SX1262 radio runs in its own FreeRTOS task, independent of display initialization. A 30-second watchdog monitors both the main loop and the radio task.

The command queue accepts a whole scene or rejects it. A 16-motor Shade scene fits behind 16 startup polls. Stop takes priority after the current radio transaction and cancels older queued movements for that motor. If a moving motor stops reporting, the bridge retries twice at five-second intervals. After three failed follow-ups or 75 seconds without a valid status, it marks the motor unreachable until a fresh status arrives. This lets polling and nightly updates resume.

| Area | Source |
| --- | --- |
| Boot, Wi-Fi, Matter endpoints and scheduler | [main.cpp](src/main.cpp) |
| Setup, E-Ink and persistent settings | [setup_portal.cpp](src/setup_portal.cpp), [heltec_matter_ui.cpp](src/heltec_matter_ui.cpp), [iohc_store.cpp](src/iohc_store.cpp) |
| Radio, scenes and motion recovery | [iohc_rf.cpp](src/iohc_rf.cpp), [iohc_jobs.h](src/iohc_jobs.h) |
| Protocol, cryptography and host tests | [iohc_codec.h](src/iohc_codec.h), [iohc_crypto.cpp](src/iohc_crypto.cpp), [test_core.cpp](test/test_core.cpp) |
| Web and Matter OTA | [http_ota.cpp](src/http_ota.cpp), [matter_ota.cpp](src/matter_ota.cpp) |
| Release packaging | [make_ota_release.py](scripts/make_ota_release.py), [make_matter_ota.py](scripts/make_matter_ota.py) |
