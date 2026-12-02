#include "OtaUpdater.h"

#include "HttpDownloader.h"
#include <Logging.h>
#include <Memory.h>
#include <esp_app_desc.h>
#include <esp_ota_ops.h>
#include <mbedtls/sha256.h>

#include <algorithm>
#include <cstring>

#include "FirmwareFlasher.h"

namespace {
constexpr char stagePath[] = "/.crosspoint/yacp-ota-update.bin";

// After downloading, release the TLS session before allocating this buffer.
// Maintenance only: one fallible 1 KiB allocation instead of a large stack frame.
OtaUpdater::OtaUpdaterError verifyStaged(size_t expectedSize, const uint8_t (&expected)[32], const char* version, const char* suffix) {
  auto buffer = makeUniqueNoThrow<uint8_t[]>(1024);
  if (!buffer) {
    LOG_ERR("OTA", "No memory for SD verification");
    return OtaUpdater::OOM_ERROR;
  }
  HalFile file;
  if (!Storage.openFileForRead("OTA", stagePath, file)) return OtaUpdater::INTERNAL_UPDATE_ERROR;
  ScopedCleanup closeFile{[&file] { file.close(); }};
  if (file.size() != expectedSize) {
    LOG_ERR("OTA", "Downloaded size differs from release");
    return OtaUpdater::INTERNAL_UPDATE_ERROR;
  }
  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  ScopedCleanup freeHash{[&sha] { mbedtls_sha256_free(&sha); }};
  if (mbedtls_sha256_starts(&sha, 0) != 0) {
    LOG_ERR("OTA", "Cannot initialize SHA-256");
    return OtaUpdater::INTERNAL_UPDATE_ERROR;
  }
  size_t remaining = expectedSize;
  while (remaining) {
    const size_t count = std::min(remaining, size_t{1024});
    if (file.read(buffer.get(), count) != static_cast<int>(count) ||
        mbedtls_sha256_update(&sha, buffer.get(), count) != 0) {
      LOG_ERR("OTA", "Cannot hash staged file");
      return OtaUpdater::INTERNAL_UPDATE_ERROR;
    }
    remaining -= count;
  }
  uint8_t actual[32];
  if (mbedtls_sha256_finish(&sha, actual) != 0 || std::memcmp(actual, expected, sizeof(actual))) {
    LOG_ERR("OTA", "Release SHA-256 mismatch");
    return OtaUpdater::INTERNAL_UPDATE_ERROR;
  }

  // ESP image header + first segment header precede the application descriptor.
  // Require the embedded YACP version/variant as well as the downloaded filename.
  char embedded[32] = {}, wanted[48] = {};
  if (!std::strcmp(suffix, "x4pro")) suffix = "x4pro-tiny";
  if (!std::strcmp(suffix, "x4c")) suffix = "x4c-tiny";
  const int length = std::snprintf(wanted, sizeof(wanted), "%s-%s", version, suffix);
  if (length <= 0 || length >= static_cast<int>(sizeof(embedded)) ||
      !file.seek(24 + 8 + offsetof(esp_app_desc_t, version)) ||
      file.read(embedded, sizeof(embedded)) != sizeof(embedded) ||
      std::memcmp(embedded, wanted, length + 1)) {
    LOG_ERR("OTA", "Embedded version/variant differs from release");
    return OtaUpdater::WRONG_DEVICE_ERROR;
  }
  return OtaUpdater::OK;
}
}  // namespace

OtaUpdater::OtaUpdaterError OtaUpdater::installUpdate(ProgressCallback onProgress, void* ctx) {
  if (!isUpdateNewer()) return UPDATE_OLDER_ERROR;
  const esp_partition_t* partition = esp_ota_get_next_update_partition(nullptr);
  if (!partition || otaSize > partition->size) {
    LOG_ERR("OTA", "YACP asset does not fit the inactive OTA partition");
    return INTERNAL_UPDATE_ERROR;
  }
  if (!Storage.ensureDirectoryExists("/.crosspoint")) return INTERNAL_UPDATE_ERROR;
  processedSize = 0;
  int lastPercent = -1;
  auto report = [&] {
    const int percent = static_cast<int>(static_cast<uint64_t>(processedSize) * 100 / totalSize);
    if (onProgress && percent != lastPercent) {
      lastPercent = percent;
      onProgress(ctx);
    }
  };
  const auto download = HttpDownloader::downloadToFile(otaUrl, stagePath, [&](size_t count, size_t) {
    processedSize = std::min(count, otaSize);
    report();
  });
  if (download != HttpDownloader::OK) {
    LOG_ERR("OTA", "YACP download failed: %d", download);
    return download == HttpDownloader::FILE_ERROR ? INTERNAL_UPDATE_ERROR : HTTP_ERROR;
  }
  const auto verified = verifyStaged(otaSize, expectedSha256, latestVersion.c_str(), firmwareVariant());
  if (verified != OK) return verified;
  // CrossPoint validates the complete image, chip and board BEFORE any erase.
  // Never bypass that validation, even after the independent release hash check.
  struct Progress {
    OtaUpdater* updater;
    ProgressCallback callback;
    void* context;
    int lastPercent;
  } progress{this, onProgress, ctx, lastPercent};
  const auto result = firmware_flash::flashFromSdPath(stagePath, [](size_t written, size_t, void* context) {
    auto& p = *static_cast<Progress*>(context);
    p.updater->processedSize = p.updater->otaSize + written;
    const int percent = static_cast<int>(static_cast<uint64_t>(p.updater->processedSize) * 100 / p.updater->totalSize);
    if (p.callback && percent != p.lastPercent) {
      p.lastPercent = percent;
      p.callback(p.context);
    }
  }, &progress);
  if (result != firmware_flash::Result::OK) {
    LOG_ERR("OTA", "YACP install failed: %s", firmware_flash::resultName(result));
    if (result == firmware_flash::Result::BAD_CHIP || result == firmware_flash::Result::WRONG_BOARD) return WRONG_DEVICE_ERROR;
    return result == firmware_flash::Result::OOM ? OOM_ERROR : INTERNAL_UPDATE_ERROR;
  }
  LOG_INF("OTA", "YACP image verified and installed");
  return OK;
}
