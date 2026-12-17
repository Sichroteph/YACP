#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include <openssl/sha.h>
#include <esp_ota_ops.h>
#include <ResumableFetch.h>
#include "HttpDownloader.h"
#include "OtaUpdater.h"
#include "FirmwareFlasher.h"
#include <BoardConfig.h>

static std::string response;
static std::string betaResponse, secondPage, requestedDownload;
static unsigned betaPages = 0;
static std::vector<uint8_t> downloadImage, inactiveImage;
static bool metadataWorks = true, partitionAvailable = true, streamOpen = false;
static bool writeWorks = true, imageValid = true, imageEnded = false;
static esp_partition_t inactivePartition{0x640000}, runningPartition{0x640000};
static const esp_partition_t* bootPartition = &runningPartition;
static unsigned aborts = 0, downloadCalls = 0;
static int lastDownloadStatus = 0;
using HttpFixture = freeink::SecureHttpClient;

const esp_partition_t* esp_ota_get_next_update_partition(const void*) {
  return partitionAvailable ? &inactivePartition : nullptr;
}
int esp_ota_begin(const esp_partition_t* partition, size_t size, esp_ota_handle_t* handle) {
  assert(partition == &inactivePartition && size == OTA_SIZE_UNKNOWN && !streamOpen);
  *handle = 1;
  inactiveImage.clear();
  streamOpen = true;
  imageEnded = false;
  return ESP_OK;
}
int esp_ota_write(esp_ota_handle_t handle, const void* data, size_t size) {
  assert(handle == 1 && streamOpen);
  if (!writeWorks) return -1;
  const auto* first = static_cast<const uint8_t*>(data);
  inactiveImage.insert(inactiveImage.end(), first, first + size);
  return ESP_OK;
}
int esp_ota_abort(esp_ota_handle_t handle) {
  assert(handle == 1 && streamOpen);
  streamOpen = false;
  ++aborts;
  return ESP_OK;
}
int esp_ota_end(esp_ota_handle_t handle) {
  assert(handle == 1 && streamOpen);
  streamOpen = false;
  imageEnded = imageValid;
  return imageValid ? ESP_OK : -1;
}
int esp_ota_set_boot_partition(const esp_partition_t* partition) {
  assert(partition == &inactivePartition && imageEnded && !streamOpen);
  bootPartition = partition;
  return ESP_OK;
}
static bool fetchMetadata(const std::string& url, const HttpDownloader::DataCallback& callback) {
  const std::string* payload = &response;
  if (url == "https://api.github.com/repos/Sichroteph/YACP/releases?per_page=30&page=1") {
    payload = &betaResponse;
    ++betaPages;
  } else if (url == "https://api.github.com/repos/Sichroteph/YACP/releases?per_page=30&page=2") {
    payload = &secondPage;
    ++betaPages;
  } else {
    assert(url == "https://api.github.com/repos/Sichroteph/YACP/releases/latest");
  }
  if (!metadataWorks) return false;
  for (size_t i = 0; i < payload->size(); i += 7)
    if (!callback(reinterpret_cast<const uint8_t*>(payload->data()+i), std::min<size_t>(7, payload->size()-i))) return false;
  return true;
}
// No downloadToFile or flashFromSdPath is linked. A return to SD staging fails the test build.
bool HttpDownloader::fetchUrl(const std::string& url, const DataCallback& callback, const std::string&,
                              const std::string&, const std::vector<Header>&) {
  if (url.starts_with("https://api.github.com/")) return fetchMetadata(url, callback);
  requestedDownload = url;
  ++downloadCalls;
  assert(streamOpen);
  freeink::FetchSink sink;
  sink.write = callback;
  const auto result = freeink::fetchResumable(url, {}, nullptr, sink);
  lastDownloadStatus = result.status;
  return result.complete;
}
int HttpDownloader::lastStatus() { return lastDownloadStatus; }
static constexpr bool isA4 =
#if FREEINK_DEVICE_EEGO_A4
    true;
#else
    false;
#endif

uint16_t firmware_flash::runningPartitionChipId() { return isA4 ? 9 : 5; }

static std::string hash(const std::vector<uint8_t>& image) {
  unsigned char digest[32]; SHA256(image.data(),image.size(),digest);
  char out[65]; for (unsigned i=0;i<32;++i) std::sprintf(out+i*2,"%02x",digest[i]);
  return "sha256:" + std::string(out);
}
static void setup(const char* embedded = "1.7.3-yacp-tiny", const char* asset = "YACP-1.7.3-yacp-tiny.bin",
                  const char* board = "CROSSPOINT-BOARD-V1:x4;", uint8_t chip = 5) {
  downloadImage.assign(70000,0);
  downloadImage[0] = 0xe9;
  downloadImage[12] = chip;
  const uint32_t magic = 0xabcd5432;
  std::memcpy(downloadImage.data() + 32, &magic, sizeof(magic));
  std::memcpy(downloadImage.data()+48, embedded, std::strlen(embedded)+1);
  std::memcpy(downloadImage.data() + 80, "YACP", sizeof("YACP"));
  // The fake CDN splits the board tag between chunks.
  std::memcpy(downloadImage.data() + 142, board, std::strlen(board));
  response = "{\"tag_name\":\"v1.7.3-yacp\",\"assets\":[{\"name\":\"" + std::string(asset) +
    "\",\"size\":70000,\"digest\":\"" + hash(downloadImage) +
    "\",\"browser_download_url\":\"https://github.com/Sichroteph/YACP/releases/download/v1.7.3-yacp/" + asset + "\"}]}";
  metadataWorks = partitionAvailable = writeWorks = imageValid = true;
  streamOpen = imageEnded = false;
  inactivePartition.size = 0x640000;
  bootPartition = &runningPartition;
  inactiveImage.clear();
  aborts = downloadCalls = HttpFixture::cdnRequests = 0;
  HttpFixture::image = &downloadImage;
  HttpFixture::interrupt = false;
}
static std::string asset(const std::string& tag, const std::string& name, const std::string& digest) {
  return "{\"name\":\"" + name + "\",\"size\":70000,\"digest\":\"" + digest +
      "\",\"browser_download_url\":\"https://github.com/Sichroteph/YACP/releases/download/" + tag + "/" + name + "\"}";
}
static std::string release(const std::string& tag, const std::string& assets, bool draft = false, bool beta = true) {
  return "{\"assets\":[" + assets + "],\"tag_name\":\"" + tag + "\",\"draft\":" + (draft ? "true" : "false") +
      ",\"prerelease\":" + (beta ? "true" : "false") + "}";
}
static void checkBeta() {
  using Channel = OtaUpdater::Channel;
  setup("2.0.0-yacp.876-tiny");
  const auto sum = hash(downloadImage);
  const auto legacy = asset("v2.0.0-yacp.877", "YACP-2.0.0-yacp.876-X3-X4-Original.bin", sum);
  const auto pro = asset("v2.0.0-yacp.877", "YACP-2.0.0-yacp.877-X4-Pro.bin", sum);
  const auto low = asset("v2.0.0-yacp.834", "YACP-2.0.0-yacp.833-X3-X4-Original.bin", sum);
  const auto fix = asset("v2.0.0-yacp.834", "YACP-2.0.0-yacp.840-X3-X4-Original.bin", sum);
  const auto draft = asset("v2.0.0-yacp.999", "YACP-2.0.0-yacp.999-tiny.bin", sum);
  const auto stable = asset("v2.1.0-yacp", "YACP-2.1.0-yacp-tiny.bin", sum);
  const auto shortRelease = release("v2.0.0-yacp.834", fix + "," + low);
  const auto expectedRelease = release("v2.0.0-yacp.877", pro + "," + legacy);
  betaResponse = "[" + expectedRelease + "," + shortRelease + "," +
      release("v2.0.0-yacp.999", draft, true) + "," + release("v2.1.0-yacp", stable, false, false) + "]";
  OtaUpdater updater;
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::OK);
  assert(updater.getLatestVersion() == "2.0.0-yacp.876" && updater.isUpdateNewer() && betaPages == 1);
  assert(updater.installUpdate() == OtaUpdater::OK);
  assert(requestedDownload.ends_with("/v2.0.0-yacp.877/YACP-2.0.0-yacp.876-X3-X4-Original.bin"));
  assert(bootPartition == &inactivePartition && inactiveImage == downloadImage && HttpFixture::cdnRequests == 1);
  bootPartition = &runningPartition;

  betaResponse = "[" + shortRelease + "]";
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::OK && updater.getLatestVersion() == "2.0.0-yacp.840");
  betaResponse = "[" + release("v2.0.0-yacp.877", pro) + "]";
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::NO_UPDATE && !updater.isUpdateNewer());
  betaResponse = "[" + release("v2.0.0-yacp.999", draft, true) + "]";
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::NO_UPDATE);
  betaResponse = "[" + release("v2.0.0-yacp.834", legacy) + "]";
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::JSON_PARSE_ERROR);
  betaResponse = "[" + release("v2.0.0-yacp.877", asset("v2.0.0-yacp.877",
      "YACP-2.0.0-yacp.876-X3-X4-Original.bin", "")) + "]";
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::JSON_PARSE_ERROR);
  betaResponse = "[" + expectedRelease + ",]";
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::JSON_PARSE_ERROR);
  betaResponse = "[{\"draft\":false,\"assets\":[]}]";
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::JSON_PARSE_ERROR);
  betaResponse = "[" + release("v2.0.0-yacp.877", legacy + "," + legacy) + "]";
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::JSON_PARSE_ERROR);
  betaResponse = "[" + expectedRelease + "]";
  betaResponse.insert(2, "\"body\":\"" + std::string(12000, 'a') + "\",");
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::OK);
  betaResponse = "[";
  for (unsigned index = 0; index < 30; ++index) {
    if (index) betaResponse += ",";
    betaResponse += shortRelease;
  }
  betaResponse += "]";
  secondPage = "[" + expectedRelease + "]";
  betaPages = 0;
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::OK && betaPages == 2);
  assert(updater.getLatestVersion() == "2.0.0-yacp.876");
  betaResponse = "[" + expectedRelease + "]";
  betaResponse.insert(2, "\"body\":\"" + std::string(1024 * 1024, 'x') + "\",");
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::JSON_PARSE_ERROR && !updater.isUpdateNewer());
  betaResponse = "[{}";
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::JSON_PARSE_ERROR && !updater.isUpdateNewer());
  betaResponse = "[" + release("v1.7.2-yacp.168", asset("v1.7.2-yacp.168",
      "YACP-1.7.2-yacp.168-tiny.bin", sum)) + "]";
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::OK && !updater.isUpdateNewer());
  assert(updater.installUpdate() == OtaUpdater::UPDATE_OLDER_ERROR && bootPartition == &runningPartition);
}
static void rejected(OtaUpdater::OtaUpdaterError error) {
  OtaUpdater updater; assert(updater.checkForUpdate()==OtaUpdater::OK);
  assert(updater.installUpdate() == error && bootPartition == &runningPartition && !streamOpen);
}
static void checkA4() {
  using Channel = OtaUpdater::Channel;
  constexpr char stableTag[] = "v2.1.0-yacp";
  constexpr char a4Asset[] = "YACP-2.1.0-yacp-eego_a4.bin";
  constexpr char a4Board[] = "CROSSPOINT-BOARD-V1:eego_a4;";
  setup("2.1.0-yacp-eego_a4", a4Asset, a4Board, 9);
  const auto sum = hash(downloadImage);
  const auto own = asset(stableTag, a4Asset, sum);
  const auto other = asset(stableTag, "YACP-2.1.0-yacp.10531-x4c.bin", sum) + "," +
                     asset(stableTag, "YACP-2.1.0-yacp.10532-x4pro.bin", sum) + "," +
                     asset(stableTag, "YACP-2.1.0-yacp.10533-tiny.bin", sum);
  response = release(stableTag, other + "," + own, false, false);
  OtaUpdater updater;
  assert(updater.checkForUpdate(Channel::Stable) == OtaUpdater::OK && updater.isUpdateNewer());
  assert(updater.getLatestVersion() == "2.1.0-yacp");
  assert(updater.installUpdate() == OtaUpdater::OK);
  assert(requestedDownload.ends_with(std::string("/") + stableTag + "/" + a4Asset));
  assert(bootPartition == &inactivePartition && inactiveImage == downloadImage && HttpFixture::cdnRequests == 1);

  constexpr char betaTag[] = "v2.1.0-yacp.10521";
  constexpr char betaAsset[] = "YACP-2.1.0-yacp.10521-eego_a4.bin";
  setup("2.1.0-yacp.10521-eego_a4", betaAsset, a4Board, 9);
  const auto betaSum = hash(downloadImage);
  const auto older = release("v2.1.0-yacp.10517", asset("v2.1.0-yacp.10517", "YACP-2.1.0-yacp.10517-eego_a4.bin", betaSum));
  const auto same = release("v2.1.0-yacp.10518", asset("v2.1.0-yacp.10518", "YACP-2.1.0-yacp.10518-eego_a4.bin", betaSum));
  const auto draft = release("v2.1.0-yacp.10530", asset("v2.1.0-yacp.10530", "YACP-2.1.0-yacp.10530-eego_a4.bin", betaSum), true);
  betaResponse = "[" + older + "," + draft + "," + release(stableTag, own, false, false) + "," +
      release(betaTag, other + "," + asset(betaTag, betaAsset, betaSum)) + "]";
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::OK && updater.isUpdateNewer());
  assert(updater.getLatestVersion() == "2.1.0-yacp.10521" && updater.installUpdate() == OtaUpdater::OK);
  assert(requestedDownload.ends_with(std::string("/") + betaTag + "/" + betaAsset));
  assert(bootPartition == &inactivePartition && inactiveImage == downloadImage);

  for (const auto& releaseEntry : {older, same}) {
    betaResponse = "[" + releaseEntry + "]";
    assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::OK && !updater.isUpdateNewer());
    const unsigned before = downloadCalls;
    assert(updater.installUpdate() == OtaUpdater::UPDATE_OLDER_ERROR && downloadCalls == before);
  }
  response = release(stableTag, other, false, false);
  assert(updater.checkForUpdate(Channel::Stable) == OtaUpdater::NO_UPDATE && !updater.isUpdateNewer());
  betaResponse = "[" + release(betaTag, other) + "," + draft + "]";
  assert(updater.checkForUpdate(Channel::Beta) == OtaUpdater::NO_UPDATE && !updater.isUpdateNewer());

  const auto reject = [&](const char* board, uint8_t chip, auto error) {
    setup("2.1.0-yacp-eego_a4", a4Asset, board, chip);
    response = release(stableTag, own, false, false);
    rejected(error);
    assert(aborts == 1 && !imageEnded);
  };
  reject("CROSSPOINT-BOARD-V1:x4pro;", 9, OtaUpdater::WRONG_DEVICE_ERROR);
  reject(a4Board, 5, OtaUpdater::WRONG_DEVICE_ERROR);
  setup("2.1.0-yacp-eego_a4", a4Asset, a4Board, 9);
  response = release(stableTag, own, false, false);
  HttpFixture::interrupt = true;
  rejected(OtaUpdater::HTTP_ERROR);
  assert(aborts == 1 && !imageEnded);
  std::puts("EEGO A4 Stable and Beta OTA: passed (mixed catalogues, exact suffix, rollback prevention, install and abort)");
}

int main(int argc, char** argv) {
  if constexpr (isA4) {
    assert(argc == 1);
    checkA4();
    return 0;
  }
  if (argc==2) {
    std::ifstream file(argv[1]); assert(file);
    response.assign(std::istreambuf_iterator<char>(file),{});
    OtaUpdater updater;
    assert(updater.checkForUpdate()==OtaUpdater::OK);
    assert(!updater.isUpdateNewer());
    assert(updater.installUpdate()==OtaUpdater::UPDATE_OLDER_ERROR);
    assert(downloadCalls == 0 && bootPartition == &runningPartition);
    std::puts("Real release metadata parsed; older release cannot install"); return 0;
  }
  setup(); OtaUpdater updater; assert(updater.checkForUpdate()==OtaUpdater::OK && updater.isUpdateNewer());
  unsigned callbacks=0;
  assert(updater.installUpdate([](void* p){++*static_cast<unsigned*>(p);}, &callbacks)==OtaUpdater::OK);
  assert(bootPartition == &inactivePartition && inactiveImage == downloadImage && HttpFixture::cdnRequests == 1);
  assert(callbacks == 101 && updater.getProcessedSize() == updater.getTotalSize());
  // A failed second check must clear the first candidate.
  metadataWorks=false; assert(updater.checkForUpdate()==OtaUpdater::HTTP_ERROR);
  assert(!updater.isUpdateNewer() && updater.installUpdate()==OtaUpdater::UPDATE_OLDER_ERROR);
  setup(); downloadImage.pop_back(); rejected(OtaUpdater::HTTP_ERROR); assert(aborts == 1);
  setup(); HttpFixture::interrupt = true; rejected(OtaUpdater::HTTP_ERROR);
  assert(aborts == 1 && inactiveImage.size() == 73 && HttpFixture::cdnRequests == 2 && !imageEnded);
  setup(); writeWorks = false; rejected(OtaUpdater::INTERNAL_UPDATE_ERROR); assert(aborts == 1);
  setup(); imageValid = false; rejected(OtaUpdater::INTERNAL_UPDATE_ERROR); assert(!imageEnded && aborts == 0);
  setup(); partitionAvailable=false; rejected(OtaUpdater::INTERNAL_UPDATE_ERROR); assert(downloadCalls==0);
  setup(); response.pop_back(); assert(updater.checkForUpdate()==OtaUpdater::JSON_PARSE_ERROR);
  setup(); response.replace(response.find("sha256:"),7,"sha512:"); assert(updater.checkForUpdate()==OtaUpdater::JSON_PARSE_ERROR);
  setup(); response.replace(response.find("https://github.com"),18,"http://github.com"); assert(updater.checkForUpdate()==OtaUpdater::JSON_PARSE_ERROR);
  setup("1.7.3-yacp-xlarge", "YACP-1.7.3-yacp-xlarge.bin"); assert(updater.checkForUpdate()==OtaUpdater::NO_UPDATE);
  setup("1.7.3-yacp-tiny", "YACP-1.7.3-yacp-tiny.bin", "CROSSPOINT-BOARD-V1:x4pro;");
  rejected(OtaUpdater::WRONG_DEVICE_ERROR);
  setup("1.7.3-yacp-tiny", "YACP-1.7.3-yacp-tiny.bin", "CROSSPOINT-BOARD-V1:x4;", 9);
  rejected(OtaUpdater::WRONG_DEVICE_ERROR);
  checkBeta();
  std::puts("Standard Stable and Beta OTA: passed (SDK redirects, streaming, partition commit and abort)");
}
