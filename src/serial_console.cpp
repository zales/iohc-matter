#include "serial_console.h"
#include "application.h"
#include "firmware_version.h"
#include "matter_bridge.h"
#include "wifi_station.h"
#include <Arduino.h>
#include <esp_wifi.h>
#include <esp_heap_caps.h>
#include <time.h>
#include <string.h>
#include <stdio.h>
#include "board_config.h"
#include "iohc_codec.h"
#include "iohc_store.h"
#include "iohc_rf.h"
#include "setup_portal.h"
#include "heltec_matter_ui.h"
#include "matter_ota.h"
#include "ota_gate.h"

void printStatus() {
  char cachedManualCode[24], cachedQrPayload[64];
  matterGetManualCode(cachedManualCode, sizeof(cachedManualCode));
  matterGetQrPayload(cachedQrPayload, sizeof(cachedQrPayload));
  char srcHex[8], ip[20], escSsid[80], escOta[192], timeStr[24];
  uint8_t src[3];
  bool hasKey = iohc_store::copyRadioProfile(src);
  iohc_codec::toHexBuf(src, 3, srcHex, sizeof(srcHex));
  matterGetIpStr(ip, sizeof(ip));
  iohc_codec::jsonEscapeBuf(iohc_store::wifiSsid, escSsid, sizeof(escSsid));
  iohc_codec::jsonEscapeBuf(iohc_store::otaManifestUrl, escOta, sizeof(escOta));
  struct tm ti{};
  if (getLocalTimeValid(ti)) {
    snprintf(timeStr, sizeof(timeStr), "%04d-%02d-%02d %02d:%02d:%02d",
             ti.tm_year + 1900, ti.tm_mon + 1, ti.tm_mday, ti.tm_hour, ti.tm_min, ti.tm_sec);
  } else {
    timeStr[0] = '\0';
  }

  Serial.printf("{\"fw\":\"%s\",\"fw_ver\":%lu,\"board\":\"%s\",\"panel\":\"%s\",\"mode\":\"%s\",\"has_key\":%s,\"src\":\"%s\",\"devs\":%u,"
                "\"matter_started\":%s,\"commissioned\":%s,\"connected\":%s,\"fabrics\":%u,\"ip\":\"%s\"",
                FW_VERSION, (unsigned long)FW_VERSION_NUM, BOARD_NAME, heltec_ui::getPanelName(),
                appIsSetupMode() ? "setup" : "matter",
                hasKey ? "true" : "false",
                srcHex, iohc_rf::getBlindCount(),
                matterIsStackStarted() ? "true" : "false",
                matterIsCommissioned() ? "true" : "false",
                matterIsConnected() ? "true" : "false",
                (unsigned)matterGetFabricCount(),
                appIsSetupMode() ? "192.168.4.1" : ip);
  Serial.printf(",\"manual_code\":\"%s\",\"qr_payload\":\"%s\",\"ota_url\":\"%s\",\"auto_ota\":%s,\"last_ota_day\":%lu,\"time\":\"%s\",\"free_heap\":%u,\"max_block\":%u",
                cachedManualCode, cachedQrPayload, escOta,
                iohc_store::autoOtaEnabled ? "true" : "false",
                (unsigned long)iohc_store::lastOtaCheckDay,
                timeStr,
                (unsigned)ESP.getFreeHeap(),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  if (appIsSetupMode()) {
    char ap[24], pass[16], escAp[48];
    setup_portal::getApSsid(ap, sizeof(ap));
    setup_portal::getApPass(pass, sizeof(pass));
    iohc_codec::jsonEscapeBuf(ap, escAp, sizeof(escAp));
    Serial.printf(",\"ap_ssid\":\"%s\",\"ap_pass\":\"%s\",\"extract\":\"%s\"",
                  escAp, pass, iohc_rf::getExtractStateStr());
  }
  wifi_ap_record_t apInfo{};
  int wifiRssi = (wifiIsConnected() && esp_wifi_sta_get_ap_info(&apInfo) == ESP_OK) ? (int)apInfo.rssi : 0;
  Serial.printf(",\"rf_ready\":%s,\"epd\":%s,\"wifi_ssid\":\"%s\",\"wifi_ok\":%s,\"wifi_rssi\":%d}\n",
                iohc_rf::isReady() ? "true" : "false",
                heltec_ui::isReady() ? "true" : "false",
                escSsid, wifiIsConnected() ? "true" : "false", wifiRssi);
}

static void printDevices() {
  iohc_rf::BlindInfo snap[iohc_rf::MAX_BLINDS];
  uint8_t bCount = iohc_rf::getAllBlindsSnapshot(snap, iohc_rf::MAX_BLINDS);
  char hex[8], escLbl[80];
  Serial.print("{\"devs\":[");
  for (uint8_t i = 0; i < bCount; i++) {
    if (i) Serial.print(',');
    const auto &b = snap[i];
    iohc_codec::toHexBuf(b.dst, 3, hex, sizeof(hex));
    iohc_codec::jsonEscapeBuf(b.label, escLbl, sizeof(escLbl));
    Serial.printf("{\"idx\":%u,\"dst\":\"%s\",\"kind\":%u,\"label\":\"%s\",\"pos\":%d,\"tilt\":%d,"
                  "\"low_power\":%s,\"battery\":%u}",
                  i, hex, b.kind, escLbl, b.pos, b.tilt, b.lowPower ? "true" : "false", b.battery);
  }
  Serial.println("]}");
}

static char *trimInPlace(char *s) {
  while (*s == ' ' || *s == '\t') s++;
  size_t len = strlen(s);
  while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t')) s[--len] = '\0';
  return s;
}

static void refreshConfiguredDevices() {
  // Running Matter endpoints and queued jobs must retain their boot-time indices.
  if (appIsSetupMode()) iohc_rf::reloadFromStore();
  heltec_ui::markDirty(true, false);
}

static void handleSerialLine(char *rawLine) {
  char *line = trimInPlace(rawLine);
  if (!line[0]) return;

  if (strcmp(line, "status") == 0 || strcmp(line, "ping") == 0) { printStatus(); return; }
  if (strcmp(line, "devs") == 0) { printDevices(); return; }
  if (strcmp(line, "setup") == 0) { appRequestSetupMode(); return; }
  if (strcmp(line, "matter") == 0) { appRequestMatterMode(); return; }
  if (strcmp(line, "reboot") == 0) {
    if (!appReserveRestart()) return;
    Serial.println("{\"ok\":true,\"cmd\":\"reboot\"}");
    delay(150);
    ESP.restart();
    return;
  }
  if (strcmp(line, "poll") == 0) {
    uint8_t cnt = iohc_rf::getBlindCount();
    bool ok = iohc_rf::enqueueSceneAll("poll");
    Serial.printf("{\"ok\":%s,\"cmd\":\"poll_all\",\"count\":%u}\n", ok ? "true" : "false", ok ? cnt : 0);
    return;
  }
  if (strcmp(line, "ota_query") == 0) {
    bool ok = matter_ota::triggerImmediateQuery();
    Serial.printf("{\"ok\":%s,\"cmd\":\"ota_query\",\"fw_ver\":%lu}\n",
                  ok ? "true" : "false", (unsigned long)FW_VERSION_NUM);
    return;
  }
  if (strncmp(line, "ota_url ", 8) == 0) {
    char *url = trimInPlace(line + 8);
    if (strcmp(url, "clear") == 0) url = (char *)"";
    bool ok = iohc_store::saveOtaUrl(url);
    char escUrl[192];
    iohc_codec::jsonEscapeBuf(iohc_store::otaManifestUrl, escUrl, sizeof(escUrl));
    Serial.printf("{\"ok\":%s,\"cmd\":\"ota_url\",\"url\":\"%s\"}\n", ok ? "true" : "false", escUrl);
    return;
  }
  if (strncmp(line, "auto_ota ", 9) == 0) {
    char *v = trimInPlace(line + 9);
    bool en = (strcmp(v, "1") == 0 || strcmp(v, "on") == 0 || strcmp(v, "true") == 0);
    bool ok = iohc_store::saveAutoOta(en);
    Serial.printf("{\"ok\":%s,\"cmd\":\"auto_ota\",\"enabled\":%s}\n",
                  ok ? "true" : "false", iohc_store::autoOtaEnabled ? "true" : "false");
    return;
  }
  if (strcmp(line, "ota_update") == 0 || strcmp(line, "ota_force") == 0) {
    if (!wifiHasCredentials() || !iohc_store::otaManifestUrl[0]) {
      Serial.println("{\"ok\":false,\"err\":\"missing_wifi_or_ota_url\"}");
      return;
    }
    bool force = (strcmp(line, "ota_force") == 0);
    if (!appReserveRestart()) return;
    if (!iohc_store::setForceOta(true, force)) {
      otaGate.release(OtaGate::Owner::Restart);
      Serial.println("{\"ok\":false,\"err\":\"nvs_write_failed\"}");
      return;
    }
    Serial.printf("{\"ok\":true,\"cmd\":\"%s\",\"rebooting\":true}\n", line);
    delay(200);
    ESP.restart();
    return;
  }
  if (strcmp(line, "decommission") == 0) {
    matterRequestDecommission();
    Serial.println("{\"ok\":true,\"cmd\":\"decommission\"}");
    return;
  }
  if (strcmp(line, "gen_key") == 0) {
    if (!iohc_rf::generateRandomKeyAndSrc()) {
      Serial.println("{\"ok\":false,\"err\":\"nvs_write_failed\"}");
      return;
    }
    char srcHex[8];
    uint8_t src[3];
    iohc_store::copyRadioProfile(src);
    iohc_codec::toHexBuf(src, 3, srcHex, sizeof(srcHex));
    Serial.printf("{\"ok\":true,\"cmd\":\"gen_key\",\"src\":\"%s\"}\n", srcHex);
    heltec_ui::markDirty(true, false);
    return;
  }
  if (strcmp(line, "extract") == 0) {
    if (!iohc_rf::armKeyExtract(120000UL)) {
      Serial.println("{\"ok\":false,\"err\":\"rf_unavailable\"}");
      return;
    }
    Serial.println("{\"ok\":true,\"cmd\":\"extract\",\"window_s\":120}");
    heltec_ui::markDirty(true, false);
    return;
  }
  if (strcmp(line, "scan") == 0) {
    if (!iohc_rf::hasKey()) {
      Serial.println("{\"ok\":false,\"err\":\"no_system_key\"}");
      return;
    }
    iohc_rf::DiscoveredDevice found[iohc_store::MAX_DEVICES];
    uint8_t n = 0;
    auto result = iohc_rf::scanPairedDevices(found, iohc_store::MAX_DEVICES, n);
    if (result == iohc_rf::PairResult::Ok && !iohc_rf::saveDiscoveredDevices(found, n))
      result = iohc_rf::PairResult::SaveFailed;
    refreshConfiguredDevices();
    Serial.printf("{\"ok\":%s,\"cmd\":\"scan\",\"found\":%u,\"total\":%u,\"reboot_required\":%s",
                  result == iohc_rf::PairResult::Ok ? "true" : "false", n, iohc_store::deviceCount,
                  (!appIsSetupMode() && n > 0) ? "true" : "false");
    if (result != iohc_rf::PairResult::Ok) Serial.printf(",\"err\":\"%s\"", iohc_rf::pairResultCode(result));
    Serial.println("}");
    return;
  }
  if (strcmp(line, "pair") == 0) {
    if (!iohc_rf::hasKey()) {
      Serial.println("{\"ok\":false,\"err\":\"no_system_key\"}");
      return;
    }
    iohc_rf::DiscoveredDevice d{};
    auto result = iohc_rf::pairNewDevice(d);
    if (result == iohc_rf::PairResult::Ok && !iohc_rf::saveDiscoveredDevices(&d, 1))
      result = iohc_rf::PairResult::SaveFailed;
    if (result == iohc_rf::PairResult::Ok) {
      refreshConfiguredDevices();
      char hex[8];
      iohc_codec::toHexBuf(d.dst, 3, hex, sizeof(hex));
      Serial.printf("{\"ok\":true,\"cmd\":\"pair\",\"dst\":\"%s\",\"config_warning\":%s,\"reboot_required\":%s}\n",
                    hex, d.configWarning ? "true" : "false", !appIsSetupMode() ? "true" : "false");
    } else {
      Serial.printf("{\"ok\":false,\"cmd\":\"pair\",\"err\":\"%s\"}\n", iohc_rf::pairResultCode(result));
    }
    return;
  }
  if (strncmp(line, "set_key ", 8) == 0) {
    char *rest = trimInPlace(line + 8);
    char *sp = strchr(rest, ' ');
    const char *sHex = nullptr;
    if (sp) {
      *sp = '\0';
      sHex = trimInPlace(sp + 1);
      if (!sHex[0]) sHex = nullptr;
    }
    bool ok = iohc_rf::setKeyHex(rest, sHex);
    Serial.printf("{\"ok\":%s,\"cmd\":\"set_key\",\"has_key\":%s}\n",
                  ok ? "true" : "false", iohc_rf::hasKey() ? "true" : "false");
    if (ok) heltec_ui::markDirty(true, false);
    return;
  }
  if (strncmp(line, "add_dev ", 8) == 0) {
    char *rest = trimInPlace(line + 8);
    char *sp1 = strchr(rest, ' ');
    if (!sp1 || (sp1 - rest) != 6) {
      Serial.println("{\"ok\":false,\"err\":\"usage: add_dev <6hex> <tilt|lift|awning|horizontal|curtain> <label>\"}");
      return;
    }
    *sp1 = '\0';
    const char *dstHex = rest;
    char *afterDst = trimInPlace(sp1 + 1);
    char *sp2 = strchr(afterDst, ' ');
    const char *kindStr = afterDst;
    char defaultLbl[32];
    const char *lbl = nullptr;
    if (sp2) {
      *sp2 = '\0';
      lbl = trimInPlace(sp2 + 1);
    }
    if (!lbl || !lbl[0]) {
      snprintf(defaultLbl, sizeof(defaultLbl), "Blind %s", dstHex);
      lbl = defaultLbl;
    }
    auto kind = iohc_store::CoverKind::VENETIAN_TILT;
    if (strcmp(kindStr, "lift") == 0 || strcmp(kindStr, "roller") == 0) {
      kind = iohc_store::CoverKind::ROLLER_LIFT;
    } else if (strcmp(kindStr, "awning") == 0 || strcmp(kindStr, "exterior") == 0) {
      kind = iohc_store::CoverKind::EXTERIOR_SHADE;
    } else if (strcmp(kindStr, "horizontal") == 0) {
      kind = iohc_store::CoverKind::HORIZONTAL_AWNING;
    } else if (strcmp(kindStr, "curtain") == 0) {
      kind = iohc_store::CoverKind::CURTAIN_TRACK;
    } else if (strcmp(kindStr, "tilt") != 0) {
      Serial.println("{\"ok\":false,\"err\":\"invalid_kind\"}");
      return;
    }
    uint8_t dst[3];
    bool ok = iohc_codec::parseHex(dstHex, dst, 3);
    if (ok) {
      int idx = iohc_store::findDevice(dst);
      ok = iohc_store::upsertDevice(dst, lbl, kind, idx >= 0 && iohc_store::devices[idx].lowPower());
    }
    if (ok) refreshConfiguredDevices();
    Serial.printf("{\"ok\":%s,\"cmd\":\"add_dev\",\"total\":%u,\"reboot_required\":%s}\n",
                  ok ? "true" : "false", iohc_store::deviceCount, (ok && !appIsSetupMode()) ? "true" : "false");
    return;
  }
  if (strncmp(line, "del_dev ", 8) == 0) {
    char *dstHex = trimInPlace(line + 8);
    uint8_t dst[3];
    bool ok = iohc_codec::parseHex(dstHex, dst, 3) && iohc_store::removeDevice(dst);
    if (ok) refreshConfiguredDevices();
    Serial.printf("{\"ok\":%s,\"cmd\":\"del_dev\",\"total\":%u,\"reboot_required\":%s}\n",
                  ok ? "true" : "false", iohc_store::deviceCount, (ok && !appIsSetupMode()) ? "true" : "false");
    return;
  }
  if (strncmp(line, "wifi ", 5) == 0) {
    char *rest = trimInPlace(line + 5);
    char *ssid = nullptr;
    const char *pass = "";
    if (rest[0] == '"') {
      char *endQ = strchr(rest + 1, '"');
      if (endQ && endQ > rest + 1) {
        *endQ = '\0';
        ssid = rest + 1;
        pass = trimInPlace(endQ + 1);
      }
    } else {
      char *sp = strchr(rest, ' ');
      if (sp) {
        *sp = '\0';
        ssid = rest;
        pass = trimInPlace(sp + 1);
      } else {
        ssid = rest;
      }
    }
    if (!ssid || !ssid[0]) {
      Serial.println("{\"ok\":false,\"err\":\"usage: wifi <ssid> <password>\"}");
      return;
    }
    bool reboot = !appIsSetupMode();
    if (reboot && !appReserveRestart()) return;
    bool ok = iohc_store::saveWifi(ssid, pass);
    if (!ok && reboot) otaGate.release(OtaGate::Owner::Restart);
    char escSsid[80];
    iohc_codec::jsonEscapeBuf(ssid, escSsid, sizeof(escSsid));
    Serial.printf("{\"ok\":%s,\"cmd\":\"wifi\",\"ssid\":\"%s\"}\n", ok ? "true" : "false", escSsid);
    heltec_ui::markDirty(true, false);
    if (ok && reboot) {
      delay(250);
      ESP.restart();
    }
    return;
  }
  if (strcmp(line, "wifi_clear") == 0) {
    bool ok = iohc_store::clearWifi();
    Serial.printf("{\"ok\":%s,\"cmd\":\"wifi_clear\"}\n", ok ? "true" : "false");
    heltec_ui::markDirty(true, false);
    return;
  }
  Serial.println("{\"ok\":false,\"help\":\"status | setup | matter | wifi <ssid> <pass> | set_key <32hex> [6hex] | gen_key | extract | scan | pair | devs | add_dev | del_dev | poll | ota_url <url|clear> | auto_ota <on|off> | ota_update | ota_force | ota_query | decommission | reboot\"}");
}

static char serialBuf[196];
static size_t serialLen = 0;

void pumpSerial() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r' || c == '\n') {
      if (serialLen > 0) {
        serialBuf[serialLen] = '\0';
        handleSerialLine(serialBuf);
        serialLen = 0;
      }
    } else if (serialLen + 1 < sizeof(serialBuf)) {
      serialBuf[serialLen++] = c;
    }
  }
}
