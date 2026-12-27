#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace eternalsonata {

// One arena per recording slot. Every command list referencing its memory
// must be submitted on the same queue before that slot's fence. Only the
// fence wait may call Retire(), including for a mid-frame readback.
template <typename Buffer>
class TextureUploadArena {
 public:
  static constexpr uint64_t kPageBytes = 2ull << 20;
  static constexpr size_t kCachedPages = 4;
  static constexpr uint64_t kAlignment = 512;  // D3D12 placed footprint

  struct Slice {
    Buffer* buffer = nullptr;
    uint8_t* data = nullptr;
    uint64_t offset = 0;
    bool dedicated = false;

    // The shared page stays mapped until full or submitted. Other backends
    // and large allocations use the original one-buffer map/unmap protocol.
    void Finish() const {
      if (dedicated)
        buffer->unmap();
    }
  };

  TextureUploadArena() = default;
  TextureUploadArena(const TextureUploadArena&) = delete;
  TextureUploadArena& operator=(const TextureUploadArena&) = delete;
  ~TextureUploadArena() { Seal(); }

  template <typename Create>
  Slice Allocate(uint64_t bytes, bool pool, Create&& create) {
    if (!bytes)
      return {};
    if (pool && bytes <= kPageBytes) {
      if (current_ && bytes > kPageBytes - cursor_)
        Seal();
      if (!current_) {
        if (next_ == pages_.size()) {
          if (auto page = create(kPageBytes))
            pages_.push_back(std::move(page));
        }
        if (next_ < pages_.size()) {
          auto* page = pages_[next_].get();
          if (auto* data = static_cast<uint8_t*>(page->map())) {
            current_ = page;
            mapped_ = data;
            ++next_;
          }
        }
      }
      if (current_) {
        const uint64_t offset = cursor_;
        cursor_ = (offset + bytes + kAlignment - 1) & ~(kAlignment - 1);
        return {current_, mapped_ + offset, offset, false};
      }
    }
    // A small exact allocation can still work when a full page failed.
    auto owned = create(bytes);
    auto* data = owned ? static_cast<uint8_t*>(owned->map()) : nullptr;
    if (!data)
      return {};
    auto* buffer = owned.get();
    dedicated_.push_back(std::move(owned));
    return {buffer, data, 0, true};
  }

  // Close CPU writes before ExecuteCommandLists. Sealing alone never makes
  // a page reusable, even if several batches submit within the same frame.
  void Seal() {
    if (current_)
      current_->unmap();
    current_ = nullptr;
    mapped_ = nullptr;
    cursor_ = 0;
  }

  void Retire() {
    Seal();
    dedicated_.clear();
    next_ = 0;
    if (pages_.size() > kCachedPages)
      pages_.resize(kCachedPages);
  }

  void Clear() {
    Retire();
    pages_.clear();
  }

 private:
  std::vector<std::unique_ptr<Buffer>> pages_;
  std::vector<std::unique_ptr<Buffer>> dedicated_;
  size_t next_ = 0;
  Buffer* current_ = nullptr;
  uint8_t* mapped_ = nullptr;
  uint64_t cursor_ = 0;
};

}  // namespace eternalsonata
