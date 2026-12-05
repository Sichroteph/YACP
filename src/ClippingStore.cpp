#include "ClippingStore.h"

#include <CredentialIntegrity.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <Serialization.h>
#include <Utf8.h>
#include <esp_random.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <cstring>
#include <ctime>

#include "clippings/ClippingPreview.h"
#include "util/BookPathMove.h"

namespace {
constexpr uint8_t LEGACY_VERSION = 1;
constexpr uint8_t LAYOUT_VERSION = 3;
constexpr uint8_t VERSION = 4;
constexpr size_t TEXT_COPY_BUFFER_SIZE = 128;
constexpr size_t HEADER_STRING_MAX = CLIPPING_TEXT_MAX;
constexpr uint16_t LEGACY_CLIPPINGS_PER_BOOK = 64;
constexpr uint16_t LEGACY_CLIPPING_TEXT_MAX = 512;
constexpr char LEGACY_CLIPPINGS_DIR[] = "/.yacp-migration-v1/original/clippings/";
constexpr char LEGACY_MIGRATION_COMPLETE[] = "/.yacp-migration-v1/complete";
constexpr uint8_t LEGACY_MIGRATION_MARK[] = {'Y', 'A', 'C', 'P', 'M', 'I', 'G', 1};
// Previous v4 readers ignore trailing bytes. Keep the receipt with the records
// so an interrupted rewrite cannot publish clips separately from the receipt.
constexpr uint8_t LEGACY_IMPORT_RECEIPT[] = {'Y', 'A', 'C', 'P', 'C', 'L', 'P', 1};

bool readClippingHeader(HalFile& file, uint8_t& version, uint16_t& count, std::string& title,
                        std::string& author, std::string& path) {
  return serialization::tryReadPod(file, version) && version >= LEGACY_VERSION && version <= VERSION &&
         serialization::tryReadPod(file, count) && serialization::tryReadString(file, title, HEADER_STRING_MAX) &&
         serialization::tryReadString(file, author, HEADER_STRING_MAX) &&
         serialization::tryReadString(file, path, HEADER_STRING_MAX);
}

std::string legacyClippingName(const std::string& path) {
  return "epub_" + std::to_string(credential_integrity::crc32(path)) + ".bin";
}

bool legacyMigrationCompleted() {
  auto complete = Storage.open(LEGACY_MIGRATION_COMPLETE);
  uint8_t mark[sizeof(LEGACY_MIGRATION_MARK)];
  return complete && complete.size() == sizeof(mark) && complete.read(mark, sizeof(mark)) == sizeof(mark) &&
         std::memcmp(mark, LEGACY_MIGRATION_MARK, sizeof(mark)) == 0;
}

bool readClippingRecord(HalFile& file, const uint8_t version, Clipping& clip) {
  if (!serialization::tryReadPod(file, clip.spineIndex) || !serialization::tryReadPod(file, clip.startPage) ||
      !serialization::tryReadPod(file, clip.endPage) || !serialization::tryReadPod(file, clip.pageCount) ||
      !serialization::tryReadPod(file, clip.startWordIndex) || !serialization::tryReadPod(file, clip.endWordIndex) ||
      !serialization::tryReadPod(file, clip.wordCount) || !serialization::tryReadPod(file, clip.paragraphIndex) ||
      !serialization::tryReadPod(file, clip.timestamp)) return false;
  if (version >= LAYOUT_VERSION && !serialization::tryReadPod(file, clip.layoutSignature)) return false;
  if (version >= VERSION &&
      (!serialization::tryReadPod(file, clip.startOffset) || !serialization::tryReadPod(file, clip.endOffset) ||
       !serialization::tryReadPod(file, clip.syncRevision) || !serialization::tryReadPod(file, clip.pendingUpload) ||
       file.read(reinterpret_cast<uint8_t*>(clip.id), sizeof(clip.id)) != sizeof(clip.id))) return false;
  if (file.read(reinterpret_cast<uint8_t*>(clip.chapterTitle), sizeof(clip.chapterTitle)) !=
      sizeof(clip.chapterTitle)) return false;
  clip.id[sizeof(clip.id) - 1] = '\0';
  clip.chapterTitle[sizeof(clip.chapterTitle) - 1] = '\0';
  uint32_t textLength = 0;
  if (version == LEGACY_VERSION) {
    if (!serialization::tryReadPod(file, textLength)) return false;
  } else {
    if (!serialization::tryReadPod(file, clip.textLength) || clip.textLength > CLIPPING_TEXT_MAX) return false;
    textLength = clip.textLength;
  }
  clip.textOffset = static_cast<uint32_t>(file.position());
  clip.textLength = static_cast<uint16_t>(std::min<uint32_t>(textLength, CLIPPING_TEXT_MAX));
  const int remaining = file.available();
  return remaining >= 0 && textLength <= static_cast<uint32_t>(remaining) &&
         (textLength == 0 || file.seekCur(textLength));
}

bool truncateDeletionTail(HalFile& journal) {
  const size_t size = journal.size();
  const size_t tail = size % sizeof(Clipping::id);
  if (tail == 0) return true;
  if (!journal.truncate(size - tail)) {
    LOG_ERR("CLIP", "Failed to recover clipping deletion journal");
    return false;
  }
  return true;
}

void copyBounded(char* dst, const size_t dstSize, const char* src) {
  if (dstSize == 0) return;
  if (!src) src = "";
  snprintf(dst, dstSize, "%s", src);
  dst[utf8SafeTruncateBuffer(dst, static_cast<int>(strlen(dst)))] = '\0';
}

bool copyBytes(HalFile& in, HalFile& out, uint16_t length) {
  std::array<uint8_t, TEXT_COPY_BUFFER_SIZE> buffer{};
  while (length > 0) {
    const size_t chunk = std::min<size_t>(length, buffer.size());
    if (in.read(buffer.data(), chunk) != static_cast<int>(chunk)) {
      return false;
    }
    if (out.write(buffer.data(), chunk) != chunk) {
      return false;
    }
    length = static_cast<uint16_t>(length - chunk);
  }
  return true;
}
enum class MovePhase { Check, Move, Rollback };

bool moveStoreFiles(const std::string& from, const std::string& to, const MovePhase phase) {
  const std::string source = ClippingStore::filePathForBook(from, "epub");
  const std::string target = ClippingStore::filePathForBook(to, "epub");
  if (source == target) return true;
  return std::all_of(ClippingStore::FILE_SUFFIXES.begin(), ClippingStore::FILE_SUFFIXES.end(), [&](const char* suffix) {
    const std::string oldPath = source + suffix;
    const std::string newPath = target + suffix;
    if (phase == MovePhase::Check) {
      if (Storage.exists(newPath.c_str())) {
        LOG_ERR("CLIP", "Move would overwrite saved clippings: %s", to.c_str());
        return false;
      }
    } else {
      const auto& src = phase == MovePhase::Move ? oldPath : newPath;
      const auto& dst = phase == MovePhase::Move ? newPath : oldPath;
      if (Storage.exists(src.c_str()) && !Storage.rename(src.c_str(), dst.c_str())) {
        LOG_ERR("CLIP", "Failed moving clipping state: %s -> %s", src.c_str(), dst.c_str());
        return false;
      }
    }
    return true;
  });
}

struct MoveDirectory {
  HalFile file;
  std::string from;
  std::string to;
};
// ponytail: cap directory depth at 32; grow this checked work stack if deeper book folders are needed.
constexpr size_t MAX_MOVE_DEPTH = 32;

bool moveTreeStores(const std::string& from, const std::string& to, const MovePhase phase, MoveDirectory* stack,
                    char* name) {
  for (size_t i = 0; i < MAX_MOVE_DEPTH; ++i) {
    if (stack[i].file) stack[i].file.close();
  }
  HalFile root = Storage.open(from.c_str());
  if (!root || !root.isDirectory()) return false;
  stack[0] = {std::move(root), from, to};
  size_t depth = 1;
  while (depth) {
    auto& directory = stack[depth - 1];
    HalFile entry = directory.file.openNextFile();
    if (!entry) {
      directory.file.close();
      --depth;
      continue;
    }
    const size_t length = entry.getName(name, 1024);
    if (length == 0 || length >= 1024) {
      LOG_ERR("CLIP", "Invalid name in folder move");
      return false;
    }
    if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
    const std::string oldPath = directory.from + (directory.from.back() == '/' ? "" : "/") + name;
    const std::string newPath = directory.to + (directory.to.back() == '/' ? "" : "/") + name;
    if (entry.isDirectory()) {
      if (depth == MAX_MOVE_DEPTH) {
        LOG_ERR("CLIP", "Folder move exceeds directory depth limit");
        return false;
      }
      stack[depth++] = {std::move(entry), oldPath, newPath};
    } else if (!moveStoreFiles(oldPath, newPath, phase)) {
      return false;
    }
  }
  return true;
}
}  // namespace

ClippingStore ClippingStore::instance;

bool ClippingStore::loadForBook(const std::string& filePath, const std::string& title, const std::string& author,
                                const std::string& bookType, const LegacyAnchorResolver& resolveLegacyAnchor) {
  return loadBook(filePath, title, author, bookType, &resolveLegacyAnchor);
}

bool ClippingStore::loadSavedBook(const SavedBook& book) {
  return loadBook(book.path, book.title, "", "epub", nullptr);
}

std::vector<ClippingStore::SavedBook> ClippingStore::listSavedBooks() {
  std::vector<SavedBook> books;
  std::vector<SavedBook> moved;
  auto directory = Storage.open(DIRECTORY);
  if (!directory || !directory.isDirectory()) return books;
  const auto storeName = [](const std::string& path) {
    return filePathForBook(path, "epub").substr(sizeof(DIRECTORY));
  };
  constexpr size_t maxBooks = INT16_MAX;
  while (books.size() + moved.size() < maxBooks) {
    auto entry = directory.openNextFile();
    if (!entry) break;
    char name[64]{};
    if (entry.isDirectory() || !entry.getName(name, sizeof(name))) continue;
    const std::string_view filename(name);
    if (!filename.starts_with("epub_") || !filename.ends_with(".bin")) continue;
    uint8_t version = 0;
    uint16_t count = 0;
    std::string title, author, path;
    if (!readClippingHeader(entry, version, count, title, author, path) || version != VERSION ||
        !count || count > CLIPPING_MAX_PER_BOOK || !FsHelpers::hasEpubExtension(std::string_view(path))) continue;
    if (storeName(path) == filename && Storage.exists(path.c_str())) {
      books.push_back({std::move(path), std::move(title)});
    } else {
      moved.push_back({std::string(filename), std::move(title)});
    }
  }
  directory.close();

  // BookPathMove renames the store with the new path's hash without rewriting
  // its header. Resolve archived books by that hash, including suffixed names.
  if (!moved.empty()) {
    std::sort(moved.begin(), moved.end(), [](const SavedBook& a, const SavedBook& b) { return a.path < b.path; });
    auto read = Storage.open("/read");
    if (read && read.isDirectory()) {
      while (auto entry = read.openNextFile()) {
        char name[512]{};
        if (entry.isDirectory() || !entry.getName(name, sizeof(name)) ||
            !FsHelpers::hasEpubExtension(std::string_view(name))) continue;
        auto path = std::string("/read/") + name;
        const auto key = storeName(path);
        auto match = std::lower_bound(moved.begin(), moved.end(), key,
                                      [](const SavedBook& book, const std::string& key) { return book.path < key; });
        if (match != moved.end() && match->path == key) books.push_back({std::move(path), std::move(match->title)});
      }
    }
  }

  for (auto& book : books) {
    if (book.title.empty()) book.title = book.path.substr(book.path.find_last_of('/') + 1);
  }
  std::sort(books.begin(), books.end(), [](const SavedBook& a, const SavedBook& b) {
    return a.title != b.title ? a.title < b.title : a.path < b.path;
  });
  return books;
}

bool ClippingStore::loadBook(const std::string& filePath, const std::string& title, const std::string& author,
                             const std::string& bookType, const LegacyAnchorResolver* resolveLegacyAnchor) {
  dirty = false;
  loaded = false;
  legacyImported = false;
  for (auto& block : clippingBlocks) block.reset();
  clippingSize = clippingCapacity = 0;
  storeFilePath.clear();
  if (bookType != "epub" || filePath.empty()) {
    LOG_ERR("CLIP", "Invalid clipping book type or path: %s", bookType.c_str());
    return false;
  }

  bookFilePath = filePath;
  bookTitle = title;
  bookAuthor = author;

  storeFilePath = filePathForBook(filePath, bookType);
  const std::string backup = storeFilePath + ".bak";
  if (!Storage.exists(storeFilePath.c_str()) && Storage.exists(backup.c_str()) &&
      !Storage.rename(backup.c_str(), storeFilePath.c_str())) {
    LOG_ERR("CLIP", "Failed to recover clipping backup");
    return false;
  }
  loaded = !Storage.exists(storeFilePath.c_str()) || readFromFile();
  if (!loaded) {
    for (auto& block : clippingBlocks) block.reset();
    clippingSize = clippingCapacity = 0;
  } else if (resolveLegacyAnchor && !legacyImported && !importLegacyClippings(*resolveLegacyAnchor)) {
    LOG_ERR("CLIP", "Legacy clipping import deferred; existing excerpts remain available");
  }
  return loaded;
}

void ClippingStore::unload() {
  if (dirty) saveToFile();
  for (auto& block : clippingBlocks) block.reset();
  clippingSize = clippingCapacity = 0;
  loaded = false;
  bookFilePath.clear();
  bookTitle.clear();
  bookAuthor.clear();
  storeFilePath.clear();
  dirty = false;
  legacyImported = false;
}

ClippingStore::AddResult ClippingStore::addClipping(const uint16_t spineIndex, const uint16_t startPage,
                                                    const uint16_t endPage, const uint16_t pageCount,
                                                    const uint16_t startWordIndex, const uint16_t endWordIndex,
                                                    const uint16_t wordCount, const char* chapterTitle,
                                                    const uint16_t paragraphIndex, const std::string& text,
                                                    const uint32_t layoutSignature, const uint32_t startOffset,
                                                    const uint32_t endOffset) {
  if (clippingSize >= CLIPPING_MAX_PER_BOOK) {
    LOG_ERR("CLIP", "Clipping limit (%u) reached", CLIPPING_MAX_PER_BOOK);
    return AddResult::LimitReached;
  }

  if (!loaded || text.size() > CLIPPING_TEXT_MAX || !reserveClippings(clippingSize + 1)) {
    LOG_ERR("CLIP", "Cannot add clipping: invalid store, text length, or allocation failure");
    return AddResult::SaveFailed;
  }
  Clipping clipping;
  clipping.spineIndex = spineIndex;
  clipping.startPage = startPage;
  clipping.endPage = endPage;
  clipping.pageCount = std::max<uint16_t>(1, pageCount);
  clipping.startWordIndex = startWordIndex;
  clipping.endWordIndex = endWordIndex;
  clipping.wordCount = wordCount;
  clipping.paragraphIndex = paragraphIndex;
  const time_t now = time(nullptr);
  clipping.timestamp = now > 1577836800 ? static_cast<uint32_t>(now) : 0;
  clipping.layoutSignature = layoutSignature;
  clipping.startOffset = startOffset;
  clipping.endOffset = endOffset;
  copyBounded(clipping.chapterTitle, sizeof(clipping.chapterTitle), chapterTitle);
  clipping.textLength = static_cast<uint16_t>(std::min(text.size(), CLIPPING_TEXT_MAX));

  clippingRef(clippingSize++) = clipping;
  dirty = true;
  if (!writeToFile(&text, clippingSize - 1)) {
    --clippingSize;
    dirty = true;
    return AddResult::SaveFailed;
  }
  dirty = false;
  return AddResult::Added;
}

bool ClippingStore::removeClippingAt(const size_t index) {
  if (!loaded || index >= clippingSize) return false;
  if (clippingRef(index).id[0]) {
    HalFile journal = Storage.open((storeFilePath + ".deleted").c_str(), O_WRONLY | O_CREAT | O_APPEND);
    if (!journal || !truncateDeletionTail(journal)) {
      LOG_ERR("CLIP", "Failed to open clipping deletion journal");
      return false;
    }
    const size_t originalSize = journal.size();
    if (journal.write(reinterpret_cast<const uint8_t*>(clippingRef(index).id), sizeof(clippingRef(index).id)) !=
        sizeof(clippingRef(index).id)) {
      if (!journal.truncate(originalSize)) LOG_ERR("CLIP", "Failed to roll back clipping deletion journal");
      LOG_ERR("CLIP", "Failed to queue clipping deletion");
      return false;
    }
    journal.flush();
  }
  Clipping clipping = std::move(clippingRef(index));
  for (size_t i = index; i + 1 < clippingSize; ++i) clippingRef(i) = clippingRef(i + 1);
  --clippingSize;
  dirty = true;
  if (!saveToFile()) {
    for (size_t i = clippingSize; i > index; --i) clippingRef(i) = clippingRef(i - 1);
    clippingRef(index) = clipping;
    ++clippingSize;
    dirty = true;
    return false;
  }
  return true;
}

const Clipping* ClippingStore::clippingAt(const size_t index) const {
  if (index >= clippingSize) return nullptr;
  return &clippingBlocks[index / CLIPPINGS_PER_BLOCK][index % CLIPPINGS_PER_BLOCK];
}

bool ClippingStore::readClippingPreview(const size_t index, char* out, const size_t outSize, size_t& outLength) const {
  outLength = 0;
  if (out && outSize > 0) out[0] = '\0';
  const Clipping* clipping = clippingAt(index);
  if (!out || outSize == 0 || !clipping || storeFilePath.empty()) {
    LOG_ERR("CLIP", "Invalid clipping preview index: %u", static_cast<unsigned>(index));
    return false;
  }
  if (clipping->textLength == 0) return true;

  HalFile f;
  if (!Storage.openFileForRead("CLIP", storeFilePath, f)) return false;
  if (!f.seek(clipping->textOffset)) {
    LOG_ERR("CLIP", "Failed to seek clipping preview at %u", clipping->textOffset);
    return false;
  }
  const bool ok = clippingPreview::read(f, clipping->textLength, out, outSize, outLength);
  if (!ok) LOG_ERR("CLIP", "Failed to read clipping preview at %u", clipping->textOffset);
  return ok;
}

bool ClippingStore::readClippingText(const size_t index, std::string& out) const {
  const Clipping* clipping = clippingAt(index);
  if (!clipping) return false;
  return readClippingText(*clipping, out);
}

bool ClippingStore::readClippingText(const Clipping& clipping, std::string& out) const {
  out.clear();
  if (clipping.textLength == 0) return true;
  if (storeFilePath.empty()) return false;

  HalFile f;
  if (!Storage.openFileForRead("CLIP", storeFilePath, f)) {
    return false;
  }
  if (!f.seek(clipping.textOffset)) {
    LOG_ERR("CLIP", "Failed to seek clipping text at %u: %s", clipping.textOffset, storeFilePath.c_str());
    return false;
  }
  out.resize(clipping.textLength);
  const int expected = static_cast<int>(clipping.textLength);
  const bool ok = f.read(&out[0], clipping.textLength) == expected;
  if (!ok) {
    out.clear();
    LOG_ERR("CLIP", "Failed to read clipping text at %u: %s", clipping.textOffset, storeFilePath.c_str());
  }
  return ok;
}

bool ClippingStore::saveToFile() {
  if (!loaded) return false;
  if (!dirty) return true;
  if (writeToFile()) {
    dirty = false;
    return true;
  }
  return false;
}

bool ClippingStore::prepareSync() {
  for (size_t index = 0; index < clippingSize; ++index) {
    Clipping& clipping = clippingRef(index);
    if (clipping.id[0]) continue;
    uint8_t bytes[16];
    esp_fill_random(bytes, sizeof(bytes));
    static constexpr char HEX_DIGITS[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(bytes); ++i) {
      clipping.id[i * 2] = HEX_DIGITS[bytes[i] >> 4];
      clipping.id[i * 2 + 1] = HEX_DIGITS[bytes[i] & 15];
    }
    clipping.id[32] = '\0';
    dirty = true;
  }
  return saveToFile();
}

bool ClippingStore::finishUploads() {
  for (size_t index = 0; index < clippingSize; ++index) {
    Clipping& clipping = clippingRef(index);
    if (!clipping.pendingUpload) continue;
    clipping.pendingUpload = false;
    dirty = true;
  }
  return saveToFile();
}

bool ClippingStore::nextDeletion(uint32_t& offset, char (&id)[65]) const {
  id[0] = '\0';
  const std::string path = storeFilePath + ".deleted";
  if (!Storage.exists(path.c_str())) return true;
  HalFile journal = Storage.open(path.c_str(), O_RDWR);
  if (!journal || !truncateDeletionTail(journal)) return false;
  if (offset % sizeof(id) != 0 || !journal.seek(offset)) {
    LOG_ERR("CLIP", "Invalid clipping deletion journal");
    return false;
  }
  while (offset < journal.size()) {
    if (journal.read(reinterpret_cast<uint8_t*>(id), sizeof(id)) != sizeof(id)) {
      LOG_ERR("CLIP", "Failed to read clipping deletion");
      return false;
    }
    offset += sizeof(id);
    id[sizeof(id) - 1] = '\0';
    size_t index = 0;
    while (index < clippingSize && strcmp(clippingAt(index)->id, id) != 0) ++index;
    if (index == clippingSize) return true;
  }
  id[0] = '\0';
  return true;
}

bool ClippingStore::finishDeletions() {
  const std::string path = storeFilePath + ".deleted";
  if (!Storage.exists(path.c_str()) || Storage.remove(path.c_str())) return true;
  LOG_ERR("CLIP", "Failed to clear acknowledged deletions");
  return false;
}

bool ClippingStore::applyRemote(const Clipping& clipping, const std::string& text, const bool deleted) {
  if (!loaded || (!deleted && text.size() > CLIPPING_TEXT_MAX)) return false;
  size_t index = 0;
  while (index < clippingSize && strcmp(clippingRef(index).id, clipping.id) != 0) ++index;
  if (index == clippingSize) {
    if (deleted) return true;
    if (clippingSize >= CLIPPING_MAX_PER_BOOK || !reserveClippings(clippingSize + 1)) {
      LOG_ERR("CLIP", "Remote clipping exceeds local capacity");
      return false;
    }
    clippingRef(clippingSize++) = clipping;
    if (!writeToFile(&text, index)) {
      --clippingSize;
      return false;
    }
    return true;
  }
  if (!deleted && clippingRef(index).syncRevision == clipping.syncRevision && !clippingRef(index).pendingUpload)
    return true;
  const Clipping previous = clippingRef(index);
  if (deleted) {
    for (size_t i = index; i + 1 < clippingSize; ++i) clippingRef(i) = clippingRef(i + 1);
    --clippingSize;
  } else {
    clippingRef(index) = clipping;
  }
  if (writeToFile(deleted ? nullptr : &text, index)) return true;
  if (deleted) {
    for (size_t i = clippingSize; i > index; --i) clippingRef(i) = clippingRef(i - 1);
    ++clippingSize;
  }
  clippingRef(index) = previous;
  return false;
}

bool ClippingStore::reserveClippings(const size_t count) {
  if (count > CLIPPING_MAX_PER_BOOK) return false;
  while (clippingCapacity < count) {
    auto block = makeUniqueNoThrow<Clipping[]>(CLIPPINGS_PER_BLOCK);
    if (!block) {
      LOG_ERR("CLIP", "OOM: clipping block (%u bytes)", static_cast<unsigned>(CLIPPINGS_PER_BLOCK * sizeof(Clipping)));
      return false;
    }
    clippingBlocks[clippingCapacity / CLIPPINGS_PER_BLOCK] = std::move(block);
    clippingCapacity += CLIPPINGS_PER_BLOCK;
  }
  return true;
}

std::string ClippingStore::legacyReadSource(const std::string& path, const std::string& title,
                                             const std::string& author) {
  constexpr std::string_view read = "/read/";
  if (path.size() <= read.size() || path.find('/', read.size()) != std::string::npos ||
      title.empty() || author.empty()) return {};
  for (size_t i = 0; i < read.size(); ++i) {
    const char c = path[i];
    if ((c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c) != read[i]) return {};
  }
  if (!legacyMigrationCompleted()) return {};
  auto directory = Storage.open(LEGACY_CLIPPINGS_DIR);
  if (!directory || !directory.isDirectory()) return {};
  std::string source;
  while (auto entry = directory.openNextFile()) {
    char name[32]{};
    if (entry.isDirectory() || !entry.getName(name, sizeof(name))) continue;
    uint8_t version = 0;
    uint16_t count = 0;
    std::string archivedTitle, archivedAuthor, archivedPath;
    if (!readClippingHeader(entry, version, count, archivedTitle, archivedAuthor, archivedPath) ||
        version != LEGACY_VERSION || count == 0 || count > LEGACY_CLIPPINGS_PER_BOOK ||
        archivedTitle != title || archivedAuthor != author || legacyClippingName(archivedPath) != name) continue;
    entry.close();
    if (!BookPathMove::matchesLegacyReadMove(archivedPath, path)) continue;
    if (!source.empty() && source != archivedPath) return {};
    source = std::move(archivedPath);
  }
  directory.close();
  if (source.empty()) return {};
  const auto target = BookPathMove::legacyReadDestination(source);
  return target == path || (!target.empty() && BookPathMove::matchesLegacyReadMove(target, path)) ? source : "";
}

bool ClippingStore::importLegacyClippings(const LegacyAnchorResolver& resolveAnchor) {
  std::string originalPath = bookFilePath;
  std::string sourcePath = LEGACY_CLIPPINGS_DIR + legacyClippingName(originalPath);
  if (!Storage.exists(sourcePath.c_str())) {
    if (!resolveAnchor) return true;
    originalPath = legacyReadSource(bookFilePath, bookTitle, bookAuthor);
    if (originalPath.empty()) return true;
    sourcePath = LEGACY_CLIPPINGS_DIR + legacyClippingName(originalPath);
  } else if (!legacyMigrationCompleted()) {
    return true;
  }
  const bool relocated = originalPath != bookFilePath;

  HalFile archive;
  uint8_t version = 0;
  uint16_t count = 0;
  {
    std::string title, author, path;
    if (!Storage.openFileForRead("CLIP", sourcePath, archive) ||
        !readClippingHeader(archive, version, count, title, author, path) ||
        version != LEGACY_VERSION || count > LEGACY_CLIPPINGS_PER_BOOK || path != originalPath) return false;
  }

  const size_t existingCount = clippingSize;
  HalFile existing;
  if (existingCount && !Storage.openFileForRead("CLIP", storeFilePath, existing)) return false;
  auto selectedText = resolveAnchor ? makeUniqueNoThrow<char[]>(LEGACY_CLIPPING_TEXT_MAX + 1) : nullptr;
  std::bitset<CLIPPING_MAX_PER_BOOK> matched;
  bool relocationProven = !relocated;
  const auto merge = [&] {
    for (uint16_t i = 0; i < count; ++i) {
      Clipping archived;
      if (!readClippingRecord(archive, version, archived)) return false;
      const auto nextRecord = archive.position();
      bool duplicate = false;
      for (size_t j = 0; j < existingCount; ++j) {
        const auto& active = clippingRef(j);
        if (matched[j] || active.spineIndex != archived.spineIndex || active.textLength != archived.textLength) continue;

        // Pair occurrences one-to-one, keeping repeated excerpts in the source.
        if (!existing.seek(active.textOffset) || !archive.seek(archived.textOffset)) return false;
        uint8_t current[64], old[64];
        size_t remaining = archived.textLength;
        while (remaining > 0) {
          const size_t chunk = std::min(remaining, sizeof(current));
          if (existing.read(current, chunk) != static_cast<int>(chunk) ||
              archive.read(old, chunk) != static_cast<int>(chunk)) return false;
          if (std::memcmp(current, old, chunk) != 0) break;
          remaining -= chunk;
        }
        if (remaining == 0) {
          matched[j] = true;
          duplicate = true;
          relocationProven |= archived.textLength > 0;
          break;
        }
      }
      if (!duplicate && selectedText && archived.textLength > 0 && archived.textLength <= LEGACY_CLIPPING_TEXT_MAX) {
        if (!archive.seek(archived.textOffset) ||
            archive.read(selectedText.get(), archived.textLength) != archived.textLength)
          return false;
        selectedText[archived.textLength] = '\0';
        if (!std::memchr(selectedText.get(), '\0', archived.textLength)) {
          resolveAnchor(archived, selectedText.get());
          relocationProven |= archived.startOffset < archived.endOffset && archived.endOffset != UINT32_MAX;
        }
      }
      if (!archive.seek(nextRecord)) return false;
      if (duplicate) continue;
      if (!reserveClippings(clippingSize + 1)) return false;

      // Old page/word ordinals are metadata only. Navigation requires an
      // independently resolved source range in the current EPUB.
      clippingRef(clippingSize++) = archived;
    }
    return archive.available() == 0;
  };
  if (!merge()) {
    clippingSize = existingCount;
    return false;
  }
  // A retired path can point at a different edition with identical metadata.
  // Require retained text evidence before attaching that archive to this EPUB.
  if (!relocationProven) {
    clippingSize = existingCount;
    return true;
  }
  if (existing) existing.close();
  legacyImported = true;
  if (!writeToFile(nullptr, SIZE_MAX, &archive, existingCount)) {
    legacyImported = false;
    clippingSize = existingCount;
    return false;
  }
  LOG_INF("CLIP", "Imported %u legacy excerpts", static_cast<unsigned>(clippingSize - existingCount));
  return true;
}

bool ClippingStore::readFromFile() {
  clippingSize = 0;
  HalFile file;
  if (!Storage.openFileForRead("CLIP", storeFilePath, file)) return false;

  uint8_t version = 0;
  uint16_t count = 0;
  std::string title, author, storedPath;
  if (!readClippingHeader(file, version, count, title, author, storedPath)) {
    LOG_ERR("CLIP", "Failed to read clipping header: %s", storeFilePath.c_str());
    return false;
  }
  if (count > CLIPPING_MAX_PER_BOOK) {
    LOG_ERR("CLIP", "Clipping count %u exceeds max, file may be corrupt: %s", count, storeFilePath.c_str());
    return false;
  }

  if (bookTitle.empty()) bookTitle = std::move(title);
  if (bookAuthor.empty()) bookAuthor = std::move(author);
  if (!reserveClippings(count)) return false;
  for (uint16_t i = 0; i < count; ++i) {
    Clipping clipping;
    if (!readClippingRecord(file, version, clipping)) {
      LOG_ERR("CLIP", "Clipping file truncated or invalid at record %u: %s", i, storeFilePath.c_str());
      return false;
    }
    clippingRef(clippingSize++) = clipping;
  }

  uint8_t receipt[sizeof(LEGACY_IMPORT_RECEIPT)];
  legacyImported = version == VERSION && file.available() == static_cast<int>(sizeof(receipt)) &&
                   file.read(receipt, sizeof(receipt)) == sizeof(receipt) &&
                   std::memcmp(receipt, LEGACY_IMPORT_RECEIPT, sizeof(receipt)) == 0;
  return true;
}

bool ClippingStore::writeToFile(const std::string* replacementText, const size_t replacementIndex,
                                HalFile* legacySource, const size_t legacyStart) {
  if (!loaded || storeFilePath.empty() || bookTitle.size() > HEADER_STRING_MAX ||
      bookAuthor.size() > HEADER_STRING_MAX || bookFilePath.size() > HEADER_STRING_MAX ||
      clippingSize > CLIPPING_MAX_PER_BOOK || (replacementText && replacementText->size() > CLIPPING_TEXT_MAX)) {
    LOG_ERR("CLIP", "Refusing to write invalid or incompletely loaded clipping store");
    return false;
  }
  const uint16_t count = static_cast<uint16_t>(clippingSize);
  auto newTextOffsets = makeUniqueNoThrow<uint32_t[]>(count);
  if (count && !newTextOffsets) {
    LOG_ERR("CLIP", "OOM: clipping text offsets");
    return false;
  }
  Storage.mkdir("/.crosspoint");
  Storage.mkdir(DIRECTORY);

  const std::string tmpPath = storeFilePath + ".tmp";
  const std::string backupPath = storeFilePath + ".bak";
  if (!Storage.exists(storeFilePath.c_str()) && Storage.exists(backupPath.c_str())) {
    if (!Storage.rename(backupPath.c_str(), storeFilePath.c_str())) {
      LOG_ERR("CLIP", "Failed to recover clipping backup: %s", backupPath.c_str());
      return false;
    }
    LOG_INF("CLIP", "Recovered clipping backup: %s", storeFilePath.c_str());
  }
  if (Storage.exists(tmpPath.c_str())) Storage.remove(tmpPath.c_str());
  if (Storage.exists(backupPath.c_str()) && Storage.exists(storeFilePath.c_str())) Storage.remove(backupPath.c_str());

  HalFile source;
  const std::string& sourcePath = storeFilePath;
  const bool hasTextSource = Storage.exists(sourcePath.c_str());
  const bool hasDestination = Storage.exists(storeFilePath.c_str());
  if (hasTextSource && !Storage.openFileForRead("CLIP", sourcePath, source)) {
    LOG_ERR("CLIP", "Failed to open clipping source for rewrite: %s", sourcePath.c_str());
    return false;
  }

  HalFile f = Storage.open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC);
  if (!f) {
    if (source) source.close();
    LOG_ERR("CLIP", "Failed to open clipping temp file for write: %s", tmpPath.c_str());
    return false;
  }

  if (!serialization::tryWritePod(f, VERSION) || !serialization::tryWritePod(f, count) ||
      !serialization::tryWriteString(f, bookTitle) || !serialization::tryWriteString(f, bookAuthor) ||
      !serialization::tryWriteString(f, bookFilePath)) {
    LOG_ERR("CLIP", "Failed to write clipping header: %s", tmpPath.c_str());
    f.close();
    if (source) source.close();
    Storage.remove(tmpPath.c_str());
    return false;
  }

  for (uint16_t i = 0; i < count; ++i) {
    const Clipping& clipping = clippingRef(i);
    if (!serialization::tryWritePod(f, clipping.spineIndex) || !serialization::tryWritePod(f, clipping.startPage) ||
        !serialization::tryWritePod(f, clipping.endPage) || !serialization::tryWritePod(f, clipping.pageCount) ||
        !serialization::tryWritePod(f, clipping.startWordIndex) ||
        !serialization::tryWritePod(f, clipping.endWordIndex) || !serialization::tryWritePod(f, clipping.wordCount) ||
        !serialization::tryWritePod(f, clipping.paragraphIndex) || !serialization::tryWritePod(f, clipping.timestamp) ||
        !serialization::tryWritePod(f, clipping.layoutSignature) ||
        !serialization::tryWritePod(f, clipping.startOffset) || !serialization::tryWritePod(f, clipping.endOffset) ||
        !serialization::tryWritePod(f, clipping.syncRevision) ||
        !serialization::tryWritePod(f, clipping.pendingUpload) ||
        f.write(reinterpret_cast<const uint8_t*>(clipping.id), sizeof(clipping.id)) != sizeof(clipping.id) ||
        f.write(reinterpret_cast<const uint8_t*>(clipping.chapterTitle), sizeof(clipping.chapterTitle)) !=
            sizeof(clipping.chapterTitle)) {
      LOG_ERR("CLIP", "Failed to write clipping record %u: %s", i, storeFilePath.c_str());
      f.close();
      if (source) source.close();
      Storage.remove(tmpPath.c_str());
      return false;
    }

    const bool useReplacement = replacementText && i == replacementIndex;
    const uint16_t textLen = useReplacement
                                 ? static_cast<uint16_t>(std::min(replacementText->size(), CLIPPING_TEXT_MAX))
                                 : clipping.textLength;
    if (!serialization::tryWritePod(f, textLen)) {
      LOG_ERR("CLIP", "Failed to write clipping text length %u: %s", i, tmpPath.c_str());
      f.close();
      if (source) source.close();
      Storage.remove(tmpPath.c_str());
      return false;
    }

    const uint32_t newTextOffset = static_cast<uint32_t>(f.position());
    bool wroteText = true;
    if (textLen > 0 && useReplacement) {
      wroteText = f.write(reinterpret_cast<const uint8_t*>(replacementText->data()), textLen) == textLen;
    } else if (textLen > 0) {
      auto& textSource = legacySource && i >= legacyStart ? *legacySource : source;
      wroteText = textSource && textSource.seek(clipping.textOffset) && copyBytes(textSource, f, textLen);
    }
    if (!wroteText) {
      LOG_ERR("CLIP", "Failed to write clipping text %u: %s", i, tmpPath.c_str());
      f.close();
      if (source) source.close();
      Storage.remove(tmpPath.c_str());
      return false;
    }
    newTextOffsets[i] = newTextOffset;
  }

  if (legacyImported && f.write(LEGACY_IMPORT_RECEIPT, sizeof(LEGACY_IMPORT_RECEIPT)) != sizeof(LEGACY_IMPORT_RECEIPT)) {
    LOG_ERR("CLIP", "Failed to write legacy clipping import receipt");
    f.close();
    if (source) source.close();
    Storage.remove(tmpPath.c_str());
    return false;
  }
  f.flush();
  const bool closed = f.close();
  if (source) source.close();
  if (!closed) {
    LOG_ERR("CLIP", "Failed to close clipping temp file");
    Storage.remove(tmpPath.c_str());
    return false;
  }

  if (hasDestination && !Storage.rename(storeFilePath.c_str(), backupPath.c_str())) {
    LOG_ERR("CLIP", "Failed to back up clipping file: %s", storeFilePath.c_str());
    Storage.remove(tmpPath.c_str());
    return false;
  }
  if (!Storage.rename(tmpPath.c_str(), storeFilePath.c_str())) {
    LOG_ERR("CLIP", "Failed to replace clipping file: %s", storeFilePath.c_str());
    Storage.remove(tmpPath.c_str());
    if (hasDestination) Storage.rename(backupPath.c_str(), storeFilePath.c_str());
    return false;
  }
  if (hasDestination && Storage.exists(backupPath.c_str())) {
    Storage.remove(backupPath.c_str());
  }
  for (uint16_t i = 0; i < count; ++i) {
    clippingRef(i).textOffset = newTextOffsets[i];
  }
  return true;
}

bool ClippingStore::deleteForFilePath(const std::string& filePath, const std::string& bookType) {
  const std::string path = filePathForBook(filePath, bookType);
  bool ok = true;
  for (const char* suffix : FILE_SUFFIXES) {
    const std::string sidecar = path + suffix;
    if (Storage.exists(sidecar.c_str()) && !Storage.remove(sidecar.c_str())) {
      LOG_ERR("CLIP", "Failed deleting clipping state: %s", sidecar.c_str());
      ok = false;
    }
  }
  return ok;
}

bool ClippingStore::moveBook(const std::string& from, const std::string& to) {
  if (from == to) return true;
  if (Storage.exists(to.c_str())) return false;
  bool directory = false;
  {
    HalFile root = Storage.open(from.c_str());
    if (!root) return false;
    directory = root.isDirectory();
  }
  // Reuse one checked heap workspace for preflight, move, and rollback.
  auto stack = directory ? makeUniqueNoThrow<MoveDirectory[]>(MAX_MOVE_DEPTH) : nullptr;
  auto name = directory ? makeUniqueNoThrow<char[]>(1024) : nullptr;
  if (directory && (!stack || !name)) {
    LOG_ERR("CLIP", "OOM: folder move work stack");
    return false;
  }
  const auto move = [&](const MovePhase phase) {
    return directory ? moveTreeStores(from, to, phase, stack.get(), name.get()) : moveStoreFiles(from, to, phase);
  };
  if (!move(MovePhase::Check)) return false;
  if (move(MovePhase::Move) && Storage.rename(from.c_str(), to.c_str())) return true;
  if (!move(MovePhase::Rollback)) {
    LOG_ERR("CLIP", "Book move rollback failed: %s -> %s", from.c_str(), to.c_str());
  }
  return false;
}
