# iohc-matter (v2.0) — Matter Bridge pro Somfy io-homecontrol 2W (Heltec Wireless Paper)

Nativní Matter-over-Wi-Fi Bridge pro **Heltec Wireless Paper v1.1 / v1.1.1 / v1.2** (ESP32-S3FN8 + SX1262 + 2.13" E-Ink), který vystaví až **16 zařízení Somfy io-homecontrol 2W** (venkovní žaluzie s náklonem, rolety, screeny, markýzy) jako **nativní Matter Bridge** (`Aggregator` + dynamické `BridgedNode` + `WindowCovering`) — **bez editace zdrojového kódu a bez USB konzole**.

## Instalace jedním klikem z prohlížeče (USB Web Flasher)
👉 **[https://zales.github.io/iohc-matter/](https://zales.github.io/iohc-matter/)** (Google Chrome / Edge / Brave — připoj Heltec USB-C kabelem a klikni na *Nahrát firmware přes USB*).

Firmware má přednastavený veřejný HTTPS OTA manifest (`https://zales.github.io/iohc-matter/manifest.json`) a automatickou noční kontrolu v **01:00**.

## Architektura
- **Dvoufázový boot pro ESP32-S3 bez PSRAM:**
  - **Setup mód:** WPA2-PSK Captive Portal AP (`SomfyBridge-XXXX` s náhodným 8znakovým heslem v QR kódu na displeji) + webový průvodce. Matter neběží → ~200 KB volné RAM.
  - **Matter Bridge mód:** Captive Portal ani web server se nespouští (0 B RAM), BLE RAM se uvolní ihned po startu, `WIFI_PS_NONE` pro nízkou latenci.
- **Vyhrazený FreeRTOS RF task (`iohc_rf`):** 868 MHz retransmise a polly nikdy neblokují tlačítko `PRG`, displej ani sériovou konzoli; přístup k SX1262 a stavovým snímkům je chráněn mutexem a spinlockem.
- **Hardwarový Task Watchdog (30 s TWDT):** hlídá jak `loopTask`, tak `iohc_rf`.
- **Nulová alokace `String` v hlavní smyčce:** stabilní paměť bez fragmentace heapu.
- **Autodetekce E-Ink panelu:** `LCMEN2R13EFC1` (v1.1) vs. `E0213A367` (v1.1.1/v1.2) se detekuje automaticky při startu.

## Struktura zdrojových kódů
- `src/iohc_codec.h` — čisté přenositelné pomocné funkce bez Arduino závislostí (UTF-8, hex, JSON escape, Somfy `0x04`/`0x71` parser).
- `src/iohc_crypto.{h,cpp}` — CRC-16 (`0x8408`), UART air kodek, AES-128 2W HMAC / Key Transfer + boot self-test.
- `src/iohc_store.{h,cpp}` — NVS persistence (Wi-Fi, 2W klíč, seznam motorů).
- `src/iohc_rf.{h,cpp}` — SX1262 868 MHz engine, FreeRTOS task, fronta příkazů, pasivní sniffer a záchranný periodický poll.
- `src/setup_portal.{h,cpp}` — WPA2 Captive Portal + mobilní webový průvodce.
- `src/heltec_matter_ui.{h,cpp}` — 2.13" E-Ink rozhraní, E-Ink OTA progress bar a gesta tlačítka `PRG`.
- `src/http_ota.{h,cpp}` — veřejné HTTP/HTTPS OTA aktualizace v lehkém OTA boot módu (~220 KB volné RAM, Mozilla CA bundle, GitHub Releases 302 redirecty, SHA-256 validace, automatický bootloader rollback).
- `src/matter_ota.{h,cpp}` — nativní Matter OTA Software Update Requestor (`0x002A` / `0x0029`, BDX, SHA-256 validace).
- `src/main.cpp` — Matter Aggregator/BridgedNode integrace, Wi-Fi STA s backoffem, sériová konzole.
- `scripts/make_ota_release.py` — vygeneruje `firmware.bin` + `manifest.json` pro veřejné HTTP/HTTPS OTA (GitHub Releases / vlastní web).
- `scripts/make_matter_ota.py` — zabalení `firmware.bin` do standardního Matter `.ota` obrazu + `.json` metadat pro lokální HA Matter Server.
- `test/test_core.cpp` — hostitelské C++17 unit testy protokolu, kryptografie, kodeku a OTA manifestu.

## Kompilace, testy a nahrání

```bash
# Hostitelské unit testy (macOS / Linux)
clang++ -std=c++17 -Wall -Wextra -Werror -Iiohc-matter/src \
  iohc-matter/test/test_core.cpp iohc-matter/src/iohc_crypto.cpp -o /tmp/test_iohc && /tmp/test_iohc

# Kompilace a nahrání přes USB
pio run -d iohc-matter -t upload

# Vytvoření veřejného HTTP/HTTPS OTA release balíčku (GitHub Releases / vlastní server)
python3 iohc-matter/scripts/make_ota_release.py \
  --input iohc-matter/.pio/build/heltec_paper/firmware.bin \
  --version 201 --version-string iohc-matter-2.0.1 \
  --base-url https://github.com/OWNER/REPO/releases/download/v2.0.1 \
  --out-dir iohc-matter/dist/release
```

## Veřejné HTTP/HTTPS OTA aktualizace (pro všechny uživatele)
1. V `platformio.ini` můžeš napevno nastavit výchozí URL pro všechny uživatele flagem:
   `-DDEFAULT_OTA_MANIFEST_URL=\"https://github.com/OWNER/REPO/releases/latest/download/manifest.json\"`
   (nebo ji uživatel zadá v Setup Portálu / sériovým příkazem `ota_url <url>`).
2. Při vydání nové verze zvyš `FW_VERSION_NUM` a `FW_VERSION` v `src/main.cpp`, přelož `pio run -d iohc-matter`, zabal release skriptem `scripts/make_ota_release.py` a nahraj `firmware.bin` + `manifest.json` do GitHub Release.
3. **Automatická noční aktualizace v 01:00 (Europe/Prague přes SNTP):** pokud je nastavena `ota_url` a zapnuto `auto_ota` (výchozí: zapnuto), Heltec se každý den mezi `01:00` a `01:03` (s náhodným jitterem podle MAC a pojistkou `last_ota_day` v NVS proti smyčce, a jen pokud žádná žaluzie zrovna nejede) restartuje do lehkého OTA módu (~220 KB volné RAM), zkontroluje `manifest.json` a při novější verzi stáhne `firmware.bin` přes HTTPS, ověří **SHA-256**, zapíše do druhého OTA slotu a restartuje se zpět do Matter módu. Aktualizaci lze spustit i ručně v Setup Portálu (**Aktualizovat z webu** nebo nahráním lokálního `.bin`) či přes USB (`ota_update`).

## Ovládání tlačítkem `PRG` (GPIO 0)
- **1× krátký stisk:** přepíná obrazovky (`Přehled` → výběr dlaždic v `Rychlém ovládání` → `Diagnostika & Stav` → zpět na `Přehled`; po 45 s se vrátí na přehled).
- **2× rychlý stisk:** na `Přehledu`/`Diagnostice` načte stav všech žaluzií; v `Rychlém ovládání` spustí vybranou scénu.
- **Stisk 2 s (LED 2× blikne):** přepne do **Setup módu** (WPA2 Captive Portal — bez ztráty Matter spárování).
- **Stisk 6 s (LED 5× blikne):** zruší Matter spárování (`Matter.decommission()`).

## Sériová konzole (115200 baud)
`status`, `setup`, `matter`, `wifi <ssid> <pass>`, `wifi_clear`, `set_key <32hex> [6hex]`, `gen_key`, `extract`, `scan`, `pair`, `devs`, `add_dev <6hex> <tilt|lift|awning> <label>`, `del_dev <6hex>`, `poll`, `ota_url <url|clear>`, `auto_ota <on|off>`, `ota_update`, `ota_force`, `ota_query`, `decommission`, `reboot`.
