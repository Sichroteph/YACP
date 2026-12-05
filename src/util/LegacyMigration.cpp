#include "LegacyMigration.h"

#include <CredentialIntegrity.h>
#include <ObfuscationUtils.h>
#include <ReadingDataPath.h>
#include <esp_mac.h>

#include <array>
#include <cmath>
#include <functional>

#include "BookmarkUtil.h"
#include "LegacyAnchor.h"
#include "LegacyRecoveryStats.h"
#include "LegacySettings.h"
#include "LegacyTextPosition.h"
#include "activities/reader/FinishedBooksIndex.h"

namespace legacy {
namespace {
constexpr uint8_t MARK[] = {'Y', 'A', 'C', 'P', 'M', 'I', 'G', 1};
constexpr uint8_t RECEIPT_MARK[] = {'Y', 'A', 'C', 'P', 'R', 'C', 'P', 2};
constexpr uint8_t TEXT_RECEIPT_MARK[] = {'Y', 'T', 'X', 1};
constexpr char CHECKED[] = "/.crosspoint/data-checked-v3";
constexpr char BOOK_MOVE[] = "/book-move.bin";
bool failed = false;
bool backupFailed = false;

bool useIsolatedReading() {
  LOG_ERR("MIG", "Import incomplete; keeping originals and using isolated reading data");
  reading_data::isolated = true;
  if (!Storage.ensureDirectoryExists(reading_data::fallbackRoot)) {
    LOG_ERR("MIG", "Cannot create reading-data directory; reading remains available");
  }
  failed = false;
  return true;
}

uint32_t gccHash(const std::string& path) {
  const auto* data = reinterpret_cast<const uint8_t*>(path.data());
  constexpr uint32_t m = 0x5bd1e995;
  uint32_t h = 0xc70f6907u ^ path.size();
  size_t i = 0;
  for (; i + 4 <= path.size(); i += 4) {
    uint32_t k = u32(data + i) * m;
    k = (k ^ (k >> 24)) * m;
    h = h * m ^ k;
  }
  if (i < path.size()) {
    uint32_t tail = 0;
    for (unsigned shift = 0; i < path.size(); ++i, shift += 8) tail |= uint32_t(data[i]) << shift;
    h = (h ^ tail) * m;
  }
  h = (h ^ (h >> 13)) * m;
  return h ^ (h >> 15);
}
bool marker(const std::string& path) {
  auto f = Storage.open(path.c_str());
  uint8_t data[sizeof(MARK)];
  return f && f.size() == sizeof(MARK) && f.read(data, sizeof(data)) == sizeof(data) &&
         !memcmp(data, MARK, sizeof(data)) && f.close();
}

struct Migration {
  Io io;
  char sourceVersion[64]{};
  char name[256]{};
  char line[1024]{};
  int sdRange = 0;
  unsigned books = 0, positions = 0, reviews = 0;
  std::unique_ptr<Anchor> anchor;
  // Boot/maintenance only. Reused for each book, never retained by a reader.
  uint8_t sourceReceipt[160]{};
  bool inspecting = false, reentry = false, repairNeeded = false, textOnly = false;
  const char* liveSource = "/.crosspoint";
  const char* sourceRoot = ORIGINAL;
  const char* targetRoot = STAGING;
  bool retryingFallback = false;
  const char* fallbackComparisonRoot = nullptr;
  static constexpr const char* RECOVERY = "/.yacp-recovery-v1/pending";
  static constexpr const char* RECOVERED = "/.yacp-reading-v1/recovery-complete-v1";
  static constexpr const char* REPAIR = "/.yacp-reentry-v2/pending";
  static constexpr const char* REPAIR_SOURCE = "/.yacp-reentry-v2/pending/original";
  static constexpr const char* REPAIR_TARGET = "/.yacp-reentry-v2/pending/staging";
  static constexpr const char* SOURCE_BACKUP = "/.yacp-source-backup/original";
  static constexpr const char* SOURCE_BACKUP_PENDING = "/.yacp-source-backup/pending";
  static constexpr const char* UPGRADE_BACKUP = "/.yacp-source-backup/pre-crosspoint-2.0";
  static constexpr const char* UPGRADE_BACKUP_PENDING = "/.yacp-source-backup/pre-crosspoint-2.0.pending";
  static constexpr const char* NATIVE_SETTINGS = "/.crosspoint/settings.json";
  static constexpr const char* CROSSINK_SETTINGS = "/.crosspoint/crossink-settings.json";

  int readSmall(const std::string& path, uint8_t* bytes, size_t capacity, bool prefix = false) {
    auto file = Storage.open(path.c_str());
    if (!file) return -1;
    const auto size = prefix ? capacity : file.size();
    const bool valid = !file.isDirectory() && size <= capacity && file.size() >= size;
    const bool read = valid && file.read(bytes, size) == int(size);
    const bool closed = file.close();
    if (!read || !closed) {
      LOG_ERR("MIG", "Cannot read bounded data record: %s", path.c_str());
      return -1;
    }
    return int(size);
  }
  bool sameBytes(const std::string& path, const uint8_t* bytes, size_t size) {
    return readSmall(path, io.a, size) == int(size) && !memcmp(io.a, bytes, size);
  }
  bool removeStaged(const std::string& path) {
    // Only the disposable, inactive copy is replaced. The full source tree
    // remains intact in REPAIR_SOURCE through every interruption.
    if (path.rfind(std::string(REPAIR_TARGET) + "/", 0) != 0) return false;
    return !Storage.exists(path.c_str()) || Storage.remove(path.c_str());
  }
  std::string nextSnapshot(const char* root) {
    for (unsigned index = 1; index; ++index) {
      const auto path = std::string(root) + "/" + std::to_string(index);
      if (!Storage.exists(path.c_str())) return path;
    }
    return {};
  }
  bool repairWifi() {
    const std::string path = std::string(liveSource) + "/wifi.json";
    if (!Storage.exists(path.c_str())) return true;
    JsonMemory memory;
    JsonDocument doc(&memory);
    if (!io.readJson(path, doc) || !doc["credentials"].is<JsonArray>() || doc["credentials"].size() > 8) return false;
    bool changed = false;
    for (JsonVariant entry : doc["credentials"].as<JsonArray>()) {
      if (!entry.is<JsonObject>()) return false;
      JsonObject row = entry.as<JsonObject>();
      const char* ssid = row["ssid"] | "";
      if (!*ssid || strlen(ssid) > 32 || row["ssid"].as<JsonString>().size() != strlen(ssid)) return false;
      bool ok = false, tooLong = false;
      const char* encoded = row["password_obf"] | "";
      auto value = *encoded ? obfuscation::deobfuscateFromBase64(encoded, 72, &ok, &tooLong) : std::string();
      if (!*encoded) ok = true;
      if (!ok || tooLong) return false;
      const bool wrapped = value.size() >= 4 && !memcmp(value.data(), "CPV1", 4);
      const bool length = !row["password_len"].isNull(), checksum = !row["password_crc32"].isNull();
      if (length != checksum ||
          (length && (!row["password_len"].is<unsigned>() || !row["password_crc32"].is<uint32_t>())))
        return false;
      if (length && (row["password_len"].as<size_t>() != value.size() ||
                     row["password_crc32"].as<uint32_t>() != credential_integrity::crc32(value)))
        return false;
      if (!wrapped) {
        if (value.size() > 64 || value.find('\0') != std::string::npos) return false;
        continue;  // Retain valid manually entered native credentials byte for byte.
      }
      // Reuse the first-migration validator and encoder, including the
      // factory-bound CPV1 checksum. Only this cold path decodes twice.
      value.clear();
      if (!credential(row, true)) return false;
      changed = true;
    }
    if (!changed) return true;
    repairNeeded = true;
    if (inspecting) return true;
    const std::string target = std::string(REPAIR_TARGET) + "/wifi.json";
    if (!removeStaged(target) || !io.writeJson(target, doc)) return false;
    LOG_INF("MIG", "Converted validated YACP WiFi credentials");
    checkpoint("reentry-wifi");
    return true;
  }
  struct TextRecord {
    // Marker, progress length, 6 progress bytes, reserved byte, source file
    // size, checked raw byte offset, and checksum. All fields are little-endian.
    uint8_t receipt[24]{};
    uint32_t size() const { return u32(receipt + 12); }
    uint32_t offset() const { return u32(receipt + 16); }
  };
  bool readTextOffset(const std::string& source, uint32_t fileSize, uint16_t page, uint32_t& offset) {
    auto index = Storage.open((source + "/index.bin").c_str());
    if (!index) return false;
    uint8_t header[30];
    const bool validHeader =
        readAt(index, 0, header, sizeof(header)) && !memcmp(header, "ITXT\3", 5) && u32(header + 5) == fileSize;
    const uint32_t count = validHeader ? u32(header + 26) : 0;
    bool valid = page < count && uint64_t(count) * 4 + sizeof(header) == index.size();
    uint32_t previous = 0;
    for (uint32_t start = 0; valid && start < count;) {
      const uint32_t entries = std::min<uint32_t>(count - start, sizeof(io.a) / 4);
      if (index.read(io.a, entries * 4) != static_cast<int>(entries * 4)) {
        valid = false;
        break;
      }
      for (uint32_t i = 0; i < entries; ++i) {
        const uint32_t value = u32(io.a + i * 4);
        if ((start + i == 0 && value != 0) || value < previous || value > fileSize) {
          valid = false;
          break;
        }
        if (start + i == page) offset = value;
        previous = value;
      }
      start += entries;
      delay(1);
    }
    return index.close() && valid;
  }
  bool readTextRecord(const std::string& path, const std::string& source, TextRecord& record) {
    const std::string identity = source + "/migration-source-path";
    if (Storage.exists(identity.c_str()) && (readSmall(identity, io.b, sizeof(io.b)) != static_cast<int>(path.size()) ||
                                             memcmp(io.b, path.data(), path.size())))
      return false;
    const int length = readSmall(source + "/progress.bin", record.receipt + 5, 6);
    if (length != 4 && length != 6) return false;
    auto book = Storage.open(path.c_str());
    if (!book) return false;
    const auto size = book.size();
    if (!book.close() || size >= UINT32_MAX) return false;
    uint32_t rawOffset = 0;
    if (length == 6) {
      rawOffset = u32(record.receipt + 7);
    } else if (!readTextOffset(source, size, u16(record.receipt + 5), rawOffset)) {
      return false;
    }
    if (rawOffset > size) return false;
    memcpy(record.receipt, TEXT_RECEIPT_MARK, sizeof(TEXT_RECEIPT_MARK));
    record.receipt[4] = length;
    put32(record.receipt + 12, size);
    put32(record.receipt + 16, rawOffset);
    put32(record.receipt + 20, hash32(record.receipt, 20));
    return true;
  }
  std::optional<uint32_t> textAnchor(const std::string& path, const TextRecord& record) {
    auto book = Storage.open(path.c_str());
    if (!book) return std::nullopt;
    if (book.size() != record.size()) {
      book.close();
      return std::nullopt;
    }
    size_t pos = 0, available = 0;
    unsigned blocks = 0;
    const auto anchor = txt::visibleOffset(record.offset(), record.size(), [&]() -> int {
      if (pos == available) {
        const int read = book.read(io.a, sizeof(io.a));
        if (read <= 0) return -1;
        available = static_cast<size_t>(read);
        pos = 0;
        if (++blocks % 16 == 0) delay(1);
      }
      return io.a[pos++];
    });
    return book.close() ? anchor : std::nullopt;
  }
  bool copyTextStats(const std::string& source, const std::string& target, const std::string& native = {},
                     const std::string& preferred = {}) {
    for (const char* stat :
         {"stats.bin", "stats_v2.bin", "stats_v3.bin", "stats_v4.bin", "stats_v5.bin", "stats_v6.bin"}) {
      for (const char* suffix : {"", ".bak"}) {
        const std::string file = std::string("/") + stat + suffix;
        if ((!native.empty() && Storage.exists((native + file).c_str())) ||
            (!preferred.empty() && Storage.exists((preferred + file).c_str())))
          continue;
        const std::string from = source + file;
        if (Storage.exists(from.c_str()) && !io.copy(from, target + file)) return false;
      }
    }
    return true;
  }
  bool retireTextCache(const std::string& key) {
    const std::string staged = std::string(REPAIR_TARGET) + "/" + key;
    const std::string retired = std::string(REPAIR) + "/retired-txt/" + key;
    // Keep the original and the retired copy in the same repair history.
    // A later rename, deletion or reuse of the old book path must never
    // activate this retired position again.
    if (Storage.exists(retired.c_str())) return !Storage.exists(staged.c_str());
    if (io.parent(retired) && Storage.rename(staged.c_str(), retired.c_str())) return true;
    LOG_ERR("MIG", "Cannot retire old plain text cache: %s", key.c_str());
    return false;
  }
  bool repairText(const std::string& path) {
    // A pending move can put the old cache at the destination while the
    // book itself still has its original path. Scan again after recovery.
    if (Storage.exists((std::string(liveSource) + BOOK_MOVE).c_str())) return true;
    const auto pathKey = std::to_string(std::hash<std::string>{}(path));
    const std::string keys[] = {"txt_" + pathKey, "txt_" + std::to_string(pathHash(path))};
    TextRecord records[2];
    bool seen[2]{};
    bool changed[2]{};
    bool acknowledged = true;
    std::optional<uint32_t> anchor;
    for (unsigned i = 0; i < 2; ++i) {
      if (i && keys[i] == keys[0]) break;
      const std::string source = std::string(liveSource) + "/" + keys[i];
      if (!Storage.exists((source + "/progress.bin").c_str())) continue;
      seen[i] = true;
      if (!readTextRecord(path, source, records[i])) {
        LOG_ERR("MIG", "Plain text position requires review: %s", path.c_str());
        return false;
      }
      const std::string receipt = std::string(liveSource) + "/txt-receipts/" + keys[i];
      const bool known = Storage.exists(receipt.c_str());
      if (known) {
        if (readSmall(receipt, io.b, sizeof(records[i].receipt)) != sizeof(records[i].receipt) ||
            memcmp(io.b, TEXT_RECEIPT_MARK, sizeof(TEXT_RECEIPT_MARK)) || u32(io.b + 20) != hash32(io.b, 20)) {
          LOG_ERR("MIG", "Corrupt plain text position receipt: %s", path.c_str());
          return false;
        }
        if (!memcmp(io.b, records[i].receipt, sizeof(records[i].receipt))) continue;
      }
      acknowledged = acknowledged && known;
      changed[i] = true;
      const auto candidate = textAnchor(path, records[i]);
      if (!candidate || (anchor && anchor != candidate)) {
        LOG_ERR("MIG", "Unresolved plain text anchor: %s", path.c_str());
        return false;
      }
      anchor = candidate;
    }
    if (!seen[0] && !seen[1]) return true;

    const std::string native = std::string(liveSource) + "/epub_" + pathKey;
    const std::string nativeProgress = native + "/progress.bin";
    bool sameAnchor = false;
    if (anchor && Storage.exists(nativeProgress.c_str())) {
      uint8_t previous[10]{};
      const int size = readSmall(nativeProgress, previous, sizeof(previous));
      if (size != 4 && size != 6 && size != 10) return false;
      const bool meaningful = u16(previous) || u16(previous + 2) || u32(previous + 6);
      sameAnchor = size == 10 && !u16(previous) && u32(previous + 6) == *anchor;
      if (meaningful && !sameAnchor && !acknowledged) {
        LOG_ERR("MIG", "Conflicting native and old plain text positions: %s", path.c_str());
        return false;
      }
    }
    repairNeeded = true;
    if (inspecting) return true;

    const std::string target = std::string(REPAIR_TARGET) + "/epub_" + pathKey;
    uint8_t result[10]{};
    if (anchor && !sameAnchor) {
      put32(result + 6, *anchor);
      if (!removeStaged(target + "/progress.bin") || !io.append(target + "/progress.bin", result, sizeof(result)))
        return false;
    }
    const std::string firstSource = changed[0] ? std::string(liveSource) + "/" + keys[0] : std::string();
    for (unsigned i = 0; i < 2; ++i) {
      if (changed[i]) {
        const std::string receipt = std::string(REPAIR_TARGET) + "/txt-receipts/" + keys[i];
        if (!copyTextStats(std::string(liveSource) + "/" + keys[i], target, native, i ? firstSource : std::string()) ||
            !removeStaged(receipt) || !io.append(receipt, records[i].receipt, sizeof(records[i].receipt)))
          return false;
      }
      if (seen[i] && !retireTextCache(keys[i])) return false;
    }
    checkpoint("reentry-text");
    return true;
  }
  bool repairBook(const std::string& path, const char* kind) {
    if (!strcmp(kind, "txt")) return repairText(path);
    if (textOnly) return true;
    const std::string key = std::string(kind) + "_" + std::to_string(pathHash(path));
    const std::string native = std::string(kind) + "_" + std::to_string(std::hash<std::string>{}(path));
    const std::string source = std::string(liveSource) + "/" + key;
    if (key == native || !Storage.exists((source + "/progress.bin").c_str())) return true;
    memset(sourceReceipt, 0, sizeof(sourceReceipt));
    memcpy(sourceReceipt, RECEIPT_MARK, sizeof(RECEIPT_MARK));
    const int size = readSmall(source + "/progress.bin", sourceReceipt + 9, 10);
    if (size != 4 && size != 6 && size != 10) return false;
    sourceReceipt[8] = size;
    unsigned mode = 0;
    if (Storage.exists((source + "/reader_settings.bin").c_str())) {
      const int profileSize = readSmall(source + "/reader_settings.bin", sourceReceipt + 20, 86);
      if (profileSize != 3 && profileSize != 86) return false;
      sourceReceipt[19] = profileSize;
      if ((profileSize == 3 && sourceReceipt[20] != 1) ||
          (profileSize == 86 && (sourceReceipt[20] != 2 || (sourceReceipt[21] & ~7))))
        return false;
      if (sourceReceipt[20] == 2 && (sourceReceipt[21] & 4)) mode = sourceReceipt[24];
      if (mode > 2) return false;
    }
    const auto chapter = section(source, u16(sourceReceipt + 9), mode);
    if (Storage.exists(chapter.c_str())) {
      if (readSmall(chapter, sourceReceipt + 107, 44, true) != 44) return false;
      sourceReceipt[106] = 44;
    }
    put32(sourceReceipt + 151, hash32(sourceReceipt, 151));
    const std::string receipt = "/legacy-receipts/" + key;
    const bool hasReceipt = Storage.exists((std::string(liveSource) + receipt).c_str());
    const bool known =
        hasReceipt &&
        readSmall(std::string(liveSource) + receipt, io.b, sizeof(sourceReceipt)) == sizeof(sourceReceipt) &&
        !memcmp(io.b, RECEIPT_MARK, sizeof(RECEIPT_MARK)) && u32(io.b + 151) == hash32(io.b, 151);
    if (hasReceipt && !known) {
      LOG_ERR("MIG", "Corrupt source receipt; refusing progress replay");
      return false;
    }
    if (sameBytes(std::string(liveSource) + receipt, sourceReceipt, sizeof(sourceReceipt))) return true;
    repairNeeded = true;
    if (inspecting) return true;
    if (strcmp(kind, "epub")) {
      LOG_ERR("MIG", "Mixed non-EPUB position requires review: %s", path.c_str());
      return false;
    }
    auto epub = makeUniqueNoThrow<Epub>(path, REPAIR_TARGET);
    if (!epub || !epub->load(true, true)) return false;
    const std::string target = std::string(REPAIR_TARGET) + "/" + native;
    const std::string scratch = std::string(REPAIR) + "/candidates/" + native;
    if (!progress(*epub, source, scratch, mode)) return false;
    uint8_t candidate[10]{};
    if (readSmall(scratch + "/progress.bin", candidate, sizeof(candidate)) != sizeof(candidate)) return false;
    uint8_t previous[10]{};
    bool meaningful = false;
    if (Storage.exists((std::string(liveSource) + "/" + native + "/progress.bin").c_str())) {
      const int count = readSmall(std::string(liveSource) + "/" + native + "/progress.bin", previous, sizeof(previous));
      if (count != 4 && count != 6 && count != 10) return false;
      meaningful = u16(previous) || u16(previous + 2) || u32(previous + 6);
      // A previous receipt proves the legacy writer changed after our last
      // conversion. Without one, two different useful positions are ambiguous.
      if (meaningful && !known &&
          (count != 10 || u16(previous) != u16(candidate) || u32(previous + 6) != u32(candidate + 6))) {
        LOG_ERR("MIG", "Conflicting native/legacy positions; originals retained: %s", path.c_str());
        return false;
      }
    }
    if (!removeStaged(target + "/progress.bin") || !io.append(target + "/progress.bin", candidate, sizeof(candidate)))
      return false;
    for (const char* stat :
         {"stats.bin", "stats_v2.bin", "stats_v3.bin", "stats_v4.bin", "stats_v5.bin", "stats_v6.bin"}) {
      for (const char* suffix : {"", ".bak"}) {
        const std::string from = source + "/" + stat + suffix;
        const std::string to = target + "/" + stat + suffix;
        if (!Storage.exists(from.c_str())) continue;
        // Existing meaningful native statistics are never replaced silently.
        if (meaningful && Storage.exists(to.c_str())) continue;
        if (!removeStaged(to) || !io.copy(from, to)) return false;
      }
    }
    if (!removeStaged(std::string(REPAIR_TARGET) + receipt) ||
        !io.append(std::string(REPAIR_TARGET) + receipt, sourceReceipt, sizeof(sourceReceipt)))
      return false;
    checkpoint("reentry-book");
    return true;
  }
  bool inspectCurrent() {
    inspecting = reentry = true;
    repairNeeded = false;
    liveSource = "/.crosspoint";
    const bool ok = (textOnly || repairWifi()) && scan("/");
    inspecting = reentry = false;
    if (!ok) LOG_ERR("MIG", "Current data has an invalid or unresolved legacy format");
    return ok;
  }
  bool recoverCurrent() {
    if (!Storage.exists(REPAIR)) {
      if (!inspectCurrent()) return false;
      if (!repairNeeded) return true;
      if (!Storage.ensureDirectoryExists(REPAIR) || !Storage.rename("/.crosspoint", REPAIR_SOURCE)) return false;
      checkpoint("reentry-original");
    }
    if (!Storage.exists(REPAIR_SOURCE)) {
      // Interruption between mkdir and rename: no data was activated.
      if (!Storage.exists("/.crosspoint") || !Storage.rename("/.crosspoint", REPAIR_SOURCE)) return false;
    }
    if (!Storage.exists("/.crosspoint")) {
      const std::string copied = std::string(REPAIR) + "/copied";
      if (!marker(copied)) {
        if (!copyTree(REPAIR_SOURCE, REPAIR_TARGET) || !io.append(copied, MARK, sizeof(MARK))) return false;
      }
      checkpoint("reentry-copied");
      liveSource = REPAIR_SOURCE;
      reentry = true;
      const bool ready = (textOnly || repairWifi()) && scan("/");
      reentry = false;
      if (!ready || !io.append(std::string(REPAIR) + "/prepared", MARK, sizeof(MARK))) return false;
      checkpoint("reentry-prepared");
      if (!Storage.rename(REPAIR_TARGET, "/.crosspoint")) return false;
      checkpoint("reentry-activated");
    } else if (Storage.exists(REPAIR_TARGET) || !marker(std::string(REPAIR) + "/prepared"))
      return false;
    const auto history = nextSnapshot("/.yacp-reentry-v2/history");
    if (history.empty() || !io.parent(history) || !Storage.rename(REPAIR, history.c_str())) return false;
    LOG_INF("MIG", "Mixed YACP store recovered; original retained at %s", history.c_str());
    return true;
  }
  bool recoverNativeTextIfPresent() {
    // On stock cards without an old TXT cache, avoid scanning the entire
    // library on cold startup. A later boot of the old reader can recreate it.
    auto root = Storage.open("/.crosspoint");
    if (!root || !root.isDirectory()) return false;
    bool found = false;
    while (auto entry = root.openNextFile()) {
      if (!entry.getName(name, sizeof(name))) {
        entry.close();
        root.close();
        return false;
      }
      found = entry.isDirectory() && !strncmp(name, "txt_", 4);
      if (!entry.close()) {
        root.close();
        return false;
      }
      if (found) break;
    }
    return root.close() && (!found || recoverCurrent());
  }
  bool review(const std::string& source, const char* reason) {
    ++reviews;
    LOG_ERR("MIG", "%s: %s (original retained)", source.c_str(), reason);
    const std::string path =
        std::string(targetRoot) + "/migration-review/" + std::to_string(pathHash(source)) + ".json";
    JsonMemory docMemory;
    JsonDocument doc(&docMemory);
    doc["source"] = source.c_str();
    doc["reason"] = reason;
    return io.writeJson(path, doc);
  }
  bool copyTree(const std::string& source, const std::string& target, unsigned depth = 0) {
    if (depth > 12 || source.size() > 480 || target.size() > 480) return false;
    auto dir = Storage.open(source.c_str());
    if (!dir || !dir.isDirectory() || !Storage.ensureDirectoryExists(target.c_str())) return false;
    uint32_t position = 0;
    while (true) {
      if (!dir.seekSet(position)) return false;
      auto item = dir.openNextFile();
      if (!item) {
#ifndef SIMULATOR
        if (dir.hasError()) return false;
#endif
        break;
      }
      const bool directory = item.isDirectory();
      if (!item.getName(name, sizeof(name))) return false;
      const std::string leaf = name;
      position = dir.position();
      if (!item.close() || !dir.close()) return false;
      if (leaf == "." || leaf == ".." || leaf.find('/') != std::string::npos) return false;
      if (!(directory ? copyTree(source + "/" + leaf, target + "/" + leaf, depth + 1)
                      : io.copy(source + "/" + leaf, target + "/" + leaf)))
        return false;
      dir = Storage.open(source.c_str());
      if (!dir) return false;
    }
    return dir.close();
  }
  bool preserveSourceStore(const char* archivePath, const char* pendingPath) {
    if (Storage.exists(archivePath)) {
      auto archive = Storage.open(archivePath);
      return archive && archive.isDirectory() && archive.close() && !Storage.exists(pendingPath);
    }
    if (!copyTree("/.crosspoint", pendingPath)) {
      LOG_ERR("MIG", "Cannot copy source data; check the SD card and free space");
      return false;
    }
    checkpoint("source-backup-copied");
    if (!Storage.rename(pendingPath, archivePath)) {
      LOG_ERR("MIG", "Cannot finalize source data backup");
      return false;
    }
    LOG_INF("MIG", "Pre-update data preserved at %s", archivePath);
    checkpoint("source-backup-published");
    return true;
  }
  bool requireUpgradeBackup() {
    if (!Storage.exists(UPGRADE_BACKUP_PENDING) && (marker(CHECKED) || !Storage.exists(NATIVE_SETTINGS))) return true;
    backupFailed = !preserveSourceStore(UPGRADE_BACKUP, UPGRADE_BACKUP_PENDING);
    return !backupFailed;
  }
  bool isNativeYacp() {
    JsonMemory memory;
    JsonDocument doc(&memory);
    return io.readJson(NATIVE_SETTINGS, doc) &&
           ((doc["yacpReaderFontInitialized"] | false) || !doc["clockDateHasBeenSynced"].isNull());
  }
  bool requireSourceBackup() {
    if (marker(CHECKED) && !Storage.exists(SOURCE_BACKUP_PENDING) && !Storage.exists(UPGRADE_BACKUP_PENDING))
      return true;
    if (!Storage.exists(SOURCE_BACKUP_PENDING) && (Storage.exists(UPGRADE_BACKUP_PENDING) || isNativeYacp()))
      return requireUpgradeBackup();
    backupFailed = !preserveSourceStore(SOURCE_BACKUP, SOURCE_BACKUP_PENDING);
    return !backupFailed;
  }
  bool importCrossInkSettings() {
    if (Storage.exists(NATIVE_SETTINGS)) return true;

    JsonMemory sourceMemory;
    JsonMemory targetMemory;
    JsonDocument source(&sourceMemory);
    JsonDocument target(&targetMemory);
    if (!io.readJson(CROSSINK_SETTINGS, source) || !source.is<JsonObject>()) {
      LOG_ERR("MIG", "Cannot read CrossInk settings; original retained");
      return false;
    }
    if (!convertCrossInkSettings(source, target)) return false;

    constexpr const char* pending = "/.yacp-source-backup/crossink-settings.pending";
    if (!io.writeJson(pending, target) || !Storage.rename(pending, NATIVE_SETTINGS)) {
      LOG_ERR("MIG", "Cannot activate imported CrossInk settings; original retained");
      return false;
    }
    LOG_INF("MIG", "Imported compatible CrossInk settings");
    return true;
  }
  bool settings() {
    JsonMemory docMemory;
    JsonDocument doc(&docMemory);
    if (!io.readJson(std::string(sourceRoot) + "/crossink-settings.json", doc)) return false;
    const char* version = doc["buttonLayoutPromptVersion"] | "";
    if (strlen(version) >= sizeof(sourceVersion)) return false;
    strcpy(sourceVersion, version);
    sdRange = doc["sdFontSizeRange"] | 0;
    if (!convertSettings(doc, sourceVersion, sdRange)) return false;
    // Frozen YACP kept these defaults when the fields were omitted.
    if (doc["trackReadingStats"].isNull()) doc["trackReadingStats"] = 1;
    if (doc["statusBarProgressBarPosition"].isNull()) doc["statusBarProgressBarPosition"] = 0;
    doc["yacpMigrationSchema"] = 1;
    if (!io.writeJson(std::string(targetRoot) + "/settings.json", doc)) return false;
    checkpoint("settings");
    return true;
  }
  bool sharedState() {
    JsonMemory docMemory;
    JsonDocument doc(&docMemory);
    const std::string source = std::string(sourceRoot) + "/state.json";
    if (Storage.exists(source.c_str()) && !io.readJson(source, doc)) return false;
    doc["showBootScreen"] = true;
    doc["lastSleepFromReader"] = false;
    doc["lastSleepRenderedQuickResume"] = false;
    doc["sleepFrameInverted"] = false;
    doc["readerActivityLoadCount"] = 0;
    for (const char* key : {"recentSleepImages", "recentOverlaySleepImages"}) {
      auto ring = doc[key].to<JsonArray>();
      for (unsigned i = 0; i < 16; ++i) ring.add(0);
    }
    for (const char* key : {"recentSleepPos", "recentSleepFill", "recentOverlaySleepPos", "recentOverlaySleepFill"})
      doc[key] = 0;
    return io.writeJson(std::string(targetRoot) + "/state.json", doc);
  }
  bool credential(JsonObject row, bool wifi) {
    const char* encoded = row["password_obf"] | "";
    std::string password;
    if (*encoded) {
      bool ok = false, tooLong = false;
      password = obfuscation::deobfuscateFromBase64(encoded, 4104, &ok, &tooLong);
      if (!ok || tooLong || password.size() < 8 || memcmp(password.data(), "CPV1", 4)) return false;
      uint8_t mac[6];
      if (esp_efuse_mac_get_default(mac) != ESP_OK) return false;
      const uint32_t expected = u32(reinterpret_cast<const uint8_t*>(password.data() + 4));
      const uint32_t actual =
          hash32(reinterpret_cast<const uint8_t*>(password.data() + 8), password.size() - 8, hash32(mac, sizeof(mac)));
      if (expected != actual) return false;
      password.erase(0, 8);
      if (!row["password"].isNull() && password != (row["password"] | "")) return false;
    } else
      password = row["password"] | "";
    if (password.find('\0') != std::string::npos || password.size() > (wifi ? 64u : 4096u)) return false;
    row["password_obf"] = obfuscation::obfuscateToBase64(password);
    row.remove("password");
    if (wifi) {
      row["password_len"] = password.size();
      row["password_crc32"] = credential_integrity::crc32(password);
    }
    return true;
  }
  bool credentials(const char* store, const char* destination = nullptr) {
    const std::string source = std::string(sourceRoot) + "/" + store + ".json";
    JsonMemory docMemory;
    JsonDocument doc(&docMemory);
    const bool wifi = strcmp(store, "wifi") == 0, opds = strcmp(store, "opds") == 0;
    if (!Storage.exists(source.c_str())) {
      if (!opds) return true;
      JsonMemory oldMemory;
      JsonDocument old(&oldMemory);
      if (!io.readJson(std::string(sourceRoot) + "/crossink-settings.json", old)) return false;
      const char* url = old["opdsServerUrl"] | "";
      if (!*url) return true;
      auto row = doc["servers"].to<JsonArray>().add<JsonObject>();
      row["name"] = "OPDS";
      row["url"] = url;
      row["username"] = old["opdsUsername"] | "";
      if (!old["opdsPassword_obf"].isNull())
        row["password_obf"] = old["opdsPassword_obf"];
      else
        row["password"] = old["opdsPassword"] | "";
    } else if (!io.readJson(source, doc)) {
      review(source, "invalid_credential_store");
      return false;
    }
    if (wifi || opds) {
      const char* key = wifi ? "credentials" : "servers";
      if (!doc[key].is<JsonArray>() || doc[key].size() > 8) {
        review(source, "unsupported_credential_store");
        return false;
      }
      for (JsonObject row : doc[key].as<JsonArray>()) {
        // An unreadable device-bound Wi-Fi credential must not hide reading
        // history. Preserve the original store without activating its data.
        if (!credential(row, wifi)) return review(source, "credential_key_or_format_requires_review");
        if (opds) {
          const char* format = row["filenameFormat"] | "author_title";
          if (strcmp(format, "author_title") && strcmp(format, "title_author"))
            return review(source, "unknown_filename_format");
          row["filenameFormat"] = strcmp(format, "title_author") == 0 ? 1 : 0;
        }
      }
    } else {
      if (!credential(doc.as<JsonObject>(), false))
        return review(source, "credential_key_or_format_requires_review");
      if (!strlen(doc["serverUrl"] | "")) doc["serverUrl"] = "https://sync.koreader.rocks:443";
      doc["cfgVersion"] = 2;
      doc["sendMetadata"] = false;
    }
    return io.writeJson(std::string(destination ? destination : targetRoot) + "/" + store + ".json", doc);
  }
  bool nativeWifiCredentials() { return recoverCurrent(); }
  bool globals() {
    if (!settings() || !sharedState()) return false;
    for (const char* file : {"global_stats.bin", "global_stats.bin.bak", "daily_reading.bin", "daily_reading.bin.bak",
                             "finished_books.bin", "finished_books.bin.bak"}) {
      const std::string source = std::string(sourceRoot) + "/" + file;
      if (Storage.exists(source.c_str()) && !io.copy(source, std::string(targetRoot) + "/" + file)) return false;
    }
    for (const char* folder : {"sleep_images", "synced_stats"}) {
      const std::string source = std::string(sourceRoot) + "/" + folder;
      if (Storage.exists(source.c_str()) && !copyTree(source, std::string(targetRoot) + "/" + folder)) return false;
    }
    const std::string recent = std::string(sourceRoot) + "/recent.json";
    if (Storage.exists(recent.c_str())) {
      JsonMemory docMemory;
      JsonDocument doc(&docMemory);
      if (!io.readJson(recent, doc)) return false;
      if (!doc["books"].is<JsonArray>() || doc["books"].size() > 18) return false;
      for (JsonObject book : doc["books"].as<JsonArray>()) book["coverBmpPath"] = "";
      if (!io.writeJson(std::string(targetRoot) + "/recent.json", doc)) return false;
    }
    return credentials("wifi") && credentials("opds") && credentials("koreader");
  }

  bool profile(const std::string& source, const std::string& target, unsigned& mode, bool import = true) {
    mode = 0;
    const std::string path = source + "/reader_settings.bin";
    if (!Storage.exists(path.c_str())) return true;
    uint8_t raw[86];
    auto file = Storage.open(path.c_str());
    if (!file || file.size() > sizeof(raw)) return review(path, "unknown_book_profile");
    const auto size = file.size();
    if (file.read(raw, size) != int(size) || !file.close()) return false;
    if ((size != 3 || raw[0] != 1) && (size != 86 || raw[0] != 2)) return review(path, "unknown_book_profile");
    const uint8_t flags = raw[0] == 1 ? (u16(raw + 1) ? 2 : 0) : raw[1];
    const unsigned seconds = u16(raw + (raw[0] == 1 ? 1 : 2));
    if (flags & ~7 || ((flags & 2) && (seconds < 5 || seconds > 120))) return review(path, "invalid_book_profile");
    if (flags & 4) {
      mode = raw[4];
      if (mode > 2) return review(path, "unknown_render_mode");
    }
    if (!import) return true;
    JsonMemory globalMemory;
    JsonDocument global(&globalMemory);
    if (!io.readJson(std::string(targetRoot) + "/settings.json", global)) return false;
    JsonMemory docMemory;
    JsonDocument doc(&docMemory);
    if ((flags & 1) && size == 86) {
      static constexpr const char* keys[] = {"fontFamily",
                                             "fontSize",
                                             "lineHeightPercent",
                                             "orientation",
                                             "screenMargin",
                                             "publisherPageNumbers",
                                             "paragraphAlignment",
                                             "embeddedStyle",
                                             "hyphenationEnabled",
                                             "textAntiAliasing",
                                             "readerDarkMode",
                                             "imageRendering",
                                             "extraParagraphSpacing",
                                             "forceParagraphIndents",
                                             "bionicReadingEnabled",
                                             "guideReadingEnabled",
                                             "epubRenderMode"};
      for (unsigned i = 0; i < 17; ++i) doc[keys[i]] = raw[5 + i];
      if (!memchr(raw + 22, 0, 64) || strlen(reinterpret_cast<char*>(raw + 22)) > 31)
        return review(path, "unsupported_book_font");
      doc["sdFontFamilyName"] = reinterpret_cast<const char*>(raw + 22);
      if (!convertSettings(doc, sourceVersion, sdRange, true)) return review(path, "book_text_settings_require_review");
      for (JsonPairConst field : doc.as<JsonObjectConst>()) global[field.key()] = field.value();
    }
    if (flags & 2) global["autoPageTurnSeconds"] = seconds;
    static constexpr const char* fields[] = {"fontFamily",
                                             "fontSize",
                                             "lineSpacing",
                                             "lineHeightPercent",
                                             "orientation",
                                             "screenMargin",
                                             "paragraphAlignment",
                                             "embeddedStyle",
                                             "hyphenationEnabled",
                                             "textAntiAliasing",
                                             "readerDarkMode",
                                             "imageRendering",
                                             "extraParagraphSpacing",
                                             "forceParagraphIndents",
                                             "focusReadingEnabled",
                                             "wordSpacing",
                                             "characterSpacing",
                                             "autoPageTurnSeconds",
                                             "guideReadingEnabled",
                                             "publisherPageNumbers"};
    static constexpr uint8_t defaults[] = {0, 14, 1, 0, 0, 5, 0, 1, 0, 1, 0, 0, 1, 0, 0, 100, 2, 30, 0, 0};
    uint8_t output[66]{};
    memcpy(output, "YBRS", 4);
    output[4] = 4;
    put32(output + 5, 1);
    output[9] = flags & 3;
    for (unsigned i = 0; i < 20; ++i) output[10 + i] = global[fields[i]] | defaults[i];
    const char* family = global["sdFontFamilyName"] | "";
    if (strlen(family) > 31) return review(path, "unsupported_book_font");
    strcpy(reinterpret_cast<char*>(output + 30), family);
    put32(output + 62, hash32(output, 62));
    return io.append(
        std::string(targetRoot) + "/book_profiles/" + target.substr(target.rfind('/') + 1) + "/reader_profile.0",
        output, sizeof(output));
  }
  std::string section(const std::string& cache, uint16_t spine, unsigned mode) {
    static constexpr const char* suffix[] = {"", "_balanced", "_light"};
    return cache + "/sections/" + std::to_string(spine) + (mode <= 2 ? suffix[mode] : "_unsupported") + ".bin";
  }
  bool progress(Epub& epub, const std::string& source, const std::string& target, unsigned mode) {
    std::string path = source + "/progress.bin";
    if (retryingFallback) {
      const int length = readSmall(path, io.a, 10);
      if (length != 4 && length != 6 && length != 10) {
        const int backupLength = readSmall(path + ".bak", io.a, 10);
        if (backupLength == 4 || backupLength == 6 || backupLength == 10) path += ".bak";
      }
    }
    if (!Storage.exists(path.c_str())) return true;
    auto f = Storage.open(path.c_str());
    if (!f) return false;
    const auto size = f.size();
    uint8_t data[10]{};
    if (size != 4 && size != 6 && size != 10) {
      return f.close() && review(path, "unknown_progress_format");
    }
    if (f.read(data, size) != int(size) || !f.close()) return false;
    const uint16_t spine = u16(data), page = u16(data + 2);
    if (spine >= epub.getSpineItemsCount()) {
      return review(path, "missing_spine");
    }
    uint32_t offset = size == 10 ? u32(data + 6) : 0;
    if (size != 10 && page != 0) {
      if (!anchor) {
        anchor = makeUniqueNoThrow<Anchor>();
        if (!anchor) return false;
      }
      if (!cachedLine(section(source, spine, mode), page, line, sizeof(line)) ||
          !anchor->find(epub, spine, line, offset)) {
        return review(path, "reading_anchor_requires_review");
      }
    }
    put16(data + 2, 0);
    put16(data + 4, 0);
    put32(data + 6, offset);
    if (!io.append(target + "/progress.bin", data, sizeof(data))) return false;
    ++positions;
    return true;
  }
  bool book(const std::string& path, const char* kind) {
    if (coexistenceScan) return coexistenceBook(path, kind);
    if (reentry) return repairBook(path, kind);
    const std::string key = std::string(kind) + "_";
    std::string source = std::string(sourceRoot) + "/" + key + std::to_string(pathHash(path));
    const auto c3Source = std::string(sourceRoot) + "/" + key + std::to_string(gccHash(path));
    if (retryingFallback && source != c3Source && Storage.exists(source.c_str()) && Storage.exists(c3Source.c_str()) &&
        !sameTree(source, c3Source)) {
      return review(path, "contradictory_legacy_caches");
    }
    if (!Storage.exists(source.c_str())) source = c3Source;
    if (!Storage.exists(source.c_str())) return true;
    std::string counterpart;
    if (fallbackComparisonRoot) {
      const auto other = std::string(fallbackComparisonRoot) + "/" + key;
      const auto fnv = other + std::to_string(pathHash(path)), c3 = other + std::to_string(gccHash(path));
      if (fnv != c3 && Storage.exists(fnv.c_str()) && Storage.exists(c3.c_str()) && !sameTree(fnv, c3))
        return review(path, "contradictory_legacy_caches");
      counterpart = Storage.exists(fnv.c_str()) ? fnv : c3;
    }
    const bool positionChanged = fallbackRecordDiffers(source, counterpart, "progress.bin") ||
                                 fallbackRecordDiffers(source, counterpart, "progress.bin.bak");
    if (positionChanged && !review(path, "legacy_position_conflict_retained")) return false;
    const bool plainText = !strcmp(kind, "txt");
    const std::string target =
        std::string(targetRoot) + "/" + (plainText ? "epub_" : key) + std::to_string(std::hash<std::string>{}(path));
    if (!Storage.ensureDirectoryExists(target.c_str())) return false;
    for (const auto hash : {std::to_string(pathHash(path)), std::to_string(gccHash(path))}) {
      if (Storage.exists((std::string(sourceRoot) + "/" + key + hash).c_str()) &&
          !io.append(std::string(targetRoot) + "/migration-known-caches/" + key + hash,
                     reinterpret_cast<const uint8_t*>(path.data()), path.size()))
        return false;
    }
    // Pin the complete identity, independently of the cache hash.
    if (!io.append(target + "/migration-source-path", reinterpret_cast<const uint8_t*>(path.data()), path.size()))
      return false;
    if (plainText) {
      if (!copyLegacyBookStats(source, counterpart, target)) return false;
      if (positionChanged) return true;
      const std::string saved = source + "/progress.bin";
      if (!Storage.exists(saved.c_str())) return true;
      TextRecord record;
      const auto offset = readTextRecord(path, source, record) ? textAnchor(path, record) : std::nullopt;
      // Preserve the unverified position in the archive and import the rest.
      if (!offset) return review(saved, "text_anchor_requires_review");
      uint8_t result[10]{};
      put32(result + 6, *offset);
      if (!io.append(target + "/progress.bin", result, sizeof(result))) return false;
      ++positions;
      return true;
    }
    if (strcmp(kind, "epub") != 0) return positionChanged || fixedProgress(path, source, target);
    ++books;
    if (!copyLegacyBookStats(source, counterpart, target)) return false;
    const bool profileChanged = fallbackRecordDiffers(source, counterpart, "reader_settings.bin");
    if (profileChanged && !review(source + "/reader_settings.bin", "legacy_book_preferences_conflict_retained"))
      return false;
    unsigned mode = 0;
    if (!profile(source, target, mode, !profileChanged)) return false;
    if (positionChanged) return true;
    if (legacyEpubAnchorDiffers(source, counterpart, mode)) return review(path, "legacy_anchor_conflict_retained");
    auto epub = makeUniqueNoThrow<Epub>(path, targetRoot);
    if (!epub) {
      LOG_ERR("MIG", "Cannot allocate EPUB metadata reader");
      return false;
    }
    if (!epub->load(true, true)) return review(source, "book_cannot_be_read");
    return progress(*epub, source, target, mode);
  }
  bool fixedProgress(const std::string& path, const std::string& source, const std::string& target) {
    const std::string saved = source + "/progress.bin";
    if (!Storage.exists(saved.c_str())) return true;
    uint8_t data[4]{};
    if (readSmall(saved, data, sizeof(data)) != sizeof(data)) return review(saved, "unknown_progress_format");
    auto file = Storage.open(path.c_str());
    if (!file) return false;
    uint8_t head[8];
    const bool valid = file.size() >= 56 && readAt(file, 0, head, sizeof(head)) &&
                       (!memcmp(head, "XTC\0", 4) || !memcmp(head, "XTCH", 4)) && u32(data) < u16(head + 6);
    if (!file.close()) return false;
    if (!valid) return review(saved, "fixed_page_requires_review");
    return io.append(target + "/progress.bin", data, sizeof(data));
  }
  bool bookmarkPage(const std::string& path, float fraction, uint16_t paragraph, uint16_t& page) {
    auto file = Storage.open(path.c_str());
    uint8_t h[44];
    if (!file || !readAt(file, 0, h, sizeof(h))) return false;
    const bool modern = !memcmp(h,
                                "\xff"
                                "CXS\x2c",
                                5);
    if (!modern && h[0] != 27) return false;
    const auto count = u16(h + (modern ? 26 : 19));
    if (!count) return false;
    page = std::min<unsigned>(unsigned(fraction * count), count - 1);
    if (paragraph != UINT16_MAX) {
      const uint32_t lut = u32(h + (modern ? 36 : 29));
      if (lut < (modern ? 44u : 37u) || !readAt(file, lut, h, 2) || u16(h) != count ||
          uint64_t(lut) + 2 + count * 2 > file.size())
        return false;
      uint16_t previous = 0;
      bool found = false;
      page = count - 1;
      for (unsigned i = 0; i < count; ++i) {
        if (!readAt(file, lut + 2 + i * 2, h, 2) || u16(h) < previous) return false;
        previous = u16(h);
        if (!found && previous >= paragraph) {
          page = i;
          found = true;
        }
      }
    }
    return file.close();
  }
  bool bookmarkFile(const std::string& source) {
    auto file = Storage.open(source.c_str());
    uint8_t record[124]{};
    if (!file || !readAt(file, 0, record, 3)) return review(source, "invalid_bookmarks");
    const unsigned version = record[0];
    if (version < 2 || version > 5) return review(source, "unknown_bookmark_version");
    const unsigned count = version == 2 ? record[1] : u16(record + 1);
    size_t cursor = version == 2 ? 2 : 3;
    if (count > 1024) return review(source, "too_many_bookmarks");
    std::string path;
    for (unsigned i = 0; i < 3; ++i) {
      if (!readAt(file, cursor, record, 4)) return review(source, "invalid_bookmark_header");
      cursor += 4;
      const size_t length = u32(record);
      if (length > 65536 || cursor > file.size() || length > file.size() - cursor)
        return review(source, "invalid_bookmark_header");
      if (i == 2) {
        if (length >= sizeof(line) || !readAt(file, cursor, reinterpret_cast<uint8_t*>(line), length) ||
            memchr(line, 0, length))
          return review(source, "invalid_bookmark_path");
        line[length] = 0;
        path = line;
      }
      cursor += length;
    }
    const unsigned recordSize = version == 5 ? 124 : version == 4 ? 60 : 58;
    if (!pathSafe(path.c_str()) || path.size() < 6 || strcasecmp(path.c_str() + path.size() - 5, ".epub") ||
        cursor + size_t(recordSize) * count != file.size())
      return review(source, "invalid_bookmark_identity");
    if (!file.close()) return false;
    if (!Storage.exists(path.c_str())) return review(source, "bookmarked_book_missing");
    std::string oldCache = std::string(sourceRoot) + "/epub_" + std::to_string(pathHash(path));
    if (!Storage.exists(oldCache.c_str()))
      oldCache = std::string(sourceRoot) + "/epub_" + std::to_string(gccHash(path));
    unsigned mode = 0;
    auto profileFile = Storage.open((oldCache + "/reader_settings.bin").c_str());
    if (profileFile) {
      if (readAt(profileFile, 0, record, 5) && record[0] == 2 && (record[1] & 4)) mode = record[4];
      profileFile.close();
    }
    auto epub = makeUniqueNoThrow<Epub>(path, targetRoot);
    if (!epub) return false;
    if (!epub->load(true, true)) return review(source, "bookmarked_book_unreadable");
    const std::string relative = BookmarkUtil::getBookmarkPath(path).substr(strlen("/.crosspoint/"));
    const std::string destination = std::string(targetRoot) + "/" + relative;
    // Lowercase identity pins also detect collisions on the native case-sensitive test filesystem.
    std::string folded = relative;
    for (char& c : folded)
      if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    const std::string owner = std::string(targetRoot) + "/migration-bookmark-owners/" + folded.substr(10);
    if (!io.append(owner, reinterpret_cast<const uint8_t*>(source.data()), source.size())) {
      LOG_ERR("MIG", "Bookmark filename collision; migration paused");
      return false;
    }
    const std::string scratch =
        std::string(targetRoot) + "/migration-bookmark-staging/" + std::to_string(pathHash(source));
    static constexpr char start[] = "{\"bookmarks\":[";
    if (!io.fragment(scratch, 0, reinterpret_cast<const uint8_t*>(start), sizeof(start) - 1)) return false;
    size_t written = sizeof(start) - 1;
    for (unsigned i = 0; i < count; ++i) {
      file = Storage.open(source.c_str());
      if (!file || !readAt(file, cursor + i * recordSize, record, recordSize) || !file.close()) return false;
      const uint16_t spine = u16(record);
      float fraction;
      memcpy(&fraction, record + 2, sizeof(fraction));
      if (spine >= epub->getSpineItemsCount() || !std::isfinite(fraction) || fraction < 0 || fraction > 1)
        return review(source, "invalid_bookmark_position");
      uint32_t offset = 0;
      if (!anchor) anchor = makeUniqueNoThrow<Anchor>();
      if (!anchor) return false;
      bool found = false;
      if (version == 5 && memchr(record + 60, 0, 64) && record[60]) {
        strcpy(line, reinterpret_cast<char*>(record + 60));
        found = anchor->find(*epub, spine, line, offset);
      }
      if (!found) {
        uint16_t page;
        const auto chapter = section(oldCache, spine, mode);
        if (!bookmarkPage(chapter, fraction, version >= 4 ? u16(record + 58) : UINT16_MAX, page) ||
            !cachedLine(chapter, page, line, sizeof(line)) || !anchor->find(*epub, spine, line, offset))
          return review(source, "bookmark_anchor_requires_review");
      }
      JsonMemory memory;
      JsonDocument entry(&memory);
      entry["xpath"] = "";
      entry["percentage"] = epub->calculateProgress(spine, fraction);
      entry["summary"] = line;
      entry["name"] = "";
      entry["si"] = spine;
      entry["pc"] = 0;
      entry["pp"] = 0;
      entry["vo"] = offset;
      const size_t size = measureJson(entry);
      if (entry.overflowed() || size > 8192) return false;
      auto json = makeUniqueNoThrow<uint8_t[]>(size + 1);
      if (!json) return false;
      if (i && !io.fragment(scratch, written++, reinterpret_cast<const uint8_t*>(","), 1)) return false;
      if (serializeJson(entry, json.get(), size + 1) != size || !io.fragment(scratch, written, json.get(), size))
        return false;
      written += size;
    }
    if (!io.fragment(scratch, written, reinterpret_cast<const uint8_t*>("]}"), 2)) return false;
    file = Storage.open(scratch.c_str());
    if (!file || file.size() != written + 2 || !file.close()) return false;
    // A failed anchor leaves only an inactive scratch file, never half a user's bookmarks.
    return io.copy(scratch, destination);
  }
  bool bookmarks() {
    const std::string folder = std::string(sourceRoot) + "/bookmarks";
    if (!Storage.exists(folder.c_str())) return true;
    auto dir = Storage.open(folder.c_str());
    if (!dir || !dir.isDirectory()) return false;
    size_t position = 0;
    while (true) {
      if (!dir.seekSet(position)) return false;
      auto item = dir.openNextFile();
      if (!item) break;
      const bool directory = item.isDirectory();
      if (!item.getName(name, sizeof(name))) return false;
      const std::string leaf = name;
      position = dir.position();
      item.close();
      dir.close();
      const char* extension = strrchr(leaf.c_str(), '.');
      if (!directory && extension && !strcmp(extension, ".bin")) {
        if (!bookmarkFile(folder + "/" + leaf)) return false;
      } else if (!directory && extension && !strcmp(extension, ".json")) {
        // Preserve bookmarks created while trying the earlier CrossPoint build.
        if (!io.copy(folder + "/" + leaf, std::string(targetRoot) + "/bookmarks/" + leaf)) return false;
      }
      dir = Storage.open(folder.c_str());
      if (!dir) return false;
    }
    return dir.close();
  }
  bool scan(const std::string& directory, unsigned depth = 0) {
    if (depth > 12 || directory.size() > 480) return review(directory, "book_path_too_deep");
    auto dir = Storage.open(directory.c_str());
    if (!dir || !dir.isDirectory()) return false;
    uint32_t position = 0;
    while (true) {
      if (!dir.seekSet(position)) return false;
      auto item = dir.openNextFile();
      if (!item) break;
      const bool isDir = item.isDirectory();
      if (!item.getName(name, sizeof(name))) return false;
      const std::string leaf = name;
      position = dir.position();
      item.close();
      dir.close();
      const std::string path = (directory == "/" ? "" : directory) + "/" + leaf;
      if (!leaf.empty() && leaf[0] != '.' && leaf != "System Volume Information" && pathSafe(path.c_str())) {
        if (isDir) {
          if (!scan(path, depth + 1)) return false;
        } else {
          const char* extension = strrchr(leaf.c_str(), '.');
          const char* kind = extension && !strcasecmp(extension, ".epub")                                     ? "epub"
                             : extension && (!strcasecmp(extension, ".txt") || !strcasecmp(extension, ".md")) ? "txt"
                             : extension && (!strcasecmp(extension, ".xtc") || !strcasecmp(extension, ".xtch"))
                                 ? "xtc"
                                 : nullptr;
          if (kind && !book(path, kind)) return false;
        }
      }
      dir = Storage.open(directory.c_str());
      if (!dir) return false;
      delay(1);
    }
    return dir.close();
  }
  bool unknownCaches() {
    auto dir = Storage.open(sourceRoot);
    if (!dir) return false;
    size_t position = 0;
    while (true) {
      if (!dir.seekSet(position)) return false;
      auto item = dir.openNextFile();
      if (!item) break;
      const bool directory = item.isDirectory();
      if (!item.getName(name, sizeof(name))) return false;
      const std::string leaf = name;
      position = dir.position();
      item.close();
      dir.close();
      if (directory && (leaf.rfind("epub_", 0) == 0 || leaf.rfind("txt_", 0) == 0 || leaf.rfind("xtc_", 0) == 0) &&
          !Storage.exists((std::string(targetRoot) + "/migration-known-caches/" + leaf).c_str()) &&
          Storage.exists((std::string(sourceRoot) + "/" + leaf + "/progress.bin").c_str()) &&
          !review(std::string(sourceRoot) + "/" + leaf, "book_path_not_identified"))
        return false;
      dir = Storage.open(sourceRoot);
      if (!dir) return false;
    }
    return dir.close();
  }
  bool sameFile(const std::string& left, const std::string& right) {
    auto a = Storage.open(left.c_str());
    if (!a || a.isDirectory()) return false;
    const size_t size = a.size();
    if (!a.close()) return false;
    auto b = Storage.open(right.c_str());
    if (!b || b.isDirectory() || b.size() != size || !b.close()) return false;
    for (size_t offset = 0; offset < size;) {
      const size_t n = std::min(sizeof(io.a), size - offset);
      a = Storage.open(left.c_str());
      if (!a || !a.seek(offset) || a.read(io.a, n) != int(n) || !a.close()) return false;
      b = Storage.open(right.c_str());
      if (!b || !b.seek(offset) || b.read(io.b, n) != int(n) || !b.close() || memcmp(io.a, io.b, n)) return false;
      offset += n;
    }
    return true;
  }
  bool fallbackRecordDiffers(const std::string& source, const std::string& counterpart, const char* name) {
    if (counterpart.empty()) return false;
    const auto a = source + "/" + name, b = counterpart + "/" + name;
    return Storage.exists(a.c_str()) && Storage.exists(b.c_str()) && !sameFile(a, b);
  }
  unsigned cachedRenderMode(const std::string& cache) {
    uint8_t profile[86];
    const auto path = cache + "/reader_settings.bin";
    if (!Storage.exists(path.c_str()) || readSmall(path, profile, sizeof(profile)) != sizeof(profile) ||
        profile[0] != 2 || !(profile[1] & 4))
      return 0;
    return profile[4];
  }
  bool legacyEpubAnchorDiffers(const std::string& source, const std::string& counterpart, unsigned mode) {
    if (counterpart.empty() || !Storage.exists((counterpart + "/progress.bin").c_str())) return false;
    uint8_t saved[10];
    const int length = readSmall(source + "/progress.bin", saved, sizeof(saved));
    if ((length != 4 && length != 6) || u16(saved + 2) == 0) return false;
    const auto from = section(source, u16(saved), mode);
    const auto other = section(counterpart, u16(saved), cachedRenderMode(counterpart));
    return Storage.exists(from.c_str()) && Storage.exists(other.c_str()) &&
           cachedLine(from, u16(saved + 2), line, sizeof(line)) &&
           cachedLine(other, u16(saved + 2), reinterpret_cast<char*>(io.b), sizeof(io.b)) &&
           strcmp(line, reinterpret_cast<const char*>(io.b));
  }
  bool copyLegacyBookStats(const std::string& source, const std::string& counterpart, const std::string& target) {
    for (const char* name :
         {"stats.bin", "stats_v2.bin", "stats_v3.bin", "stats_v4.bin", "stats_v5.bin", "stats_v6.bin"}) {
      for (const char* suffix : {"", ".bak"}) {
        const std::string leaf = std::string(name) + suffix;
        const std::string input = source + "/" + leaf;
        if (!Storage.exists(input.c_str())) continue;
        if (fallbackRecordDiffers(source, counterpart, leaf.c_str())) {
          if (!review(input, "legacy_book_history_conflict_retained")) return false;
        } else if (!io.copy(input, target + "/" + leaf)) {
          return false;
        }
      }
    }
    return true;
  }
  bool sameTree(const std::string& a, const std::string& b, unsigned depth = 0) {
    if (depth > 12 || a.size() > 480 || b.size() > 480) return false;
    // Check both directions, including empty folders and unexpected files.
    for (unsigned side = 0; side < 2; ++side) {
      const auto& source = side ? b : a;
      const auto& target = side ? a : b;
      auto dir = Storage.open(source.c_str());
      if (!dir || !dir.isDirectory()) return false;
      uint32_t position = 0;
      while (true) {
        if (!dir.seekSet(position)) return false;
        auto item = dir.openNextFile();
        if (!item) {
#ifndef SIMULATOR
          if (dir.hasError()) return false;
#endif
          break;
        }
        const bool directory = item.isDirectory();
        if (!item.getName(name, sizeof(name))) return false;
        const std::string leaf = name;
        position = dir.position();
        if (!item.close() || !dir.close()) return false;
        if (leaf == "." || leaf == ".." || leaf.find('/') != std::string::npos) return false;
        if (side ? !Storage.exists((target + "/" + leaf).c_str())
                 : !(directory ? sameTree(source + "/" + leaf, target + "/" + leaf, depth + 1)
                               : sameFile(source + "/" + leaf, target + "/" + leaf)))
          return false;
        dir = Storage.open(source.c_str());
        if (!dir) return false;
      }
      if (!dir.close()) return false;
    }
    return true;
  }
  unsigned legacy181Variant(const char* root) {
    if (Storage.exists((std::string(root) + "/migration-ready").c_str())) return 0;
    JsonMemory memory;
    JsonDocument doc(&memory);
    if (!io.readJson(std::string(root) + "/crossink-settings.json", doc)) return 0;
    const char* version = doc["buttonLayoutPromptVersion"] | "";
    if (!strcmp(version, "1.8.1-yacp.8-tiny")) return 1;
    if (!strcmp(version, "1.8.1-yacp.9-xlarge")) return 2;
    return 0;
  }
  bool readGlobal(const std::string& root, uint8_t* data) {
    for (const char* suffix : {"", ".bak"}) {
      const auto path = root + "/global_stats.bin" + suffix;
      if (readSmall(path, sourceReceipt, 1, true) == 1 && sourceReceipt[0] > 3) return false;
      memset(data, 0, 159);
      const int size = readSmall(path, data, 159);
      if (recoveryGlobal(data, size)) {
        data[0] = 3;
        return true;
      }
    }
    return false;
  }
  static bool dailyHistoryContinues(const uint8_t* archived, const uint8_t* live) {
    const auto archivedDay = u32(archived + 5), liveDay = u32(live + 5);
    if (liveDay < archivedDay || liveDay - archivedDay >= 730) return false;
    const auto shift = liveDay - archivedDay;
    bool sharedReadingDay = false;
    for (unsigned i = 0; i + shift < 730; ++i) {
      const auto previous = u16(archived + 9 + 2 * i);
      const auto current = u16(live + 9 + 2 * (i + shift));
      if (current < previous) return false;
      sharedReadingDay |= previous != 0 && current == previous;
    }
    return sharedReadingDay;
  }
  struct FallbackSource {
    const char* root = ORIGINAL;
    const char* comparison = nullptr;
    bool globalHistory = true;
    bool dailyHistory = true;
    bool preferencesDiffer = false;
  };
  bool selectFallbackSource(FallbackSource& source) {
    if (!marker(std::string(ROOT) + "/intent") || Storage.exists((std::string(ROOT) + "/complete").c_str()))
      return false;
    const auto variant = legacy181Variant(ORIGINAL);
    if (!variant) return false;
    const std::string residual = std::string(ORIGINAL) + "/settings.json";
    if (Storage.exists(residual.c_str())) {
      // A displaced CrossPoint profile can coexist with a recognized YACP 1.8.1
      // archive. Never use it as the active profile or accept a proven 2.0 store.
      JsonMemory memory;
      JsonDocument doc(&memory);
      if (!io.readJson(residual, doc) || !doc.is<JsonObject>() ||
          !doc["yacpMigrationSchema"].isNull() || (doc["yacpReaderFontInitialized"] | false) ||
          !doc["clockDateHasBeenSynced"].isNull() || !doc["lineHeight"].isNull())
        return false;
    }
    constexpr const char* live = "/.crosspoint";
    if (!Storage.exists(live)) return true;
    if (legacy181Variant(live) != variant) return false;
    const bool samePreferences = sameFile(std::string(ORIGINAL) + "/crossink-settings.json", CROSSINK_SETTINGS);
    const bool nativeSettings = Storage.exists(NATIVE_SETTINGS);
    const bool archivedGlobal = readGlobal(ORIGINAL, io.a);
    const bool liveGlobal = readGlobal(live, io.b);
    const bool bothGlobal = archivedGlobal && liveGlobal;
    const bool sameGlobal = bothGlobal && !memcmp(io.a, io.b, 159);
    bool monotonic = bothGlobal;
    bool increased = false;
    bool recordedGlobal = false;
    for (unsigned offset = 1; offset <= 13; offset += 4) {
      monotonic = monotonic && u32(io.b + offset) >= u32(io.a + offset);
      increased = increased || u32(io.b + offset) > u32(io.a + offset);
      recordedGlobal = recordedGlobal || u32(io.a + offset) != 0;
    }
    auto days = makeUniqueNoThrow<uint8_t[]>(2938);
    if (!days) return false;
    const bool archivedDaily = readDaily(ORIGINAL, days.get()) > 0;
    const bool liveDaily = readDaily(live, days.get() + 1469) > 0;
    const bool bothDaily = archivedDaily && liveDaily;
    const bool sameDaily = bothDaily && !memcmp(days.get(), days.get() + 1469, 1469);
    bool recordedDaily = false;
    for (unsigned i = 0; sameDaily && !recordedDaily && i < 730; ++i)
      recordedDaily = u16(days.get() + 9 + 2 * i) != 0;
    source.preferencesDiffer = !samePreferences || nativeSettings;
    // The archive's residual settings were checked above for native 2.0 provenance.
    // The same old file in both directories does not determine the history's lineage.
    const bool compatibleResidual = !nativeSettings || sameFile(residual, NATIVE_SETTINGS);
    if (compatibleResidual && monotonic && increased && bothDaily &&
        dailyHistoryContinues(days.get(), days.get() + 1469)) {
      // Select one advancing history, never sum the two versions of that history.
      source.root = live;
      source.comparison = ORIGINAL;
      source.dailyHistory = liveDaily;
      return true;
    }
    // Settings alone do not bridge conflicting histories or a mixed directory.
    if (source.preferencesDiffer && !(sameGlobal && recordedGlobal) && !(sameDaily && recordedDaily)) return false;
    if (!sameGlobal && !sameDaily && (bothGlobal || bothDaily)) return false;
    source.comparison = live;
    source.globalHistory = sameGlobal;
    source.dailyHistory = sameDaily;
    return true;
  }
  bool hasNativeBookHistory(const std::string& cache) {
    // Any format the reader can open outranks an imported older history. A
    // backup can be the only native copy, just as it can for progress.
    for (const char* leaf : {"stats_v6.bin", "stats_v6.bin.bak", "stats_v5.bin", "stats_v4.bin", "stats.bin"})
      if (Storage.exists((cache + "/" + leaf).c_str())) return true;
    return false;
  }
  bool mergeRecoveredFiles(const std::string& source, const std::string& target, const std::string& native,
                           unsigned depth = 0) {
    if (depth > 12 || source.size() > 480 || target.size() > 480) return false;
    auto dir = Storage.open(source.c_str());
    if (!dir || !dir.isDirectory() || !Storage.ensureDirectoryExists(target.c_str())) return false;
    uint32_t position = 0;
    while (true) {
      if (!dir.seekSet(position)) return false;
      auto item = dir.openNextFile();
      if (!item) {
#ifndef SIMULATOR
        if (dir.hasError()) return false;
#endif
        break;
      }
      const bool directory = item.isDirectory();
      if (!item.getName(name, sizeof(name))) return false;
      const std::string leaf = name;
      position = dir.position();
      if (!item.close() || !dir.close()) return false;
      if (leaf == "." || leaf == ".." || leaf.find('/') != std::string::npos) return false;
      // Import reading data only. Existing 2.0 preferences, recents, credentials,
      // synced device totals and sleep snapshots continue unchanged.
      const bool allowed = depth || leaf.rfind("epub_", 0) == 0 || leaf.rfind("xtc_", 0) == 0 ||
                           leaf == "book_profiles" || leaf == "migration-review" || leaf == "finished_books.bin";
      if (allowed) {
        const auto dst = target + "/" + leaf;
        if (directory) {
          // Both profile slots form one saved choice. Do not introduce an old
          // generation beside a newer user's profile, even if its slot is empty.
          if (depth == 1 && source == std::string(targetRoot) + "/book_profiles" && Storage.exists(dst.c_str())) {
            if (!review(source + "/" + leaf, "existing_2_0_profile_retained")) return false;
          } else if (!mergeRecoveredFiles(source + "/" + leaf, dst, native + "/" + leaf, depth + 1))
            return false;
        } else if (depth == 1 && leaf.rfind("stats", 0) == 0 && hasNativeBookHistory(native)) {
          if (!review(source + "/" + leaf, "existing_2_0_book_history_retained")) return false;
        } else if ((leaf == "progress.bin" || leaf == "progress.bin.bak" || leaf == "finished_books.bin") &&
                   (Storage.exists(
                        (target + "/" + (leaf == "finished_books.bin" ? "finished_books.bin" : "progress.bin"))
                            .c_str()) ||
                    Storage.exists(
                        (target + "/" + (leaf == "finished_books.bin" ? "finished_books.bin.bak" : "progress.bin.bak"))
                            .c_str()))) {
          // A valid native backup can be the reader's only durable position.
          // Importing an old primary would take precedence over that backup.
          if (!review(source + "/" + leaf, "existing_2_0_data_retained")) return false;
        } else if (!Storage.exists(dst.c_str())) {
          if (!io.copy(source + "/" + leaf, dst)) return false;
        } else if (!sameFile(source + "/" + leaf, dst) && !review(source + "/" + leaf, "existing_2_0_data_retained"))
          return false;
      }
      dir = Storage.open(source.c_str());
      if (!dir) return false;
    }
    return dir.close();
  }
  bool recoverGlobalHistory(const std::string& native, const std::string& target) {
    const bool old = readGlobal(sourceRoot, io.a);
    // readGlobal uses its supplied buffer, including when it falls back to .bak.
    const bool current = readGlobal(native, io.b);
    if (!old) return true;  // A missing/unsupported source stays in the archive.
    if (current) {
      if (!memcmp(io.a, io.b, 159)) {
        // A manually restored duplicate is not counted as a second session set.
        if (!review(native + "/global_stats.bin", "identical_history_kept_once")) return false;
        if (!readGlobal(sourceRoot, io.a)) return false;
      } else {
        recoveryMergeGlobal(io.a, io.b);
      }
    } else if (Storage.exists((native + "/global_stats.bin").c_str()) ||
               Storage.exists((native + "/global_stats.bin.bak").c_str())) {
      return review(native + "/global_stats.bin", "unrecognized_2_0_history_retained");
    }
    // The target does not yet contain either global file, so publication is
    // append-only and verified; the two original versions remain separate.
    memcpy(sourceReceipt, io.a, 159);
    return io.append(target + "/global_stats.bin", sourceReceipt, 159);
  }
  int readDaily(const std::string& root, uint8_t* data) {
    for (const char* suffix : {"", ".bak"}) {
      const auto path = root + "/daily_reading.bin" + suffix;
      if (readSmall(path, sourceReceipt, 5, true) == 5 && !memcmp(sourceReceipt, "CRHM", 4) && sourceReceipt[4] > 2)
        return -1;
      const int size = readSmall(path, data, 1469);
      if (recoveryDaily(data, size)) return size;
    }
    return -1;
  }
  bool recoverDailyHistory(const std::string& native, const std::string& target) {
    // Two bounded v2 records (2938 bytes) exist only during boot recovery.
    // Keeping them off the boot stack also respects the single-open-file HAL.
    auto data = makeUniqueNoThrow<uint8_t[]>(2938);
    if (!data) {
      LOG_ERR("MIG", "Cannot allocate daily history recovery buffer");
      return false;
    }
    const bool old = readDaily(sourceRoot, data.get()) > 0;
    const bool current = readDaily(native, data.get() + 1469) > 0;
    if (!old) return true;
    if (current) {
      if (memcmp(data.get(), data.get() + 1469, 1469)) recoveryMergeDaily(data.get(), data.get() + 1469);
    } else if (Storage.exists((native + "/daily_reading.bin").c_str()) ||
               Storage.exists((native + "/daily_reading.bin.bak").c_str())) {
      return review(native + "/daily_reading.bin", "unrecognized_2_0_history_retained");
    }
    return io.append(target + "/daily_reading.bin", data.get(), 1469);
  }
  bool recoverFinishedBooks(const std::string& target) {
    const std::string filename = "/finished_books.bin";
    if (Storage.exists((target + filename).c_str()) || Storage.exists((target + filename + ".bak").c_str()))
      return true;
    for (const char* suffix : {"", ".bak"}) {
      const auto source = std::string(sourceRoot) + filename + suffix;
      if (!Storage.exists(source.c_str())) continue;
      bool newerFormat = false;
      if (FinishedBooksIndex::readableAt(source.c_str(), newerFormat)) return io.copy(source, target + filename);
      if (!review(source, "legacy_finished_books_requires_review")) return false;
      if (newerFormat) break;
    }
    return true;
  }
  bool recoverFallback() {
    const std::string pending = RECOVERY;
    const auto before = pending + "/before", prepared = pending + "/prepared";
    // Only a prepared transaction may bridge the short gap between renames.
    if (!Storage.exists(reading_data::fallbackRoot) && Storage.exists(before.c_str())) {
      if (!marker(pending + "/ready") || !marker(pending + "/prepared/recovery-complete-v1") ||
          !Storage.rename((pending + "/prepared").c_str(), reading_data::fallbackRoot)) {
        LOG_ERR("MIG", "Cannot activate recovery; restoring the previous 2.0 store");
        if (!Storage.rename(before.c_str(), reading_data::fallbackRoot)) return false;
      }
    }
    if (marker(RECOVERED)) return true;
    // An invalid receipt is ambiguous: never add historical totals a second time.
    if (Storage.exists(RECOVERED) || Storage.exists(before.c_str())) return false;
    FallbackSource source;
    if (!selectFallbackSource(source)) {
      LOG_INF("MIG", "No unambiguous 1.8.1 recovery source; all stores retained");
      return true;
    }
    // A pre-commit interruption may be followed by more ordinary reading or
    // another 1.8.1 boot. Start from fresh snapshots, never replay stale staging.
    if (Storage.exists(RECOVERY)) {
      if (!Storage.ensureDirectoryExists("/.yacp-recovery-v1/history")) return false;
      const auto history = nextSnapshot("/.yacp-recovery-v1/history");
      if (history.empty() || !Storage.rename(RECOVERY, history.c_str())) return false;
    }
    const auto legacy = pending + "/legacy", converted = pending + "/converted", native = pending + "/native";
    const auto comparison = pending + "/legacy-comparison";
    const bool snapshotLiveComparison = source.comparison && source.root == ORIGINAL;
    if (!copyTree(source.root, legacy) || !copyTree(reading_data::fallbackRoot, native) ||
        (snapshotLiveComparison && !copyTree(source.comparison, comparison)))
      return false;
    checkpoint("recovery-snapshots");
    sourceRoot = legacy.c_str();
    targetRoot = converted.c_str();
    fallbackComparisonRoot = snapshotLiveComparison ? comparison.c_str() : source.comparison;
    retryingFallback = true;
    // Recover compatible preferences for per-book conversion. Active 2.0 settings are copied separately.
    if (!Storage.ensureDirectoryExists(targetRoot) || !settings()) return false;
    if (source.preferencesDiffer && !review(legacy + "/crossink-settings.json", "legacy_preferences_conflict_retained"))
      return false;
    if ((!source.globalHistory && !review(legacy + "/global_stats.bin", "legacy_global_history_not_concordant")) ||
        (!source.dailyHistory && !review(legacy + "/daily_reading.bin", "legacy_daily_history_not_concordant")) ||
        !scan("/") || !unknownCaches())
      return false;
    checkpoint("recovery-converted");
    // Copy native files except history, which is combined separately into a
    // fresh destination. No overwrites or deletion are needed at any point.
    if (!copyTree(native, prepared)) return false;
    // Move the two optional native history files out of the inactive copy.
    for (const char* file : {"global_stats.bin", "daily_reading.bin"}) {
      const auto path = prepared + "/" + file;
      if (Storage.exists(path.c_str()) && !Storage.rename(path.c_str(), (pending + "/" + file).c_str())) return false;
    }
    const auto& merged = prepared;
    if ((source.globalHistory && !recoverGlobalHistory(native, merged)) ||
        (source.dailyHistory && !recoverDailyHistory(native, merged)))
      return false;
    // Preserve a native history file verbatim if no supported legacy record was
    // available. Backups are already present and never rotated by recovery.
    for (const char* file : {"global_stats.bin", "daily_reading.bin"}) {
      if (!Storage.exists((merged + "/" + file).c_str()) && Storage.exists((native + "/" + file).c_str()) &&
          !io.copy(native + "/" + file, merged + "/" + file))
        return false;
    }
    if (!recoverFinishedBooks(merged)) return false;
    if (!Storage.exists((merged + "/wifi.json").c_str()) && !credentials("wifi", merged.c_str())) return false;
    if (!mergeRecoveredFiles(converted, merged, native)) return false;
    JsonMemory memory;
    JsonDocument report(&memory);
    report["source"] = source.root;
    if (fallbackComparisonRoot) report["legacyComparisonSnapshot"] = fallbackComparisonRoot;
    report["positions"] = positions;
    report["reviews"] = reviews;
    report["legacySnapshot"] = legacy;
    report["nativeSnapshot"] = native;
    if (!io.writeJson(merged + "/recovery-report.json", report) ||
        !io.append(merged + "/recovery-complete-v1", MARK, sizeof(MARK)))
      return false;
    // Publish a flat active store, without exposing the construction directory.
    if (!io.append(pending + "/ready", MARK, sizeof(MARK))) return false;
    checkpoint("recovery-prepared");
    if (!Storage.rename(reading_data::fallbackRoot, before.c_str())) return false;
    checkpoint("recovery-detached");
    if (!Storage.rename((pending + "/prepared").c_str(), reading_data::fallbackRoot)) {
      LOG_ERR("MIG", "Recovery activation deferred; keeping the previous reading store");
      Storage.rename(before.c_str(), reading_data::fallbackRoot);
      return false;
    }
    checkpoint("recovery-activated");
    LOG_INF("MIG", "Recovered 1.8.1 reading data: %u convertible positions, %u review records", positions, reviews);
    return true;
  }
  // A settled coexistence receipt refers to a source generation, never to a
  // filename alone. The active store can keep changing after activation.
  static constexpr const char* COEX = "/.yacp-coexistence-v1/pending";
  static constexpr const char* COEX_RECEIPT = "/.yacp-coexistence-v1/receipt";
  static constexpr const char* COEX_ACTIVE = "/.yacp-reading-v1/coexistence-source-v1";
  static constexpr const char* COEX_HISTORY = "/.yacp-coexistence-v1/history";
  static constexpr const char* NATIVE_READY = "/.crosspoint/migration-ready";
  static constexpr uint64_t COEX_MERGE = 0x59414350434f5801ull;
  static constexpr uint64_t COEX_SELECT = 0x59414350434f5802ull;
  using CoexPlan = std::array<uint64_t, 5>;

  static bool directory(const std::string& path) {
    if (!Storage.exists(path.c_str())) return false;
    auto file = Storage.open(path.c_str());
    return file && file.isDirectory() && file.close();
  }
  static bool resumableLegacyActivation() {
    if (!Storage.exists(RECOVERY)) return false;
    const std::string pending = RECOVERY;
    return marker(pending + "/ready") && marker(pending + "/prepared/recovery-complete-v1") &&
           directory(pending + "/before");
  }
  static bool possiblyCoexisting() {
    const bool hasOtherStore = Storage.exists(reading_data::fallbackRoot) || Storage.exists(RECOVERY);
    return hasOtherStore && (Storage.exists(NATIVE_READY) || Storage.exists((std::string(ROOT) + "/complete").c_str()));
  }
  static bool validCoexPlan(const CoexPlan& plan) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(plan.data());
    return (plan[0] == COEX_MERGE || plan[0] == COEX_SELECT) && plan[4] == hash32(bytes, 4 * sizeof(uint64_t));
  }
  static bool activeCoexGeneration(uint64_t generation) {
    if (!Storage.exists(COEX_ACTIVE) || !Storage.exists("/.yacp-reading-v1/settings.json")) return false;
    auto file = Storage.open(COEX_ACTIVE);
    uint64_t active = 0;
    if (!file) return false;
    const bool valid = !file.isDirectory() && file.size() == sizeof(active) &&
                       file.read(reinterpret_cast<uint8_t*>(&active), sizeof(active)) == sizeof(active);
    return file.close() && valid && active == generation;
  }
  static bool settledIsolatedStore() {
    if (!Storage.exists(COEX_RECEIPT)) return false;
    auto file = Storage.open(COEX_RECEIPT);
    CoexPlan plan{};
    if (!file) return false;
    const bool read = !file.isDirectory() && file.size() == sizeof(plan) &&
                      file.read(reinterpret_cast<uint8_t*>(plan.data()), sizeof(plan)) == sizeof(plan);
    return file.close() && read && validCoexPlan(plan) && plan[0] == COEX_MERGE && activeCoexGeneration(plan[1]);
  }
  void notePossibleLegacyRestore() {
    const std::string old = std::string(RECOVERY) + "/legacy/crossink-settings.json";
    const std::string oldGlobal = std::string(RECOVERY) + "/legacy/global_stats.bin";
    const std::string liveGlobal = "/.crosspoint/global_stats.bin";
    if (!legacy181Variant("/.crosspoint")) return;
    if (!Storage.exists(old.c_str())) {
      LOG_ERR("MIG", "Legacy recovery receipt has no matching snapshot; both stores retained");
    } else if (!sameFile(old, CROSSINK_SETTINGS) ||
               (Storage.exists(oldGlobal.c_str()) && Storage.exists(liveGlobal.c_str()) &&
                !sameFile(oldGlobal, liveGlobal))) {
      LOG_ERR("MIG", "Previously recovered store and restored legacy source differ; both retained for review");
    }
  }
  bool readCoexPlan(const std::string& path, CoexPlan& plan) {
    return Storage.exists(path.c_str()) &&
           readSmall(path, reinterpret_cast<uint8_t*>(plan.data()), sizeof(plan)) == sizeof(plan) &&
           validCoexPlan(plan);
  }
  bool writeCoexPlan(const std::string& path, const CoexPlan& plan) {
    return io.append(path, reinterpret_cast<const uint8_t*>(plan.data()), sizeof(plan));
  }
  bool retire(const char* root, const char* history) {
    const auto dst = nextSnapshot(history);
    return !dst.empty() && io.parent(dst) && Storage.rename(root, dst.c_str());
  }
  static bool emptyStore(const std::string& root) {
    auto dir = Storage.open(root.c_str());
    if (!dir || !dir.isDirectory()) return false;
    auto item = dir.openNextFile();
    const bool empty = !item;
    if (!empty) item.close();
#ifndef SIMULATOR
    const bool valid = !dir.hasError();
#else
    const bool valid = true;
#endif
    return dir.close() && valid && empty;
  }
  bool nativePreferences(const std::string& root) {
    JsonMemory memory;
    JsonDocument doc(&memory);
    return !Storage.exists((root + "/crossink-settings.json").c_str()) &&
           io.readJson(root + "/settings.json", doc) && doc["language"].is<const char*>() &&
           doc["fontFamily"].is<int>() && doc["fontSize"].is<int>() && doc["lineHeight"].is<int>();
  }
  bool digestTree(const std::string& root, uint64_t& digest, unsigned depth = 0, size_t base = 0) {
    if (depth > 16 || root.size() > 480) return false;
    if (!depth) base = root.size();
    auto dir = Storage.open(root.c_str());
    if (!dir || !dir.isDirectory()) return false;
    size_t offset = 0;
    while (true) {
      if (!dir.seekSet(offset)) return false;
      auto file = dir.openNextFile();
      if (!file) {
#ifndef SIMULATOR
        if (dir.hasError()) return false;
#endif
        break;
      }
      if (!file.getName(name, sizeof(name))) return false;
      const std::string leaf = name, path = root + "/" + leaf;
      const bool folder = file.isDirectory();
      offset = dir.position();
      if (!dir.close() || leaf == "." || leaf == ".." || leaf.find('/') != std::string::npos) return false;
      // Render caches can be regenerated. They are still copied and retained,
      // without rereading their image and chapter payloads to identify a generation.
      if (folder) {
        if (!file.close()) return false;
        if (leaf != "sections" && leaf != "images" && leaf != "sleep_images" &&
            !digestTree(path, digest, depth + 1, base))
          return false;
      } else {
        uint64_t record = pathHash(path.substr(base) + "\n" + std::to_string(file.size()));
        for (size_t remaining = file.size(); remaining;) {
          const size_t count = std::min(remaining, sizeof(io.a));
          if (file.read(io.a, count) != int(count)) return false;
          for (size_t i = 0; i < count; ++i) record = (record ^ io.a[i]) * 1099511628211ull;
          remaining -= count;
        }
        if (!file.close()) return false;
        digest += record;
      }
      dir = Storage.open(root.c_str());
      if (!dir) return false;
    }
    return dir.close();
  }
  bool coexGeneration(uint64_t& generation) {
    uint64_t original = 0, current = 0;
    if (!digestTree(ORIGINAL, original) || !digestTree("/.crosspoint", current)) return false;
    generation = original * 1099511628211ull + current;
    return true;
  }
  static bool hasHistoryFile(const std::string& root, const char* name) {
    const auto path = root + "/" + name;
    return Storage.exists(path.c_str()) || Storage.exists((path + ".bak").c_str());
  }
  std::string importedBook(const std::string& path, const std::string& cache) {
    if (!sameBytes(cache + "/migration-source-path", reinterpret_cast<const uint8_t*>(path.data()), path.size()))
      return {};
    for (const auto hash : {pathHash(path), uint64_t(gccHash(path))}) {
      const auto key = "epub_" + std::to_string(hash);
      const auto pin = "/.crosspoint/migration-known-caches/" + key;
      if (!Storage.exists(pin.c_str()) ||
          !sameBytes(pin, reinterpret_cast<const uint8_t*>(path.data()), path.size()))
        continue;
      const auto source = std::string(ORIGINAL) + "/" + key + "/progress.bin";
      for (const char* suffix : {"", ".bak"}) {
        const auto file = source + suffix;
        if (!Storage.exists(file.c_str())) continue;
        const int size = readSmall(file, sourceReceipt, 10);
        if (size == 4 || size == 6 || size == 10)
          return source.substr(0, source.rfind('/'));
      }
    }
    return {};
  }
  bool coexistenceAnchor(const std::string& book, const std::string& legacy, uint16_t spine, uint32_t offset) {
    // Reopen the actual EPUB, independently of either saved metadata cache.
    // A replaced book or mismatched chapter must not receive a stored offset.
    auto epub = makeUniqueNoThrow<Epub>(book, std::string(COEX) + "/book-checks");
    if (!epub || !epub->load(true, true) || spine >= epub->getSpineItemsCount()) return false;
    auto old = legacy + "/progress.bin";
    uint8_t data[10]{};
    int size = Storage.exists(old.c_str()) ? readSmall(old, data, sizeof(data)) : -1;
    if (size != 4 && size != 6 && size != 10) {
      old += ".bak";
      if (!Storage.exists(old.c_str())) return false;
      size = readSmall(old, data, sizeof(data));
    }
    if ((size != 4 && size != 6 && size != 10) || u16(data) >= epub->getSpineItemsCount()) return false;
    if (size == 10) return offset == u32(data + 6) && spine == u16(data);
    const auto oldSpine = u16(data), page = u16(data + 2);
    if (!page) return !offset && spine == oldSpine;
    if (!anchor) anchor = makeUniqueNoThrow<Anchor>();
    uint32_t verified = 0;
    return anchor && cachedLine(section(legacy, oldSpine, cachedRenderMode(legacy)), page, line, sizeof(line)) &&
           anchor->find(*epub, oldSpine, line, verified) && spine == oldSpine && offset == verified;
  }
  bool coexistenceScan = false, coexistenceProof = false, coexistenceHistoryConflict = false;
  bool coexReview(const std::string& source, const char* reason) {
    ++reviews;
    LOG_ERR("MIG", "%s: %s (original retained)", source.c_str(), reason);
    JsonMemory memory;
    JsonDocument doc(&memory);
    doc["source"] = source;
    doc["reason"] = reason;
    const auto key = std::to_string(pathHash(source + "/" + reason));
    return io.writeJson(std::string(COEX) + "/review/" + key + ".json", doc);
  }
  bool coexistenceBook(const std::string& path, const char* kind) {
    if (strcmp(kind, "epub") || (inspecting && coexistenceProof)) return true;
    const std::string key = "epub_" + std::to_string(std::hash<std::string>{}(path));
    const auto cache = "/.crosspoint/" + key;
    const auto primary = cache + "/progress.bin";
    std::string from = primary;
    if (!Storage.exists(from.c_str())) from += ".bak";
    uint8_t saved[10]{};
    if (!Storage.exists(from.c_str()) || readSmall(from, saved, sizeof(saved)) != sizeof(saved) ||
        !Storage.exists((cache + "/migration-source-path").c_str()))
      return true;
    const auto legacy = importedBook(path, cache);
    if (legacy.empty()) return true;
    // The migrated record has already been anchored to the book at this path.
    // Never attach it to an existing native cache bound to another identity.
    if (inspecting) {
      coexistenceProof = true;
      return true;
    }
    const auto dst = std::string(targetRoot) + "/" + key;
    const auto pin = dst + "/migration-source-path";
    if (Storage.exists(pin.c_str()) &&
        !sameBytes(pin, reinterpret_cast<const uint8_t*>(path.data()), path.size()))
      return coexReview(path, "coexistence_book_identity_conflict");
    if (hasHistoryFile(dst, "progress.bin")) {
      const auto active = dst + "/progress.bin";
      const auto stored = Storage.exists(active.c_str()) ? active : active + ".bak";
      if (!sameFile(stored, from) && !coexReview(path, "coexistence_active_position_retained")) return false;
    } else {
      if (!coexistenceAnchor(path, legacy, u16(saved), u32(saved + 6)))
        return coexReview(path, "coexistence_book_anchor_conflict");
      if (!io.copy(from, dst + "/progress.bin") ||
          (!Storage.exists(pin.c_str()) && !io.copy(cache + "/migration-source-path", pin)))
        return false;
      ++positions;
    }
    if (coexistenceHistoryConflict || hasNativeBookHistory(dst)) return true;
    for (const char* suffix : {"", ".bak"}) {
      const auto stats = cache + "/stats_v6.bin" + suffix;
      if (Storage.exists(stats.c_str()) && readSmall(stats, sourceReceipt, 73) == 73 && sourceReceipt[0] == 6)
        return io.copy(stats, dst + "/stats_v6.bin");
    }
    return true;
  }
  bool historyCoexistence(const std::string& left, const std::string& right, const char* output) {
    const bool oldGlobal = readGlobal(left, io.a), newGlobal = readGlobal(right, io.b);
    uint8_t global[159];
    if (oldGlobal) memcpy(global, io.a, sizeof(global));
    const bool sameGlobal = oldGlobal && newGlobal && !memcmp(io.a, io.b, sizeof(global));
    auto days = makeUniqueNoThrow<uint8_t[]>(2938);
    if (!days) return false;
    const bool oldDaily = readDaily(left, days.get()) > 0, newDaily = readDaily(right, days.get() + 1469) > 0;
    const bool sameDaily = oldDaily && newDaily && !memcmp(days.get(), days.get() + 1469, 1469);
    if (!output) {
      coexistenceProof = (sameGlobal && u32(global + 5) > 0) || (sameDaily && u32(days.get() + 5) > 0);
      return true;
    }
    // Different native aggregates can overlap. In that case do not mix daily,
    // global or per-book histories, even when individual files are absent.
    coexistenceHistoryConflict =
        (oldGlobal && newGlobal && !sameGlobal) || (oldDaily && newDaily && !sameDaily) ||
        (!oldGlobal && hasHistoryFile(left, "global_stats.bin")) ||
        (!newGlobal && hasHistoryFile(right, "global_stats.bin")) ||
        (!oldDaily && hasHistoryFile(left, "daily_reading.bin")) ||
        (!newDaily && hasHistoryFile(right, "daily_reading.bin"));
    if (coexistenceHistoryConflict) return coexReview(left, "coexistence_history_conflict_retained");
    return (!oldGlobal || newGlobal || io.append(std::string(output) + "/global_stats.bin", global, sizeof(global))) &&
           (!oldDaily || newDaily || io.append(std::string(output) + "/daily_reading.bin", days.get(), 1469));
  }
  bool provenNativeImport() {
    const auto complete = std::string(ROOT) + "/complete";
    if (!marker(std::string(ROOT) + "/intent") || !marker(NATIVE_READY) ||
        (Storage.exists(complete.c_str()) && !marker(complete)) ||
        !legacy181Variant(ORIGINAL) || Storage.exists((std::string(ORIGINAL) + "/settings.json").c_str()) ||
        !nativePreferences("/.crosspoint"))
      return false;
    {
      JsonMemory memory;
      JsonDocument doc(&memory);
      if (!io.readJson("/.crosspoint/migration-report.json", doc) || (doc["schema"] | 0) != 1 ||
          strcmp(doc["original"] | "", ORIGINAL) || !doc["positions"].is<unsigned>() ||
          !doc["books"].is<unsigned>() || !doc["reviews"].is<unsigned>())
        return false;
    }
    if (!historyCoexistence("/.crosspoint", ORIGINAL, nullptr)) return false;
    if (!coexistenceProof) {
      coexistenceScan = inspecting = true;
      const bool scanned = scan("/");
      coexistenceScan = inspecting = false;
      if (!scanned) return false;
    }
    return coexistenceProof;
  }
  bool coexRollback(const std::string& before, const CoexPlan* plan = nullptr) {
    if (!Storage.exists(reading_data::fallbackRoot) && Storage.exists(before.c_str())) {
      uint64_t preserved = 0;
      if (!plan || !digestTree(before, preserved) || preserved != (*plan)[2] ||
          !Storage.rename(before.c_str(), reading_data::fallbackRoot))
        return false;
    }
    LOG_ERR("MIG", "Coexistence transaction no longer matches its source; both stores retained");
    return retire(COEX, COEX_HISTORY);
  }
  bool coexistence(bool proven) {
    const std::string pending = COEX, iso = reading_data::fallbackRoot;
    const auto before = pending + "/before", prepared = pending + "/prepared", planPath = pending + "/ready";
    CoexPlan plan{};
    uint64_t generation = 0;
    if (readCoexPlan(planPath, plan)) {
      if (!proven || !coexGeneration(generation) || generation != plan[1]) return coexRollback(before, &plan);
    } else {
      if (Storage.exists(COEX)) {
        // No ready receipt can precede detachment. Keep invalid evidence separate.
        if (!coexRollback(before)) return false;
      }
      if (!proven || !directory(iso) || !coexGeneration(generation)) return false;
      CoexPlan previous{};
      if (readCoexPlan(COEX_RECEIPT, previous) && previous[0] == COEX_MERGE && previous[1] == generation &&
          activeCoexGeneration(generation))
        return true;
      plan[0] = emptyStore(iso) ? COEX_SELECT : COEX_MERGE;
      plan[1] = generation;
      if (!digestTree(iso, plan[2]) || !Storage.ensureDirectoryExists(COEX)) return false;
      checkpoint("coexistence-planned");
      if (plan[0] == COEX_MERGE) {
        if (!nativePreferences(iso) || !copyTree(iso, prepared)) return false;
        targetRoot = prepared.c_str();
        if (!historyCoexistence("/.crosspoint", iso, targetRoot)) return false;
        coexistenceScan = true;
        const bool converted = scan("/");
        coexistenceScan = false;
        targetRoot = STAGING;
        const auto sourcePin = prepared + "/coexistence-source-v1";
        if (!converted ||
            (Storage.exists(sourcePin.c_str()) &&
             !Storage.rename(sourcePin.c_str(), (pending + "/prior-active-receipt").c_str())) ||
            !io.append(sourcePin, reinterpret_cast<const uint8_t*>(&generation), sizeof(generation)) ||
            !digestTree(prepared, plan[3]))
          return false;
      }
      plan[4] = hash32(reinterpret_cast<const uint8_t*>(plan.data()), 4 * sizeof(uint64_t));
      if (!writeCoexPlan(planPath, plan)) {
        LOG_ERR("MIG", "Cannot write verified coexistence plan");
        return false;
      }
      checkpoint("coexistence-prepared");
    }
    if (!Storage.exists(before.c_str())) {
      uint64_t active = 0, staged = 0;
      if (!digestTree(iso, active) || active != plan[2] ||
          (plan[0] == COEX_MERGE && (!digestTree(prepared, staged) || staged != plan[3])))
        return coexRollback(before, &plan);
      if (!Storage.rename(iso.c_str(), before.c_str())) {
        LOG_ERR("MIG", "Cannot preserve the active coexistence store");
        return false;
      }
      checkpoint("coexistence-detached");
    }
    uint64_t preserved = 0;
    if (!digestTree(before, preserved) || preserved != plan[2]) return coexRollback(before, &plan);
    if (plan[0] == COEX_MERGE) {
      uint64_t active = 0;
      const auto& candidate = Storage.exists(iso.c_str()) ? iso : prepared;
      if (!digestTree(candidate, active) || active != plan[3] ||
          (candidate == iso && Storage.exists(prepared.c_str())))
        return coexRollback(before, &plan);
      if (candidate == prepared && !Storage.rename(prepared.c_str(), iso.c_str())) {
        LOG_ERR("MIG", "Cannot activate the prepared coexistence store");
        return false;
      }
    } else if (Storage.exists(iso.c_str())) {
      return coexRollback(before, &plan);
    }
    checkpoint("coexistence-activated");
    CoexPlan previous{};
    if (!readCoexPlan(COEX_RECEIPT, previous) || previous != plan) {
      if (Storage.exists(COEX_RECEIPT) &&
          !Storage.rename(COEX_RECEIPT, (pending + "/prior-receipt").c_str()))
        return false;
      if (!writeCoexPlan(COEX_RECEIPT, plan)) return false;
    }
    checkpoint("coexistence-receipt");
    if (!retire(COEX, COEX_HISTORY)) return false;
    LOG_INF("MIG", "Coexistence resolved; restored %u positions, %u conflicts retained", positions, reviews);
    return true;
  }

  bool identifySource(bool& isYacp) {
    // Reuse the bounded boot-only JSON reader; release the document before
    // preparing settings or scanning books. No extra persistent buffer.
    JsonMemory memory;
    JsonDocument doc(&memory);
    const char* path = Storage.exists(ORIGINAL) ? "/.yacp-migration-v1/original/crossink-settings.json"
                                                : "/.crosspoint/crossink-settings.json";
    if (!io.readJson(path, doc) || !doc.is<JsonObject>()) {
      LOG_ERR("MIG", "Cannot identify legacy settings source; data retained");
      return false;
    }
    const char* version = doc["buttonLayoutPromptVersion"] | "";
    isYacp = strstr(version, "-yacp") != nullptr;
    return true;
  }
  bool run() {
    const std::string done = std::string(ROOT) + "/complete";
    if (marker(done)) return requireUpgradeBackup() && recoverCurrent();
    const std::string ready = std::string("/.crosspoint/") + "migration-ready";
    if (marker(ready)) return io.append(done, MARK, sizeof(MARK)) && recoverCurrent();
    if (Storage.exists(done.c_str())) return false;
    if (!Storage.exists(ROOT) && !Storage.exists("/.crosspoint") && !Storage.exists(SOURCE_BACKUP_PENDING) &&
        !Storage.exists(UPGRADE_BACKUP_PENDING))
      return true;
    if (!Storage.exists(ROOT) && !Storage.exists(CROSSINK_SETTINGS))
      return requireSourceBackup() && recoverNativeTextIfPresent();
    bool sourceIsYacp = false;
    if (!identifySource(sourceIsYacp)) return false;
    if (!sourceIsYacp) {
      if (Storage.exists(ORIGINAL) || Storage.exists((std::string(ROOT) + "/intent").c_str())) {
        LOG_ERR("MIG", "Pending transaction has no YACP source identity; original retained");
        return false;
      }
      // A leftover CrossInk store must not replace an existing native profile.
      if (!requireSourceBackup() || !importCrossInkSettings() || !nativeWifiCredentials()) return false;
      checkpoint("native-settings");
      return true;
    }
    if (!Storage.exists(ORIGINAL)) {
      if (!Storage.exists("/.crosspoint/crossink-settings.json")) return false;
      if (!Storage.ensureDirectoryExists(ROOT) || !io.append(std::string(ROOT) + "/intent", MARK, sizeof(MARK)))
        return false;
      if (!Storage.rename("/.crosspoint", ORIGINAL)) return false;
      checkpoint("original");
    }
    if (!marker(std::string(ROOT) + "/intent") || Storage.exists("/.crosspoint")) return false;
    if (!Storage.ensureDirectoryExists(STAGING) || !globals() || !scan("/") || !bookmarks() || !unknownCaches())
      return false;
    checkpoint("prepared");
    JsonMemory reportMemory;
    JsonDocument report(&reportMemory);
    report["schema"] = 1;
    report["books"] = books;
    report["positions"] = positions;
    report["reviews"] = reviews;
    report["original"] = ORIGINAL;
    if (!io.writeJson(std::string(targetRoot) + "/migration-report.json", report) ||
        !io.append(std::string(targetRoot) + "/migration-ready", MARK, sizeof(MARK)) ||
        !Storage.rename(STAGING, "/.crosspoint"))
      return false;
    checkpoint("activated");
    if (!io.append(done, MARK, sizeof(MARK))) return false;
    LOG_INF("MIG", "Migration complete: %u books, %u positions, %u review records; originals retained", books,
            positions, reviews);
    return true;
  }
};
}  // namespace
}  // namespace legacy

bool LegacyMigration::canPreviewSavedReaderPage() {
  using legacy::Migration;
  if (Storage.exists(Migration::COEX)) return false;
  if (Storage.exists(reading_data::fallbackRoot)) {
    if (!Migration::directory(reading_data::fallbackRoot) ||
        (Migration::possiblyCoexisting() && !Migration::settledIsolatedStore()))
      return false;
    reading_data::isolated = true;
    return true;
  }
  return !Storage.exists(Migration::RECOVERY) && legacy::marker(legacy::CHECKED) &&
         !Storage.exists(Migration::REPAIR) && !Storage.exists(Migration::SOURCE_BACKUP_PENDING) &&
         !Storage.exists(Migration::UPGRADE_BACKUP_PENDING);
}

bool LegacyMigration::run(bool checkedDeepSleepResume) {
  using legacy::Migration;
  reading_data::isolated = false;
#ifdef SIMULATOR
  checkedDeepSleepResume = checkedDeepSleepResume || std::getenv("YACP_TEST_DEEP_RESUME");
#endif
  const auto iso = reading_data::fallbackRoot;
  const bool coexistencePending = Storage.exists(Migration::COEX);
  const bool isolatedDir = Migration::directory(iso);
  if (!coexistencePending && checkedDeepSleepResume && isolatedDir && Migration::settledIsolatedStore()) {
    reading_data::isolated = true;
    return true;
  }
  // A real interrupted v1 activation still owns the previous store.
  // A ready marker without either snapshot cannot select an isolated store.
  if (!coexistencePending && !Storage.exists(iso) && Migration::resumableLegacyActivation()) {
    auto migration = makeUniqueNoThrow<Migration>();
    if (!migration || !migration->recoverFallback() || !Migration::directory(iso)) return false;
    reading_data::isolated = true;
    return true;
  }
  bool useCanonical = false;
  if (coexistencePending || Migration::possiblyCoexisting()) {
    auto migration = makeUniqueNoThrow<Migration>();
    if (!migration) return false;
    const bool proven = migration->provenNativeImport();
    if (coexistencePending || (proven && isolatedDir)) {
      const bool resolved = migration->coexistence(proven);
      if (Migration::directory(iso)) {
        if (!resolved) LOG_ERR("MIG", "Coexistence deferred; active 2.0 data and originals retained");
        reading_data::isolated = true;
        return true;
      }
      if (!resolved || !proven) return false;
    }
    if (proven) {
      useCanonical = true;
      if (Storage.exists(iso))
        LOG_ERR("MIG", "Invalid isolated path; using proven native data, original retained");
      if (Storage.exists(Migration::RECOVERY) &&
          !migration->retire(Migration::RECOVERY, "/.yacp-recovery-v1/history"))
        LOG_ERR("MIG", "Orphaned recovery journal retained; using proven native data");
    }
  }
  if (!useCanonical && Storage.exists(iso)) {
    if (!Migration::directory(iso)) {
      LOG_ERR("MIG", "Isolated reading path is not a directory; original retained");
      return false;
    }
    if (legacy::marker(Migration::RECOVERED)) {
      if (!checkedDeepSleepResume) {
        auto migration = makeUniqueNoThrow<Migration>();
        if (migration) migration->notePossibleLegacyRestore();
      }
    } else {
      auto migration = makeUniqueNoThrow<Migration>();
      if (!migration || !migration->recoverFallback())
        LOG_ERR("MIG", "Reading-data recovery deferred; preserved stores remain available");
    }
    reading_data::isolated = true;
    legacy::failed = false;
    return true;
  }
  const std::string checked = legacy::CHECKED;
  if (checkedDeepSleepResume && !Storage.exists(legacy::Migration::REPAIR) &&
      !Storage.exists(legacy::Migration::SOURCE_BACKUP_PENDING) && legacy::marker(checked)) {
    LOG_DBG("MIG", "Checked deep-sleep resume");
    return true;
  }
  // About 4 KiB for file-copy buffers and path/text scratch, released before
  // ordinary font, reader and network initialization. Anchor storage is lazy.
  auto migration = makeUniqueNoThrow<legacy::Migration>();
  if (!migration) {
    LOG_ERR("MIG", "Cannot allocate migration workspace");
    return legacy::useIsolatedReading();
  }
  legacy::failed = !(Storage.exists(legacy::Migration::REPAIR) ? migration->recoverCurrent() : migration->run());
  if (!legacy::failed && !Storage.exists((std::string("/.crosspoint") + legacy::BOOK_MOVE).c_str()) &&
      !legacy::marker(checked)) {
    legacy::failed = !migration->io.append(checked, legacy::MARK, sizeof(legacy::MARK));
  }
  if (legacy::failed) return legacy::useIsolatedReading();
  return true;
}
bool LegacyMigration::repairTextAfterBookMove() {
  if (reading_data::isolated) return true;
  auto migration = makeUniqueNoThrow<legacy::Migration>();
  if (!migration) {
    LOG_ERR("MIG", "Cannot allocate migration workspace after book move");
    return legacy::useIsolatedReading();
  }
  // Settings and recents are already loaded for book move recovery. Limit
  // this pass to positions and per-book statistics.
  migration->textOnly = true;
  legacy::failed = !migration->recoverNativeTextIfPresent() ||
                   !migration->io.append(legacy::CHECKED, legacy::MARK, sizeof(legacy::MARK));
  if (legacy::failed) return legacy::useIsolatedReading();
  return true;
}
bool LegacyMigration::blocked() { return legacy::failed; }
bool LegacyMigration::sourceBackupFailed() { return legacy::backupFailed; }
