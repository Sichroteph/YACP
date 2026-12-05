#pragma once

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace freeink {

// Script the two HTTP responses beneath the real SDK's redirect and retry loop.
class SecureHttpClient {
 public:
  using AbortCallback = std::function<bool()>;
  static inline const std::string cdn = "https://release-assets.githubusercontent.com/test-image";
  static inline const std::vector<uint8_t>* image = nullptr;
  static inline bool interrupt = false;
  static inline unsigned cdnRequests = 0;
  static inline size_t expectedSize = 70000;

  bool begin(const std::string& address) {
    url = address;
    return true;
  }
  void setReserveFullRecord(bool) {}
  void addHeader(const std::string& name, const std::string& value) {
    assert(name == "Range");
    hasRange = true;
    assert(value == "bytes=73-");
  }
  int getStatus() const { return status; }
  bool hasContentLength() const { return true; }
  size_t getContentLength() const { return expectedSize; }
  bool responseComplete() const { return complete; }
  bool aborted() const { return false; }
  std::string getHeader(const std::string& name) const {
    return status == 302 && name == "location" ? cdn : "";
  }
  static bool resolveUrl(const std::string&, const std::string& location, std::string& target) {
    target = location;
    return true;
  }
  int GET(const std::function<bool(const uint8_t*, size_t)>& write, const AbortCallback&) {
    if (url.starts_with("https://github.com/Sichroteph/YACP/releases/download/")) {
      status = 302;
      const uint8_t redirectBody = 0x42;
      assert(write(&redirectBody, 1));
      return status;
    }
    assert(url == cdn && image);
    ++cdnRequests;
    if (hasRange) {
      assert(interrupt || image->size() == 73);
      return status = 503;
    }
    status = 200;
    const auto count = interrupt ? size_t{73} : image->size();
    for (size_t offset = 0; offset < count; offset += 73) {
      if (!write(image->data() + offset, std::min<size_t>(73, count - offset))) return status;
    }
    complete = !interrupt;
    return status;
  }

 private:
  std::string url;
  int status = 0;
  bool hasRange = false;
  bool complete = false;
};

}  // namespace freeink
