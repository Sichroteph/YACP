#include "OtaReleaseCatalog.h"

#include <cstring>
#include <string_view>

#include "YacpReleasePolicy.h"

namespace yacp_release {
namespace {
template <size_t N>
bool copyToken(char (&out)[N], const char* value, size_t size) {
  if (size >= N || std::memchr(value, '\0', size)) return false;
  std::memcpy(out, value, size);
  out[size] = '\0';
  return true;
}
}  // namespace

CatalogParser::CatalogParser(bool list, const char* variant, OnAsset onAsset, void* context)
    : list(list), variant(variant), onAsset(onAsset), context(context),
      parser(JsonCallbacks{this, key, string, number, boolean, nullValue, objectStart, objectEnd,
                           arrayStart, arrayEnd, stringOverflow}) {}

void CatalogParser::feed(const char* data, size_t size) {
  syntax.feed(data, size);
  parser.feed(data, size);
}

bool CatalogParser::complete() const {
  return syntax.complete() && !parser.hasError() && !invalid && depth == 0 && (list || count == 1);
}

void CatalogParser::clearRelease() {
  best = {};
  releaseTag[0] = '\0';
  releaseKeys = 0;
  draft = prerelease = releaseInvalid = false;
}

void CatalogParser::commitAsset() {
  CatalogAsset candidate;
  if (!assetVersion(name, variant, candidate.version)) return;
  const std::string_view fullUrl(url);
  const auto relative = fullUrl.starts_with(assetPrefix) ? fullUrl.substr(sizeof(assetPrefix) - 1) : std::string_view{};
  const auto slash = relative.find('/');
  Version tagVersion;
  if (assetInvalid || size < 64 * 1024 || size > 16 * 1024 * 1024 || slash == std::string_view::npos ||
      relative.substr(slash + 1) != name || !copyToken(candidate.tag, relative.data(), slash) ||
      !parseVersion(candidate.tag, tagVersion) || !digest(digestText, candidate.digest)) {
    releaseInvalid = true;
    return;
  }
  std::memcpy(candidate.name, name, std::strlen(name) + 1);
  candidate.size = size;
  if (!best.size || newer(candidate.version, best.version)) {
    best = candidate;
  } else if (!newer(best.version, candidate.version)) {
    releaseInvalid = true;
  }
}

void CatalogParser::commitRelease() {
  ++count;
  constexpr auto bit = [](Key key) { return 1u << static_cast<unsigned>(key); };
  constexpr unsigned visibility = bit(Key::Draft) | bit(Key::Prerelease);
  if (list && (releaseKeys & visibility) != visibility) {
    invalid = true;
    return;
  }
  if (draft || prerelease != list) return;
  Version tagVersion;
  if (releaseInvalid || !parseVersion(releaseTag, tagVersion) ||
      (best.size && std::strcmp(best.tag, releaseTag))) {
    invalidCandidate = true;
    return;
  }
  if (best.size) onAsset(context, best);
}

void CatalogParser::wrongValue() {
  if (currentKey != Key::None) {
    if (assetDepth) assetInvalid = true;
    else releaseInvalid = true;
  } else if (depth == 0 || (list && depth == 1)) {
    invalid = true;
  }
  currentKey = Key::None;
}

void CatalogParser::key(void* ctx, const char* value, size_t size) {
  auto& p = *static_cast<CatalogParser*>(ctx);
  const std::string_view token(value, size);
  p.currentKey = Key::None;
  uint16_t* seen = nullptr;
  if (p.releaseDepth && p.depth == p.releaseDepth) {
    if (token == "tag_name") p.currentKey = Key::Tag;
    else if (token == "assets") p.currentKey = Key::Assets;
    else if (token == "draft") p.currentKey = Key::Draft;
    else if (token == "prerelease") p.currentKey = Key::Prerelease;
    seen = &p.releaseKeys;
  } else if (p.assetDepth && p.depth == p.assetDepth) {
    if (token == "name") p.currentKey = Key::Name;
    else if (token == "browser_download_url") p.currentKey = Key::Url;
    else if (token == "digest") p.currentKey = Key::Digest;
    else if (token == "size") p.currentKey = Key::Size;
    seen = &p.assetKeys;
  }
  if (seen && p.currentKey != Key::None) {
    const auto bit = uint16_t(1u << static_cast<unsigned>(p.currentKey));
    if (*seen & bit) p.wrongValue();
    *seen |= bit;
  }
}

void CatalogParser::string(void* ctx, const char* value, size_t size) {
  auto& p = *static_cast<CatalogParser*>(ctx);
  bool copied = false;
  switch (p.currentKey) {
    case Key::Tag: copied = copyToken(p.releaseTag, value, size); break;
    case Key::Name: copied = copyToken(p.name, value, size); break;
    case Key::Url: copied = copyToken(p.url, value, size); break;
    case Key::Digest: copied = copyToken(p.digestText, value, size); break;
    default: break;
  }
  if (copied) p.currentKey = Key::None;
  else p.wrongValue();
}

void CatalogParser::number(void* ctx, const char* value, size_t size) {
  auto& p = *static_cast<CatalogParser*>(ctx);
  if (p.currentKey == Key::Size) {
    const char* end = value;
    uint32_t parsed = 0;
    if (yacp_release::number(end, parsed) && end == value + size) {
      p.size = parsed;
      p.currentKey = Key::None;
      return;
    }
  }
  p.wrongValue();
}

void CatalogParser::boolean(void* ctx, bool value) {
  auto& p = *static_cast<CatalogParser*>(ctx);
  if (p.currentKey == Key::Draft) p.draft = value;
  else if (p.currentKey == Key::Prerelease) p.prerelease = value;
  else {
    p.wrongValue();
    return;
  }
  p.currentKey = Key::None;
}

void CatalogParser::nullValue(void* ctx) { static_cast<CatalogParser*>(ctx)->wrongValue(); }

void CatalogParser::objectStart(void* ctx) {
  auto& p = *static_cast<CatalogParser*>(ctx);
  const auto releaseStart = p.list ? 1 : 0;
  if (p.depth == 0 && p.list) p.invalid = true;
  if (p.depth == releaseStart) {
    p.clearRelease();
    p.releaseDepth = p.depth + 1;
  } else if (p.assetsDepth && p.depth == p.assetsDepth) {
    p.assetDepth = p.depth + 1;
    p.name[0] = p.url[0] = p.digestText[0] = '\0';
    p.size = 0;
    p.assetKeys = 0;
    p.assetInvalid = false;
  } else {
    p.wrongValue();
  }
  ++p.depth;
}

void CatalogParser::objectEnd(void* ctx) {
  auto& p = *static_cast<CatalogParser*>(ctx);
  if (p.assetDepth && p.depth == p.assetDepth) {
    p.commitAsset();
    p.assetDepth = 0;
  } else if (p.releaseDepth && p.depth == p.releaseDepth) {
    p.commitRelease();
    p.releaseDepth = 0;
  }
  if (p.depth) --p.depth;
  p.currentKey = Key::None;
}

void CatalogParser::arrayStart(void* ctx) {
  auto& p = *static_cast<CatalogParser*>(ctx);
  if (p.depth == 0) {
    if (!p.list) p.invalid = true;
  } else if (p.currentKey == Key::Assets) {
    p.assetsDepth = p.depth + 1;
  } else {
    p.wrongValue();
  }
  p.currentKey = Key::None;
  ++p.depth;
}

void CatalogParser::arrayEnd(void* ctx) {
  auto& p = *static_cast<CatalogParser*>(ctx);
  if (p.assetsDepth && p.depth == p.assetsDepth) p.assetsDepth = 0;
  if (p.depth) --p.depth;
  p.currentKey = Key::None;
}

void CatalogParser::stringOverflow(void* ctx, const char*, size_t) {
  static_cast<CatalogParser*>(ctx)->wrongValue();
}
}  // namespace yacp_release
