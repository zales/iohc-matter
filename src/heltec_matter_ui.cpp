#include "heltec_matter_ui.h"
#include <Arduino.h>
#include <heltec-eink-modules.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <qrcode.h>
#include <freertos/FreeRTOS.h>
#include <string.h>
#include <stdio.h>
#include "board_config.h"
#include "iohc_codec.h"
#include "iohc_store.h"
#include "iohc_rf.h"

namespace heltec_ui {

static constexpr int16_t SCR_W = 250;
static constexpr int16_t SCR_H = 122;
static constexpr uint32_t RF_DEBOUNCE_MS = 2200;
static constexpr uint32_t MAX_MOVING_WAIT_MS = 6500;
static constexpr uint8_t FULL_REFRESH_EVERY = 10;
static constexpr uint32_t PRG_DBLCLICK_MS = 380;
static constexpr uint32_t PRG_SETUP_HOLD_MS = 2200;
static constexpr uint32_t PRG_RESET_HOLD_MS = 6000;
static constexpr uint32_t AUTO_HOME_MS = 45000;
static constexpr uint8_t CARDS_PER_PAGE = 6;

enum class View : uint8_t {
  DASHBOARD = 0,
  QUICK_CTRL = 1,
  STATUS_INFO = 2,
};

static BaseDisplay *epd = nullptr;
static const char *panelName = "none";
static bool epdReady = false;
static portMUX_TYPE dirtyMux = portMUX_INITIALIZER_UNLOCKED;
static bool dirty = false;
static bool forceImmediate = false;
static bool forceFullNext = true;
static uint8_t partialCount = 0;
static View activeView = View::DASHBOARD;
static uint8_t dashPage = 0;
static uint8_t quickSel = 0;  // 0=OPEN, 1=SHADE, 2=CLOSE, 3=STOP
static uint32_t lastInteractionMs = 0;
static uint32_t lastDirtyMs = 0;
static uint32_t firstDirtyMs = 0;
static uint32_t lastRenderedHash = 0;
static bool hasRenderedOnce = false;

static char toastMsg[32] = "";
static uint32_t toastUntilMs = 0;

// PRG button (GPIO 0, active LOW) gesture detector
static bool btnDown = false;
static uint32_t btnDownMs = 0;
static bool btnMidNotified = false;
static bool btnLongFired = false;
static uint8_t pendingClicks = 0;
static uint32_t lastClickReleaseMs = 0;

static void blinkLed(uint8_t count, uint16_t onMs = 40, uint16_t offMs = 45) {
  for (uint8_t i = 0; i < count; i++) {
    digitalWrite(PIN_LED, HIGH);
    delay(onMs);
    digitalWrite(PIN_LED, LOW);
    if (i + 1 < count) delay(offMs);
  }
}

static void showToast(const char *msg, uint32_t durationMs = 2800) {
  strncpy(toastMsg, msg, sizeof(toastMsg) - 1);
  toastMsg[sizeof(toastMsg) - 1] = '\0';
  toastUntilMs = millis() + durationMs;
  markDirty(true, false);
}

static void formatUptime(uint32_t sec, char *out, size_t n) {
  uint32_t d = sec / 86400UL;
  uint32_t h = (sec % 86400UL) / 3600UL;
  uint32_t m = (sec % 3600UL) / 60UL;
  if (d > 0) snprintf(out, n, "%lud %02luh", (unsigned long)d, (unsigned long)h);
  else if (h > 0) snprintf(out, n, "%luh %02lum", (unsigned long)h, (unsigned long)m);
  else snprintf(out, n, "%lum %02lus", (unsigned long)m, (unsigned long)(sec % 60UL));
}

static void formatAge(uint32_t eventMs, char *out, size_t n) {
  if (eventMs == 0) { snprintf(out, n, "--"); return; }
  uint32_t s = (millis() - eventMs) / 1000UL;
  if (s < 60) snprintf(out, n, "%lus", (unsigned long)s);
  else if (s < 3600) snprintf(out, n, "%lum", (unsigned long)(s / 60UL));
  else snprintf(out, n, "%luh", (unsigned long)(s / 3600UL));
}

static void drawCentered(const char *txt, int16_t cx, int16_t y, uint16_t color,
                         const GFXfont *font = nullptr, uint8_t size = 1) {
  epd->setFont(font);
  epd->setTextSize(size);
  epd->setTextColor(color);
  int16_t x1, y1;
  uint16_t w, h;
  epd->getTextBounds(txt, 0, 0, &x1, &y1, &w, &h);
  epd->setCursor(cx - (int16_t)(w / 2) - x1, y);
  epd->print(txt);
}

static void drawRight(const char *txt, int16_t rightX, int16_t y, uint16_t color,
                      const GFXfont *font = nullptr, uint8_t size = 1) {
  epd->setFont(font);
  epd->setTextSize(size);
  epd->setTextColor(color);
  int16_t x1, y1;
  uint16_t w, h;
  epd->getTextBounds(txt, 0, 0, &x1, &y1, &w, &h);
  epd->setCursor(rightX - (int16_t)w - x1, y);
  epd->print(txt);
}

static void drawWifiBars(int16_t x, int16_t y, int rssi, bool connected, uint16_t fg) {
  if (!connected) {
    epd->drawLine(x + 1, y + 1, x + 8, y + 8, fg);
    epd->drawLine(x + 8, y + 1, x + 1, y + 8, fg);
    return;
  }
  int bars = 1;
  if (rssi >= -62) bars = 3;
  else if (rssi >= -76) bars = 2;
  if (bars >= 1) epd->fillRect(x, y + 6, 2, 3, fg);
  else epd->drawRect(x, y + 6, 2, 3, fg);
  if (bars >= 2) epd->fillRect(x + 4, y + 3, 2, 6, fg);
  else epd->drawRect(x + 4, y + 3, 2, 6, fg);
  if (bars >= 3) epd->fillRect(x + 8, y, 2, 9, fg);
  else epd->drawRect(x + 8, y, 2, 9, fg);
}

static void drawBlindGlyph(int16_t x, int16_t y, int8_t pos, int8_t tilt, bool hasTilt, bool moving) {
  epd->drawRect(x, y, 13, 19, BLACK);
  epd->fillRect(x, y, 13, 2, BLACK);

  if (pos < 0) {
    epd->setFont(nullptr);
    epd->setTextSize(1);
    epd->setTextColor(BLACK);
    epd->setCursor(x + 4, y + 7);
    epd->print("?");
    return;
  }

  int closedPx = ((100 - pos) * 15 + 50) / 100;
  if (closedPx > 15) closedPx = 15;

  if (closedPx > 0) {
    int slatThick = (hasTilt && tilt >= 35 && tilt <= 75) ? 1 : 2;
    for (int dy = 3; dy < 3 + closedPx; dy += 3) {
      int h = min(slatThick, (3 + closedPx) - dy);
      if (h > 0) epd->fillRect(x + 2, y + dy, 9, h, BLACK);
    }
  }
  if (moving) {
    epd->fillTriangle(x + 6, y + 16, x + 3, y + 12, x + 9, y + 12, BLACK);
  }
}

static void drawQrLeft(const char *payload) {
  if (!payload || !payload[0]) return;
  auto drawQrCb = [](esp_qrcode_handle_t qrcode) {
    int sz = esp_qrcode_get_size(qrcode);
    int scale = 104 / sz;
    if (scale < 2) scale = 2;
    int qrPx = sz * scale;
    int ox = (118 - qrPx) / 2;
    int oy = (SCR_H - qrPx) / 2;
    for (int y = 0; y < sz; y++) {
      for (int x = 0; x < sz; x++) {
        if (esp_qrcode_get_module(qrcode, x, y)) {
          epd->fillRect(ox + x * scale, oy + y * scale, scale, scale, BLACK);
        }
      }
    }
  };
  esp_qrcode_config_t qcfg = ESP_QRCODE_CONFIG_DEFAULT();
  qcfg.display_func = drawQrCb;
  qcfg.max_qrcode_version = 6;
  qcfg.qrcode_ecc_level = ESP_QRCODE_ECC_LOW;
  esp_qrcode_generate(&qcfg, payload);
}

static uint32_t mixStr(uint32_t h, const char *s) {
  for (; s && *s; s++) {
    h ^= (uint8_t)*s;
    h *= 16777619UL;
  }
  return h;
}

static uint32_t computeStateHash(const iohc_rf::BlindInfo *snap, uint8_t bCount,
                                 const iohc_rf::DiagStats &diag) {
  auto mix = [](uint32_t h, uint32_t v) -> uint32_t {
    h ^= v;
    h *= 16777619UL;
    return h;
  };
  uint32_t h = 2166136261UL;
  h = mix(h, appIsSetupMode() ? 1 : 0);
  h = mix(h, (uint32_t)activeView);
  h = mix(h, quickSel);
  h = mix(h, dashPage);
  h = mix(h, wifiHasCredentials() ? 1 : 0);
  h = mix(h, wifiIsConnected() ? 1 : 0);
  h = mix(h, matterIsStackStarted() ? 1 : 0);
  h = mix(h, matterIsCommissioned() ? 1 : 0);
  h = mix(h, matterIsConnected() ? 1 : 0);
  h = mix(h, iohc_rf::hasKey() ? 1 : 0);
  h = mix(h, bCount);

  bool toastActive = toastMsg[0] && (int32_t)(toastUntilMs - millis()) > 0;
  h = mix(h, toastActive ? 1 : 0);
  if (toastActive) h = mixStr(h, toastMsg);

  if (appIsSetupMode()) {
    h = mixStr(h, iohc_rf::getExtractStateStr());
    char ap[24];
    appGetSetupApSsid(ap, sizeof(ap));
    h = mixStr(h, ap);
  } else {
    char ip[20];
    matterGetIpStr(ip, sizeof(ip));
    h = mixStr(h, ip);
    if (activeView == View::STATUS_INFO) {
      h = mix(h, diag.txCount);
      h = mix(h, diag.rxCount);
      h = mix(h, appGetFreeHeapKb());
      h = mix(h, matterGetFabricCount());
      h = mix(h, appGetUptimeSec() / 60UL);
    } else if (matterIsStackStarted() && !matterIsCommissioned()) {
      char mc[24];
      matterGetManualCode(mc, sizeof(mc));
      h = mixStr(h, mc);
    } else {
      for (uint8_t i = 0; i < bCount; i++) {
        const auto &b = snap[i];
        h = mix(h, (uint32_t)(b.pos + 2));
        h = mix(h, (uint32_t)(b.tilt + 2));
        h = mix(h, (uint32_t)(b.state == 4 ? 1 : 0));
      }
    }
  }
  return h;
}

static bool anyBlindMoving(const iohc_rf::BlindInfo *snap, uint8_t bCount) {
  for (uint8_t i = 0; i < bCount; i++) {
    if (snap[i].state == 4) return true;
  }
  return false;
}

// ---------------------------------------------------------------------------
// Screen 1: WPA2 Captive Portal Onboarding Wizard
// ---------------------------------------------------------------------------
static void drawSetupPortalScreen(uint8_t bCount) {
  char qr[72], ap[24], pass[16];
  appGetSetupQrPayload(qr, sizeof(qr));
  appGetSetupApSsid(ap, sizeof(ap));
  appGetSetupApPass(pass, sizeof(pass));

  drawQrLeft(qr);
  epd->drawLine(119, 6, 119, SCR_H - 7, BLACK);

  epd->fillRoundRect(124, 4, 122, 16, 3, BLACK);
  drawCentered("SETUP WIZARD", 185, 8, WHITE);

  epd->setFont(nullptr);
  epd->setTextSize(1);
  epd->setTextColor(BLACK);

  char lineAp[24], linePass[24];
  snprintf(lineAp, sizeof(lineAp), "AP: %.16s", ap);
  snprintf(linePass, sizeof(linePass), "Pass: %.14s", pass);

  epd->setCursor(126, 24); epd->print("1. Scan Wi-Fi QR");
  epd->setCursor(126, 35); epd->print(lineAp);
  epd->setCursor(126, 46); epd->print(linePass);
  epd->setCursor(126, 57); epd->print("2. Web: 192.168.4.1");

  epd->drawLine(126, 68, 244, 68, BLACK);

  char l1[24], l2[24], l3[24];
  snprintf(l1, sizeof(l1), "Wi-Fi:   %s", wifiHasCredentials() ? "OK" : "MISSING");
  snprintf(l2, sizeof(l2), "2W Key:  %s", iohc_rf::hasKey() ? "OK" : "MISSING");
  snprintf(l3, sizeof(l3), "Blinds:  %u", bCount);
  epd->setCursor(126, 72); epd->print(l1);
  epd->setCursor(126, 83); epd->print(l2);
  epd->setCursor(126, 94); epd->print(l3);

  const char *es = iohc_rf::getExtractStateStr();
  if (strcmp(es, "idle") != 0) {
    epd->fillRect(124, 106, 122, 13, BLACK);
    drawCentered("868MHz: KEY LISTEN", 185, 109, WHITE);
  } else {
    epd->setCursor(126, 108);
    epd->print("PRG = start Matter");
  }
}

// ---------------------------------------------------------------------------
// Screen 2: Waiting for Wi-Fi connection / reconnect
// ---------------------------------------------------------------------------
static void drawWifiWaitScreen(uint8_t bCount) {
  epd->fillRect(0, 0, SCR_W, 18, BLACK);
  epd->setFont(nullptr);
  epd->setTextSize(1);
  epd->setTextColor(WHITE);
  epd->setCursor(6, 5);
  epd->print("SOMFY MATTER BRIDGE");
  drawWifiBars(SCR_W - 16, 4, -100, false, WHITE);

  epd->setTextColor(BLACK);
  drawCentered("Connecting to Wi-Fi...", SCR_W / 2, 30, BLACK);

  char ssid[33], ssidLine[40];
  wifiGetSsid(ssid, sizeof(ssid));
  snprintf(ssidLine, sizeof(ssidLine), "SSID: %.26s", ssid);
  drawCentered(ssidLine, SCR_W / 2, 48, BLACK);

  epd->drawRoundRect(10, 66, SCR_W - 20, 32, 4, BLACK);
  drawCentered("Hold PRG 2s for Wi-Fi Setup", SCR_W / 2, 73, BLACK);
  drawCentered("or USB: wifi <ssid> <pass>", SCR_W / 2, 85, BLACK);

  char foot[40];
  snprintf(foot, sizeof(foot), "Key: %s | Blinds: %u",
           iohc_rf::hasKey() ? "OK" : "MISSING", bCount);
  drawCentered(foot, SCR_W / 2, 107, BLACK);
}

// ---------------------------------------------------------------------------
// Screen 3: Matter QR Commissioning
// ---------------------------------------------------------------------------
static void drawMatterQrScreen(uint8_t bCount) {
  char qrPayload[64], manualCode[24], ip[20];
  matterGetQrPayload(qrPayload, sizeof(qrPayload));
  matterGetManualCode(manualCode, sizeof(manualCode));
  matterGetIpStr(ip, sizeof(ip));

  if (qrPayload[0]) {
    drawQrLeft(qrPayload);
  } else {
    epd->drawRoundRect(8, 12, 102, 98, 6, BLACK);
    drawCentered("Starting", 59, 48, BLACK);
    drawCentered("Matter...", 59, 62, BLACK);
  }

  epd->drawLine(119, 6, 119, SCR_H - 7, BLACK);

  epd->fillRoundRect(124, 4, 122, 18, 3, BLACK);
  drawCentered("MATTER PAIRING", 185, 9, WHITE);

  epd->setFont(nullptr);
  epd->setTextSize(1);
  epd->setTextColor(BLACK);
  drawCentered("Scan in HA / Home", 185, 27, BLACK);

  epd->drawRoundRect(124, 40, 122, 20, 4, BLACK);
  size_t mLen = strlen(manualCode);
  if (mLen == 11) {
    char fmt[16];
    snprintf(fmt, sizeof(fmt), "%.4s-%.3s-%.4s", manualCode, manualCode + 4, manualCode + 7);
    drawCentered(fmt, 185, 46, BLACK);
  } else if (mLen > 0) {
    drawCentered(manualCode, 185, 46, BLACK);
  } else {
    drawCentered("waiting for code...", 185, 46, BLACK);
  }

  char lIp[24], lKey[24];
  snprintf(lIp, sizeof(lIp), "IP:%s", ip[0] ? ip : "DHCP...");
  snprintf(lKey, sizeof(lKey), "Blinds:%u | Key:%s",
           bCount, iohc_rf::hasKey() ? "OK" : "!");
  epd->setCursor(126, 68);  epd->print(lIp);
  epd->setCursor(126, 81);  epd->print(lKey);
  epd->setCursor(126, 94);  epd->print("PRG 2s = Web Setup");
  epd->setCursor(126, 107); epd->print("PRG 6s = Reset Mtr");
}

// ---------------------------------------------------------------------------
// Screen 4A: Live Blind Dashboard
// ---------------------------------------------------------------------------
static void drawDashboardScreen(const iohc_rf::BlindInfo *snap, uint8_t total,
                                const iohc_rf::DiagStats &diag) {
  epd->fillRect(0, 0, SCR_W, 17, BLACK);
  epd->setFont(nullptr);
  epd->setTextSize(1);
  epd->setTextColor(WHITE);
  epd->setCursor(5, 5);
  epd->print("SOMFY");

  if (matterIsConnected()) {
    epd->fillRoundRect(40, 3, 42, 11, 2, WHITE);
    drawCentered("MATTER", 61, 5, BLACK);
  } else {
    epd->drawRoundRect(40, 3, 42, 11, 2, WHITE);
    drawCentered("WAIT", 61, 5, WHITE);
  }

  char ip[20];
  matterGetIpStr(ip, sizeof(ip));
  drawWifiBars(SCR_W - 15, 4, wifiGetRssi(), wifiIsConnected(), WHITE);
  drawRight(ip[0] ? ip : "DHCP...", SCR_W - 20, 5, WHITE);

  uint8_t totalPages = (uint8_t)((total + CARDS_PER_PAGE - 1) / CARDS_PER_PAGE);
  if (totalPages == 0) totalPages = 1;
  if (dashPage >= totalPages) dashPage = 0;

  uint8_t startIdx = (uint8_t)(dashPage * CARDS_PER_PAGE);
  uint8_t okCount = 0;
  for (uint8_t i = 0; i < total; i++) {
    if (snap[i].seen) okCount++;
  }

  for (uint8_t slot = 0; slot < CARDS_PER_PAGE; slot++) {
    uint8_t idx = (uint8_t)(startIdx + slot);
    if (idx >= total) break;
    const auto &b = snap[idx];
    bool hasTilt = (b.kind == (uint8_t)iohc_store::CoverKind::VENETIAN_TILT);

    int16_t col = slot / 3;
    int16_t row = slot % 3;
    int16_t cx = (int16_t)(2 + col * 124);
    int16_t cy = (int16_t)(19 + row * 29);
    int16_t cw = 122;
    int16_t ch = 27;

    epd->drawRoundRect(cx, cy, cw, ch, 3, BLACK);
    drawBlindGlyph(cx + 3, cy + 4, b.pos, b.tilt, hasTilt, b.state == 4);

    char shortLbl[10];
    strncpy(shortLbl, b.name, sizeof(shortLbl) - 1);
    shortLbl[sizeof(shortLbl) - 1] = '\0';
    epd->setFont(nullptr);
    epd->setTextSize(1);
    epd->setTextColor(BLACK);
    epd->setCursor(cx + 19, cy + 4);
    epd->print(shortLbl);

    if (b.state == 4) {
      epd->fillRoundRect(cx + cw - 30, cy + 3, 27, 10, 2, BLACK);
      drawCentered("MOVE", cx + cw - 16, cy + 4, WHITE);
    } else {
      char val[14];
      if (b.pos >= 0 || b.tilt >= 0) {
        char ps[4], ts[4];
        if (b.pos >= 0) snprintf(ps, sizeof(ps), "%d", b.pos);
        else snprintf(ps, sizeof(ps), "-");
        if (hasTilt) {
          if (b.tilt >= 0) snprintf(ts, sizeof(ts), "%d", b.tilt);
          else snprintf(ts, sizeof(ts), "-");
          snprintf(val, sizeof(val), "%s/%s", ps, ts);
        } else {
          snprintf(val, sizeof(val), "%s%%", ps);
        }
      } else {
        snprintf(val, sizeof(val), hasTilt ? "--/--" : "--%%");
      }
      drawRight(val, cx + cw - 3, cy + 4, BLACK);
    }

    int16_t bx = cx + 19;
    int16_t by = cy + 16;
    int16_t bw = cw - 23;
    int16_t bh = 7;
    epd->drawRect(bx, by, bw, bh, BLACK);
    if (b.pos > 0) {
      int16_t fw = (int16_t)(((int32_t)(bw - 2) * b.pos) / 100);
      if (fw > 0) epd->fillRect(bx + 1, by + 1, fw, bh - 2, BLACK);
    }
  }

  epd->drawLine(2, 108, SCR_W - 3, 108, BLACK);
  bool toastActive = toastMsg[0] && (int32_t)(toastUntilMs - millis()) > 0;
  if (toastActive) {
    epd->fillRect(2, 109, SCR_W - 4, 12, BLACK);
    drawCentered(toastMsg, SCR_W / 2, 111, WHITE);
  } else {
    char leftFoot[34];
    if (totalPages > 1) {
      snprintf(leftFoot, sizeof(leftFoot), "%u/%u OK p.%u/%u", okCount, total, dashPage + 1, totalPages);
    } else if (diag.lastRssi < -1.0f) {
      snprintf(leftFoot, sizeof(leftFoot), "%u/%u OK %.0fdBm", okCount, total, diag.lastRssi);
    } else {
      snprintf(leftFoot, sizeof(leftFoot), "%u/%u OK 868MHz", okCount, total);
    }
    epd->setFont(nullptr);
    epd->setTextSize(1);
    epd->setTextColor(BLACK);
    epd->setCursor(4, 112);
    epd->print(leftFoot);
    drawRight("1x:ctrl 2x:poll 2s:web", SCR_W - 4, 112, BLACK);
  }
}

// ---------------------------------------------------------------------------
// Screen 4B: Quick Physical Control
// ---------------------------------------------------------------------------
static void drawQuickCtrlScreen(uint8_t total) {
  epd->fillRect(0, 0, SCR_W, 17, BLACK);
  epd->setFont(nullptr);
  epd->setTextSize(1);
  epd->setTextColor(WHITE);
  epd->setCursor(6, 5);
  epd->print("QUICK CONTROL");
  char cnt[16];
  snprintf(cnt, sizeof(cnt), "ALL (%u)", total);
  drawRight(cnt, SCR_W - 6, 5, WHITE);

  struct TileDef { const char *title; const char *sub; };
  static const TileDef TILES[4] = {
      {"OPEN",  "100% fully open"},
      {"SHADE", "0% / tilt 50%"},
      {"CLOSE", "0% fully closed"},
      {"STOP",  "Stop all motion"},
  };

  for (uint8_t i = 0; i < 4; i++) {
    int16_t col = i % 2;
    int16_t row = i / 2;
    int16_t x = (int16_t)(3 + col * 124);
    int16_t y = (int16_t)(21 + row * 43);
    int16_t w = 120;
    int16_t h = 39;
    bool sel = (i == quickSel);
    uint16_t fg = sel ? WHITE : BLACK;

    if (sel) epd->fillRoundRect(x, y, w, h, 5, BLACK);
    else epd->drawRoundRect(x, y, w, h, 5, BLACK);

    int16_t ix = x + 13, iy = y + 19;
    if (i == 0) {
      epd->fillTriangle(ix, iy - 6, ix - 6, iy + 4, ix + 6, iy + 4, fg);
    } else if (i == 1) {
      for (int s = -5; s <= 5; s += 4) epd->fillRect(ix - 6, iy + s, 12, 2, fg);
    } else if (i == 2) {
      epd->fillTriangle(ix, iy + 6, ix - 6, iy - 4, ix + 6, iy - 4, fg);
    } else {
      epd->fillRect(ix - 5, iy - 5, 11, 11, fg);
    }

    drawCentered(TILES[i].title, x + 70, y + 19, fg, &FreeSansBold9pt7b);
    drawCentered(TILES[i].sub, x + 70, y + 27, fg);
  }

  epd->drawLine(2, 108, SCR_W - 3, 108, BLACK);
  bool toastActive = toastMsg[0] && (int32_t)(toastUntilMs - millis()) > 0;
  if (toastActive) {
    epd->fillRect(2, 109, SCR_W - 4, 12, BLACK);
    drawCentered(toastMsg, SCR_W / 2, 111, WHITE);
  } else {
    epd->setFont(nullptr);
    epd->setTextSize(1);
    epd->setTextColor(BLACK);
    epd->setCursor(4, 112);
    epd->print("1x:next");
    drawRight("2x:RUN | end:status", SCR_W - 4, 112, BLACK);
  }
}

// ---------------------------------------------------------------------------
// Screen 4C: Live Diagnostics & System Status
// ---------------------------------------------------------------------------
static void drawStatusInfoScreen(const iohc_rf::BlindInfo *snap, uint8_t total,
                                 const iohc_rf::DiagStats &diag) {
  epd->fillRect(0, 0, SCR_W, 17, BLACK);
  epd->setFont(nullptr);
  epd->setTextSize(1);
  epd->setTextColor(WHITE);
  epd->setCursor(6, 5);
  epd->print("DIAGNOSTICS & INFO");
  drawRight("v2.0.4", SCR_W - 6, 5, WHITE);

  epd->drawRoundRect(2, 20, 122, 85, 4, BLACK);
  epd->fillRect(2, 20, 122, 13, BLACK);
  epd->setTextColor(WHITE);
  epd->setCursor(6, 23);
  epd->print("NET & MATTER");
  drawWifiBars(110, 22, wifiGetRssi(), wifiIsConnected(), WHITE);

  epd->setTextColor(BLACK);
  char ip[20], up[16], l1[24], l2[24], l3[24], l4[24], l5[24];
  matterGetIpStr(ip, sizeof(ip));
  formatUptime(appGetUptimeSec(), up, sizeof(up));
  snprintf(l1, sizeof(l1), "IP:%s", ip[0] ? ip : "DHCP");
  snprintf(l2, sizeof(l2), "WiFi:%ddBm", wifiIsConnected() ? wifiGetRssi() : 0);
  snprintf(l3, sizeof(l3), "Mtr:%s (%uf)", matterIsConnected() ? "ON" : "WAIT", matterGetFabricCount());
  snprintf(l4, sizeof(l4), "Up:%s", up);
  snprintf(l5, sizeof(l5), "RAM:%luK free", (unsigned long)appGetFreeHeapKb());
  epd->setCursor(6, 37); epd->print(l1);
  epd->setCursor(6, 50); epd->print(l2);
  epd->setCursor(6, 63); epd->print(l3);
  epd->setCursor(6, 76); epd->print(l4);
  epd->setCursor(6, 89); epd->print(l5);

  epd->drawRoundRect(126, 20, 122, 85, 4, BLACK);
  epd->fillRect(126, 20, 122, 13, BLACK);
  epd->setTextColor(WHITE);
  epd->setCursor(130, 23);
  epd->print("868MHz SOMFY 2W");

  uint8_t okCount = 0;
  for (uint8_t i = 0; i < total; i++) {
    if (snap[i].seen) okCount++;
  }
  char srcHex[8], age[12], r1[24], r2[24], r3[24], r4[24], r5[24];
  iohc_codec::toHexBuf(iohc_rf::getSrcAddr(), 3, srcHex, sizeof(srcHex));
  formatAge(diag.lastRfActivityMs, age, sizeof(age));
  snprintf(r1, sizeof(r1), "Hub:%s (%s)", srcHex, iohc_rf::hasKey() ? "OK" : "!");
  snprintf(r2, sizeof(r2), "Motors:%u/%u OK", okCount, total);
  snprintf(r3, sizeof(r3), "TX:%lu RX:%lu", (unsigned long)diag.txCount, (unsigned long)diag.rxCount);
  if (diag.lastRssi < -1.0f) {
    snprintf(r4, sizeof(r4), "RF:%.0fdBm (%s)", diag.lastRssi, age);
  } else {
    snprintf(r4, sizeof(r4), "RF: idle (%s)", age);
  }
  snprintf(r5, sizeof(r5), "AP: PRG 2s = web");
  epd->setTextColor(BLACK);
  epd->setCursor(130, 37); epd->print(r1);
  epd->setCursor(130, 50); epd->print(r2);
  epd->setCursor(130, 63); epd->print(r3);
  epd->setCursor(130, 76); epd->print(r4);
  epd->setCursor(130, 89); epd->print(r5);

  epd->drawLine(2, 108, SCR_W - 3, 108, BLACK);
  epd->setCursor(4, 112);
  epd->print("1x:home 2x:poll");
  drawRight("2s:web 6s:reset", SCR_W - 4, 112, BLACK);
}

static void renderNow(bool allowPartial, bool fullRequested) {
  if (!epdReady || !epd) return;

  iohc_rf::BlindInfo snap[iohc_rf::MAX_BLINDS];
  uint8_t bCount = iohc_rf::getAllBlindsSnapshot(snap, iohc_rf::MAX_BLINDS);
  iohc_rf::DiagStats diag = iohc_rf::getDiagStats();

  uint32_t h = computeStateHash(snap, bCount, diag);
  if (hasRenderedOnce && !fullRequested && h == lastRenderedHash) {
    return;
  }

  bool isQrScreen = appIsSetupMode() ||
                    (wifiHasCredentials() && wifiIsConnected() &&
                     matterIsStackStarted() && !matterIsCommissioned());
  bool useFull = fullRequested || !allowPartial || isQrScreen || !hasRenderedOnce ||
                 (partialCount >= FULL_REFRESH_EVERY);

  if (useFull) {
    epd->fastmodeOff();
    partialCount = 0;
  } else {
    epd->fastmodeOn();
    partialCount++;
  }

  epd->clearMemory();

  if (appIsSetupMode()) {
    drawSetupPortalScreen(bCount);
  } else if (!wifiIsConnected()) {
    drawWifiWaitScreen(bCount);
  } else if (!matterIsStackStarted() || !matterIsCommissioned()) {
    drawMatterQrScreen(bCount);
  } else {
    switch (activeView) {
      case View::QUICK_CTRL:  drawQuickCtrlScreen(bCount); break;
      case View::STATUS_INFO: drawStatusInfoScreen(snap, bCount, diag); break;
      case View::DASHBOARD:
      default:                drawDashboardScreen(snap, bCount, diag); break;
    }
  }

  epd->update();
  lastRenderedHash = h;
  hasRenderedOnce = true;
}

void markDirty(bool immediate, bool fullRefresh) {
  uint32_t now = millis();
  portENTER_CRITICAL(&dirtyMux);
  if (!dirty) firstDirtyMs = now;
  dirty = true;
  lastDirtyMs = now;
  if (immediate) forceImmediate = true;
  if (fullRefresh) forceFullNext = true;
  portEXIT_CRITICAL(&dirtyMux);
}

bool begin() {
  if (epdReady) return true;
  // Auto-detect Heltec Wireless Paper E-Ink panel revision via BUSY idle polarity:
  //   v1.1 (LCMEN2R13EFC1): BUSY is active-LOW  -> idle HIGH after hardware reset
  //   v1.1.1 / v1.2 (E0213A367): BUSY is active-HIGH -> idle LOW after hardware reset
  pinMode(PIN_VEXT, OUTPUT);
  digitalWrite(PIN_VEXT, LOW);
  pinMode(PIN_EPD_RST, OUTPUT);
  pinMode(PIN_EPD_BUSY, INPUT);
  digitalWrite(PIN_EPD_RST, LOW);
  delay(15);
  digitalWrite(PIN_EPD_RST, HIGH);
  delay(80);
  int busyIdle = digitalRead(PIN_EPD_BUSY);
  if (busyIdle == HIGH) {
    panelName = "LCMEN2R13EFC1";
    epd = new LCMEN2R13EFC1();
  } else {
    panelName = "E0213A367";
    epd = new E0213A367();
  }
  Serial.printf("[EPD] Auto-detected panel=%s (busy_idle=%d)\n", panelName, busyIdle);
  if (!epd) return false;
  epd->landscape();
  epd->setBackgroundColor(WHITE);
  epd->setTextWrap(false);
  epdReady = true;
  markDirty(true, true);
  lastInteractionMs = millis();
  return true;
}

bool isReady() { return epdReady; }
const char *getPanelName() { return panelName; }

void drawOtaProgress(const char *title, const char *detail, int pct) {
  if (!epdReady || !epd) return;
  if (!hasRenderedOnce || pct < 0 || pct == 100) {
    epd->fastmodeOff();
  } else {
    epd->fastmodeOn();
  }
  epd->clearMemory();

  epd->fillRect(0, 0, SCR_W, 18, BLACK);
  epd->setFont(nullptr);
  epd->setTextSize(1);
  epd->setTextColor(WHITE);
  epd->setCursor(6, 5);
  epd->print("HTTP/HTTPS OTA");
  drawRight("v2.0.4", SCR_W - 6, 5, WHITE);

  drawCentered(title ? title : "FIRMWARE UPDATE", SCR_W / 2, 30, BLACK);
  if (detail && detail[0]) {
    char dline[34];
    snprintf(dline, sizeof(dline), "%.32s", detail);
    drawCentered(dline, SCR_W / 2, 48, BLACK);
  }

  if (pct >= 0) {
    int p = (pct > 100) ? 100 : pct;
    epd->drawRoundRect(20, 68, SCR_W - 40, 16, 3, BLACK);
    int fw = ((SCR_W - 44) * p) / 100;
    if (fw > 0) epd->fillRect(22, 70, fw, 12, BLACK);
    char ptxt[12];
    snprintf(ptxt, sizeof(ptxt), "%d %%", p);
    drawCentered(ptxt, SCR_W / 2, 92, BLACK);
  } else {
    epd->drawRoundRect(14, 68, SCR_W - 28, 22, 4, BLACK);
    drawCentered("Returning to Matter in 3s...", SCR_W / 2, 75, BLACK);
  }

  epd->update();
  hasRenderedOnce = true;
}

static void executeSingleClick() {
  lastInteractionMs = millis();
  if (appIsSetupMode()) {
    blinkLed(2, 45, 45);
    appRequestMatterMode();
    return;
  }
  if (!matterIsCommissioned()) {
    markDirty(true, true);
    return;
  }

  blinkLed(1, 30, 0);
  if (activeView == View::DASHBOARD) {
    uint8_t totalPages = (uint8_t)((iohc_rf::getBlindCount() + CARDS_PER_PAGE - 1) / CARDS_PER_PAGE);
    if (totalPages > 1 && dashPage + 1 < totalPages) {
      dashPage++;
    } else {
      dashPage = 0;
      activeView = View::QUICK_CTRL;
      quickSel = 0;
    }
  } else if (activeView == View::QUICK_CTRL) {
    if (quickSel < 3) {
      quickSel++;
    } else {
      activeView = View::STATUS_INFO;
    }
  } else {
    activeView = View::DASHBOARD;
    dashPage = 0;
  }
  markDirty(true, false);
}

static void executeDoubleClick() {
  lastInteractionMs = millis();
  if (appIsSetupMode()) {
    blinkLed(2, 45, 45);
    appRequestMatterMode();
    return;
  }

  if (activeView == View::QUICK_CTRL && matterIsCommissioned()) {
    static const char *SCENES[4] = {"open", "shade", "close", "stop"};
    static const char *LABELS[4] = {"Sent: OPEN ALL", "Sent: SHADE ALL", "Sent: CLOSE ALL", "Sent: STOP ALL"};
    blinkLed(2, 50, 50);
    bool ok = iohc_rf::enqueueSceneAll(SCENES[quickSel]);
    activeView = View::DASHBOARD;
    showToast(ok ? LABELS[quickSel] : "Scene not queued", 3200);
    return;
  }

  blinkLed(2, 40, 40);
  bool ok = iohc_rf::enqueueSceneAll("poll");
  showToast(ok ? "Polling all blinds..." : "Poll not queued", 2600);
}

static void handlePrgButton() {
  bool pressed = (digitalRead(PIN_BTN_PRG) == LOW);
  uint32_t now = millis();

  if (pressed && !btnDown) {
    btnDown = true;
    btnDownMs = now;
    btnMidNotified = false;
    btnLongFired = false;
  } else if (pressed && btnDown) {
    uint32_t held = now - btnDownMs;
    if (!appIsSetupMode() && !btnMidNotified && held >= PRG_SETUP_HOLD_MS) {
      btnMidNotified = true;
      pendingClicks = 0;
      blinkLed(2, 50, 50);
    }
    if (!appIsSetupMode() && !btnLongFired && held >= PRG_RESET_HOLD_MS) {
      btnLongFired = true;
      pendingClicks = 0;
      Serial.println("{\"evt\":\"btn\",\"action\":\"long_decommission\"}");
      blinkLed(5, 50, 50);
      matterRequestDecommission();
    }
  } else if (!pressed && btnDown) {
    uint32_t held = now - btnDownMs;
    btnDown = false;
    if (btnLongFired) return;

    if (!appIsSetupMode() && held >= PRG_SETUP_HOLD_MS) {
      pendingClicks = 0;
      Serial.println("{\"evt\":\"btn\",\"action\":\"enter_setup\"}");
      appRequestSetupMode();
      return;
    }

    if (held >= 35 && held < PRG_SETUP_HOLD_MS) {
      pendingClicks++;
      lastClickReleaseMs = now;
      if (pendingClicks >= 2) {
        pendingClicks = 0;
        executeDoubleClick();
      }
    }
  }

  if (pendingClicks == 1 && (now - lastClickReleaseMs) >= PRG_DBLCLICK_MS) {
    pendingClicks = 0;
    executeSingleClick();
  }
}

void loop() {
  handlePrgButton();

  uint32_t now = millis();

  if (toastMsg[0] && (int32_t)(now - toastUntilMs) >= 0) {
    toastMsg[0] = '\0';
    markDirty(false, false);
  }

  if (!appIsSetupMode() && activeView != View::DASHBOARD &&
      (now - lastInteractionMs) >= AUTO_HOME_MS) {
    activeView = View::DASHBOARD;
    markDirty(true, false);
  }

  if (!epdReady) return;

  bool isDirty = false, imm = false, fullReq = false;
  uint32_t lastD = 0, firstD = 0;
  portENTER_CRITICAL(&dirtyMux);
  isDirty = dirty;
  imm = forceImmediate;
  fullReq = forceFullNext;
  lastD = lastDirtyMs;
  firstD = firstDirtyMs;
  portEXIT_CRITICAL(&dirtyMux);

  if (!isDirty) return;

  bool readyToDraw = imm;
  if (!readyToDraw) {
    iohc_rf::BlindInfo snap[iohc_rf::MAX_BLINDS];
    uint8_t bCount = iohc_rf::getAllBlindsSnapshot(snap, iohc_rf::MAX_BLINDS);
    bool settled = (now - lastD) >= RF_DEBOUNCE_MS;
    bool moving = anyBlindMoving(snap, bCount);
    bool maxWaited = (now - firstD) >= MAX_MOVING_WAIT_MS;
    if ((settled && !moving) || maxWaited) {
      readyToDraw = true;
    }
  }

  if (readyToDraw) {
    portENTER_CRITICAL(&dirtyMux);
    dirty = false;
    forceImmediate = false;
    forceFullNext = false;
    portEXIT_CRITICAL(&dirtyMux);
    renderNow(true, fullReq);
  }
}

}  // namespace heltec_ui
