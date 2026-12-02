#include "OtaUpdater.h"

#include <BoardConfig.h>
#include <Logging.h>
#include <Memory.h>

#include <cstring>

#include "HttpDownloader.h"
#include "OtaCheckTrace.h"
#include "OtaReleaseCatalog.h"
#include "YacpReleasePolicy.h"

#ifdef SIMULATOR
#include <cstdio>
#include <cstdlib>
#endif

namespace {
constexpr char latestReleaseUrl[] = "https://api.github.com/repos/Sichroteph/YACP/releases/latest";
constexpr char releasesUrl[] = "https://api.github.com/repos/Sichroteph/YACP/releases?per_page=30&page=";
constexpr size_t releasesPerPage = 30;
constexpr unsigned maxPages = 4;
constexpr size_t maxMetadataBytes = 1024 * 1024;


bool fetchMetadata(const std::string& url, const HttpDownloader::DataCallback& callback) {
#ifdef SIMULATOR
  // The simulator has no OTA installation. Feed local metadata fixtures into
  // the same discovery code so the two menu choices can be exercised offline.
  const char* directory = std::getenv("CROSSPOINT_SIM_OTA_FIXTURES");
  if (!directory || !*directory) return false;
  const auto fileName = url == latestReleaseUrl ? "stable.json" : "beta-" + url.substr(url.size() - 1) + ".json";
  const auto path = std::string(directory) + "/" + fileName;
  auto* file = std::fopen(path.c_str(), "rb");
  if (!file) return false;
  ScopedCleanup close{[&file] { std::fclose(file); }};
  uint8_t buffer[256];
  while (const size_t bytes = std::fread(buffer, 1, sizeof(buffer), file)) {
    if (!callback(buffer, bytes)) return false;
  }
  return !std::ferror(file);
#else
  return HttpDownloader::fetchOtaMetadata(url, callback);
#endif
}
}  // namespace

const char* OtaUpdater::firmwareVariant() {
#if FREEINK_DEVICE_X4PRO
#ifdef YACP_XLARGE
  return "x4pro-xlarge";
#else
  return "x4pro";
#endif
#elif FREEINK_DEVICE_X4CLASSIC
#ifdef YACP_XLARGE
  return "x4c-xlarge";
#else
  return "x4c";
#endif
#elif FREEINK_DEVICE_X3 || FREEINK_DEVICE_X4
#ifdef YACP_XLARGE
  return "xlarge";
#else
  return "tiny";
#endif
#else
  return nullptr;
#endif
}

OtaUpdater::OtaUpdaterError OtaUpdater::checkForUpdate(Channel channel) {
  updateAvailable = false;
  latestVersion.clear();
  otaUrl.clear();
  otaSize = totalSize = processedSize = 0;
  std::memset(expectedSha256, 0, sizeof(expectedSha256));
#ifdef SIMULATOR
  if (!std::getenv("CROSSPOINT_SIM_OTA_FIXTURES")) return NO_UPDATE;
#endif
  if (!firmwareVariant()) {
    ota_check_trace::event("policy_no_variant");
    return NO_UPDATE;
  }
  LOG_DBG("OTA", "Checking YACP update (current: %s)", CROSSPOINT_VERSION);

  struct Selection {
    yacp_release::CatalogAsset best;
    bool conflicting = false;
  } selection;
  const auto choose = [](void* context, const yacp_release::CatalogAsset& asset) {
    auto& selected = *static_cast<Selection*>(context);
    if (!selected.best.size || yacp_release::newer(asset.version, selected.best.version)) {
      selected.best = asset;
      selected.conflicting = false;
    } else if (!yacp_release::newer(selected.best.version, asset.version) &&
               (asset.size != selected.best.size ||
                std::memcmp(asset.digest, selected.best.digest, sizeof(asset.digest)))) {
      selected.conflicting = true;
    }
  };

  const bool beta = channel == Channel::Beta;
  bool invalidCandidate = false;
  bool finished = false;
  for (unsigned page = 1; page <= (beta ? maxPages : 1); ++page) {
    auto parser = makeUniqueNoThrow<yacp_release::CatalogParser>(beta, firmwareVariant(), choose, &selection);
    if (!parser) return OOM_ERROR;

    std::string url = latestReleaseUrl;
    if (beta) {
      url = releasesUrl;
      url += static_cast<char>('0' + page);
    }
    size_t received = 0;
    bool tooLarge = false;
    if (!fetchMetadata(url, [&](const uint8_t* data, size_t size) {
          if (size > maxMetadataBytes - received) {
            tooLarge = true;
            return false;
          }
          received += size;
          parser->feed(reinterpret_cast<const char*>(data), size);
          return true;
        })) {
      return tooLarge ? JSON_PARSE_ERROR : HTTP_ERROR;
    }
    if (!parser->complete() || parser->releaseCount() > releasesPerPage) return JSON_PARSE_ERROR;
    invalidCandidate |= parser->hasInvalidCandidate();
    if (!beta || parser->releaseCount() < releasesPerPage) {
      finished = true;
      break;
    }
  }
  if (!finished || selection.conflicting) return JSON_PARSE_ERROR;
  ota_check_trace::event("parser_ok");
  const auto& asset = selection.best;
  if (!asset.size) {
    ota_check_trace::event("policy_no_asset");
    return invalidCandidate ? JSON_PARSE_ERROR : NO_UPDATE;
  }
  latestVersion = asset.version;
  otaUrl = yacp_release::assetPrefix;
  otaUrl += asset.tag;
  otaUrl += '/';
  otaUrl += asset.name;
  std::memcpy(expectedSha256, asset.digest, sizeof(expectedSha256));
  otaSize = asset.size;
  totalSize = otaSize * 2;
  updateAvailable = true;
  ota_check_trace::event("policy_asset_ok");
  return OK;
}

bool OtaUpdater::isUpdateNewer() const {
  return updateAvailable && yacp_release::newer(latestVersion.c_str(), CROSSPOINT_VERSION);
}

const std::string& OtaUpdater::getLatestVersion() const { return latestVersion; }

