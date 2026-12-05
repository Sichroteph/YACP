#include <cstdio>
#include <functional>

#include "ClippingStore.h"
#include "CrossPointState.h"
#include "RecentBooksStore.h"
#include "activities/reader/FinishedBooksIndex.h"
#include "util/BookGallery.h"
#include "util/BookPathMove.h"
#include "util/BookmarkUtil.h"

// Only gallery naming is stubbed; its own format is covered separately.
bool BookGallery::folderForBook(std::string_view path, char (&out)[FOLDER_CAPACITY]) {
  snprintf(out, sizeof(out), "/.book-galleries/%zu", std::hash<std::string_view>{}(path));
  return true;
}
const std::string source = "/Books/Example.epub", target = "/read/Example.epub";
std::string cache(const std::string& p) { return "/.crosspoint/epub_" + std::to_string(std::hash<std::string>{}(p)); }
std::string profile(const std::string& p) {
  return "/.crosspoint/book_profiles/epub_" + std::to_string(std::hash<std::string>{}(p));
}
std::string gallery(const std::string& p) {
  char value[BookGallery::FOLDER_CAPACITY];
  BookGallery::folderForBook(p, value);
  return value;
}
void put(const std::string& path, const std::string& content) { files[path] = {content.begin(), content.end()}; }
std::string text(const std::string& path) {
  const auto& bytes = files.at(path);
  return {bytes.begin(), bytes.end()};
}
bool seededCompanion = true;
const std::string companion = R"({"opaque":"unchanged","sync":true})";
void seed(bool withCompanion = true) {
  seededCompanion = withCompanion;
  for (const auto& h : handles) assert(h.second == 0);
  files.clear();
  directories.clear();
  handles.clear();
  mutation = failAt = 0;
  tornWrites = historyCollision = false;
  assert(BookPathMove::recover());
  directories = {"/.crosspoint", "/Books", "/read", cache(source), profile(source), gallery(source)};
  put(source, "EPUB payload");
  if (withCompanion) put(source + ".meta.json", companion);
  put(cache(source) + "/progress.bin", "exact progress");
  put(cache(source) + "/stats.bin", "reading history");
  put(cache(source) + "/unknown.bin", "keep unknown data");
  put(profile(source) + "/a.bin", "book preferences");
  put(gallery(source) + "/image.bmp", "sleep image");
  put(BookmarkUtil::getBookmarkPath(source), "bookmarks");
  for (const char* suffix : ClippingStore::FILE_SUFFIXES) {
    put(ClippingStore::filePathForBook(source, "epub") + suffix, std::string("clipping data") + suffix);
  }
  put("/.crosspoint/recent.json", "recent:" + source);
  put("/.crosspoint/state.json", "state:" + source);
  finishedPath = RECENT_BOOKS.path = APP_STATE.openEpubPath = source;
}
void checkContent(const std::string& path) {
  assert(text(path) == "EPUB payload");
  if (seededCompanion) {
    assert(text(path + ".meta.json") == companion);
    assert(!files.count((path == source ? target : source) + ".meta.json"));
  } else {
    assert(!files.count(source + ".meta.json") && !files.count(target + ".meta.json"));
  }
  assert(text(cache(path) + "/progress.bin") == "exact progress");
  assert(text(cache(path) + "/stats.bin") == "reading history");
  assert(text(cache(path) + "/unknown.bin") == "keep unknown data");
  assert(text(profile(path) + "/a.bin") == "book preferences");
  assert(text(gallery(path) + "/image.bmp") == "sleep image");
  assert(text(BookmarkUtil::getBookmarkPath(path)) == "bookmarks");
  for (const char* suffix : ClippingStore::FILE_SUFFIXES) {
    assert(text(ClippingStore::filePathForBook(path, "epub") + suffix) == std::string("clipping data") + suffix);
    const auto& otherPath = path == source ? target : source;
    assert(!files.count(ClippingStore::filePathForBook(otherPath, "epub") + suffix));
  }
}
bool reboot() {
  if (!BookPathMove::prepareRecovery()) return false;
  RECENT_BOOKS.path = text("/.crosspoint/recent.json").substr(7);
  APP_STATE.openEpubPath = text("/.crosspoint/state.json").substr(6);
  return BookPathMove::recover();
}
void legacyJournal(uint8_t version, uint16_t presence) {
  std::vector<uint8_t> record(24 + 512 * 2 + 4, 0);
  memcpy(record.data(), "YBM1", 4);
  record[4] = version;
  record[5] = uint8_t(presence);
  record[7] = uint8_t(presence >> 8);
  memcpy(record.data() + 24, source.c_str(), source.size());
  memcpy(record.data() + 24 + 512, target.c_str(), target.size());
  uint32_t hash = 2166136261u;
  for (size_t i = 0; i < record.size() - 4; ++i) hash = (hash ^ record[i]) * 16777619u;
  for (unsigned i = 0; i < 4; ++i) record[record.size() - 4 + i] = uint8_t(hash >> (i * 8));
  files["/.crosspoint/book-move.bin"] = std::move(record);
}
int main() {
  seed();
  assert(BookPathMove::move(source, target));
  checkContent(target);
  assert(finishedPath == target && RECENT_BOOKS.path == target && APP_STATE.openEpubPath == target);
  const unsigned operations = mutation;
  unsigned cases = 1;
  for (unsigned n = 1; n <= operations; ++n) {
    for (bool torn : {false, true}) {
      seed();
      failAt = n;
      tornWrites = torn;
      assert(!BookPathMove::move(source, target));
      failAt = 0;
      if (reboot()) {
        if (files.count(target)) {
          checkContent(target);
          assert(finishedPath == target && RECENT_BOOKS.path == target && APP_STATE.openEpubPath == target);
        } else
          checkContent(source);
        assert(!BookPathMove::blocked());
      } else {
        // A torn intent has not authorized any rename. Keep it, and all data.
        assert(BookPathMove::blocked());
        checkContent(source);
      }
      ++cases;
    }
  }
  for (unsigned component = 0; component < 5; ++component) {
    seed();
    const std::string collision[] = {target, cache(target), BookmarkUtil::getBookmarkPath(target), profile(target),
                                     gallery(target)};
    put(collision[component], "unrelated target data");
    const auto originals = files;
    assert(!BookPathMove::move(source, target));
    assert(files == originals);
    assert(mutation == 0);
    ++cases;
  }
  for (const char* suffix : ClippingStore::FILE_SUFFIXES) {
    seed();
    put(ClippingStore::filePathForBook(target, "epub") + suffix, "unrelated clippings");
    const auto originals = files;
    assert(!BookPathMove::move(source, target));
    assert(files == originals);
    assert(mutation == 0);
    ++cases;
  }
  for (const std::string& invalid : std::vector<std::string>{
           "/", "/read/../Example.epub", "/.hidden/Example.epub", "/read//Example.epub", "/books/example.epub",
           "/read/Example.xtc", std::string("/read/") + std::string(512, 'a')}) {
    seed();
    const auto originals = files;
    assert(!BookPathMove::move(source, invalid));
    assert(files == originals);
    ++cases;
  }
  seed();
  historyCollision = true;
  assert(!BookPathMove::move(source, target));
  checkContent(source);
  assert(mutation == 0);
  ++cases;

  // Web Novels uploads a staging file before finalizing a new EPUB.
  seed();
  const std::string newBook = "/Books/New.epub", stagedNewBook = newBook + ".new";
  put(stagedNewBook, "new EPUB payload");
  assert(BookPathMove::move(stagedNewBook, newBook));
  assert(!Storage.exists(stagedNewBook.c_str()) && text(newBook) == "new EPUB payload");
  checkContent(source);
  ++cases;

  // On update, the plugin has removed the existing EPUB before renaming
  // the uploaded replacement. Reading state for the final name stays put.
  seed();
  const std::string stagedUpdate = source + ".new";
  put(stagedUpdate, "updated EPUB payload");
  put(stagedUpdate + ".meta.json", "staged companion stays separate");
  const auto beforeCollision = files;
  assert(!BookPathMove::move(stagedUpdate, source));
  assert(files == beforeCollision && !BookPathMove::hasPending());
  ++cases;

  files.erase(source);
  auto expectedUpdate = files;
  expectedUpdate[source] = expectedUpdate.at(stagedUpdate);
  expectedUpdate.erase(stagedUpdate);
  historyCollision = true;
  assert(BookPathMove::move(stagedUpdate, source));
  assert(files == expectedUpdate && !BookPathMove::hasPending());
  assert(finishedPath == source && RECENT_BOOKS.path == source && APP_STATE.openEpubPath == source);
  ++cases;

  // Losing power before or after the FAT rename must retain the reading state.
  for (unsigned fault : {3u, 4u}) {
    seed();
    files.erase(source);
    put(stagedUpdate, "updated EPUB payload");
    put(stagedUpdate + ".meta.json", "staged companion stays separate");
    failAt = fault;
    assert(!BookPathMove::move(stagedUpdate, source));
    assert(BookPathMove::hasPending());
    failAt = 0;
    assert(reboot());
    assert(files == expectedUpdate && !BookPathMove::hasPending());
    assert(finishedPath == source && RECENT_BOOKS.path == source && APP_STATE.openEpubPath == source);
    ++cases;
  }

  seed();
  put(stagedNewBook, "new EPUB payload");
  const auto beforeWrongName = files;
  assert(!BookPathMove::move(stagedNewBook, "/read/New.epub"));
  assert(!BookPathMove::move(stagedNewBook, "/Books/Other.epub"));
  assert(files == beforeWrongName && !BookPathMove::hasPending());
  ++cases;

  // Interrupt every metadata write, then interrupt its recovery as well.
  for (unsigned n = 1; n <= operations; ++n) {
    seed();
    failAt = n;
    BookPathMove::move(source, target);
    failAt = 0;
    if (!files.count("/.crosspoint/book-move.bin")) continue;
    if (!BookPathMove::prepareRecovery()) continue;
    mutation = 0;
    failAt = 1;
    reboot();
    failAt = 0;
    assert(reboot());
    checkContent(target);
    ++cases;
  }
  // The unified TXT reader stores reflowable data under epub_. Protected
  // book sidecars join the same journal so a restart cannot lose access.
  seed();
  const std::string txt = "/Books/Example.txt", movedTxt = "/read/Example.txt";
  put(txt, "text payload");
  put(txt + ".key", "key payload");
  put(txt + ".rights", "rights payload");
  put(txt + ".meta.json", "TXT opaque metadata");
  directories.insert(cache(txt));
  put(cache(txt) + "/progress.bin", "converted position");
  assert(BookPathMove::move(txt, movedTxt));
  assert(text(cache(movedTxt) + "/progress.bin") == "converted position");
  assert(text(movedTxt + ".key") == "key payload");
  assert(text(movedTxt + ".rights") == "rights payload");
  assert(text(movedTxt + ".meta.json") == "TXT opaque metadata");
  ++cases;

  for (const char* extension : {".md", ".xtc"}) {
    for (bool withCompanion : {false, true}) {
      seed();
      const std::string from = std::string("/Books/Other") + extension;
      const std::string to = std::string("/read/Other") + extension;
      const std::string renamed = std::string("/read/Renamed") + extension;
      put(from, "other format payload");
      if (withCompanion) put(from + ".meta.json", companion);
      assert(BookPathMove::move(from, to));
      assert(text(to) == "other format payload");
      assert(files.count(to + ".meta.json") == size_t(withCompanion));
      if (withCompanion) assert(text(to + ".meta.json") == companion);
      ++cases;
      assert(BookPathMove::move(to, renamed));
      assert(text(renamed) == "other format payload");
      assert(files.count(renamed + ".meta.json") == size_t(withCompanion));
      if (withCompanion) assert(text(renamed + ".meta.json") == companion);
      assert(!files.count(to + ".meta.json"));
      ++cases;
    }
  }

  // Ordinary moves and same-folder renames include the opaque companion, or work without it.
  for (bool withCompanion : {false, true}) {
    seed(withCompanion);
    assert(BookPathMove::move(source, target));
    checkContent(target);
    ++cases;
    seed(withCompanion);
    const std::string renamed = "/Books/Renamed.epub";
    assert(BookPathMove::move(source, renamed));
    checkContent(renamed);
    ++cases;
    seed(withCompanion);
    put(target + ".meta.json", "unrelated companion");
    const auto before = files;
    assert(!BookPathMove::move(source, target));
    assert(files == before && mutation == 0 && !BookPathMove::hasPending());
    ++cases;
  }
  seed();
  directories.insert(target + ".meta.json");
  {
    const auto before = files;
    const auto dirs = directories;
    assert(!BookPathMove::move(source, target));
    assert(files == before && directories == dirs && mutation == 0);
    ++cases;
  }

  // Old versions retain their original masks and leave unjournalled companions untouched.
  constexpr size_t oldPairs = 7 + ClippingStore::FILE_SUFFIXES.size();
  for (uint8_t version : {1, 2, 3}) {
    seed();
    put(source + ".key", "old key");
    put(source + ".rights", "old rights");
    uint16_t presence = version == 1 ? 0x1f : version == 2 ? 0x7f : (1u << oldPairs) - 1;
    legacyJournal(version, presence);
    assert(reboot());
    assert(!BookPathMove::hasPending());
    assert(text(target) == "EPUB payload" && text(cache(target) + "/progress.bin") == "exact progress");
    assert(text(source + ".meta.json") == companion && !files.count(target + ".meta.json"));
    assert(text((version >= 2 ? target : source) + ".key") == "old key");
    for (const char* suffix : ClippingStore::FILE_SUFFIXES)
      assert(text(ClippingStore::filePathForBook(version >= 3 ? target : source, "epub") + suffix) ==
             std::string("clipping data") + suffix);
    ++cases;
    seed();
    legacyJournal(version, uint16_t(0x1f | (1u << oldPairs)));
    const auto unchanged = files;
    assert(!reboot());
    assert(files == unchanged);
    ++cases;
  }

  // A companion that appears after the durable intent must also block recovery.
  bool collisionDuringRecovery = false;
  for (unsigned n = 1; n <= operations && !collisionDuringRecovery; ++n) {
    seed();
    failAt = n;
    BookPathMove::move(source, target);
    failAt = 0;
    if (!files.count(source) || !files.count(source + ".meta.json") || !BookPathMove::hasPending() ||
        !BookPathMove::prepareRecovery())
      continue;
    put(target + ".meta.json", "new unrelated metadata");
    const auto before = files;
    const auto dirs = directories;
    assert(!reboot());
    assert(files == before && directories == dirs);
    assert(text(source + ".meta.json") == companion);
    collisionDuringRecovery = true;
    ++cases;
  }
  assert(collisionDuringRecovery);

  // Opaque bytes need neither valid JSON nor a parsing-size limit.
  seed();
  const std::string opaque = std::string(1, char(0)) + std::string(300 * 1024, 'x');
  put(source + ".meta.json", opaque);
  assert(BookPathMove::move(source, target));
  assert(text(target + ".meta.json") == opaque);
  ++cases;

  // Resume old journals with their cache already renamed, or with all files renamed.
  for (uint8_t version : {1, 2, 3})
    for (bool bookAlreadyMoved : {false, true}) {
      seed();
      put(source + ".key", "old key");
      put(source + ".rights", "old rights");
      const uint16_t presence = version == 1 ? 0x1f : version == 2 ? 0x7f : (1u << oldPairs) - 1;
      legacyJournal(version, presence);
      assert(Storage.rename(cache(source).c_str(), cache(target).c_str()));
      if (bookAlreadyMoved) {
        assert(Storage.rename(BookmarkUtil::getBookmarkPath(source).c_str(),
                              BookmarkUtil::getBookmarkPath(target).c_str()));
        assert(Storage.rename(profile(source).c_str(), profile(target).c_str()));
        assert(Storage.rename(gallery(source).c_str(), gallery(target).c_str()));
        if (version >= 2)
          for (const char* suffix : {".key", ".rights"})
            assert(Storage.rename((source + suffix).c_str(), (target + suffix).c_str()));
        if (version >= 3)
          for (const char* suffix : ClippingStore::FILE_SUFFIXES)
            assert(Storage.rename((ClippingStore::filePathForBook(source, "epub") + suffix).c_str(),
                                  (ClippingStore::filePathForBook(target, "epub") + suffix).c_str()));
        assert(Storage.rename(source.c_str(), target.c_str()));
      }
      assert(reboot());
      assert(text(target) == "EPUB payload");
      assert(text(cache(target) + "/stats.bin") == "reading history");
      assert(text(source + ".meta.json") == companion);
      ++cases;
    }

  // Corrupt intent cannot initiate any recovery operation.
  seed();
  failAt = operations;
  assert(!BookPathMove::move(source, target));
  failAt = 0;
  files["/.crosspoint/book-move.bin"][31] ^= 1;
  const auto before = files;
  assert(!reboot());
  assert(files == before);
  ++cases;
  printf("PASS: %u move/recovery/collision/fault cases, %u mutation points\n", cases, operations);
}
