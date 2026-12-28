#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace eternalsonata::texture_layout {

// Convert a two-channel fetch into RGBA. Each byte of a multiplier is zero
// or one, so multiplication broadcasts the input channel to exactly the
// requested positions. Source selectors 3 and 5 are constant one.
struct TwoChannelExpansion {
  uint32_t red = 0, green = 0, ones = 0;

  explicit TwoChannelExpansion(uint32_t swizzle) {
    for (uint32_t channel = 0; channel < 4; ++channel) {
      const uint32_t unit = 1u << (8 * channel);
      switch ((swizzle >> (channel * 3)) & 7u) {
        case 0: red |= unit; break;
        case 1: green |= unit; break;
        case 3:
        case 5: ones |= unit * 255u; break;
        default: break;
      }
    }
  }

  void WriteRow(const uint8_t* src, uint8_t* dst, uint32_t width) const {
    for (uint32_t x = 0; x < width; ++x) {
      const uint32_t rgba = src[2 * x] * red | src[2 * x + 1] * green | ones;
      std::memcpy(dst + 4 * x, &rgba, sizeof(rgba));
    }
  }
};

// Xenos 2D tiled byte address, in units of addressable blocks (texels or
// compressed blocks). The bank, pipe and y bits are inserted into the offset.
template <uint32_t BlockBytes>
inline uint32_t BlockOffset(uint32_t x, uint32_t y, uint32_t pitch_tiles) {
  const uint32_t outer = ((y >> 5) * pitch_tiles + (x >> 5)) << 6;
  const uint32_t inner = (((y >> 1) & 7) << 3) | (x & 7);
  const uint32_t offset = (outer | inner) * BlockBytes;
  const uint32_t bank = (y >> 4) & 1;
  const uint32_t pipe = ((x >> 3) & 3) ^ (((y >> 3) & 1) << 1);
  return ((y & 1) << 4) | (pipe << 6) | (bank << 11) | (offset & 15) |
         ((offset & 16) << 1) | ((offset & 224) << 3) | ((offset >> 8) << 12);
}

// Within eight horizontally aligned blocks only the low three x bits change.
// Their bytes come in 16-byte runs, separated by the y and pipe bits. Resolve
// the address and check the greatest source offset once per group. Short rows
// and unaligned packed mip origins use the same block formula at the edges.
template <uint32_t BlockBytes>
bool UntileRows(const uint8_t* src, uint64_t extent, uint8_t* dst, uint32_t row_bytes,
                uint32_t width, uint32_t height, uint32_t pitch_tiles,
                uint32_t origin_x, uint32_t origin_y) {
  constexpr uint32_t group_bytes = 8 * BlockBytes;
  constexpr uint32_t run_bytes = group_bytes < 16 ? group_bytes : 16;
  constexpr uint32_t runs = group_bytes / run_bytes;
  constexpr auto delta = [](uint32_t run) {
    return (run >> 1) * 256 + (run & 1) * 32;
  };
  for (uint32_t y = 0; y < height; ++y) {
    uint8_t* row = dst + size_t(y) * row_bytes;
    uint32_t x = 0;
    auto copy_one = [&]() {
      const uint32_t offset = BlockOffset<BlockBytes>(origin_x + x, origin_y + y, pitch_tiles);
      if (uint64_t(offset) + BlockBytes > extent)
        return false;
      std::memcpy(row + size_t(x) * BlockBytes, src + offset, BlockBytes);
      ++x;
      return true;
    };
    while (x < width && ((origin_x + x) & 7)) {
      if (!copy_one())
        return false;
    }
    for (; width - x >= 8; x += 8) {
      const uint32_t offset = BlockOffset<BlockBytes>(origin_x + x, origin_y + y, pitch_tiles);
      if (uint64_t(offset) + delta(runs - 1) + run_bytes > extent)
        return false;
      for (uint32_t i = 0; i < runs; ++i) {
        std::memcpy(row + size_t(x) * BlockBytes + i * run_bytes,
                    src + offset + delta(i), run_bytes);
      }
    }
    while (x < width) {
      if (!copy_one())
        return false;
    }
  }
  return true;
}

inline bool Untile(const uint8_t* src, uint64_t extent, uint8_t* dst, uint32_t row_bytes,
                   uint32_t width, uint32_t height, uint32_t pitch_tiles, uint32_t block_bytes,
                   uint32_t origin_x, uint32_t origin_y) {
  if (uint64_t(width) * block_bytes > row_bytes)
    return false;
  switch (block_bytes) {
    case 1:
      return UntileRows<1>(src, extent, dst, row_bytes, width, height, pitch_tiles, origin_x, origin_y);
    case 2:
      return UntileRows<2>(src, extent, dst, row_bytes, width, height, pitch_tiles, origin_x, origin_y);
    case 4:
      return UntileRows<4>(src, extent, dst, row_bytes, width, height, pitch_tiles, origin_x, origin_y);
    case 8:
      return UntileRows<8>(src, extent, dst, row_bytes, width, height, pitch_tiles, origin_x, origin_y);
    case 16:
      return UntileRows<16>(src, extent, dst, row_bytes, width, height, pitch_tiles, origin_x, origin_y);
    default:
      return false;
  }
}

}  // namespace eternalsonata::texture_layout
