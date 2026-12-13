#include "wifi_station.h"
#include <Arduino.h>
#include <atomic>
#include <esp_netif.h>
#include <esp_event.h>
#include <esp_wifi.h>
#include "iohc_store.h"

static bool inOtaMode = false;
// Compact ESP-IDF Wi-Fi STA state (tuned for ESP32-S3 internal DRAM without PSRAM)
static esp_netif_t *staNetif = nullptr;
static bool wifiBeginCalled = false;
static std::atomic_bool staGotIp{false};
static std::atomic<uint32_t> wifiReconnectAtMs{0};
static uint32_t wifiBackoffMs = 1000UL;  // Owned by the ESP event loop.

static void connectStation() {
  esp_err_t err = esp_wifi_connect();
  if (err != ESP_OK && !staGotIp) {
    Serial.printf("[WIFI] Connect failed: %d\n", (int)err);
    uint32_t empty = 0;
    wifiReconnectAtMs.compare_exchange_strong(empty, (millis() + 5000UL) | 1UL);
  }
}

static void onStaWifiEvent(void *arg, esp_event_base_t base, int32_t id, void *data) {
  (void)arg;
  if (base == WIFI_EVENT) {
    if (id == WIFI_EVENT_STA_START) {
      esp_wifi_set_ps(WIFI_PS_NONE);
      connectStation();
    } else if (id == WIFI_EVENT_STA_CONNECTED) {
      esp_wifi_set_ps(WIFI_PS_NONE);
      wifiReconnectAtMs = 0;
      wifiBackoffMs = 1000UL;
      if (staNetif && !inOtaMode) esp_netif_create_ip6_linklocal(staNetif);
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
      staGotIp = false;
      wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
      uint32_t delayMs = wifiBackoffMs;
      wifiReconnectAtMs = (millis() + delayMs) | 1UL;
      wifiBackoffMs = (delayMs < 15000UL) ? min(delayMs * 2UL, 15000UL) : 15000UL;
      Serial.printf("[WIFI] Disconnected (reason=%u), retry in %lums...\n",
                    ev ? (unsigned)ev->reason : 0, (unsigned long)delayMs);
    }
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    staGotIp = true;
    wifiReconnectAtMs = 0;
    wifiBackoffMs = 1000UL;
  }
}

void serviceWifiReconnect() {
  uint32_t due = wifiReconnectAtMs;
  if (due != 0 && (int32_t)(millis() - due) >= 0 && wifiReconnectAtMs.compare_exchange_strong(due, 0)) {
    if (!staGotIp) connectStation();
  }
}

void startWifiSta(bool otaMode) {
  if (!iohc_store::wifiSsid[0] || wifiBeginCalled) return;
  inOtaMode = otaMode;
  wifiBeginCalled = true;

  esp_netif_init();
  esp_event_loop_create_default();
  staNetif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (!staNetif) staNetif = esp_netif_create_default_wifi_sta();

  esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, onStaWifiEvent, nullptr, nullptr);
  esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, onStaWifiEvent, nullptr, nullptr);

  wifi_mode_t mode;
  if (esp_wifi_get_mode(&mode) == ESP_ERR_WIFI_NOT_INIT) {
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.static_rx_buf_num = 4;
    cfg.dynamic_rx_buf_num = 8;
    cfg.dynamic_tx_buf_num = 8;
    cfg.cache_tx_buf_num = 4;
    cfg.rx_ba_win = 6;
    esp_err_t wi = esp_wifi_init(&cfg);
    if (wi != ESP_OK) {
      Serial.printf("[WIFI] compact init failed (%d), retrying default\n", (int)wi);
      wifi_init_config_t defCfg = WIFI_INIT_CONFIG_DEFAULT();
      esp_wifi_init(&defCfg);
    }
  }

  wifi_config_t wcfg{};
  memcpy(wcfg.sta.ssid, iohc_store::wifiSsid, strlen(iohc_store::wifiSsid));
  memcpy(wcfg.sta.password, iohc_store::wifiPass, strlen(iohc_store::wifiPass));
  wcfg.sta.threshold.authmode = iohc_store::wifiPass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
  wcfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
  wcfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

  Serial.printf("[WIFI] Connecting to '%s' (compact esp_wifi STA)...\n", iohc_store::wifiSsid);
  esp_wifi_set_storage(WIFI_STORAGE_RAM);
  esp_wifi_set_mode(WIFI_MODE_STA);
  esp_wifi_set_config(WIFI_IF_STA, &wcfg);
  esp_wifi_start();
  esp_wifi_set_ps(WIFI_PS_NONE);
}

bool wifiHasCredentials() { return iohc_store::wifiSsid[0] != '\0'; }
bool wifiIsConnected() { return staGotIp.load(); }
void wifiGetSsid(char *out, size_t outSize) {
  if (!out || outSize == 0) return;
  snprintf(out, outSize, "%s", iohc_store::wifiSsid);
}
int wifiGetRssi() {
  wifi_ap_record_t ap{};
  if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) return ap.rssi;
  return -100;
}

void matterGetIpStr(char *out, size_t outSize) {
  if (!out || outSize == 0) return;
  out[0] = '\0';
  esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (!netif) return;
  esp_netif_ip_info_t ip{};
  if (esp_netif_get_ip_info(netif, &ip) != ESP_OK || ip.ip.addr == 0) return;
  snprintf(out, outSize, IPSTR, IP2STR(&ip.ip));
}
