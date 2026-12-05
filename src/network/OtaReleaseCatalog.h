#pragma once

#include <JsonSyntaxGuard.h>
#include <StreamingJsonParser.h>

#include <cstdint>

namespace yacp_release {
constexpr char assetPrefix[] = "https://github.com/Sichroteph/YACP/releases/download/";

struct CatalogAsset {
  char tag[32] = {};
  char name[64] = {};
  char version[32] = {};
  uint8_t digest[32] = {};
  size_t size = 0;
};

// One JSON token, one current asset and one candidate per release. The caller
// retains only the best candidate across releases and pages.
class CatalogParser {
 public:
  using OnAsset = void (*)(void*, const CatalogAsset&);
  CatalogParser(bool list, const char* variant, OnAsset onAsset, void* context);
  void feed(const char* data, size_t size);
  bool complete() const;
  size_t releaseCount() const { return count; }
  bool hasInvalidCandidate() const { return invalidCandidate; }

 private:
  enum class Key : uint8_t { None, Tag, Assets, Draft, Prerelease, Name, Url, Digest, Size };
  static void key(void*, const char*, size_t);
  static void string(void*, const char*, size_t);
  static void number(void*, const char*, size_t);
  static void boolean(void*, bool);
  static void nullValue(void*);
  static void objectStart(void*);
  static void objectEnd(void*);
  static void arrayStart(void*);
  static void arrayEnd(void*);
  static void stringOverflow(void*, const char*, size_t);

  void clearRelease();
  void commitAsset();
  void commitRelease();
  void wrongValue();
  const bool list;
  const char* const variant;
  const OnAsset onAsset;
  void* const context;
  JsonSyntaxGuard syntax{false};
  StreamingJsonParser parser;
  CatalogAsset best;
  char releaseTag[32] = {};
  char name[64] = {};
  char url[sizeof(assetPrefix) + 32 + 64] = {};
  char digestText[72] = {};
  size_t size = 0, count = 0;
  Key currentKey = Key::None;
  uint8_t depth = 0, releaseDepth = 0, assetsDepth = 0, assetDepth = 0;
  uint16_t releaseKeys = 0, assetKeys = 0;
  bool draft = false, prerelease = false, releaseInvalid = false, assetInvalid = false;
  bool invalid = false, invalidCandidate = false;
};
}  // namespace yacp_release
