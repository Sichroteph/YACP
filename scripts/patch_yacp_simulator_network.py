"""RC03 API compatibility for the explicitly pinned native network dependency."""
from pathlib import Path


def patch(source: Path, root: Path):
    printer = source / 'Print.h'
    text = printer.read_text(encoding='utf-8')
    if 'size_t write(const char *text)' not in text:
        anchor = '  virtual void flush() {}'
        if text.count(anchor) != 1:
            raise ValueError('Unknown native Print interface')
        text = text.replace(anchor, '  size_t write(const char *text) { return write(reinterpret_cast<const uint8_t *>(text), std::strlen(text)); }\n' + anchor, 1)
        printer.write_text(text, encoding='utf-8')

    # Real SHA-256 is required for the new bookmark sync IDs. The old native
    # context shim XORed bytes and must not pretend to validate identity hashes.
    sha = source / 'mbedtls/sha256.h'
    sha.write_text('''#pragma once
#include <cstddef>
#include <cstring>
#include <openssl/sha.h>
struct mbedtls_sha256_context { SHA256_CTX state{}; bool is224 = false; };
inline void mbedtls_sha256_init(mbedtls_sha256_context* c) { if (c) *c = {}; }
inline int mbedtls_sha256_starts(mbedtls_sha256_context* c, int is224) {
  if (!c) return -1;
  c->is224 = is224 != 0;
  return (c->is224 ? SHA224_Init(&c->state) : SHA256_Init(&c->state)) == 1 ? 0 : -1;
}
inline int mbedtls_sha256_update(mbedtls_sha256_context* c, const unsigned char* input, size_t length) {
  if (!c || (!input && length)) return -1;
  return SHA256_Update(&c->state, input, length) == 1 ? 0 : -1;
}
inline int mbedtls_sha256_finish(mbedtls_sha256_context* c, unsigned char output[32]) {
  if (!c || !output) return -1;
  std::memset(output, 0, 32);
  return (c->is224 ? SHA224_Final(output, &c->state) : SHA256_Final(output, &c->state)) == 1 ? 0 : -1;
}
inline void mbedtls_sha256_free(mbedtls_sha256_context* c) { if (c) *c = {}; }
inline int mbedtls_sha256(const unsigned char* input, size_t length, unsigned char output[32], int is224) {
  if (!output || (!input && length)) return -1;
  std::memset(output, 0, 32);
  return (is224 ? SHA224(input, length, output) : SHA256(input, length, output)) ? 0 : -1;
}
''', encoding='utf-8')

    header = source / 'WebServer.h'
    text = header.read_text(encoding='utf-8')
    if 'virtual bool canUpload(' not in text:
        anchor = '  virtual bool canRaw('
        if text.count(anchor) != 1:
            raise ValueError('Unknown native RequestHandler interface')
        text = text.replace(anchor, '  virtual bool canUpload(WebServer&, const String&) { return false; }\n  virtual void upload(WebServer&, const String&, HTTPUpload&) {}\n' + anchor, 1)
        header.write_text(text, encoding='utf-8')

    server = source / 'WebServer.cpp'
    text = server.read_text(encoding='utf-8')
    marker = '// RC03 table routes receive the same multipart events as registered routes.'
    if marker not in text:
        start = text.index('        if (route.uploadHandler &&')
        end = text.index('        route.handler();', start)
        multipart = text[start:end].replace('route.uploadHandler &&', 'requestHandler->canUpload(*this, impl_->currentUri) &&').replace('route.uploadHandler();', 'requestHandler->upload(*this, impl_->currentUri, impl_->currentUpload);')
        start = text.index('        if (requestHandler->canHandle(*this, impl_->currentMethod,')
        end = text.index('\n      }', start)
        text = text[:start] + '''        // RC03 table routes receive the same multipart events as registered routes.
        if (requestHandler->canHandle(*this, impl_->currentMethod, impl_->currentUri)) {
''' + multipart + '''          if (requestHandler->handle(*this, impl_->currentMethod, impl_->currentUri)) {
            handled = true;
            break;
          }
        }''' + text[end:]
        text = text.replace('  void emitMultipartAbort() {', '  void emitMultipartAbort(WebServer& server) {', 1)
        text = text.replace('impl_->emitMultipartAbort();', 'impl_->emitMultipartAbort(*this);', 1)
        start = text.index('  void emitMultipartAbort(WebServer& server) {')
        end = text.index('\n  }', start)
        text = text[:end] + '''
    for (auto& handler : requestHandlers) {
      if (!handler->canUpload(server, currentUri)) continue;
      currentUpload.status = UPLOAD_FILE_ABORTED;
      currentUpload.currentSize = 0;
      currentUpload.totalSize = requestContentLength;
      currentUpload.buf = nullptr;
      handler->upload(server, currentUri, currentUpload);
    }''' + text[end:]
        server.write_text(text, encoding='utf-8')

    header = source / 'WebSocketsServer.h'
    text = header.read_text(encoding='utf-8')
    if 'WEBSOCKETS_SERVER_CLIENT_MAX' not in text:
        text = text.replace('#pragma once', '#pragma once\n#define WEBSOCKETS_SERVER_CLIENT_MAX (5)', 1)
    if 'clientIsConnected(' not in text:
        text = text.replace('  void close();', '  bool clientIsConnected(uint8_t num);\n  void disconnect(uint8_t num);\n  void close();', 1)
    header.write_text(text, encoding='utf-8')
    server = source / 'WebSocketsServer.cpp'
    text = server.read_text(encoding='utf-8')
    if 'bool WebSocketsServer::clientIsConnected(' not in text:
        text += '''
bool WebSocketsServer::clientIsConnected(uint8_t num) { return impl_->clientFd(num) >= 0; }
void WebSocketsServer::disconnect(uint8_t num) {
  const int fd = impl_->clientFd(num);
  // The reader thread owns close() and the disconnected event.
  if (fd >= 0) ::shutdown(fd, SHUT_RDWR);
}
'''
        server.write_text(text, encoding='utf-8')

    origin = root / 'freeink-sdk/libs/network/SecureNet/include/FetchOrigin.h'
    (source / 'FetchOrigin.h').write_bytes(origin.read_bytes())
    fetch = source / 'ResumableFetch.h'
    text = fetch.read_text(encoding='utf-8')
    if 'inline std::string fetchOrigin(' in text:
        start = text.index('inline std::string fetchOrigin(')
        end = text.index('\n}\n', start) + len('\n}\n')
        text = text[:start] + text[end:]
    if '#include <FetchOrigin.h>' not in text:
        text = text.replace('#pragma once', '#pragma once\n#include <FetchOrigin.h>', 1)
    fetch.write_text(text, encoding='utf-8')
