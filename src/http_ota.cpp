#include "http_ota.h"
#include <Arduino.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_ota_ops.h>
#include <esp_task_wdt.h>
#include <crypto/CHIPCryptoPAL.h>
#include <string.h>
#include <stdio.h>
#include "iohc_codec.h"

namespace http_ota {

static inline void feedWdt() {
  if (esp_task_wdt_status(nullptr) == ESP_OK) {
    esp_task_wdt_reset();
  }
}

// ============================================================================
// Step 1: Fetch manifest.json (follows 301/302 redirects cleanly)
// ============================================================================
struct ManifestFetchCtx {
  char buf[1024];
  size_t len = 0;
  bool overflow = false;
};

static esp_err_t onManifestHttpEvent(esp_http_client_event_t *evt) {
  auto *ctx = static_cast<ManifestFetchCtx *>(evt->user_data);
  if (!ctx) return ESP_OK;
  if (evt->event_id == HTTP_EVENT_REDIRECT) {
    ctx->len = 0;
    ctx->overflow = false;
  } else if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
    feedWdt();
    if (esp_http_client_get_status_code(evt->client) != 200) return ESP_OK;
    if (ctx->len + (size_t)evt->data_len >= sizeof(ctx->buf)) {
      ctx->overflow = true;
      return ESP_FAIL;
    }
    memcpy(ctx->buf + ctx->len, evt->data, (size_t)evt->data_len);
    ctx->len += (size_t)evt->data_len;
    ctx->buf[ctx->len] = '\0';
  }
  return ESP_OK;
}

// ============================================================================
// Step 2: Stream firmware.bin directly into inactive OTA partition + SHA-256
// ============================================================================
struct FirmwareStreamCtx {
  const esp_partition_t *partition = nullptr;
  esp_ota_handle_t otaHandle = 0;
  bool otaBegun = false;
  chip::Crypto::Hash_SHA256_stream sha;
  bool shaActive = false;
  uint32_t expectedSize = 0;
  uint32_t written = 0;
  int lastReportedPct = -1;
  bool failed = false;
  char failReason[36] = "";
  ProgressCb cb = nullptr;
  const char *verLabel = "";
};

static esp_err_t onFirmwareHttpEvent(esp_http_client_event_t *evt) {
  auto *ctx = static_cast<FirmwareStreamCtx *>(evt->user_data);
  if (!ctx) return ESP_OK;

  if (evt->event_id == HTTP_EVENT_ON_HEADER) {
    feedWdt();
  } else if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
    feedWdt();
    if (ctx->failed) return ESP_FAIL;
    int status = esp_http_client_get_status_code(evt->client);
    if (status != 200) return ESP_OK;  // Ignore 302 redirect HTML body

    const uint8_t *chunk = static_cast<const uint8_t *>(evt->data);
    size_t len = (size_t)evt->data_len;

    if (!ctx->otaBegun) {
      if (chunk[0] != 0xE9) {
        snprintf(ctx->failReason, sizeof(ctx->failReason), "Invalid ESP32 .bin");
        ctx->failed = true;
        return ESP_FAIL;
      }
      int64_t contentLen = esp_http_client_get_content_length(evt->client);
      if (contentLen > 0) ctx->expectedSize = (uint32_t)contentLen;
      if (ctx->expectedSize > ctx->partition->size) {
        snprintf(ctx->failReason, sizeof(ctx->failReason), "Image too large");
        ctx->failed = true;
        return ESP_FAIL;
      }
      esp_err_t berr = esp_ota_begin(ctx->partition, OTA_WITH_SEQUENTIAL_WRITES, &ctx->otaHandle);
      if (berr != ESP_OK) {
        snprintf(ctx->failReason, sizeof(ctx->failReason), "Flash begin 0x%x", (unsigned)berr);
        ctx->failed = true;
        return ESP_FAIL;
      }
      ctx->otaBegun = true;
      if (ctx->sha.Begin() != CHIP_NO_ERROR) {
        snprintf(ctx->failReason, sizeof(ctx->failReason), "SHA-256 init error");
        ctx->failed = true;
        return ESP_FAIL;
      }
      ctx->shaActive = true;
    }

    if (ctx->written + len > ctx->partition->size) {
      snprintf(ctx->failReason, sizeof(ctx->failReason), "OTA slot overflow");
      ctx->failed = true;
      return ESP_FAIL;
    }

    esp_err_t werr = esp_ota_write(ctx->otaHandle, chunk, len);
    if (werr != ESP_OK) {
      snprintf(ctx->failReason, sizeof(ctx->failReason), "Flash write 0x%x", (unsigned)werr);
      ctx->failed = true;
      return ESP_FAIL;
    }
    if (ctx->sha.AddData(chip::ByteSpan(chunk, len)) != CHIP_NO_ERROR) {
      snprintf(ctx->failReason, sizeof(ctx->failReason), "SHA-256 error");
      ctx->failed = true;
      return ESP_FAIL;
    }
    ctx->written += (uint32_t)len;

    if (ctx->expectedSize > 0) {
      int pct = (int)(((uint64_t)ctx->written * 100ULL) / ctx->expectedSize);
      if (pct > 100) pct = 100;
      if (ctx->lastReportedPct < 0 || pct >= ctx->lastReportedPct + 20 || pct == 100) {
        ctx->lastReportedPct = pct;
        Serial.printf("[HTTP OTA] Downloading %s: %d%% (%lu / %lu B)\n",
                      ctx->verLabel, pct, (unsigned long)ctx->written, (unsigned long)ctx->expectedSize);
        if (ctx->cb) ctx->cb("DOWNLOADING FW", ctx->verLabel, pct);
      }
    }
  }
  return ESP_OK;
}

Result runUpdate(const char *manifestUrl, uint32_t currentVersion, bool forceInstall, ProgressCb cb) {
  if (!manifestUrl || !manifestUrl[0]) {
    Serial.println("[HTTP OTA] No manifest URL configured.");
    if (cb) cb("OTA ERROR", "Missing manifest URL", -1);
    return Result::ERR_NO_URL;
  }

  Serial.printf("[HTTP OTA] Checking manifest: %s (freeHeap=%u maxBlock=%u)\n",
                manifestUrl, (unsigned)ESP.getFreeHeap(),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  if (cb) cb("CHECKING UPDATE", "Fetching manifest...", 5);

  // 1. Download manifest.json (IPv4 + up to 3 attempts on transient DNS/network hiccups)
  ManifestFetchCtx mctx{};
  esp_err_t merr = ESP_FAIL;
  int mStatus = 0;
  for (int attempt = 1; attempt <= 3; attempt++) {
    memset(&mctx, 0, sizeof(mctx));
    esp_http_client_config_t mcfg{};
    mcfg.url = manifestUrl;
    mcfg.event_handler = onManifestHttpEvent;
    mcfg.user_data = &mctx;
    mcfg.crt_bundle_attach = esp_crt_bundle_attach;
    mcfg.addr_type = HTTP_ADDR_TYPE_INET;
    mcfg.timeout_ms = 15000;
    mcfg.buffer_size = 4096;
    mcfg.buffer_size_tx = 1536;
    mcfg.max_redirection_count = 5;

    esp_http_client_handle_t mclient = esp_http_client_init(&mcfg);
    if (!mclient) {
      if (cb) cb("OTA ERROR", "HTTP init failed", -1);
      return Result::ERR_MANIFEST_HTTP;
    }
    feedWdt();
    merr = esp_http_client_perform(mclient);
    mStatus = esp_http_client_get_status_code(mclient);
    esp_http_client_cleanup(mclient);

    if (merr == ESP_OK && mStatus == 200 && !mctx.overflow && mctx.len > 0) {
      break;
    }
    Serial.printf("[HTTP OTA] Manifest attempt %d/3 failed: err=0x%x http=%d len=%u\n",
                  attempt, (unsigned)merr, mStatus, (unsigned)mctx.len);
    if (attempt < 3) {
      for (int i = 0; i < 30; i++) {
        feedWdt();
        delay(50);
      }
    }
  }

  if (merr != ESP_OK || mStatus != 200 || mctx.overflow || mctx.len == 0) {
    char msg[32];
    snprintf(msg, sizeof(msg), "HTTP %d (err 0x%x)", mStatus, (unsigned)merr);
    if (cb) cb("OTA ERROR", msg, -1);
    return Result::ERR_MANIFEST_HTTP;
  }

  // 2. Parse manifest.json
  iohc_codec::OtaManifest man{};
  if (!iohc_codec::parseOtaManifest(mctx.buf, man) || !man.hasSha256) {
    Serial.println("[HTTP OTA] Invalid manifest JSON or missing sha256!");
    if (cb) cb("OTA ERROR", "Invalid manifest/SHA256", -1);
    return Result::ERR_MANIFEST_PARSE;
  }

  const char *verLabel = man.versionStr[0] ? man.versionStr : "new FW";
  Serial.printf("[HTTP OTA] Remote version=%lu (%s) current=%lu force=%d\n",
                (unsigned long)man.version, verLabel,
                (unsigned long)currentVersion, forceInstall ? 1 : 0);

  if (!forceInstall && man.version <= currentVersion) {
    Serial.println("[HTTP OTA] Already up to date.");
    char msg[32];
    snprintf(msg, sizeof(msg), "Up to date: v%lu", (unsigned long)currentVersion);
    if (cb) cb("FIRMWARE UP TO DATE", msg, 100);
    return Result::UP_TO_DATE;
  }

  // 3. Stream firmware.bin into inactive OTA partition (IPv4 + up to 2 attempts)
  const esp_partition_t *part = esp_ota_get_next_update_partition(nullptr);
  if (!part) {
    Serial.println("[HTTP OTA] No inactive OTA partition!");
    if (cb) cb("OTA ERROR", "No OTA partition", -1);
    return Result::ERR_FLASH;
  }

  FirmwareStreamCtx fctx{};
  esp_err_t ferr = ESP_FAIL;
  int fStatus = 0;
  for (int attempt = 1; attempt <= 2; attempt++) {
    fctx = FirmwareStreamCtx{};
    fctx.partition = part;
    fctx.expectedSize = man.size;
    fctx.cb = cb;
    fctx.verLabel = verLabel;

    if (cb) cb("DOWNLOADING FW", verLabel, 0);

    esp_http_client_config_t fcfg{};
    fcfg.url = man.url;
    fcfg.event_handler = onFirmwareHttpEvent;
    fcfg.user_data = &fctx;
    fcfg.crt_bundle_attach = esp_crt_bundle_attach;
    fcfg.addr_type = HTTP_ADDR_TYPE_INET;
    fcfg.timeout_ms = 25000;
    fcfg.buffer_size = 4096;
    fcfg.buffer_size_tx = 1536;
    fcfg.max_redirection_count = 5;

    esp_http_client_handle_t fclient = esp_http_client_init(&fcfg);
    if (!fclient) {
      if (cb) cb("OTA ERROR", "HTTP init failed", -1);
      return Result::ERR_DOWNLOAD;
    }

    feedWdt();
    ferr = esp_http_client_perform(fclient);
    fStatus = esp_http_client_get_status_code(fclient);
    esp_http_client_cleanup(fclient);

    if (ferr == ESP_OK && fStatus == 200 && !fctx.failed && fctx.otaBegun && fctx.written >= 65536UL) {
      break;
    }
    Serial.printf("[HTTP OTA] Download attempt %d/2 failed: err=0x%x http=%d written=%lu reason=%s\n",
                  attempt, (unsigned)ferr, fStatus, (unsigned long)fctx.written, fctx.failReason);
    if (fctx.otaBegun) {
      esp_ota_abort(fctx.otaHandle);
      fctx.otaBegun = false;
    }
    if (attempt < 2) {
      for (int i = 0; i < 30; i++) {
        feedWdt();
        delay(50);
      }
    }
  }

  if (ferr != ESP_OK || fStatus != 200 || fctx.failed || !fctx.otaBegun || fctx.written < 65536UL) {
    if (fctx.otaBegun) esp_ota_abort(fctx.otaHandle);
    if (cb) cb("OTA ERROR", fctx.failReason[0] ? fctx.failReason : "Download failed", -1);
    return Result::ERR_DOWNLOAD;
  }

  // 4. Verify SHA-256 digest
  if (cb) cb("VERIFYING SHA-256", verLabel, 100);
  uint8_t actualSha[32];
  chip::MutableByteSpan shaSpan(actualSha);
  if (fctx.sha.Finish(shaSpan) != CHIP_NO_ERROR || memcmp(actualSha, man.sha256, 32) != 0) {
    Serial.println("[HTTP OTA] SHA-256 mismatch! Aborting.");
    esp_ota_abort(fctx.otaHandle);
    if (cb) cb("OTA ERROR", "SHA-256 mismatch!", -1);
    return Result::ERR_SHA256;
  }

  // 5. Finalize ESP32 image validation & switch boot partition
  esp_err_t eerr = esp_ota_end(fctx.otaHandle);
  if (eerr != ESP_OK) {
    Serial.printf("[HTTP OTA] esp_ota_end failed: 0x%x\n", (unsigned)eerr);
    if (cb) cb("OTA ERROR", "Invalid image (ota_end)", -1);
    return Result::ERR_FLASH;
  }

  esp_err_t serr = esp_ota_set_boot_partition(part);
  if (serr != ESP_OK) {
    Serial.printf("[HTTP OTA] esp_ota_set_boot_partition failed: 0x%x\n", (unsigned)serr);
    if (cb) cb("OTA ERROR", "Boot switch failed", -1);
    return Result::ERR_FLASH;
  }

  Serial.printf("[HTTP OTA] SUCCESS! Flashed %lu B to '%s', SHA-256 OK -> rebooting...\n",
                (unsigned long)fctx.written, part->label);
  if (cb) cb("UPDATE COMPLETE", "Rebooting into new FW...", 100);
  return Result::UPDATED_REBOOTING;
}

void confirmRunningImageIfPending() {
  const esp_partition_t *running = esp_ota_get_running_partition();
  if (!running) return;
  esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
  if (esp_ota_get_state_partition(running, &state) == ESP_OK &&
      state == ESP_OTA_IMG_PENDING_VERIFY) {
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    Serial.printf("[HTTP OTA] Pending image '%s' confirmed valid (err=%d)\n",
                  running->label, (int)err);
  }
}

}  // namespace http_ota
