#pragma once

namespace ota_check_trace {
#ifdef YACP_OTA_DIAGNOSTIC
void begin();
void event(const char* stage, int a = 0, int b = 0, int c = 0);
void transport(bool enabled);
void save();
#else
inline void begin() {}
inline void event(const char*, int = 0, int = 0, int = 0) {}
inline void transport(bool) {}
inline void save() {}
#endif
}  // namespace ota_check_trace
