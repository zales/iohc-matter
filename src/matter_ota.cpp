#include "matter_ota.h"
#include "ota_gate.h"
#include <Arduino.h>
#include <Matter.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <crypto/CHIPCryptoPAL.h>
#include <string.h>

#include <app/clusters/ota-requestor/BDXDownloader.h>
#include <app/clusters/ota-requestor/CodegenIntegration.h>
#include <app/clusters/ota-requestor/DefaultOTARequestor.h>
#include <app/clusters/ota-requestor/DefaultOTARequestorDriver.h>
#include <app/clusters/ota-requestor/DefaultOTARequestorEventGenerator.h>
#include <app/clusters/ota-requestor/DefaultOTARequestorStorage.h>
#include <app/clusters/ota-requestor/OTARequestorAttributes.h>
#include <app/server/Server.h>
#include <lib/core/OTAImageHeader.h>
#include <platform/CHIPDeviceLayer.h>
#include <platform/OTAImageProcessor.h>
#include <esp_matter.h>
#include <esp_matter_cluster.h>

namespace matter_ota {

static std::atomic<uint8_t> gProgressPct{0};
static bool gClustersAdded = false;
static bool gStarted = false;

// ============================================================================
// ESP32-S3 Matter OTA Image Processor (header parse + SHA-256 + esp_ota_ops)
// ============================================================================
class EspOtaImageProcessor : public chip::OTAImageProcessorInterface {
 public:
  void SetOTADownloader(chip::OTADownloader *downloader) { mDownloader = downloader; }

  CHIP_ERROR PrepareDownload() override {
    if (!mDownloader || !otaGate.acquire(OtaGate::Owner::Matter)) return CHIP_ERROR_BUSY;
    gProgressPct = 0;
    CHIP_ERROR err = chip::DeviceLayer::PlatformMgr().ScheduleWork(HandlePrepareDownload, reinterpret_cast<intptr_t>(this));
    if (err != CHIP_NO_ERROR) otaGate.release(OtaGate::Owner::Matter);
    return err;
  }

  CHIP_ERROR Finalize() override {
    return ScheduleTransferWork(HandleFinalize);
  }

  CHIP_ERROR Apply() override {
    return ScheduleTransferWork(HandleApply);
  }

  CHIP_ERROR Abort() override {
    if (!otaGate.matterActive()) return CHIP_NO_ERROR;
    return ScheduleTransferWork(HandleAbort);
  }

  CHIP_ERROR ProcessBlock(chip::ByteSpan &block) override {
    if (!mOtaActive) return CHIP_ERROR_INCORRECT_STATE;
    if (block.empty()) {
      return CHIP_NO_ERROR;
    }
    if (!SetBlock(block)) {
      CleanupOta(true);
      return CHIP_ERROR_NO_MEMORY;
    }
    return ScheduleTransferWork(HandleProcessBlock);
  }

  bool IsFirstImageRun() override {
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) return false;
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(running, &state) != ESP_OK) return false;
    return state == ESP_OTA_IMG_PENDING_VERIFY;
  }

  CHIP_ERROR ConfirmCurrentImage() override {
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err != ESP_OK) {
      Serial.printf("[OTA] ConfirmCurrentImage failed: %d\n", (int)err);
      return CHIP_ERROR_INTERNAL;
    }
    Serial.println("[OTA] Running firmware confirmed valid (rollback cancelled).");
    return CHIP_NO_ERROR;
  }

 private:
  CHIP_ERROR ScheduleTransferWork(void (*handler)(intptr_t)) {
    if (!otaGate.matterActive()) return CHIP_ERROR_INCORRECT_STATE;
    CHIP_ERROR err = chip::DeviceLayer::PlatformMgr().ScheduleWork(handler, reinterpret_cast<intptr_t>(this));
    if (err != CHIP_NO_ERROR) CleanupOta(true);
    return err;
  }

  bool SetBlock(chip::ByteSpan &block) {
    if (block.size() > mBlockCap) {
      ReleaseBlock();
      mBlockData = static_cast<uint8_t *>(malloc(block.size()));
      if (!mBlockData) return false;
      mBlockCap = block.size();
    }
    memcpy(mBlockData, block.data(), block.size());
    mBlockLen = block.size();
    return true;
  }

  void ReleaseBlock() {
    if (mBlockData) {
      free(mBlockData);
      mBlockData = nullptr;
    }
    mBlockCap = 0;
    mBlockLen = 0;
  }

  void CleanupOta(bool abortFlash) {
    if (abortFlash && mOtaActive) {
      esp_ota_abort(mOtaHandle);
    }
    mOtaActive = false;
    mShaActive = false;
    mHeaderParser.Clear();
    ReleaseBlock();
    mPartition = nullptr;
    mVerified = false;
    otaGate.release(OtaGate::Owner::Matter);
  }

  static void HandlePrepareDownload(intptr_t context) {
    auto *self = reinterpret_cast<EspOtaImageProcessor *>(context);
    if (!self || !self->mDownloader || !otaGate.matterActive()) return;

    self->mParams = chip::OTAImageProgress{};
    self->mHasExpectedDigest = false;
    self->mLastLoggedPct = 0;

    self->mPartition = esp_ota_get_next_update_partition(nullptr);
    if (!self->mPartition) {
      Serial.println("[OTA] No inactive OTA partition available!");
      self->CleanupOta(false);
      (void)self->mDownloader->OnPreparedForDownload(CHIP_ERROR_INTERNAL);
      return;
    }

    esp_err_t err = esp_ota_begin(self->mPartition, OTA_WITH_SEQUENTIAL_WRITES, &self->mOtaHandle);
    if (err != ESP_OK) {
      Serial.printf("[OTA] esp_ota_begin failed: 0x%x\n", (unsigned)err);
      self->CleanupOta(false);
      (void)self->mDownloader->OnPreparedForDownload(CHIP_ERROR_INTERNAL);
      return;
    }
    self->mOtaActive = true;

    if (self->mSha.Begin() != CHIP_NO_ERROR) {
      Serial.println("[OTA] SHA-256 init failed!");
      self->CleanupOta(true);
      (void)self->mDownloader->OnPreparedForDownload(CHIP_ERROR_INTERNAL);
      return;
    }
    self->mShaActive = true;
    self->mHeaderParser.Init();

    Serial.printf("[OTA] Prepared download into partition '%s' (0x%06lx, %lu bytes)\n",
                  self->mPartition->label,
                  (unsigned long)self->mPartition->address,
                  (unsigned long)self->mPartition->size);
    (void)self->mDownloader->OnPreparedForDownload(CHIP_NO_ERROR);
  }

  CHIP_ERROR ProcessHeader(chip::ByteSpan &block) {
    if (!mHeaderParser.IsInitialized()) return CHIP_NO_ERROR;
    chip::OTAImageHeader header{};
    CHIP_ERROR err = mHeaderParser.AccumulateAndDecode(block, header);
    if (err == CHIP_ERROR_BUFFER_TOO_SMALL) {
      return err;
    }
    if (err != CHIP_NO_ERROR) {
      Serial.printf("[OTA] Invalid Matter OTA header: %" CHIP_ERROR_FORMAT "\n", err.Format());
      return err;
    }

    mParams.totalFileBytes = header.mPayloadSize;
    if (header.mPayloadSize == 0 || header.mPayloadSize > mPartition->size) {
      Serial.printf("[OTA] Payload size %llu exceeds partition %lu\n",
                    (unsigned long long)header.mPayloadSize, (unsigned long)mPartition->size);
      return CHIP_ERROR_INVALID_ARGUMENT;
    }

    if (header.mImageDigestType == chip::OTAImageDigestType::kSha256 &&
        header.mImageDigest.size() == 32) {
      memcpy(mExpectedDigest, header.mImageDigest.data(), 32);
      mHasExpectedDigest = true;
    } else {
      Serial.printf("[OTA] Unsupported digest type=%u len=%u\n",
                    (unsigned)header.mImageDigestType, (unsigned)header.mImageDigest.size());
      return CHIP_ERROR_INVALID_ARGUMENT;
    }

    Serial.printf("[OTA] Header OK: VID=0x%04x PID=0x%04x ver=%lu (%.*s) payload=%llu B\n",
                  (unsigned)header.mVendorId, (unsigned)header.mProductId,
                  (unsigned long)header.mSoftwareVersion,
                  (int)header.mSoftwareVersionString.size(), header.mSoftwareVersionString.data(),
                  (unsigned long long)header.mPayloadSize);
    mHeaderParser.Clear();
    return CHIP_NO_ERROR;
  }

  static void HandleProcessBlock(intptr_t context) {
    auto *self = reinterpret_cast<EspOtaImageProcessor *>(context);
    if (!self || !self->mDownloader || !self->mOtaActive) return;

    chip::ByteSpan block(self->mBlockData, self->mBlockLen);
    CHIP_ERROR hdrErr = self->ProcessHeader(block);
    if (hdrErr == CHIP_ERROR_BUFFER_TOO_SMALL) {
      (void)self->mDownloader->FetchNextData();
      return;
    }
    if (hdrErr != CHIP_NO_ERROR) {
      self->CleanupOta(true);
      self->mDownloader->EndDownload(hdrErr);
      return;
    }

    if (!block.empty()) {
      esp_err_t werr = esp_ota_write(self->mOtaHandle, block.data(), block.size());
      if (werr != ESP_OK) {
        Serial.printf("[OTA] esp_ota_write failed: 0x%x\n", (unsigned)werr);
        self->CleanupOta(true);
        self->mDownloader->EndDownload(CHIP_ERROR_WRITE_FAILED);
        return;
      }
      if (self->mShaActive && self->mSha.AddData(block) != CHIP_NO_ERROR) {
        Serial.println("[OTA] SHA-256 AddData failed!");
        self->CleanupOta(true);
        self->mDownloader->EndDownload(CHIP_ERROR_INTERNAL);
        return;
      }
      self->mParams.downloadedBytes += block.size();
      if (self->mParams.totalFileBytes > 0) {
        uint8_t pct = (uint8_t)((self->mParams.downloadedBytes * 100ULL) / self->mParams.totalFileBytes);
        if (pct > 100) pct = 100;
        gProgressPct = pct;
        if (pct >= self->mLastLoggedPct + 10 || pct == 100) {
          self->mLastLoggedPct = pct;
          Serial.printf("[OTA] Downloading: %u%% (%llu / %llu B)\n",
                        (unsigned)pct,
                        (unsigned long long)self->mParams.downloadedBytes,
                        (unsigned long long)self->mParams.totalFileBytes);
        }
      }
    }

    (void)self->mDownloader->FetchNextData();
  }

  static void HandleFinalize(intptr_t context) {
    auto *self = reinterpret_cast<EspOtaImageProcessor *>(context);
    if (!self) return;

    bool ok = self->mOtaActive && self->mShaActive && self->mHasExpectedDigest &&
              self->mParams.downloadedBytes == self->mParams.totalFileBytes;
    if (ok) {
      uint8_t actualDigest[32];
      chip::MutableByteSpan digestSpan(actualDigest);
      self->mShaActive = false;
      if (self->mSha.Finish(digestSpan) != CHIP_NO_ERROR ||
          memcmp(actualDigest, self->mExpectedDigest, 32) != 0) {
        Serial.println("[OTA] SHA-256 digest mismatch! Aborting.");
        ok = false;
      }
    }

    if (ok) {
      esp_err_t err = esp_ota_end(self->mOtaHandle);
      self->mOtaActive = false;
      if (err != ESP_OK) {
        Serial.printf("[OTA] esp_ota_end validation failed: 0x%x\n", (unsigned)err);
        ok = false;
      }
    }

    if (!ok) {
      self->CleanupOta(true);
      if (self->mDownloader) self->mDownloader->EndDownload(CHIP_ERROR_INTEGRITY_CHECK_FAILED);
      return;
    }

    self->ReleaseBlock();
    self->mVerified = true;
    gProgressPct = 100;
    Serial.println("[OTA] Image finalized & SHA-256 verified OK!");
  }

  static void HandleAbort(intptr_t context) {
    auto *self = reinterpret_cast<EspOtaImageProcessor *>(context);
    if (!self) return;
    Serial.println("[OTA] Download aborted.");
    self->CleanupOta(true);
  }

  static void HandleApply(intptr_t context) {
    auto *self = reinterpret_cast<EspOtaImageProcessor *>(context);
    if (!self || !self->mPartition || !self->mVerified) {
      Serial.println("[OTA] Cannot apply an unverified image");
      if (self) self->CleanupOta(true);
      return;
    }
    esp_err_t err = esp_ota_set_boot_partition(self->mPartition);
    if (err != ESP_OK) {
      Serial.printf("[OTA] esp_ota_set_boot_partition failed: 0x%x\n", (unsigned)err);
      self->CleanupOta(false);
      return;
    }
    Serial.printf("[OTA] Boot partition set to '%s' — rebooting into new firmware...\n",
                  self->mPartition->label);
    delay(400);
    esp_restart();
  }

  chip::OTADownloader *mDownloader = nullptr;
  const esp_partition_t *mPartition = nullptr;
  bool mVerified = false;
  esp_ota_handle_t mOtaHandle = 0;
  bool mOtaActive = false;
  chip::Crypto::Hash_SHA256_stream mSha;
  bool mShaActive = false;
  uint8_t mExpectedDigest[32] = {0};
  bool mHasExpectedDigest = false;
  chip::OTAImageHeaderParser mHeaderParser;
  uint8_t *mBlockData = nullptr;
  size_t mBlockCap = 0;
  size_t mBlockLen = 0;
  uint8_t mLastLoggedPct = 0;
};

// Static singletons (owned for device lifetime, ~1 KB total BSS)
static chip::DefaultOTARequestor gRequestorCore;
static chip::DefaultOTARequestorStorage gRequestorStorage;
static chip::DeviceLayer::DefaultOTARequestorDriver gRequestorDriver;
static chip::BDXDownloader gDownloader;
static EspOtaImageProcessor gImageProcessor;

bool addClustersBeforeBegin() {
  if (gClustersAdded) return true;
  esp_matter::node_t *node = esp_matter::node::get();
  if (!node) return false;
  esp_matter::endpoint_t *rootEp = esp_matter::endpoint::get(node, 0);
  if (!rootEp) return false;

  esp_matter::cluster::ota_software_update_requestor::config_t reqCfg{};
  reqCfg.update_possible = true;
  esp_matter::cluster_t *reqCluster = esp_matter::cluster::ota_software_update_requestor::create(
      rootEp, &reqCfg, esp_matter::CLUSTER_FLAG_SERVER);

  esp_matter::cluster::ota_software_update_provider::config_t provCfg{};
  esp_matter::cluster_t *provCluster = esp_matter::cluster::ota_software_update_provider::create(
      rootEp, &provCfg, esp_matter::CLUSTER_FLAG_CLIENT);

  gClustersAdded = (reqCluster != nullptr && provCluster != nullptr);
  Serial.printf("[OTA] Root Node clusters added: requestor=%d provider_client=%d\n",
                reqCluster != nullptr ? 1 : 0, provCluster != nullptr ? 1 : 0);
  return gClustersAdded;
}

bool startAfterBegin() {
  if (gStarted) return true;
  if (!gClustersAdded || !Matter.isStackStarted()) return false;

  chip::DeviceLayer::PlatformMgr().LockChipStack();

  auto &server = chip::Server::GetInstance();
  gRequestorStorage.Init(server.GetPersistentStorage());

  CHIP_ERROR err = gRequestorCore.Init(
      server,
      gRequestorStorage,
      gRequestorDriver,
      gDownloader,
      chip::GetOTARequestorAttributes(),
      chip::GetDefaultOTARequestorEventGenerator());

  if (err == CHIP_NO_ERROR) {
    chip::SetRequestorInstance(&gRequestorCore);
    gDownloader.SetImageProcessorDelegate(&gImageProcessor);
    gImageProcessor.SetOTADownloader(&gDownloader);
    gRequestorDriver.SetPeriodicQueryTimeout(3600);  // Query every 1h + immediate HA AnnounceOTAProvider
    gRequestorDriver.SetWatchdogTimeout(300);
    gRequestorDriver.Init(&gRequestorCore, &gImageProcessor);
    gStarted = true;
  }

  chip::DeviceLayer::PlatformMgr().UnlockChipStack();

  if (err != CHIP_NO_ERROR) {
    Serial.printf("[OTA] Requestor init failed: %" CHIP_ERROR_FORMAT "\n", err.Format());
    return false;
  }
  Serial.println("[OTA] Native Matter OTA Requestor started (BDX ready).");
  return true;
}

bool triggerImmediateQuery() {
  if (!gStarted) return false;
  chip::DeviceLayer::PlatformMgr().LockChipStack();
  CHIP_ERROR err = gRequestorCore.TriggerImmediateQuery(chip::kUndefinedFabricIndex);
  chip::DeviceLayer::PlatformMgr().UnlockChipStack();
  Serial.printf("[OTA] TriggerImmediateQuery -> %" CHIP_ERROR_FORMAT "\n", err.Format());
  return err == CHIP_NO_ERROR;
}

bool isUpdating() { return otaGate.matterActive(); }
uint8_t getProgressPct() { return gProgressPct; }

}  // namespace matter_ota
