#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace eternalsonata::asset_copy {

// Only handle the disjoint mappings actually used for the title's reader
// buffers, physical payloads and virtual texture allocations. In particular,
// disjoint guest addresses in the A, C and E apertures can alias each other.
inline bool Within(uint32_t address, uint64_t size, uint32_t first, uint32_t end) {
  return address >= first && address < end && size && size <= end - address;
}

struct Chunk {
  uint32_t source, destination, available, remaining;

  uint32_t Bytes(uint8_t flags) const {
    if (flags != 0 || available > 128 * 1024 || remaining > 0x7FFFFFFFu)
      return 0;
    const uint32_t n = std::min(available, remaining);
    return Within(source, n, 0x82000000u, 0x83000000u) &&
                   Within(destination, n, 0xE0000000u, 0xFFFFF000u)
               ? n
               : 0;
  }

  void Advance(uint32_t bytes) {
    source += bytes;
    destination += bytes;
    available -= bytes;
    remaining -= bytes;
  }
};

inline bool CanSwap16(uint32_t destination, uint32_t source, uint32_t format,
                      uint32_t stride, uint32_t count) {
  const uint64_t bytes = uint64_t(count) * 2;
  // Matching alignment can use the title's existing fast path. The scalar
  // fallback costs a recompiled function call for each two-byte element.
  return format == 0x00020001u && stride == 2 && ((destination ^ source) & 15) &&
         !((destination | source) & 1) && bytes <= (64u << 20) &&
         Within(source, bytes, 0xE0000000u, 0xFFFFF000u) &&
         Within(destination, bytes, 0x40000000u, 0x50000000u);
}

inline void Swap16(uint8_t* destination, const uint8_t* source, uint32_t count) {
  for (uint32_t i = 0; i < count; ++i) {
    destination[i * 2] = source[i * 2 + 1];
    destination[i * 2 + 1] = source[i * 2];
  }
}

}  // namespace eternalsonata::asset_copy
