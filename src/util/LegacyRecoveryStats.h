#pragma once

// Boot-only operations on the existing v3 global and v2 daily formats. The
// caller keeps both input stores; no reader format or ordinary save path changes.
namespace legacy {
inline uint32_t recoveryAdd(uint32_t a, uint32_t b) { return UINT32_MAX - a < b ? UINT32_MAX : a + b; }

inline bool recoveryGlobal(uint8_t* data, int size) {
  return (size == 13 && data[0] == 1) || (size == 17 && data[0] == 2) || (size == 159 && data[0] == 3);
}

inline void recoveryMergeGlobal(uint8_t* old, const uint8_t* current) {
  for (unsigned offset = 1; offset < 61; offset += 4)
    put32(old + offset, recoveryAdd(u32(old + offset), u32(current + offset)));
  const uint32_t oldDay = u32(old + 61), newDay = u32(current + 61), day = std::max(oldDay, newDay);
  // Shift the old history in place from oldest to newest, then union the new
  // history at the same anchor. Only the most recent 730 days are representable.
  for (int i = 729; i >= 0; --i) {
    const bool a =
        day - oldDay <= unsigned(i) && (old[65 + (i - (day - oldDay)) / 8] & (1u << ((i - (day - oldDay)) % 8)));
    const bool b =
        day - newDay <= unsigned(i) && (current[65 + (i - (day - newDay)) / 8] & (1u << ((i - (day - newDay)) % 8)));
    const uint8_t bit = 1u << (i % 8);
    old[65 + i / 8] = (old[65 + i / 8] & ~bit) | ((a || b) ? bit : 0);
  }
  old[156] &= 3;  // 730 bits.
  put32(old + 61, day);
  put16(old + 157, std::max(u16(old + 157), u16(current + 157)));
  old[0] = 3;
}

inline bool recoveryDaily(const uint8_t* data, int size) {
  if (size != 1469 || memcmp(data, "CRHM\2", 5)) return false;
  for (unsigned i = 0; i < 730; ++i)
    if (u16(data + 9 + i * 2) > 1440) return false;
  return true;
}

inline void recoveryMergeDaily(uint8_t* old, const uint8_t* current) {
  const uint32_t oldDay = u32(old + 5), newDay = u32(current + 5), day = std::max(oldDay, newDay);
  for (int i = 729; i >= 0; --i) {
    const unsigned a = day - oldDay <= unsigned(i) ? u16(old + 9 + (i - (day - oldDay)) * 2) : 0;
    const unsigned b = day - newDay <= unsigned(i) ? u16(current + 9 + (i - (day - newDay)) * 2) : 0;
    put16(old + 9 + i * 2, std::min(1440u, a + b));
  }
  put32(old + 5, day);
}
}  // namespace legacy
