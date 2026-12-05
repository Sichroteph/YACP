#pragma once

namespace library {
inline unsigned dirtyCalls = 0;
inline bool markLibraryIndexDirty() {
  ++dirtyCalls;
  return true;
}
}  // namespace library
