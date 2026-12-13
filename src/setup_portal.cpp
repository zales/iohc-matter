#include "setup_portal.h"
#include <Arduino.h>
#include "firmware_version.h"
#include "setup_page.h"
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <esp_mac.h>
#include <esp_ota_ops.h>
#include <esp_random.h>
#include <esp_task_wdt.h>
#include "board_config.h"
#include "iohc_codec.h"
#include "iohc_store.h"
#include "iohc_rf.h"

namespace setup_portal {

static WebServer *server = nullptr;
static DNSServer *dns = nullptr;
static bool active = false;
static char apSsid[24] = "";
static char apPass[16] = "";
static bool rebootScheduled = false;
static uint32_t rebootAtMs = 0;
static StateChangedCb onStateChanged = nullptr;

// Local .bin upload state (active only during POST /api/ota/upload in Setup Mode)
static const esp_partition_t *webOtaPart = nullptr;
static esp_ota_handle_t webOtaHandle = 0;
static bool webOtaActive = false;
static bool webOtaFailed = false;
static uint32_t webOtaBytes = 0;
static char webOtaErr[48] = "";

static String jsonEscStr(const char *s) {
  char buf[160];
  iohc_codec::jsonEscapeBuf(s, buf, sizeof(buf));
  return String(buf);
}

static void sendPairError(iohc_rf::PairResult result) {
  const char *err = iohc_rf::pairResultCode(result);
  server->send(200, "application/json", String("{\"ok\":false,\"err\":\"") + err + "\"}");
}

static void savePairedMotor(const iohc_rf::DiscoveredDevice &d) {
  if (!iohc_rf::saveDiscoveredDevices(&d, 1)) {
    return sendPairError(iohc_rf::PairResult::SaveFailed);
  }
  iohc_rf::reloadFromStore();
  if (onStateChanged) onStateChanged();
  char hex[8];
  char resp[72];
  snprintf(resp, sizeof(resp), "{\"ok\":true,\"dst\":\"%s\",\"config_warning\":%s}",
           iohc_codec::toHexBuf(d.dst, 3, hex, sizeof(hex)), d.configWarning ? "true" : "false");
  server->send(200, "application/json", resp);
}

static void generateApPassword(char *out, size_t len) {
  // Human-readable alphabet (excludes 0/O, 1/I/l to avoid typos if typed manually)
  static const char ALPHA[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
  constexpr size_t N = sizeof(ALPHA) - 1;
  for (size_t i = 0; i < len; i++) {
    out[i] = ALPHA[esp_random() % N];
  }
  out[len] = '\0';
}

static String buildStateJson() {
  iohc_rf::BlindInfo snap[iohc_rf::MAX_BLINDS];
  uint8_t bCount = iohc_rf::getAllBlindsSnapshot(snap, iohc_rf::MAX_BLINDS);
  iohc_rf::DiscoveredDevice sniff[iohc_rf::MAX_SNIFFED];
  uint8_t sCount = iohc_rf::getSniffedSnapshot(sniff, iohc_rf::MAX_SNIFFED);
  iohc_rf::DiagStats diag = iohc_rf::getDiagStats();

  char hex[8];
  String s;
  s.reserve(1400);
  s += "{\"board\":\""; s += BOARD_NAME;
  s += "\",\"fw\":\""; s += FW_VERSION; s += "\",\"ap_ssid\":\""; s += jsonEscStr(apSsid);
  s += "\",\"has_wifi\":"; s += iohc_store::wifiSsid[0] ? "true" : "false";
  s += ",\"wifi_ssid\":\""; s += jsonEscStr(iohc_store::wifiSsid);
  s += "\",\"ota_url\":\""; s += jsonEscStr(iohc_store::otaManifestUrl);
  s += "\",\"auto_ota\":"; s += iohc_store::autoOtaEnabled ? "true" : "false";
  uint8_t src[3];
  s += ",\"rf_ready\":"; s += iohc_rf::isReady() ? "true" : "false";
  s += ",\"has_key\":"; s += iohc_store::copyRadioProfile(src) ? "true" : "false";
  s += ",\"src\":\""; s += iohc_codec::toHexBuf(src, 3, hex, sizeof(hex));
  s += "\",\"extract_state\":\""; s += iohc_rf::getExtractStateStr();
  s += "\",\"tx\":"; s += String((unsigned long)diag.txCount);
  s += ",\"rx\":"; s += String((unsigned long)diag.rxCount);
  s += ",\"last_rssi\":"; s += String(diag.lastRssi, 1);
  s += ",\"free_heap\":"; s += String((unsigned)ESP.getFreeHeap());
  s += ",\"devices\":[";
  for (uint8_t i = 0; i < bCount; i++) {
    if (i) s += ',';
    const auto &b = snap[i];
    s += "{\"dst\":\""; s += iohc_codec::toHexBuf(b.dst, 3, hex, sizeof(hex));
    s += "\",\"label\":\""; s += jsonEscStr(b.label);
    s += "\",\"shortName\":\""; s += jsonEscStr(b.name);
    s += "\",\"kind\":"; s += String(b.kind);
    s += ",\"low_power\":"; s += b.lowPower ? "true" : "false";
    s += ",\"battery\":"; s += String(b.battery);
    s += ",\"pos\":"; s += String(b.pos);
    s += ",\"tilt\":"; s += String(b.tilt);
    s += ",\"seen\":"; s += b.seen ? "true" : "false";
    s += ",\"moving\":"; s += (b.state == iohc_rf::MotorState::Moving) ? "true" : "false";
    s += ",\"rssi\":"; s += String(b.rssi, 1);
    s += '}';
  }
  s += "],\"sniffed\":[";
  bool firstS = true;
  for (uint8_t i = 0; i < sCount; i++) {
    const auto &d = sniff[i];
    if (iohc_store::findDevice(d.dst) >= 0) continue;
    if (!firstS) s += ',';
    firstS = false;
    s += "{\"dst\":\""; s += iohc_codec::toHexBuf(d.dst, 3, hex, sizeof(hex));
    s += "\",\"rssi\":"; s += String(d.rssi, 1);
    s += ",\"hasTilt\":"; s += d.hasTilt ? "true" : "false";
    s += '}';
  }
  s += "]}";
  return s;
}

static String buildBackupJson() {
  char hex[36];
  String s;
  s.reserve(1024);
  s += "{\n  \"fw\": \""; s += FW_VERSION; s += "\",\n  \"src\": \"";
  uint8_t src[3], key[16];
  bool hasKey = iohc_store::copyRadioProfile(src, key);
  s += iohc_codec::toHexBuf(src, 3, hex, sizeof(hex));
  s += "\",\n  \"system_key\": \"";
  if (hasKey) s += iohc_codec::toHexBuf(key, 16, hex, sizeof(hex));
  s += "\",\n  \"wifi_ssid\": \"";
  s += jsonEscStr(iohc_store::wifiSsid);
  s += "\",\n  \"devices\": [\n";
  for (uint8_t i = 0; i < iohc_store::deviceCount; i++) {
    const auto &e = iohc_store::devices[i];
    if (i) s += ",\n";
    s += "    {\"dst\":\""; s += iohc_codec::toHexBuf(e.dst, 3, hex, sizeof(hex));
    s += "\",\"kind\":"; s += String(static_cast<uint8_t>(e.kind()));
    s += ",\"low_power\":"; s += e.lowPower() ? "true" : "false";
    s += ",\"label\":\""; s += jsonEscStr(e.label);
    s += "\"}";
  }
  s += "\n  ]\n}\n";
  return s;
}

static void handleCaptiveRedirect() {
  server->sendHeader("Location", "http://192.168.4.1/", true);
  server->send(302, "text/plain", "");
}

void setStateChangedCallback(StateChangedCb cb) { onStateChanged = cb; }

bool begin() {
  if (active) return true;

  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
  snprintf(apSsid, sizeof(apSsid), "SomfyBridge-%02X%02X", mac[4], mac[5]);
  generateApPassword(apPass, 8);

  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleep(false);
  WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1), IPAddress(255, 255, 255, 0));
  WiFi.softAP(apSsid, apPass);
  delay(150);

  dns = new DNSServer();
  dns->setErrorReplyCode(DNSReplyCode::NoError);
  dns->start(53, "*", IPAddress(192, 168, 4, 1));

  server = new WebServer(80);
  server->on("/", HTTP_GET, []() {
    server->send_P(200, "text/html; charset=utf-8", INDEX_HTML);
  });
  server->on("/generate_204", HTTP_GET, handleCaptiveRedirect);
  server->on("/hotspot-detect.html", HTTP_GET, handleCaptiveRedirect);
  server->on("/connecttest.txt", HTTP_GET, handleCaptiveRedirect);
  server->on("/fwlink", HTTP_GET, handleCaptiveRedirect);

  server->on("/api/state", HTTP_GET, []() {
    server->send(200, "application/json", buildStateJson());
  });

  server->on("/api/backup", HTTP_GET, []() {
    server->sendHeader("Content-Disposition", "attachment; filename=\"somfy-bridge-backup.json\"");
    server->send(200, "application/json", buildBackupJson());
  });

  server->on("/api/wifi_scan", HTTP_GET, []() {
    int n = WiFi.scanNetworks(false, false);
    String out = "[";
    bool first = true;
    for (int i = 0; i < n; i++) {
      String ss = WiFi.SSID(i);
      if (!ss.length()) continue;
      bool dup = false;
      for (int j = 0; j < i; j++) {
        if (WiFi.SSID(j) == ss) { dup = true; break; }
      }
      if (dup) continue;
      if (!first) out += ',';
      first = false;
      out += "{\"ssid\":\""; out += jsonEscStr(ss.c_str());
      out += "\",\"rssi\":"; out += String(WiFi.RSSI(i));
      out += ",\"enc\":"; out += String((int)WiFi.encryptionType(i));
      out += '}';
    }
    out += "]";
    WiFi.scanDelete();
    server->send(200, "application/json", out);
  });

  server->on("/api/wifi", HTTP_POST, []() {
    String ssid = server->arg("ssid");
    String pass = server->arg("pass");
    bool ok = iohc_store::saveWifi(ssid.c_str(), pass.c_str());
    if (ok && onStateChanged) onStateChanged();
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/key/extract", HTTP_POST, []() {
    String act = server->arg("action");
    if (act == "stop") iohc_rf::disarmKeyExtract();
    else if (!iohc_rf::armKeyExtract(120000UL)) {
      server->send(200, "application/json", "{\"ok\":false,\"err\":\"rf_unavailable\"}");
      return;
    }
    if (onStateChanged) onStateChanged();
    server->send(200, "application/json", "{\"ok\":true}");
  });

  server->on("/api/key/generate", HTTP_POST, []() {
    if (!iohc_rf::generateRandomKeyAndSrc()) {
      server->send(200, "application/json", "{\"ok\":false,\"err\":\"nvs_write_failed\"}");
      return;
    }
    if (onStateChanged) onStateChanged();
    char hex[8];
    char resp[48];
    uint8_t src[3];
    iohc_store::copyRadioProfile(src);
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"src\":\"%s\"}",
             iohc_codec::toHexBuf(src, 3, hex, sizeof(hex)));
    server->send(200, "application/json", resp);
  });

  server->on("/api/key/set", HTTP_POST, []() {
    String k = server->arg("key");
    String s = server->arg("src");
    k.trim(); s.trim();
    bool ok = iohc_rf::setKeyHex(k.c_str(), s.length() ? s.c_str() : nullptr);
    if (ok && onStateChanged) onStateChanged();
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/scan_paired", HTTP_POST, []() {
    iohc_rf::DiscoveredDevice found[iohc_store::MAX_DEVICES];
    uint8_t n = 0;
    auto result = iohc_rf::scanPairedDevices(found, iohc_store::MAX_DEVICES, n);
    if (result != iohc_rf::PairResult::Ok) return sendPairError(result);
    bool ok = iohc_rf::saveDiscoveredDevices(found, n);
    iohc_rf::reloadFromStore();
    if (onStateChanged) onStateChanged();
    if (!ok) return sendPairError(iohc_rf::PairResult::SaveFailed);
    if (n && !iohc_rf::enqueueSceneAll("poll")) return sendPairError(iohc_rf::PairResult::Unavailable);
    char resp[40];
    snprintf(resp, sizeof(resp), "{\"ok\":%s,\"count\":%u}", ok ? "true" : "false", (unsigned)n);
    server->send(200, "application/json", resp);
  });

  server->on("/api/pair_new", HTTP_POST, []() {
    iohc_rf::DiscoveredDevice d{};
    auto result = iohc_rf::pairNewDevice(d);
    if (result != iohc_rf::PairResult::Ok) return sendPairError(result);
    savePairedMotor(d);
  });

  server->on("/api/motors/discover", HTTP_POST, []() {
    iohc_rf::DiscoveredDevice found[iohc_rf::MAX_BLINDS];
    uint8_t count = 0;
    auto result = iohc_rf::scanCandidates(found, count);
    if (result != iohc_rf::PairResult::Ok) return sendPairError(result);
    String response = "{\"ok\":true,\"motors\":[";
    for (uint8_t i = 0; i < count; ++i) {
      const auto &d = found[i];
      char hex[8], entry[80];
      snprintf(entry, sizeof(entry), "%s{\"dst\":\"%s\",\"type\":%u,\"rssi\":%.0f,\"low_power\":%s}",
               i ? "," : "", iohc_codec::toHexBuf(d.dst, 3, hex, sizeof(hex)), d.devType, d.rssi,
               d.lowPower ? "true" : "false");
      response += entry;
    }
    response += "]}";
    server->send(200, "application/json", response);
  });

  server->on("/api/motors/pair", HTTP_POST, []() {
    String id = server->arg("dst");
    uint8_t dst[3];
    if (id.length() != 6 || !iohc_codec::parseHex(id.c_str(), dst, 3))
      return sendPairError(iohc_rf::PairResult::Stale);
    iohc_rf::DiscoveredDevice d{};
    auto result = iohc_rf::pairCandidate(dst, d);
    if (result != iohc_rf::PairResult::Ok) return sendPairError(result);
    savePairedMotor(d);
  });

  server->on("/api/dev/save", HTTP_POST, []() {
    String dstHex = server->arg("dst");
    String lbl = server->arg("label");
    String kind = server->arg("kind");
    String power = server->arg("low_power");
    dstHex.trim(); lbl.trim();
    uint8_t dst[3];
    if (!iohc_codec::parseHex(dstHex.c_str(), dst, 3) ||
        kind.length() != 1 || kind[0] < '0' || kind[0] > '4' ||
        (server->hasArg("low_power") && power != "0" && power != "1")) {
      server->send(200, "application/json", "{\"ok\":false}");
      return;
    }
    int idx = iohc_store::findDevice(dst);
    bool lowPower = server->hasArg("low_power") ? power == "1" : idx >= 0 && iohc_store::devices[idx].lowPower();
    bool ok = iohc_store::upsertDevice(dst, lbl.c_str(), static_cast<iohc_store::CoverKind>(kind[0] - '0'), lowPower);
    iohc_rf::reloadFromStore();
    if (ok && onStateChanged) onStateChanged();
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/dev/delete", HTTP_POST, []() {
    String dstHex = server->arg("dst");
    dstHex.trim();
    uint8_t dst[3];
    bool ok = iohc_codec::parseHex(dstHex.c_str(), dst, 3) && iohc_store::removeDevice(dst);
    iohc_rf::reloadFromStore();
    if (ok && onStateChanged) onStateChanged();
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/dev/test", HTTP_POST, []() {
    String dstHex = server->arg("dst");
    String cmd = server->arg("cmd");
    dstHex.trim(); cmd.trim();
    uint8_t dst[3];
    bool ok = iohc_codec::parseHex(dstHex.c_str(), dst, 3) &&
              iohc_rf::testCommandByDst(dst, cmd.c_str());
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/dev/pos", HTTP_POST, []() {
    String dstHex = server->arg("dst");
    int pos = server->arg("pos").toInt();
    dstHex.trim();
    uint8_t dst[3];
    bool ok = iohc_codec::parseHex(dstHex.c_str(), dst, 3) &&
              iohc_rf::testPosByDst(dst, constrain(pos, 0, 100));
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/dev/tilt", HTTP_POST, []() {
    String dstHex = server->arg("dst");
    int tilt = server->arg("tilt").toInt();
    dstHex.trim();
    uint8_t dst[3];
    bool ok = iohc_codec::parseHex(dstHex.c_str(), dst, 3) &&
              iohc_rf::testTiltByDst(dst, constrain(tilt, 0, 100));
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/all", HTTP_POST, []() {
    String cmd = server->arg("cmd");
    cmd.trim();
    bool ok = iohc_rf::enqueueSceneAll(cmd.c_str());
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/ota/url", HTTP_POST, []() {
    String url = server->arg("url");
    url.trim();
    bool ok = iohc_store::saveOtaUrl(url.c_str());
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/ota/auto", HTTP_POST, []() {
    String en = server->arg("enabled");
    bool ok = iohc_store::saveAutoOta(en == "1" || en == "true");
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/ota/online", HTTP_POST, []() {
    if (!iohc_store::wifiSsid[0] || !iohc_store::otaManifestUrl[0]) {
      server->send(200, "application/json", "{\"ok\":false}");
      return;
    }
    if (!iohc_store::setForceSetup(false) || !iohc_store::setForceOta(true, false)) {
      server->send(200, "application/json", "{\"ok\":false,\"err\":\"nvs_write_failed\"}");
      return;
    }
    rebootScheduled = true;
    rebootAtMs = millis() + 500UL;
    server->send(200, "application/json", "{\"ok\":true}");
  });

  server->on(
      "/api/ota/upload", HTTP_POST,
      []() {
        bool ok = !webOtaFailed && webOtaBytes >= 65536UL;
        if (ok) {
          rebootScheduled = true;
          rebootAtMs = millis() + 600UL;
          server->send(200, "application/json", "{\"ok\":true}");
        } else {
          char resp[96];
          snprintf(resp, sizeof(resp), "{\"ok\":false,\"err\":\"%s\"}",
                   webOtaErr[0] ? webOtaErr : "upload_failed");
          server->send(200, "application/json", resp);
        }
      },
      []() {
        HTTPUpload &up = server->upload();
        if (esp_task_wdt_status(nullptr) == ESP_OK) esp_task_wdt_reset();
        if (up.status == UPLOAD_FILE_START) {
          webOtaActive = false;
          webOtaFailed = false;
          webOtaBytes = 0;
          webOtaErr[0] = '\0';
          webOtaPart = esp_ota_get_next_update_partition(nullptr);
          if (!webOtaPart) {
            webOtaFailed = true;
            snprintf(webOtaErr, sizeof(webOtaErr), "no_ota_partition");
            return;
          }
          esp_err_t err = esp_ota_begin(webOtaPart, OTA_WITH_SEQUENTIAL_WRITES, &webOtaHandle);
          if (err != ESP_OK) {
            webOtaFailed = true;
            snprintf(webOtaErr, sizeof(webOtaErr), "ota_begin_0x%x", (unsigned)err);
            return;
          }
          webOtaActive = true;
          Serial.printf("[WEB OTA] Upload started -> '%s'\n", webOtaPart->label);
        } else if (up.status == UPLOAD_FILE_WRITE) {
          if (!webOtaActive || webOtaFailed) return;
          if (webOtaBytes == 0 && up.currentSize > 0 && up.buf[0] != 0xE9) {
            webOtaFailed = true;
            snprintf(webOtaErr, sizeof(webOtaErr), "invalid_esp32_bin");
            esp_ota_abort(webOtaHandle);
            webOtaActive = false;
            return;
          }
          esp_err_t err = esp_ota_write(webOtaHandle, up.buf, up.currentSize);
          if (err != ESP_OK) {
            webOtaFailed = true;
            snprintf(webOtaErr, sizeof(webOtaErr), "ota_write_0x%x", (unsigned)err);
            esp_ota_abort(webOtaHandle);
            webOtaActive = false;
            return;
          }
          webOtaBytes += up.currentSize;
        } else if (up.status == UPLOAD_FILE_END) {
          if (!webOtaActive || webOtaFailed) return;
          esp_err_t eerr = esp_ota_end(webOtaHandle);
          webOtaActive = false;
          if (eerr != ESP_OK) {
            webOtaFailed = true;
            snprintf(webOtaErr, sizeof(webOtaErr), "ota_end_0x%x", (unsigned)eerr);
            return;
          }
          if (!iohc_store::setForceSetup(false)) {
            webOtaFailed = true;
            snprintf(webOtaErr, sizeof(webOtaErr), "nvs_write_failed");
            return;
          }
          esp_err_t serr = esp_ota_set_boot_partition(webOtaPart);
          if (serr != ESP_OK) {
            webOtaFailed = true;
            snprintf(webOtaErr, sizeof(webOtaErr), "set_boot_0x%x", (unsigned)serr);
            return;
          }
          Serial.printf("[WEB OTA] Flashed %lu B OK -> rebooting!\n", (unsigned long)webOtaBytes);
        } else if (up.status == UPLOAD_FILE_ABORTED) {
          if (webOtaActive) {
            esp_ota_abort(webOtaHandle);
            webOtaActive = false;
          }
          webOtaFailed = true;
          snprintf(webOtaErr, sizeof(webOtaErr), "aborted");
        }
      });

  server->on("/api/finish", HTTP_POST, []() {
    if (!iohc_store::setForceSetup(false)) {
      server->send(200, "application/json", "{\"ok\":false,\"err\":\"nvs_write_failed\"}");
      return;
    }
    rebootScheduled = true;
    rebootAtMs = millis() + 500UL;
    server->send(200, "application/json", "{\"ok\":true}");
  });

  server->onNotFound(handleCaptiveRedirect);
  server->begin();
  active = true;
  Serial.printf("[SETUP] WPA2 Captive Portal AP '%s' (pass=%s) at http://192.168.4.1/\n", apSsid, apPass);
  return true;
}

bool isActive() { return active; }

void getApSsid(char *out, size_t outSize) {
  if (!out || outSize == 0) return;
  snprintf(out, outSize, "%s", apSsid);
}

void getApPass(char *out, size_t outSize) {
  if (!out || outSize == 0) return;
  snprintf(out, outSize, "%s", apPass);
}

void getWifiQrPayload(char *out, size_t outSize) {
  if (!out || outSize == 0) return;
  snprintf(out, outSize, "WIFI:T:WPA;S:%s;P:%s;;", apSsid, apPass);
}

void loop() {
  if (!active) return;
  if (dns) dns->processNextRequest();
  if (server) server->handleClient();
  if (rebootScheduled && (int32_t)(millis() - rebootAtMs) >= 0) {
    ESP.restart();
  }
}

}  // namespace setup_portal
