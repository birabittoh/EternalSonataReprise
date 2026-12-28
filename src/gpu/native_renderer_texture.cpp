// eternalsonata - ReXGlue Recompiled Project
//
// See native_renderer_texture.h.

#include "native_renderer_texture.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/pipeline/texture/replacement.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/thread/mutex.h>

#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__)
#include <sys/uio.h>
#include <unistd.h>

#include <cerrno>
#endif

#include "native_renderer.h"
#include "native_renderer_frame.h"
#include "native_renderer_readback.h"
#include "native_renderer_plume.h"
#include "native_renderer_plume_internal.h"
#include "native_renderer_profile.h"

REXCVAR_DECLARE(int32_t, native_texture_budget_mb);
REXCVAR_DECLARE(bool, native_readable_probe);

namespace eternalsonata {
namespace {

// Sampled once per frame, so a texture decoded mid frame cannot disagree with
// the cache key its bind computed.
std::atomic<bool> g_texture_generated_mips{true};

using namespace plume;

// D3D12 wants a placed footprint's rows 256 byte aligned and its offset 512
// byte aligned. Each upload gets a buffer of its own, so only the first bites.
constexpr uint32_t kUploadRowAlignment = 256;

// A bound on what will be believed out of a fetch constant. The decode is
// runtime-verified (see the handoff's texture section), but an extent is still
// read from guest memory that anything could have written, and the product of
// two 13 bit fields is what gets allocated. The largest texture this title was
// observed to bind is 1280x720.
constexpr uint32_t kMaxTextureExtent = 4096;
constexpr uint64_t kMaxTextureBytes = 64ull * 1024 * 1024;

uint32_t AlignUp(uint32_t value, uint32_t alignment) {
  return (value + alignment - 1) / alignment * alignment;
}

// Smallest n with (1 << n) >= value. Zero for 0 and 1.
uint32_t Log2Ceil(uint32_t value) {
  uint32_t n = 0;
  while ((1u << n) < value)
    ++n;
  return n;
}

#ifdef __linux__
// rex::memory::QueryProtect reads and parses /proc/self/maps on every call,
// about 70 us with the ~760 mappings this title runs with, and the mirror asks
// several times per decoded texture. process_vm_readv on our own pid answers
// the same question from the kernel: it honours each page's host protection and
// reports a fault as an error instead of a signal. Protection is per page, so
// one byte per page is enough.
//
// False when the call itself is unavailable (a seccomp filter, or a kernel built
// without it), which says nothing about the pages.
bool ProbeReadableBytes(const uint8_t* start, uint64_t bytes, uint64_t& readable) {
  static const uint64_t page = uint64_t(sysconf(_SC_PAGESIZE));
  static const pid_t self = getpid();
  const uint64_t begin = uint64_t(reinterpret_cast<uintptr_t>(start));
  const uint64_t end = begin + bytes;
  constexpr size_t kBatch = 512;
  uint8_t sink[kBatch];
  iovec local = {sink, kBatch};
  iovec remote[kBatch];
  uint64_t cursor = begin & ~(page - 1);
  while (cursor < end) {
    size_t count = 0;
    for (uint64_t at = cursor; at < end && count < kBatch; at += page, ++count)
      remote[count] = {reinterpret_cast<void*>(uintptr_t(at)), 1};
    local.iov_len = count;
    // A partial transfer stops at the first iovec it cannot read, which is the
    // first unreadable page.
    const ssize_t read = process_vm_readv(self, &local, 1, remote, count, 0);
    if (read < 0 && errno != EFAULT)
      return false;
    const uint64_t readable_pages = read < 0 ? 0 : uint64_t(read);
    cursor += readable_pages * page;
    if (readable_pages < count)
      break;
  }
  const uint64_t readable_end = std::min(cursor, end);
  readable = readable_end > begin ? readable_end - begin : 0;
  return true;
}
#endif

// Is the whole of [start, start + bytes) readable?
//
// A fetch constant is guest state, and a stage can hold one that points at
// memory the guest has not committed: an address left over from a freed
// resource, or a slot the game never cleared because it never sampled it. The
// guest only fetches from stages its shader reads, but the mirror visits all
// sixteen because it cannot know which those are without reflecting the blob.
// The first texture the title binds is this case (0x0AF5C000 at the second
// pipeline).
//
// Returns how many bytes from `start` are readable, capped at `bytes`. A count
// rather than a flag, because a refusal one page short of the end is a
// different bug from nothing mapped at all.
uint64_t GuestRangeReadableBytes(const uint8_t* start, uint64_t bytes) {
  if (start == nullptr || bytes == 0)
    return 0;
#ifdef _WIN32
  const uint8_t* cursor = start;
  const uint8_t* end = start + bytes;
  while (cursor < end) {
    MEMORY_BASIC_INFORMATION info = {};
    if (VirtualQuery(cursor, &info, sizeof(info)) == 0)
      break;
    if (info.State != MEM_COMMIT)
      break;
    const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                           PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((info.Protect & readable) == 0 || (info.Protect & PAGE_GUARD) != 0)
      break;
    cursor = static_cast<const uint8_t*>(info.BaseAddress) + info.RegionSize;
  }
  return cursor > end ? bytes : uint64_t(cursor - start);
#else
#ifdef __linux__
  uint64_t readable = 0;
  if (REXCVAR_GET(native_readable_probe) && ProbeReadableBytes(start, bytes, readable))
    return readable;
#endif
  const uint8_t* cursor = start;
  const uint8_t* end = start + bytes;
  while (cursor < end) {
    size_t region_length = 0;
    rex::memory::PageAccess access = rex::memory::PageAccess::kNoAccess;
    if (!rex::memory::QueryProtect(const_cast<uint8_t*>(cursor), region_length, access))
      break;
    if (access == rex::memory::PageAccess::kNoAccess || region_length == 0)
      break;
    cursor += region_length;
  }
  return cursor > end ? bytes : uint64_t(cursor - start);
#endif
}

bool GuestRangeReadable(const uint8_t* start, uint64_t bytes) {
  return GuestRangeReadableBytes(start, bytes) >= bytes;
}

// A host pointer to guest physical memory.
//
// The bare physical address a fetch constant carries is not mapped: the host
// backs physical memory only through the 360's virtual apertures. 0x00000000
// and 0x80000000 are unmapped and 0xA0000000, 0xC0000000 and 0xE0000000 alias
// the same pages (0xA0000000 is the cached one), so where all three are mapped
// the bytes are identical.
//
// They do not all cover the same range. The first intro logo's 1280x720 DXT1
// source at 0x08567000 needs 460800 bytes and the A aperture is committed only
// as far as 0x085C0000, 364544 bytes in, while C and E carry the whole thing.
// So the aperture is chosen per read, by asking which one spans the bytes
// wanted.
//
// The address is the physical one the fetch decode produces, not the raw field,
// so an E-aperture resource and its resolve destination agree on one key.
//
// Guest side, the 0xE0000000 view sits one 4 KB page above physical memory
// (PhysicalHeap::GetPhysicalAddress adds 0x1000 for a heap based there). Host
// side, whether that page is in the mapping depends on the platform:
// Memory::MapViews maps the E view at file offset 0x100001000 rounded down to
// the allocation granularity, so the page survives only where the granularity
// is 4 KB. On Windows, at 64 KB, it is masked away and the heap emulates the
// offset in its own bookkeeping, leaving the E view aliasing A and C byte for
// byte.
const uint32_t kEApertureShift =
    rex::memory::allocation_granularity() > 0x1000 ? 0u : 0x1000u;

const uint8_t* GuestPhysicalPointer(uint8_t* memory_base, uint32_t physical_address,
                                    uint64_t bytes, bool* readable = nullptr) {
  ProfileZone zone(kPhaseGuestPointer);
  const uint32_t offset = physical_address & 0x1FFFFFFFu;
  const uint8_t* first = nullptr;
  for (uint32_t aperture : {0xA0000000u, 0xC0000000u, 0xE0000000u}) {
    const uint32_t shifted = aperture == 0xE0000000u ? offset - kEApertureShift : offset;
    const uint8_t* candidate = memory_base + (aperture | shifted);
    if (first == nullptr)
      first = candidate;
    if (GuestRangeReadableBytes(candidate, bytes) >= bytes) {
      if (readable != nullptr)
        *readable = true;
      return candidate;
    }
  }
  // Nothing spans it. Hand back the cached aperture anyway so the caller's own
  // readability check is what refuses, and reports against the usual one.
  if (readable != nullptr)
    *readable = false;
  return first;
}

// ---------------------------------------------------------------------------
// Formats

// What a guest texture format costs and what it becomes on the host.
//
// `block` is the edge of one addressable unit in texels: 1 for an uncompressed
// format and 4 for the DXT ones. Tiling works in these units, not texels.
//
// `expand` is how a guest unit with no host format of its own is widened on the
// way to the GPU. Plume's RenderFormat list has no 16 bit colour format, so the
// packed 5:6:5 and 1:5:5:5 the game takes its photos in are read out of guest
// memory as the two byte units they are (which tiling and the endian swap need)
// and unpacked into B8G8R8A8 before the upload.
//
// The BC entries use the same mechanism because the host format exists but the
// device may not support it. Vulkan guarantees one compressed family of BC,
// ETC2 or ASTC, and mobile GPUs implement the latter two, so the DXT formats are
// decoded to B8G8R8A8 there. See g_bc_supported.
enum class Expand {
  kNone,
  k5_6_5,
  k1_5_5_5,
  k8_8,
  kBC1,
  kBC2,
  kBC3,
};

bool IsBlockExpand(Expand expand) {
  return expand == Expand::kBC1 || expand == Expand::kBC2 || expand == Expand::kBC3;
}

// Whether the device can sample BC directly. Queried once at first use rather
// than at startup, because the texture mirror has no init hook that runs after
// the Plume device exists.
int g_bc_supported = -1;

bool DeviceSupportsBC() {
  if (g_bc_supported < 0) {
    RenderDevice* device = PlumeDevice();
    if (device == nullptr)
      return true;
    g_bc_supported = device->getCapabilities().textureCompressionBC ? 1 : 0;
    // Forces the decode path on a device that does support BC, which is the
    // only way to exercise it where a frame debugger is available.
    if (std::getenv("ETERNALSONATA_NO_BC") != nullptr)
      g_bc_supported = 0;
    REXLOG_DEBUG("native_renderer: device texture compression BC={}",
                g_bc_supported != 0 ? "yes" : "no, DXT will be decoded to B8G8R8A8");
  }
  return g_bc_supported != 0;
}

struct FormatInfo {
  RenderFormat host = RenderFormat::UNKNOWN;
  uint32_t block_bytes = 0;
  uint32_t block = 1;
  Expand expand = Expand::kNone;
};

// Bytes one addressable unit costs on the host, which is the guest's own size
// unless the unit is being widened on the way up.
uint32_t HostBlockBytes(const FormatInfo& info) {
  return info.expand == Expand::kNone ? info.block_bytes : 4;
}

bool MapTextureFormat(uint32_t format, FormatInfo& out) {
  switch (format) {
    // k_1_5_5_5 and k_5_6_5. The in-game photo feature renders into one of
    // these, and a refused format is drawn with the 1x1 white placeholder, which
    // is exactly what a photo that comes out completely white looks like.
    case 3:
      out = {RenderFormat::B8G8R8A8_UNORM, 2, 1, Expand::k1_5_5_5};
      return true;
    case 4:
      out = {RenderFormat::B8G8R8A8_UNORM, 2, 1, Expand::k5_6_5};
      return true;
    // k_8_8_8_8. Taken as BGRA rather than RGBA to match the frame layer's own
    // colour targets, which are B8G8R8A8_UNORM: a resolve destination and an
    // asset both arrive here as format 6, and they cannot disagree about
    // channel order. See the caveat on the fetch constant swizzle below.
    case 6:
      out = {RenderFormat::B8G8R8A8_UNORM, 4, 1};
      return true;
    // Preserve unsigned sampling while allowing constant channels in the fetch swizzle.
    case 10:
      out = {RenderFormat::R8G8B8A8_UNORM, 2, 1, Expand::k8_8};
      return true;
    // The guest unit stays 8 or 16 bytes over a 4x4 block either way: that is
    // what the untiler and the endian swap address in, and it is what guest
    // memory holds. Only the host format and the step before the upload change.
    case 18:  // k_DXT1
      if (DeviceSupportsBC())
        out = {RenderFormat::BC1_UNORM, 8, 4};
      else
        out = {RenderFormat::B8G8R8A8_UNORM, 8, 4, Expand::kBC1};
      return true;
    case 19:  // k_DXT2_3
      if (DeviceSupportsBC())
        out = {RenderFormat::BC2_UNORM, 16, 4};
      else
        out = {RenderFormat::B8G8R8A8_UNORM, 16, 4, Expand::kBC2};
      return true;
    case 20:  // k_DXT4_5
      if (DeviceSupportsBC())
        out = {RenderFormat::BC3_UNORM, 16, 4};
      else
        out = {RenderFormat::B8G8R8A8_UNORM, 16, 4, Expand::kBC3};
      return true;
    default:
      return false;
  }
}

// ---------------------------------------------------------------------------
// Endianness
//
// Guest memory holds what the PowerPC wrote, and the fetch constant's endian
// field says how the texture hardware unswizzles it on the way in. Xenia's
// texture loaders apply the swap *uniformly over the whole addressable unit*
// (XeEndianSwap32 in texture_load_64bpb/128bpb.xesli), so a DXT block is swapped
// in its entirety, index bytes included, rather than only at its endpoints.
// Swapping only the 16 bit endpoint pair, as a reader of the on-disk NTX2
// container does, is right for a file and wrong here; the two differ only in the
// index bytes, which gives a subtly scrambled texture.

void EndianSwapUnit(uint8_t* data, uint32_t bytes, uint32_t endianness) {
  switch (endianness) {
    case 1:  // k_8in16
      for (uint32_t i = 0; i + 1 < bytes; i += 2)
        std::swap(data[i], data[i + 1]);
      break;
    case 2:  // k_8in32
      for (uint32_t i = 0; i + 3 < bytes; i += 4) {
        std::swap(data[i], data[i + 3]);
        std::swap(data[i + 1], data[i + 2]);
      }
      break;
    case 3:  // k_16in32
      for (uint32_t i = 0; i + 3 < bytes; i += 4) {
        std::swap(data[i], data[i + 2]);
        std::swap(data[i + 1], data[i + 3]);
      }
      break;
    default:  // k_none
      break;
  }
}

// ---------------------------------------------------------------------------
// Tiling
//
// The Xenos 2D tiled address, in units of one addressable block. Transcribed
// from xenia's texture_util.cc and cross-checked against eternal-sonata-studio's
// Ntx2Parser, which carries the same two functions and was validated against
// this title's own textures.

uint32_t TiledCombine(uint32_t oib, uint32_t bank, uint32_t pipe, uint32_t y_lsb) {
  return (y_lsb << 4) | (pipe << 6) | (bank << 11) | (oib & 0xF) | (((oib >> 4) & 1) << 5) |
         (((oib >> 5) & 7) << 8) | ((oib >> 8) << 12);
}

uint32_t TiledBlockOffset(uint32_t bx, uint32_t by, uint32_t pitch_macro_tiles,
                          uint32_t block_bytes_log2) {
  const uint32_t outer = ((by >> 5) * pitch_macro_tiles + (bx >> 5)) << 6;
  const uint32_t inner = (((by >> 1) & 7) << 3) | (bx & 7);
  const uint32_t oib = (outer | inner) << block_bytes_log2;
  const uint32_t bank = (by >> 4) & 1;
  const uint32_t pipe = ((bx >> 3) & 3) ^ (((by >> 3) & 1) << 1);
  return TiledCombine(oib, bank, pipe, by & 1);
}

uint32_t Log2Exact(uint32_t value) {
  uint32_t bits = 0;
  while ((1u << bits) < value)
    ++bits;
  return bits;
}

// ---------------------------------------------------------------------------
// The cache

struct TextureSourceRange {
  uint32_t address = 0;
  uint32_t raw_address = 0;
  uint64_t bytes = 0;
  const uint8_t* pointer = nullptr;
  uint64_t pointer_frame = ~0ull;
  // Whether `pointer` spanned committed pages when it was chosen. The guest
  // frees texture memory it may still bind, so reading an unreadable one faults.
  bool readable = false;
};

struct MirroredTexture {
  uint32_t address = 0;
  uint32_t format = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  std::unique_ptr<RenderTexture> texture;

  // What this entry is filed under in g_texture_index, so eviction can drop the
  // index entry without reconstructing a fetch constant it no longer has.
  uint64_t key_layout = 0;
  uint32_t key_interpretation = 0;

  // The host footprint of `texture`, and this entry's share of g_texture_bytes.
  uint64_t bytes = 0;

  // What the guest bytes behind this texture looked like when it was uploaded.
  // Without it the cache serves whatever was at this address the first time it
  // was bound, forever, which is not a corner case in this title: the game
  // streams a new texture into a buffer it already owns rather than allocating
  // a new one, so a cutscene effect and a menu background can be the same
  // address at the same size and format. See CheckSourceChanged.
  uint64_t content_hash = 0;
  std::vector<TextureSourceRange> sources;

  // The aperture-resolved host pointer to each source, and the frame each
  // choice was last validated in.
  //
  // Picking the aperture is a VirtualQuery walk over the whole source: 73 us a
  // call against the 12 us hash it feeds, once per texture per frame. The answer
  // is a property of the guest's memory map rather than of the frame, so it is
  // kept and revalidated occasionally.
  //
  // A free or decommit reaches the watch callback, and the bind that follows
  // walks again before reading; see ForgetSourcePointers.
  // The frame this texture's source was last hashed in. The hash covers the
  // whole source and is too expensive to repeat on every bind, so it runs at
  // most once per texture per frame. See HashSource.
  uint64_t hashed_frame = ~0ull;

  // The frame this texture was last handed to a draw. Only read by
  // TextureMirrorRebaselineSources, to say in the log whether a cached texture
  // sharing a resolve destination's pages is one the game is still drawing.
  uint64_t bound_frame = ~0ull;

  // The XXH3 of level 0 the host texture was last chosen for, and whether that
  // choice was a mod's replacement, which has its own extent and format. See
  // the replacement section.
  uint64_t replacement_hash = 0;
  bool replaced = false;
  uint32_t replaced_width = 0;
  uint32_t replaced_height = 0;
  uint32_t dumps = 0;

  // The texture holds level 0 alone while the mip worker builds its generated
  // chain under this job id. See QueueMipChain.
  bool single_level = false;
  uint64_t mip_job = 0;

  // Guest write notification state. See the watch section below.
  std::atomic<bool> watch_armed{false};
  std::atomic<bool> watch_dirty{false};
};

// Bumped once per guest swap. Only ever compared for equality.
uint64_t g_frame = 0;

// How often a cached aperture choice is checked again.
//
// The three apertures alias the same physical pages, so a stale choice only
// matters if the one that was picked stops being committed while another still
// spans the range, and the readability check on the resolved pointer catches
// that anyway. Must stay well above kWatchRevalidateFrames: the cached pointer
// is only ever consulted from HashSources, which a watch armed texture reaches
// exactly once every kWatchRevalidateFrames, so equal periods meant the age was
// always exactly at the limit and the cache never hit once.
constexpr uint64_t kApertureRevalidateFrames = 512;

// Textures loaded together would otherwise all revalidate in the same frame.
constexpr uint32_t kMaxApertureRevalidationsPerFrame = 8;
uint64_t g_revalidation_frame = ~0ull;
uint32_t g_revalidations = 0;

// Walks behind the cache, so the saving is visible rather than assumed.
uint64_t g_aperture_walks = 0;
uint64_t g_aperture_reuses = 0;

std::vector<std::unique_ptr<MirroredTexture>> g_textures;

// An index over the same entries, because a linear scan of the cache is paid
// per texture slot per draw. At a few hundred entries that was the single
// largest cost in the frame; the working set here reaches ~390.
//
// Entries are heap allocated, so the raw pointers here survive g_textures being
// reordered; eviction is what has to keep the two in step. See EvictTexture.
struct TextureCacheKey {
  uint64_t layout;
  uint32_t interpretation;
  bool operator==(const TextureCacheKey&) const = default;
};

struct TextureCacheHash {
  size_t operator()(const TextureCacheKey& key) const {
    return std::hash<uint64_t>{}(key.layout) ^
           (std::hash<uint32_t>{}(key.interpretation) * size_t(0x9E3779B9u));
  }
};

std::unordered_map<TextureCacheKey, MirroredTexture*, TextureCacheHash> g_texture_index;

uint64_t TextureKey(uint32_t address, uint32_t format, uint32_t width, uint32_t height) {
  return (uint64_t(address) << 32) | (uint64_t(format & 0x3F) << 26) |
         (uint64_t(width & 0x1FFF) << 13) | uint64_t(height & 0x1FFF);
}

uint32_t TextureInterpretation(const TextureFetch& fetch) {
  // The mip setting belongs in the key: without it a toggle would keep matching
  // entries built under the old setting and appear to do nothing.
  return (g_texture_generated_mips.load(std::memory_order_relaxed) ? 0u : 0x80000000u) ^
         (fetch.format == 10 ? fetch.swizzle : 0u) ^
         (fetch.mip_address * 0x9E3779B9u) ^ (fetch.mip_min_level << 20) ^
         (fetch.mip_max_level << 24) ^ (uint32_t(fetch.packed_mips) << 28) ^
         (uint32_t(fetch.tiled) << 29);
}

uint64_t g_resolve_hits = 0;
uint64_t g_decode_hits = 0;
uint64_t g_decoded = 0;
uint64_t g_generated_mip_textures = 0;
uint64_t g_refused_format = 0;
uint64_t g_refused_extent = 0;
uint64_t g_refused_upload = 0;
uint64_t g_refused_unmapped = 0;

// Failed decodes that were attempted again on a later bind, and how many of
// those attempts eventually succeeded. A refusal is counted once per address,
// on the first attempt only, so that the refusal counters stay a count of
// distinct textures the mirror could not produce rather than a count of binds.
uint64_t g_retries = 0;
uint64_t g_recovered = 0;
bool g_count_refusals = true;

void CountRefusal(uint64_t& counter) {
  if (g_count_refusals)
    ++counter;
}

// Cached textures whose guest bytes changed under them and were re-uploaded.
uint64_t g_refreshed = 0;

// Cached textures dropped for going unbound or for the budget, and what the
// cache is holding right now. See EvictStaleTextures.
uint64_t g_textures_evicted = 0;
uint64_t g_textures_evicted_budget = 0;
uint64_t g_texture_bytes = 0;

// ---------------------------------------------------------------------------
// Guest write watches
//
// Hashing the source is how a rewritten texture is noticed, and it is
// expensive: the font atlas alone is 864x864, near three megabytes, and hashing
// it proves nothing changed nearly every time. Throttling to once a frame is
// cheap but wrong, because the game rasterises a glyph into the atlas *between*
// two draws of the same frame, so the second draw samples a cell the mirror has
// already decided is current, and a letter shows whatever character was in its
// cell before.
//
// So the mirror is told instead of asking. The physical heap can write protect
// guest pages and report the first write to them, the mechanism Xenia
// invalidates its GPU copies with, so a watch over a texture's source turns
// "hash three megabytes per bind" into "one page fault per write burst".
//
// Every mirrored texture is watched, not only ones seen to change: selecting by
// mutability leaves the ~370 static assets on the per frame hash, still a
// gigabyte a second of reads. Arming one is a single protection pass over its
// pages and costs nothing again if nothing writes it.
//
// The hash stays as the safety net. An armed texture is revalidated every
// kWatchRevalidateFrames instead of every frame, so a write the notification
// misses still surfaces within about a second, at a sixty fourth of the cost. An
// unarmed one keeps the per frame hash.
// How often an armed texture is hashed anyway. Entries were last hashed in
// different frames, so this staggers itself.
constexpr uint64_t kWatchRevalidateFrames = 64;

struct TextureWatch {
  uint32_t begin;  // physical address, inclusive
  uint32_t end;    // physical address, exclusive
  MirroredTexture* entry;
  bool mip;
};

// Guards g_watches only. The notification arrives on whichever guest thread
// took the fault, with the memory subsystem's global lock held, so this must
// never be held across a call back into the memory subsystem.
std::mutex g_watch_mutex;
std::vector<TextureWatch> g_watches;

void* g_watch_handle = nullptr;

uint64_t g_watch_arms = 0;
uint64_t g_watch_hits = 0;
uint64_t g_mip_ranges_watched = 0;
uint64_t g_mip_ranges_dirtied = 0;
uint64_t g_mip_ranges_hashed = 0;
uint64_t g_mip_ranges_refreshed = 0;

// A guest write landed on watched pages. The heap unprotects them before this
// returns, so every entry reported here is disarmed and re-armed by the refresh
// its dirty flag triggers.
std::pair<uint32_t, uint32_t> TextureWatchCallback(void*, uint32_t physical_address_start,
                                                   uint32_t length, bool) {
  const uint32_t begin = physical_address_start;
  const uint32_t end = physical_address_start + length;
  uint32_t unwatch_begin = begin;
  uint32_t unwatch_end = end;
  bool hit = false;

  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    std::vector<MirroredTexture*> dirty_entries;
    for (const TextureWatch& watch : g_watches) {
      if (watch.end <= begin || watch.begin >= end)
        continue;
      if (watch.mip)
        ++g_mip_ranges_dirtied;
      if (std::find(dirty_entries.begin(), dirty_entries.end(), watch.entry) ==
          dirty_entries.end())
        dirty_entries.push_back(watch.entry);
    }
    for (size_t i = 0; i < g_watches.size();) {
      const TextureWatch& watch = g_watches[i];
      if (std::find(dirty_entries.begin(), dirty_entries.end(), watch.entry) ==
          dirty_entries.end()) {
        ++i;
        continue;
      }
      hit = true;
      watch.entry->watch_dirty.store(true, std::memory_order_relaxed);
      watch.entry->watch_armed.store(false, std::memory_order_relaxed);
      // Widen the range the heap unprotects to the whole texture. A glyph
      // rasteriser walks rows, so unprotecting only the faulting page would
      // fault again on the next one; the atlas is worth one fault, not 729.
      unwatch_begin = std::min(unwatch_begin, watch.begin);
      unwatch_end = std::max(unwatch_end, watch.end);
      g_watches[i] = g_watches.back();
      g_watches.pop_back();
    }
  }

  if (hit) {
    ++g_watch_hits;
    // Otherwise a draw whose fetch constants did not move reuses the descriptor
    // sets it built before the write and never asks the mirror again.
    BumpTextureContentEpoch();
  }
  return {unwatch_begin, unwatch_end - unwatch_begin};
}

void ArmTextureWatch(MirroredTexture* entry) {
  if (entry->watch_armed.load(std::memory_order_relaxed) || entry->sources.empty())
    return;
  rex::memory::Memory* memory = rex::system::kernel_memory();
  if (memory == nullptr)
    return;
  for (const TextureSourceRange& source : entry->sources) {
    const uint64_t begin = source.address & 0x1FFFFFFFu;
    if (source.bytes == 0 || source.bytes > 0xFFFFFFFFull ||
        begin + source.bytes > 0x20000000ull)
      return;
  }

  if (g_watch_handle == nullptr) {
    g_watch_handle = memory->RegisterPhysicalMemoryInvalidationCallback(TextureWatchCallback,
                                                                       nullptr);
    if (g_watch_handle == nullptr)
      return;
  }

  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    for (size_t i = 0; i < entry->sources.size(); ++i) {
      const TextureSourceRange& source = entry->sources[i];
      const uint32_t begin = source.address & 0x1FFFFFFFu;
      const uint32_t bytes = uint32_t(source.bytes);
      g_watches.push_back({begin, begin + bytes, entry, i != 0});
    }
    entry->watch_armed.store(true, std::memory_order_relaxed);
  }
  g_watch_arms += entry->sources.size();
  if (entry->sources.size() > 1)
    ++g_mip_ranges_watched;
  // Outside the lock: this takes the memory subsystem's global lock, which the
  // notification path already holds when it takes ours.
  for (const TextureSourceRange& source : entry->sources) {
    const uint32_t begin = source.address & 0x1FFFFFFFu;
    memory->EnablePhysicalMemoryAccessCallbacks(begin, uint32_t(source.bytes), true, false);
  }
}

// Report each unhandled guest format once. There are only 64 of them, so a flat
// array is cheaper than deciding whether it is worth being cleverer.
bool g_format_reported[64] = {};

// How many bytes of guest memory this texture occupies, which is both what
// bounds the read below and what the content hash covers. Tiled and linear
// disagree: the tiled swizzle's highest offset is not the last block of the
// last row, so it is bounded by the whole macro tile grid instead.
uint64_t SourceExtentBytes(const TextureFetch& fetch, const FormatInfo& info) {
  const uint32_t height_blocks = (fetch.height + info.block - 1) / info.block;
  const uint32_t pitch_texels = fetch.pitch > fetch.width ? fetch.pitch : fetch.width;
  const uint32_t pitch_blocks = (pitch_texels + info.block - 1) / info.block;

  if (fetch.tiled) {
    const uint32_t pitch_macro_tiles = pitch_blocks / 32 > 1 ? pitch_blocks / 32 : 1;
    const uint32_t macro_rows = (height_blocks + 31) / 32;
    return uint64_t(pitch_macro_tiles) * macro_rows * 32 * 32 * info.block_bytes;
  }
  return uint64_t(pitch_blocks) * info.block_bytes * height_blocks;
}

uint32_t MipLevelCount(const TextureFetch& fetch) {
  uint32_t last = 0;
  for (uint32_t size = std::max(fetch.width, fetch.height); size > 1; size >>= 1)
    ++last;
  return std::min(fetch.mip_max_level, last) + 1;
}

// Level `mip` of `fetch`, sized from the power of two base the guest lays mips
// out from. Mip rows are padded to 32 blocks, and linear ones to 256 bytes too.
TextureFetch MipLevelFetch(const TextureFetch& fetch, const FormatInfo& info, uint32_t mip) {
  TextureFetch level = fetch;
  level.width = std::max((1u << Log2Ceil(fetch.width)) >> mip, 1u);
  level.height = std::max((1u << Log2Ceil(fetch.height)) >> mip, 1u);
  uint32_t row_bytes = AlignUp((level.width + info.block - 1) / info.block, 32) * info.block_bytes;
  if (!fetch.tiled)
    row_bytes = AlignUp(row_bytes, 256);
  level.pitch = row_bytes / info.block_bytes * info.block;
  return level;
}

// Bytes from one mip level to the next. Every level spans 32 block rows even
// when it is shorter, so a linear level is not just its used rows, and is 4 KB
// aligned (texture_util GetGuestTextureLayout).
uint64_t MipLevelStride(const TextureFetch& level, const FormatInfo& info) {
  const uint64_t row_bytes = uint64_t(level.pitch / info.block) * info.block_bytes;
  const uint32_t rows = AlignUp((level.height + info.block - 1) / info.block, 32);
  return AlignUp(uint32_t(row_bytes * rows), 4096);
}

// The packed tail is one 32x32 block tile at the level's pitch.
uint64_t PackedTailBytes(const TextureFetch& level, const FormatInfo& info) {
  return uint64_t(level.pitch / info.block) * info.block_bytes * 32;
}

bool PackedMipOffset(uint32_t width, uint32_t height, uint32_t block, uint32_t mip,
                     uint32_t& x, uint32_t& y) {
  const uint32_t lw = Log2Ceil(width), lh = Log2Ceil(height), ls = std::min(lw, lh);
  if (ls > 4 + mip)
    return false;
  const uint32_t base = ls > 4 ? ls - 4 : 0, packed = mip - base;
  uint32_t offset = packed < 3 ? 16u >> packed
                               : (1u << (std::max(lw, lh) - base)) >> (packed - 2);
  const bool along_x = packed < 3 ? lw <= lh : lw > lh;
  x = along_x ? offset / block : 0;
  y = along_x ? 0 : offset / block;
  return true;
}

// A packed texture no larger than 16 on its short side keeps level 0 inside the
// mip tail tile, 16 texels along x, or along y when wider than tall
// (texture_util GetGuestTextureLayout).
bool PackedLevel0Blocks(const TextureFetch& fetch, const FormatInfo& info, uint32_t& x,
                        uint32_t& y) {
  x = y = 0;
  return fetch.packed_mips && PackedMipOffset(1u << Log2Ceil(fetch.width),
                                              1u << Log2Ceil(fetch.height), info.block, 0, x, y);
}

// Where level 0 starts, as an offset from the fetch constant's base. A packed
// linear level 0 is a plain byte offset; a packed tiled one is an origin inside
// the tile instead, see PackedLevel0Origin.
//
// Unpacked, it is zero unless `mip_address` is 0 with a non-zero
// `mip_max_level`, where the mip chain comes first and level 0 follows one
// extent in.
uint64_t Level0ByteOffset(const TextureFetch& fetch, const FormatInfo& info) {
  uint32_t x, y;
  if (PackedLevel0Blocks(fetch, info, x, y)) {
    if (fetch.tiled)
      return 0;
    const uint32_t pitch_texels = fetch.pitch > fetch.width ? fetch.pitch : fetch.width;
    const uint32_t pitch_blocks = (pitch_texels + info.block - 1) / info.block;
    return (uint64_t(y) * pitch_blocks + x) * info.block_bytes;
  }
  if (fetch.mip_address != 0 || fetch.mip_max_level == 0)
    return 0;
  return SourceExtentBytes(fetch, info);
}

// The tiled counterpart of Level0ByteOffset's packed case. The tiled read is
// bounded by the whole tile, so the origin stays in reach.
bool PackedLevel0Origin(const TextureFetch& fetch, const FormatInfo& info, uint32_t& x,
                        uint32_t& y) {
  if (fetch.tiled && PackedLevel0Blocks(fetch, info, x, y))
    return true;
  x = y = 0;
  return false;
}

uint32_t TexturePhysicalAddress(uint32_t raw_address) {
  return (raw_address & 0x1FFFFFFFu) + (((raw_address >> 20) + 512u) & 0x1000u);
}

std::vector<TextureSourceRange> TextureSourceRanges(const TextureFetch& fetch,
                                                    const FormatInfo& info) {
  std::vector<TextureSourceRange> sources;
  const uint32_t level0_offset = uint32_t(Level0ByteOffset(fetch, info));
  sources.push_back({TexturePhysicalAddress(fetch.raw_base_address + level0_offset),
                     fetch.raw_base_address + level0_offset,
                     SourceExtentBytes(fetch, info)});

  const uint32_t mip_levels = MipLevelCount(fetch);
  if (mip_levels <= 1)
    return sources;

  const uint32_t pow2_width = 1u << Log2Ceil(fetch.width);
  const uint32_t pow2_height = 1u << Log2Ceil(fetch.height);
  uint64_t mip_offset = 0;
  uint64_t mip_bytes = 0;
  for (uint32_t mip = 1; mip < mip_levels; ++mip) {
    const TextureFetch level_fetch = MipLevelFetch(fetch, info, mip);
    uint32_t x = 0, y = 0;
    if (fetch.packed_mips &&
        PackedMipOffset(pow2_width, pow2_height, info.block, mip, x, y)) {
      mip_bytes = std::max(mip_bytes, mip_offset + PackedTailBytes(level_fetch, info));
    } else {
      mip_bytes = std::max(mip_bytes, mip_offset + SourceExtentBytes(level_fetch, info));
      mip_offset += MipLevelStride(level_fetch, info);
    }
  }
  const uint32_t raw_address = fetch.mip_address ? fetch.mip_address : fetch.raw_base_address;
  sources.push_back(
      {TexturePhysicalAddress(raw_address), raw_address, mip_bytes});
  return sources;
}

// A fingerprint of the guest bytes, used to notice that the game has replaced a
// texture's contents under an address the cache has already seen.
//
// It covers **every byte**. The font glyph cache is an 864x864 atlas the game
// fills a cell at a time, a cell being roughly 30x34 pixels in three megabytes.
// Sampling 64 chunks of 32 bytes covers 2048 of 2,985,984 bytes, so a newly
// rasterised glyph falls between samples, the atlas never refreshes, and the
// cell keeps its earlier character ("Brani" reads as "trani"). Sampling would
// catch wholesale replacement, such as streaming a new asset into a buffer the
// game already owns, but not this.
//
// Completeness is throttled to once per texture per frame (see
// MirroredTexture::hashed_frame) rather than run on each of the ~700 binds a
// frame contains. That is too coarse alone, since the guest rasterises glyphs
// between draws of the same frame; a write watch supplies the mid frame
// boundary and this stays as the discovery path. See TextureWatch.
// Bytes fed through HashSource, so the cost of completeness shows in the
// summary.
uint64_t g_hash_bytes = 0;

// Cached textures re-baselined because a readback fill crossed them, reported a
// few times so the overlap itself is visible without a line per save.
uint32_t g_rebaselines_reported = 0;
constexpr uint32_t kMaxRebaselineReports = 12;

uint64_t HashSource(const uint8_t* source, uint64_t bytes) {
  ProfileZone zone(kPhaseTextureHash);
  g_hash_bytes += bytes;

  // Four independent FNV-1a lanes rather than one. A single accumulator makes
  // every multiply wait for the previous one, which is the whole cost of the
  // loop; four lanes fill that latency and cost nothing in collision terms,
  // since they are folded together at the end. This is what makes hashing the
  // full extent affordable enough to do at all.
  constexpr uint64_t kPrime = 1099511628211ull;
  uint64_t lanes[4] = {1469598103934665603ull, 1469598103934665603ull ^ bytes,
                       1469598103934665603ull, 1469598103934665603ull ^ (bytes << 17)};

  uint64_t offset = 0;
  for (; offset + 32 <= bytes; offset += 32) {
    uint64_t chunk[4];
    std::memcpy(chunk, source + offset, sizeof(chunk));
    for (uint32_t i = 0; i < 4; ++i) {
      lanes[i] ^= chunk[i];
      lanes[i] *= kPrime;
    }
  }

  uint64_t hash = bytes;
  for (uint32_t i = 0; i < 4; ++i) {
    hash ^= lanes[i];
    hash *= kPrime;
  }
  for (; offset < bytes; ++offset) {
    hash ^= source[offset];
    hash *= kPrime;
  }
  return hash;
}

// Read the texels out of guest memory into `out`, laid out linearly at
// `dest_row_bytes` per row of blocks, untiling and byte swapping on the way.
// False when the source would be read out of bounds, which is the check on the
// extent and pitch the fetch constant claims.
bool ReadTexels(const uint8_t* source, const TextureFetch& fetch, const FormatInfo& info,
                uint32_t dest_row_bytes, std::vector<uint8_t>& out, uint32_t origin_x = 0,
                uint32_t origin_y = 0, uint64_t extent_override = 0) {
  const uint32_t width_blocks = (fetch.width + info.block - 1) / info.block;
  const uint32_t height_blocks = (fetch.height + info.block - 1) / info.block;

  // The pitch is in texels and is what the *source* is laid out at; the
  // destination is packed to its own aligned pitch. A pitch below the width
  // would mean the extent and the pitch disagree, so take the wider of the two
  // rather than reading rows that overlap.
  const uint32_t pitch_texels = fetch.pitch > fetch.width ? fetch.pitch : fetch.width;
  const uint32_t pitch_blocks = (pitch_texels + info.block - 1) / info.block;

  out.assign(size_t(dest_row_bytes) * height_blocks, 0);

  // Another guest thread can free the source between the readability check and
  // the copy. Its free takes this lock before revoking the pages.
  auto lock = rex::thread::global_critical_region::AcquireDirect();

  if (fetch.tiled) {
    // A macro tile is 32x32 blocks. The hardware pads the pitch up to one, so a
    // texture narrower than a macro tile still occupies a whole one.
    const uint32_t pitch_macro_tiles = pitch_blocks / 32 > 1 ? pitch_blocks / 32 : 1;
    const uint32_t block_bytes_log2 = Log2Exact(info.block_bytes);

    // What the tiled layout can address, which is what bounds the read.
    const uint64_t source_bytes = extent_override ? extent_override : SourceExtentBytes(fetch, info);
    if (source_bytes > kMaxTextureBytes) {
      CountRefusal(g_refused_extent);
      return false;
    }
    if (!GuestRangeReadable(source, source_bytes)) {
      CountRefusal(g_refused_unmapped);
      return false;
    }

    for (uint32_t by = 0; by < height_blocks; ++by) {
      uint8_t* dest_row = out.data() + size_t(by) * dest_row_bytes;
      for (uint32_t bx = 0; bx < width_blocks; ++bx) {
        const uint32_t offset = TiledBlockOffset(bx + origin_x, by + origin_y, pitch_macro_tiles,
                                                 block_bytes_log2);
        if (uint64_t(offset) + info.block_bytes > source_bytes)
          return false;
        std::memcpy(dest_row + size_t(bx) * info.block_bytes, source + offset, info.block_bytes);
      }
    }
  } else {
    const uint32_t source_row_bytes = pitch_blocks * info.block_bytes;
    const uint64_t source_bytes = extent_override ? extent_override : SourceExtentBytes(fetch, info);
    if (source_bytes > kMaxTextureBytes) {
      CountRefusal(g_refused_extent);
      return false;
    }
    if (!GuestRangeReadable(source, source_bytes)) {
      CountRefusal(g_refused_unmapped);
      return false;
    }

    const uint32_t copy_bytes = width_blocks * info.block_bytes;
    for (uint32_t by = 0; by < height_blocks; ++by) {
      std::memcpy(out.data() + size_t(by) * dest_row_bytes,
                  source + size_t(by + origin_y) * source_row_bytes +
                      size_t(origin_x) * info.block_bytes, copy_bytes);
    }
  }

  // Swap after untiling rather than before. The two are independent -- tiling
  // moves whole blocks and the swap works inside one -- so this is only a
  // matter of touching the bytes that are actually kept.
  for (uint32_t by = 0; by < height_blocks; ++by) {
    EndianSwapUnit(out.data() + size_t(by) * dest_row_bytes, width_blocks * info.block_bytes,
                   fetch.endianness);
  }
  return true;
}

// Unpack a 16 bit guest colour into the B8G8R8A8 the host format is in.
//
// `in` is already untiled and byte swapped, so a plain uint16 load reads the
// value the PowerPC wrote. The channel order is the one the Xenos names the
// format for, with the widest channel in the middle for 5:6:5 and the alpha bit
// at the top for 1:5:5:5; the low bits are replicated upward rather than zero
// filled so that an all-ones channel comes out as 255 rather than 248.
void ExpandRows(const std::vector<uint8_t>& in, uint32_t in_row_bytes, uint32_t width,
                uint32_t height, Expand expand, uint32_t out_row_bytes,
                std::vector<uint8_t>& out, const TextureFetch& fetch) {
  out.assign(size_t(out_row_bytes) * height, 0);
  for (uint32_t y = 0; y < height; ++y) {
    const uint8_t* source = in.data() + size_t(y) * in_row_bytes;
    uint8_t* dest = out.data() + size_t(y) * out_row_bytes;
    for (uint32_t x = 0; x < width; ++x) {
      uint16_t value = 0;
      std::memcpy(&value, source + size_t(x) * 2, 2);
      if (expand == Expand::k8_8) {
        const uint8_t r = source[size_t(x) * 2];
        const uint8_t g = source[size_t(x) * 2 + 1];
        const uint8_t channels[8] = {r, g, 0, 255, 0, 255, 0, 0};
        for (uint32_t channel = 0; channel < 4; ++channel)
          dest[x * 4 + channel] = channels[(fetch.swizzle >> (channel * 3)) & 7u];
        continue;
      }
      uint8_t r = 0, g = 0, b = 0, a = 255;
      if (expand == Expand::k5_6_5) {
        const uint32_t r5 = (value >> 11) & 0x1F;
        const uint32_t g6 = (value >> 5) & 0x3F;
        const uint32_t b5 = value & 0x1F;
        r = uint8_t((r5 << 3) | (r5 >> 2));
        g = uint8_t((g6 << 2) | (g6 >> 4));
        b = uint8_t((b5 << 3) | (b5 >> 2));
      } else {
        const uint32_t r5 = (value >> 10) & 0x1F;
        const uint32_t g5 = (value >> 5) & 0x1F;
        const uint32_t b5 = value & 0x1F;
        r = uint8_t((r5 << 3) | (r5 >> 2));
        g = uint8_t((g5 << 3) | (g5 >> 2));
        b = uint8_t((b5 << 3) | (b5 >> 2));
        a = (value & 0x8000) != 0 ? 255 : 0;
      }
      dest[x * 4 + 0] = b;
      dest[x * 4 + 1] = g;
      dest[x * 4 + 2] = r;
      dest[x * 4 + 3] = a;
    }
  }
}

// Decode BC1/BC2/BC3 blocks into B8G8R8A8 rows, for devices with no BC support.
//
// The block bytes arrive in the standard little endian DXT layout: the endian
// swap ahead of this runs uniformly over the whole 8 or 16 byte unit, which is
// what the fetch constant asks for and what leaves the block readable here.
//
// `height` is in blocks, so the output carries height * 4 rows. Edge blocks are
// written whole; the row is padded out to the upload pitch and the extra texels
// are outside the copied extent.
void DecodeBlockRows(const std::vector<uint8_t>& in, uint32_t in_row_bytes, uint32_t width,
                     uint32_t height, Expand expand, uint32_t out_row_bytes,
                     std::vector<uint8_t>& out) {
  const uint32_t block_bytes = expand == Expand::kBC1 ? 8 : 16;
  out.assign(size_t(out_row_bytes) * height * 4, 0);

  for (uint32_t by = 0; by < height; ++by) {
    const uint8_t* source = in.data() + size_t(by) * in_row_bytes;
    for (uint32_t bx = 0; bx < width; ++bx) {
      const uint8_t* block = source + size_t(bx) * block_bytes;
      const uint8_t* colour = expand == Expand::kBC1 ? block : block + 8;

      uint16_t c0 = uint16_t(colour[0] | (colour[1] << 8));
      uint16_t c1 = uint16_t(colour[2] | (colour[3] << 8));
      uint32_t bits = uint32_t(colour[4]) | (uint32_t(colour[5]) << 8) |
                      (uint32_t(colour[6]) << 16) | (uint32_t(colour[7]) << 24);

      uint8_t red[4], green[4], blue[4], alpha[4];
      const uint16_t endpoints[2] = {c0, c1};
      for (uint32_t i = 0; i < 2; ++i) {
        const uint32_t r5 = (endpoints[i] >> 11) & 0x1F;
        const uint32_t g6 = (endpoints[i] >> 5) & 0x3F;
        const uint32_t b5 = endpoints[i] & 0x1F;
        red[i] = uint8_t((r5 << 3) | (r5 >> 2));
        green[i] = uint8_t((g6 << 2) | (g6 >> 4));
        blue[i] = uint8_t((b5 << 3) | (b5 >> 2));
        alpha[i] = 255;
      }

      // The one bit punchthrough mode exists only in BC1. BC2 and BC3 carry
      // their alpha separately and always take the four colour interpolation.
      const bool punchthrough = expand == Expand::kBC1 && c0 <= c1;
      if (punchthrough) {
        red[2] = uint8_t((red[0] + red[1]) / 2);
        green[2] = uint8_t((green[0] + green[1]) / 2);
        blue[2] = uint8_t((blue[0] + blue[1]) / 2);
        alpha[2] = 255;
        red[3] = green[3] = blue[3] = 0;
        alpha[3] = 0;
      } else {
        red[2] = uint8_t((2 * red[0] + red[1]) / 3);
        green[2] = uint8_t((2 * green[0] + green[1]) / 3);
        blue[2] = uint8_t((2 * blue[0] + blue[1]) / 3);
        alpha[2] = 255;
        red[3] = uint8_t((red[0] + 2 * red[1]) / 3);
        green[3] = uint8_t((green[0] + 2 * green[1]) / 3);
        blue[3] = uint8_t((blue[0] + 2 * blue[1]) / 3);
        alpha[3] = 255;
      }

      // BC3's alpha palette: two endpoints and either six or four interpolated
      // values, the shorter run reserving two slots for 0 and 255.
      uint8_t alpha_palette[8] = {};
      if (expand == Expand::kBC3) {
        alpha_palette[0] = block[0];
        alpha_palette[1] = block[1];
        if (alpha_palette[0] > alpha_palette[1]) {
          for (uint32_t i = 1; i < 7; ++i) {
            alpha_palette[i + 1] =
                uint8_t(((7 - i) * alpha_palette[0] + i * alpha_palette[1]) / 7);
          }
        } else {
          for (uint32_t i = 1; i < 5; ++i) {
            alpha_palette[i + 1] =
                uint8_t(((5 - i) * alpha_palette[0] + i * alpha_palette[1]) / 5);
          }
          alpha_palette[6] = 0;
          alpha_palette[7] = 255;
        }
      }
      uint64_t alpha_bits = 0;
      if (expand == Expand::kBC3) {
        for (uint32_t i = 0; i < 6; ++i)
          alpha_bits |= uint64_t(block[2 + i]) << (8 * i);
      }

      for (uint32_t y = 0; y < 4; ++y) {
        uint8_t* dest = out.data() + size_t(by * 4 + y) * out_row_bytes +
                        size_t(bx) * 4 * 4;
        for (uint32_t x = 0; x < 4; ++x) {
          const uint32_t texel = y * 4 + x;
          const uint32_t index = (bits >> (2 * texel)) & 0x3;
          uint8_t a = alpha[index];
          if (expand == Expand::kBC2) {
            const uint8_t nibble = uint8_t((block[texel / 2] >> ((texel & 1) * 4)) & 0xF);
            a = uint8_t((nibble << 4) | nibble);
          } else if (expand == Expand::kBC3) {
            a = alpha_palette[(alpha_bits >> (3 * texel)) & 0x7];
          }
          dest[x * 4 + 0] = blue[index];
          dest[x * 4 + 1] = green[index];
          dest[x * 4 + 2] = red[index];
          dest[x * 4 + 3] = a;
        }
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Generated mips
//
// Character models ship their DXT textures without a mip chain, so a 512x512
// skin a few dozen pixels tall on screen minifies from level 0 alone and
// shimmers. Those get levels built here: decoded, box filtered and encoded back
// to the same BC format, so the cache keeps its compressed footprint.

// How many levels to build for `fetch`, 1 meaning none. Only DXT with no guest
// chain at all, which also keeps resolve targets out, since those are never
// block compressed. Power of two sizes only, stopping at a 4x4 level so every
// level is whole blocks.
uint32_t GeneratedMipLevelCount(const TextureFetch& fetch) {
  if (!g_texture_generated_mips.load(std::memory_order_relaxed))
    return 1;
  if (fetch.mip_max_level != 0 || fetch.format < 18 || fetch.format > 20)
    return 1;
  if ((fetch.width & (fetch.width - 1)) != 0 || (fetch.height & (fetch.height - 1)) != 0)
    return 1;
  uint32_t levels = 1;
  while (std::min(fetch.width, fetch.height) >> levels >= 4)
    ++levels;
  return levels;
}

Expand BlockExpandForFormat(uint32_t format) {
  return format == 18 ? Expand::kBC1 : format == 19 ? Expand::kBC2 : Expand::kBC3;
}

// Halve a tightly packed B8G8R8A8 image. Colour is weighted by alpha so the
// black behind punchthrough texels does not bleed into the edges.
void DownsampleBGRA(const std::vector<uint8_t>& in, uint32_t width, uint32_t height,
                    std::vector<uint8_t>& out) {
  const uint32_t out_width = std::max(width >> 1, 1u), out_height = std::max(height >> 1, 1u);
  out.resize(size_t(out_width) * out_height * 4);
  for (uint32_t y = 0; y < out_height; ++y) {
    for (uint32_t x = 0; x < out_width; ++x) {
      uint32_t sum[3] = {}, alpha = 0, plain[3] = {};
      for (uint32_t dy = 0; dy < 2; ++dy) {
        for (uint32_t dx = 0; dx < 2; ++dx) {
          const uint32_t sx = std::min(x * 2 + dx, width - 1), sy = std::min(y * 2 + dy, height - 1);
          const uint8_t* texel = in.data() + (size_t(sy) * width + sx) * 4;
          for (uint32_t c = 0; c < 3; ++c) {
            sum[c] += texel[c] * texel[3];
            plain[c] += texel[c];
          }
          alpha += texel[3];
        }
      }
      uint8_t* dest = out.data() + (size_t(y) * out_width + x) * 4;
      for (uint32_t c = 0; c < 3; ++c)
        dest[c] = uint8_t(alpha != 0 ? (sum[c] + alpha / 2) / alpha : (plain[c] + 2) / 4);
      dest[3] = uint8_t((alpha + 2) / 4);
    }
  }
}

uint16_t Pack565(const uint8_t bgr[3]) {
  return uint16_t((((bgr[2] * 31 + 127) / 255) << 11) | (((bgr[1] * 63 + 127) / 255) << 5) |
                  ((bgr[0] * 31 + 127) / 255));
}

void Unpack565(uint16_t value, int bgr[3]) {
  const int r5 = (value >> 11) & 0x1F, g6 = (value >> 5) & 0x3F, b5 = value & 0x1F;
  bgr[0] = (b5 << 3) | (b5 >> 2);
  bgr[1] = (g6 << 2) | (g6 >> 4);
  bgr[2] = (r5 << 3) | (r5 >> 2);
}

// One BC colour block from 16 B8G8R8A8 texels. With `punchthrough`, texels
// under half alpha take BC1's transparent index.
void EncodeColourBlock(const uint8_t texels[16][4], bool punchthrough, uint8_t* out) {
  uint8_t low[3] = {255, 255, 255}, high[3] = {0, 0, 0};
  bool transparent = false, any_opaque = false;
  for (uint32_t i = 0; i < 16; ++i) {
    if (punchthrough && texels[i][3] < 128) {
      transparent = true;
      continue;
    }
    any_opaque = true;
    for (uint32_t c = 0; c < 3; ++c) {
      low[c] = std::min(low[c], texels[i][c]);
      high[c] = std::max(high[c], texels[i][c]);
    }
  }
  if (!any_opaque) {
    std::memset(out, 0, 4);
    std::memset(out + 4, 0xFF, 4);
    return;
  }
  // Pulling the box in by a sixteenth puts the endpoints where the error is
  // lower than at the extremes.
  for (uint32_t c = 0; c < 3; ++c) {
    const uint8_t inset = uint8_t((high[c] - low[c]) / 16);
    low[c] = uint8_t(low[c] + inset);
    high[c] = uint8_t(high[c] - inset);
  }
  uint16_t c0 = Pack565(high), c1 = Pack565(low);
  // Four colour mode wants c0 > c1, three colour mode c0 <= c1.
  if (transparent ? c0 > c1 : c0 < c1)
    std::swap(c0, c1);

  int palette[4][3];
  Unpack565(c0, palette[0]);
  Unpack565(c1, palette[1]);
  const uint32_t choices = transparent ? 3 : 4;
  for (uint32_t c = 0; c < 3; ++c) {
    if (transparent) {
      palette[2][c] = (palette[0][c] + palette[1][c]) / 2;
    } else {
      palette[2][c] = (2 * palette[0][c] + palette[1][c]) / 3;
      palette[3][c] = (palette[0][c] + 2 * palette[1][c]) / 3;
    }
  }

  uint32_t bits = 0;
  for (uint32_t i = 0; i < 16; ++i) {
    uint32_t index = 3;
    if (!(punchthrough && texels[i][3] < 128)) {
      int best = INT32_MAX;
      for (uint32_t p = 0; p < choices; ++p) {
        int error = 0;
        for (uint32_t c = 0; c < 3; ++c) {
          const int d = int(texels[i][c]) - palette[p][c];
          error += d * d;
        }
        if (error < best) {
          best = error;
          index = p;
        }
      }
    }
    bits |= index << (2 * i);
  }
  out[0] = uint8_t(c0);
  out[1] = uint8_t(c0 >> 8);
  out[2] = uint8_t(c1);
  out[3] = uint8_t(c1 >> 8);
  for (uint32_t i = 0; i < 4; ++i)
    out[4 + i] = uint8_t(bits >> (8 * i));
}

void EncodeBC3AlphaBlock(const uint8_t texels[16][4], uint8_t* out) {
  uint8_t low = 255, high = 0;
  for (uint32_t i = 0; i < 16; ++i) {
    low = std::min(low, texels[i][3]);
    high = std::max(high, texels[i][3]);
  }
  std::memset(out, 0, 8);
  out[0] = high;
  out[1] = low;
  if (high == low)
    return;
  int palette[8] = {high, low};
  for (uint32_t i = 1; i < 7; ++i)
    palette[i + 1] = ((7 - i) * high + i * low) / 7;
  uint64_t bits = 0;
  for (uint32_t i = 0; i < 16; ++i) {
    uint32_t index = 0;
    int best = INT32_MAX;
    for (uint32_t p = 0; p < 8; ++p) {
      const int error = std::abs(int(texels[i][3]) - palette[p]);
      if (error < best) {
        best = error;
        index = p;
      }
    }
    bits |= uint64_t(index) << (3 * i);
  }
  for (uint32_t i = 0; i < 6; ++i)
    out[2 + i] = uint8_t(bits >> (8 * i));
}

// Encode a tightly packed B8G8R8A8 image whose sides are multiples of 4 into
// rows of `row_bytes`.
void EncodeBlocks(const std::vector<uint8_t>& image, uint32_t width, uint32_t height, Expand expand,
                  uint32_t row_bytes, std::vector<uint8_t>& out) {
  const uint32_t block_bytes = expand == Expand::kBC1 ? 8 : 16;
  out.assign(size_t(row_bytes) * (height / 4), 0);
  uint8_t texels[16][4];
  for (uint32_t by = 0; by < height / 4; ++by) {
    for (uint32_t bx = 0; bx < width / 4; ++bx) {
      for (uint32_t i = 0; i < 16; ++i)
        std::memcpy(texels[i],
                    image.data() + ((size_t(by) * 4 + i / 4) * width + bx * 4 + i % 4) * 4, 4);
      uint8_t* block = out.data() + size_t(by) * row_bytes + size_t(bx) * block_bytes;
      if (expand == Expand::kBC1) {
        EncodeColourBlock(texels, true, block);
        continue;
      }
      if (expand == Expand::kBC2) {
        for (uint32_t i = 0; i < 16; ++i) {
          const uint8_t nibble = uint8_t((texels[i][3] * 15 + 127) / 255);
          block[i / 2] |= uint8_t(nibble << ((i & 1) * 4));
        }
      } else {
        EncodeBC3AlphaBlock(texels, block);
      }
      EncodeColourBlock(texels, false, block + 8);
    }
  }
}

// Uploads are batched: the copies go into one command list that is submitted
// once, before the frame's own list, instead of one list, one fence and one
// blocking GPU round trip per texture. There is a single queue, so submission
// order is execution order and every copy still runs before any draw that
// samples it, exactly as the per-upload wait used to guarantee.
//
// The staging buffers cannot be freed at the end of the decode any more, so a
// submitted batch holds them (and its list) until the frame it was submitted
// under has retired.
constexpr uint64_t kUploadBatchByteLimit = 16ull << 20;

struct UploadBatch {
  std::unique_ptr<RenderCommandList> commands;
  std::vector<std::unique_ptr<RenderBuffer>> staging;
  uint64_t frame = 0;
  uint64_t bytes = 0;
};

UploadBatch g_upload_batch;
std::vector<UploadBatch> g_upload_in_flight;

void ReleaseRetiredUploads() {
  auto done = std::remove_if(g_upload_in_flight.begin(), g_upload_in_flight.end(),
                             [](const UploadBatch& batch) { return PlumeFrameRetired(batch.frame); });
  g_upload_in_flight.erase(done, g_upload_in_flight.end());
}

// The open batch's list, started on first use.
RenderCommandList* UploadCommands(RenderCommandQueue* queue) {
  if (!g_upload_batch.commands) {
    ReleaseRetiredUploads();
    g_upload_batch.commands = queue->createCommandList();
    if (!g_upload_batch.commands)
      return nullptr;
    g_upload_batch.commands->begin();
  }
  return g_upload_batch.commands.get();
}

}  // namespace

void TextureUploadFlush() {
  if (!g_upload_batch.commands)
    return;
  RenderCommandQueue* queue = PlumeQueue();
  if (queue == nullptr)
    return;
  g_upload_batch.commands->end();
  const RenderCommandList* submit = g_upload_batch.commands.get();
  queue->executeCommandLists(&submit, 1, nullptr, 0, nullptr, 0, nullptr);
  g_upload_batch.frame = FrameIndex();
  g_upload_in_flight.push_back(std::move(g_upload_batch));
  g_upload_batch = UploadBatch{};
}

namespace {

// Hand the staging bytes to the open batch and flush it if it has grown past
// the limit, so a frame that decodes a whole area's worth of textures does not
// have to keep all of them mapped at once.
void EndUpload(std::unique_ptr<RenderBuffer> staging, uint64_t bytes) {
  g_upload_batch.bytes += bytes;
  g_upload_batch.staging.push_back(std::move(staging));
  if (g_upload_batch.bytes >= kUploadBatchByteLimit)
    TextureUploadFlush();
}

// A generated chain: level 0 as uploaded, and what it takes to build the rest.
// Plain data, so the build can run on the mip worker.
struct MipChainSource {
  std::vector<uint8_t> texels;
  uint32_t width = 0, height = 0;
  uint32_t upload_row_bytes = 0, upload_row_texels = 0;
  uint32_t width_blocks = 0, height_blocks = 0;
  uint32_t format = 0, block_bytes = 0, levels = 0;
  // Level 0 is already B8G8R8A8 (no BC support), so the levels stay that way.
  bool decoded = false;
};

struct GeneratedLevel {
  uint32_t width, height, row_texels;
  uint64_t offset;
  std::vector<uint8_t> data;
};

std::vector<GeneratedLevel> BuildGeneratedLevels(MipChainSource source) {
  // Level 0 as a tight B8G8R8A8 image, the start of the box filter.
  std::vector<uint8_t> image(size_t(source.width) * source.height * 4);
  std::vector<uint8_t> decoded;
  const std::vector<uint8_t>* rows = &source.texels;
  uint32_t rows_bytes = source.upload_row_bytes;
  if (!source.decoded) {
    rows_bytes = source.width_blocks * 16;
    DecodeBlockRows(source.texels, source.upload_row_bytes, source.width_blocks,
                    source.height_blocks, BlockExpandForFormat(source.format), rows_bytes, decoded);
    rows = &decoded;
  }
  for (uint32_t y = 0; y < source.height; ++y)
    std::memcpy(image.data() + size_t(y) * source.width * 4,
                rows->data() + size_t(y) * rows_bytes, size_t(source.width) * 4);

  std::vector<GeneratedLevel> levels;
  levels.push_back({source.width, source.height, source.upload_row_texels, 0,
                    std::move(source.texels)});
  uint64_t staging_size = levels[0].data.size();
  uint32_t width = source.width, height = source.height;
  std::vector<uint8_t> smaller;
  for (uint32_t mip = 1; mip < source.levels; ++mip) {
    DownsampleBGRA(image, width, height, smaller);
    image.swap(smaller);
    width >>= 1;
    height >>= 1;
    GeneratedLevel level{width, height, 0, AlignUp(uint32_t(staging_size), 512), {}};
    if (source.decoded) {
      const uint32_t row_bytes = AlignUp(width * 4, kUploadRowAlignment);
      level.row_texels = row_bytes / 4;
      level.data.assign(size_t(row_bytes) * height, 0);
      for (uint32_t y = 0; y < height; ++y)
        std::memcpy(level.data.data() + size_t(y) * row_bytes,
                    image.data() + size_t(y) * width * 4, size_t(width) * 4);
    } else {
      const uint32_t row_bytes = AlignUp(width / 4 * source.block_bytes, kUploadRowAlignment);
      level.row_texels = row_bytes / source.block_bytes * 4;
      EncodeBlocks(image, width, height, BlockExpandForFormat(source.format), row_bytes,
                   level.data);
    }
    staging_size = level.offset + level.data.size();
    levels.push_back(std::move(level));
  }
  return levels;
}

// Copy `levels` into `existing`, or into a new texture returned in `created`.
bool UploadLevels(const std::vector<GeneratedLevel>& levels, uint32_t width, uint32_t height,
                  RenderFormat format, RenderTexture* existing,
                  std::unique_ptr<RenderTexture>& created, uint64_t& bytes) {
  RenderDevice* device = PlumeDevice();
  RenderCommandQueue* queue = PlumeQueue();
  if (device == nullptr || queue == nullptr || levels.empty())
    return false;
  if (existing == nullptr) {
    created = device->createTexture(
        RenderTextureDesc::Texture2D(width, height, uint32_t(levels.size()), format));
    if (!created)
      return false;
    existing = created.get();
  }
  const uint64_t staging_size = levels.back().offset + levels.back().data.size();
  auto staging = device->createBuffer(RenderBufferDesc::UploadBuffer(staging_size));
  auto* mapped = staging ? static_cast<uint8_t*>(staging->map()) : nullptr;
  if (mapped == nullptr)
    return false;
  for (const GeneratedLevel& level : levels)
    std::memcpy(mapped + level.offset, level.data.data(), level.data.size());
  staging->unmap();
  RenderCommandList* upload = UploadCommands(queue);
  if (upload == nullptr)
    return false;
  upload->barriers(RenderBarrierStage::COPY,
                   RenderTextureBarrier(existing, RenderTextureLayout::COPY_DEST));
  for (uint32_t mip = 0; mip < levels.size(); ++mip) {
    const GeneratedLevel& level = levels[mip];
    upload->copyTextureRegion(
        RenderTextureCopyLocation::Subresource(existing, mip),
        RenderTextureCopyLocation::PlacedFootprint(staging.get(), format, level.width,
                                                   level.height, 1, level.row_texels,
                                                   level.offset));
  }
  upload->barriers(RenderBarrierStage::GRAPHICS,
                   RenderTextureBarrier(existing, RenderTextureLayout::SHADER_READ));
  EndUpload(std::move(staging), staging_size);
  bytes = staging_size;
  return true;
}

// Set by FillTexture around a first fill. A texture that wants a generated chain
// then uploads level 0 alone and leaves the chain here for the mip worker, so a
// scene that loads a hundred character textures at once (a battle start) does
// not run the box filter for all of them in one frame.
MipChainSource* g_defer_mip_chain = nullptr;
bool g_deferred_mip_chain = false;

// Decode and upload. `existing` is null on a cache miss, in which case a texture
// is created; on a refresh it is the texture already in the cache and the texels
// are copied over it in place. Reusing the object is what makes a refresh safe:
// the descriptor sets and command lists that already point at it stay valid,
// where destroying and replacing it would be a use-after-free on whatever is
// still in flight. It is always the same size and format, because those are part
// of the cache key.
// `bytes_out`, when given, receives what the upload wrote, which is the host
// footprint of the image and so what the cache is charged for holding it.
std::unique_ptr<RenderTexture> DecodeAndUpload(uint8_t* memory_base, const TextureFetch& fetch,
                                               const FormatInfo& info, RenderTexture* existing,
                                               uint64_t* bytes_out = nullptr) {
  ProfileZone zone(kPhaseTextureUpload);
  HitchTimer hitch(g_hitch.upload_ns, g_hitch.uploads);

  // If this address is a resolve destination, guest memory holds nothing the
  // host ever wrote and the decode below would read whatever the allocation
  // came with. Reaching here at all means the frame layer's own lookup missed,
  // so the readback is the only thing that can put an image there. It is also
  // what unprotects pages the readback path may have armed.
  ReadbackFillForRead(fetch);
  RenderDevice* device = PlumeDevice();
  RenderCommandQueue* queue = PlumeQueue();
  if (device == nullptr || queue == nullptr)
    return nullptr;

  const uint32_t mip_levels = MipLevelCount(fetch);
  if (mip_levels > 1) {
    struct Level { uint32_t width, height, row_width; uint64_t offset; std::vector<uint8_t> data; };
    std::vector<Level> levels;
    uint64_t mip_offset = 0, staging_size = 0;
    const uint32_t pow2_width = 1u << Log2Ceil(fetch.width);
    const uint32_t pow2_height = 1u << Log2Ceil(fetch.height);
    for (uint32_t mip = 0; mip < mip_levels; ++mip) {
      const TextureFetch level_fetch = mip ? MipLevelFetch(fetch, info, mip) : fetch;
      const uint32_t wb = (level_fetch.width + info.block - 1) / info.block;
      const uint32_t hb = (level_fetch.height + info.block - 1) / info.block;
      const uint32_t host_bytes = HostBlockBytes(info);
      const uint32_t row_bytes = AlignUp((IsBlockExpand(info.expand) ? wb * info.block : wb) *
                                             host_bytes, kUploadRowAlignment);
      const uint32_t row_width = (row_bytes / host_bytes) *
                                 (IsBlockExpand(info.expand) ? 1 : info.block);
      const uint32_t read_row = info.expand == Expand::kNone ? row_bytes : wb * info.block_bytes;
      uint32_t x = 0, y = 0;
      uint64_t extent = SourceExtentBytes(level_fetch, info);
      uint32_t address = fetch.raw_base_address + uint32_t(Level0ByteOffset(fetch, info));
      if (mip) {
        address = (fetch.mip_address ? fetch.mip_address : fetch.raw_base_address) +
                  uint32_t(mip_offset);
        if (fetch.packed_mips && PackedMipOffset(pow2_width, pow2_height, info.block, mip, x, y))
          extent = PackedTailBytes(level_fetch, info);
        else
          mip_offset += MipLevelStride(level_fetch, info);
      } else {
        PackedLevel0Origin(fetch, info, x, y);
      }
      // Host APIs derive non-power-of-two mip extents from the actual base
      // size, while Xenos lays their source rows out from the next power of
      // two. Keep the Xenos row pitch, but bound the copied footprint to the
      // host subresource so a 1280-wide base copies 640 texels into level 1.
      const uint32_t host_width = mip ? std::max(fetch.width >> mip, 1u) : fetch.width;
      const uint32_t host_height = mip ? std::max(fetch.height >> mip, 1u) : fetch.height;
      Level level{host_width, host_height, row_width,
                  AlignUp(uint32_t(staging_size), 512), {}};
      if (!ReadTexels(GuestPhysicalPointer(memory_base, address, extent), level_fetch, info,
                      read_row, level.data, x, y, extent))
        return nullptr;
      if (IsBlockExpand(info.expand)) {
        std::vector<uint8_t> decoded;
        DecodeBlockRows(level.data, read_row, wb, hb, info.expand, row_bytes, decoded);
        level.data.swap(decoded);
      } else if (info.expand != Expand::kNone) {
        std::vector<uint8_t> expanded;
        ExpandRows(level.data, read_row, wb, hb, info.expand, row_bytes, expanded, level_fetch);
        level.data.swap(expanded);
      }
      staging_size = level.offset + level.data.size();
      levels.push_back(std::move(level));
    }
    std::unique_ptr<RenderTexture> created;
    if (!existing) {
      created = device->createTexture(RenderTextureDesc::Texture2D(fetch.width, fetch.height,
                                                                   mip_levels, info.host));
      if (!created) return nullptr;
      existing = created.get();
    }
    auto staging = device->createBuffer(RenderBufferDesc::UploadBuffer(staging_size));
    if (!staging) return nullptr;
    auto* mapped = static_cast<uint8_t*>(staging->map());
    if (!mapped) return nullptr;
    for (const Level& level : levels)
      std::memcpy(mapped + level.offset, level.data.data(), level.data.size());
    staging->unmap();
    RenderCommandList* commands = UploadCommands(queue);
    if (commands == nullptr) return nullptr;
    commands->barriers(RenderBarrierStage::COPY,
                       RenderTextureBarrier(existing, RenderTextureLayout::COPY_DEST));
    for (uint32_t mip = 0; mip < levels.size(); ++mip) {
      const Level& level = levels[mip];
      commands->copyTextureRegion(RenderTextureCopyLocation::Subresource(existing, mip),
          RenderTextureCopyLocation::PlacedFootprint(staging.get(), info.host, level.width,
                                                     level.height, 1, level.row_width, level.offset));
    }
    commands->barriers(RenderBarrierStage::GRAPHICS,
                       RenderTextureBarrier(existing, RenderTextureLayout::SHADER_READ));
    EndUpload(std::move(staging), staging_size);
    ++g_decoded;
    if (bytes_out != nullptr)
      *bytes_out = staging_size;
    return created;
  }

  const uint32_t width_blocks = (fetch.width + info.block - 1) / info.block;
  const uint32_t height_blocks = (fetch.height + info.block - 1) / info.block;

  // Plume takes a placed footprint's row width in *texels* and derives the row
  // pitch as ceil(rowWidth / block) * block_bytes, so the alignment has to be
  // chosen in blocks and handed back as texels.
  const uint32_t host_block_bytes = HostBlockBytes(info);
  // A decoded block is no longer one host unit but info.block of them across,
  // so its row is counted in texels rather than in blocks.
  const uint32_t host_row_units =
      IsBlockExpand(info.expand) ? width_blocks * info.block : width_blocks;
  const uint32_t row_bytes = host_row_units * host_block_bytes;
  const uint32_t upload_row_bytes = AlignUp(row_bytes, kUploadRowAlignment);
  const uint32_t upload_row_units = upload_row_bytes / host_block_bytes;
  const uint32_t upload_row_texels =
      IsBlockExpand(info.expand) ? upload_row_units : upload_row_units * info.block;

  // A widened format is read at its own packed guest pitch and unpacked into the
  // upload pitch afterwards; everything else is read straight into the layout the
  // upload wants.
  const bool expanding = info.expand != Expand::kNone;
  const uint32_t read_row_bytes =
      expanding ? width_blocks * info.block_bytes : upload_row_bytes;

  std::vector<uint8_t> texels;
  uint32_t origin_x = 0, origin_y = 0;
  PackedLevel0Origin(fetch, info, origin_x, origin_y);
  if (!ReadTexels(GuestPhysicalPointer(memory_base,
                                       fetch.base_address +
                                           uint32_t(Level0ByteOffset(fetch, info)),
                                       SourceExtentBytes(fetch, info)),
                  fetch, info,
                  read_row_bytes, texels, origin_x, origin_y)) {
    // ReadTexels has already counted why, so this does not count it again.
    // Only on the first attempt at an address: a retry that fails again is the
    // expected case for a slot holding a stale fetch constant, and logging it
    // would be one line per bind forever.
    if (g_count_refusals && g_refused_unmapped + g_refused_extent <= 8) {
      const uint64_t wanted = SourceExtentBytes(fetch, info);
      const uint32_t offset = fetch.base_address & 0x1FFFFFFFu;
      REXLOG_DEBUG(
          "native_renderer: texture mirror refused {}x{} fmt {} {} pitch {} at 0x{:08X}, "
          "of {} source byte(s) readable: A={} C={} E={} 0={} 8={}",
          fetch.width, fetch.height, fetch.format, fetch.tiled ? "tiled" : "linear", fetch.pitch,
          fetch.base_address, wanted,
          GuestRangeReadableBytes(memory_base + (0xA0000000u | offset), wanted),
          GuestRangeReadableBytes(memory_base + (0xC0000000u | offset), wanted),
          GuestRangeReadableBytes(memory_base + (0xE0000000u | (offset - kEApertureShift)), wanted),
          GuestRangeReadableBytes(memory_base + offset, wanted),
          GuestRangeReadableBytes(memory_base + (0x80000000u | offset), wanted));
    }
    return nullptr;
  }

  if (IsBlockExpand(info.expand)) {
    std::vector<uint8_t> decoded;
    DecodeBlockRows(texels, read_row_bytes, width_blocks, height_blocks, info.expand,
                    upload_row_bytes, decoded);
    texels.swap(decoded);
  } else if (expanding) {
    // What the 16 bit units actually look like, once, per format.
    //
    // Brownish, low contrast output has two possible causes that argue the same
    // way and are only separable from the bytes: a unit that was never byte
    // swapped, so the channels straddle the wrong bit fields, or the right value
    // with red and blue the wrong way round. Both raw and swapped are printed
    // with what each would decode to, so the log says which reading is a picture
    // and which is noise.
    static bool reported[2] = {false, false};
    const size_t which = info.expand == Expand::k5_6_5 ? 0 : 1;
    if (!reported[which] && texels.size() >= 16) {
      reported[which] = true;
      std::string raw;
      std::string swapped;
      for (uint32_t i = 0; i < 8; ++i) {
        uint16_t value = 0;
        std::memcpy(&value, texels.data() + size_t(i) * 2, 2);
        const uint16_t other = uint16_t((value >> 8) | (value << 8));
        raw += fmt::format(" {:04X}(r{} g{} b{})", value, (value >> 11) & 0x1F, (value >> 5) & 0x3F,
                           value & 0x1F);
        swapped += fmt::format(" {:04X}(r{} g{} b{})", other, (other >> 11) & 0x1F,
                               (other >> 5) & 0x3F, other & 0x1F);
      }
      REXLOG_WARN(
          "native_renderer: expand fmt {} {}x{} {} pitch {} endian {} at 0x{:08X}\n"
          "  as read: {}\n"
          "  swapped:{}",
          fetch.format, fetch.width, fetch.height, fetch.tiled ? "tiled" : "linear", fetch.pitch,
          fetch.endianness, fetch.base_address, raw, swapped);
    }

    std::vector<uint8_t> widened;
    ExpandRows(texels, read_row_bytes, width_blocks, height_blocks, info.expand, upload_row_bytes,
               widened, fetch);
    texels.swap(widened);
  }

  if (const uint32_t generated = GeneratedMipLevelCount(fetch); generated > 1) {
    MipChainSource source;
    source.width = fetch.width;
    source.height = fetch.height;
    source.upload_row_bytes = upload_row_bytes;
    source.upload_row_texels = upload_row_texels;
    source.width_blocks = width_blocks;
    source.height_blocks = height_blocks;
    source.format = fetch.format;
    source.block_bytes = info.block_bytes;
    source.levels = generated;
    source.decoded = IsBlockExpand(info.expand);
    if (g_defer_mip_chain != nullptr && existing == nullptr) {
      // Level 0 alone below; the chain follows from the mip worker.
      source.texels = texels;
      *g_defer_mip_chain = std::move(source);
      g_deferred_mip_chain = true;
    } else {
      source.texels = std::move(texels);
      std::unique_ptr<RenderTexture> created;
      uint64_t bytes = 0;
      if (!UploadLevels(BuildGeneratedLevels(std::move(source)), fetch.width, fetch.height,
                        info.host, existing, created, bytes)) {
        CountRefusal(g_refused_upload);
        return nullptr;
      }
      if (bytes_out != nullptr)
        *bytes_out = bytes;
      ++g_decoded;
      ++g_generated_mip_textures;
      return created;
    }
  }

  std::unique_ptr<RenderTexture> created;
  if (existing == nullptr) {
    created = device->createTexture(
        RenderTextureDesc::Texture2D(fetch.width, fetch.height, 1, info.host));
    if (!created) {
      CountRefusal(g_refused_upload);
      return nullptr;
    }
    existing = created.get();
  }

  auto staging = device->createBuffer(RenderBufferDesc::UploadBuffer(texels.size()));
  if (!staging) {
    CountRefusal(g_refused_upload);
    return nullptr;
  }
  auto* mapped = static_cast<uint8_t*>(staging->map());
  if (mapped == nullptr) {
    CountRefusal(g_refused_upload);
    return nullptr;
  }
  std::memcpy(mapped, texels.data(), texels.size());
  staging->unmap();

  // Not the frame's list, for the same reason the overlay's upload uses its
  // own: this runs from inside a draw, and the frame's list is mid-record.
  RenderCommandList* upload = UploadCommands(queue);
  if (upload == nullptr) {
    CountRefusal(g_refused_upload);
    return nullptr;
  }
  upload->barriers(RenderBarrierStage::COPY,
                   RenderTextureBarrier(existing, RenderTextureLayout::COPY_DEST));
  upload->copyTextureRegion(
      RenderTextureCopyLocation::Subresource(existing),
      RenderTextureCopyLocation::PlacedFootprint(staging.get(), info.host, fetch.width,
                                                 fetch.height, 1, upload_row_texels));
  upload->barriers(RenderBarrierStage::GRAPHICS,
                   RenderTextureBarrier(existing, RenderTextureLayout::SHADER_READ));
  EndUpload(std::move(staging), texels.size());

  if (bytes_out != nullptr)
    *bytes_out = texels.size();
  ++g_decoded;
  if (g_decoded <= 8) {
    REXLOG_DEBUG(
        "native_renderer: texture mirror decoded {}x{} fmt {} {} pitch {} endian {} at 0x{:08X}",
        fetch.width, fetch.height, fetch.format, fetch.tiled ? "tiled" : "linear", fetch.pitch,
        fetch.endianness, fetch.base_address);
  }

  // On a refresh there is no new object to hand back; the caller keeps the one
  // it already has, which now holds the new contents.
  return created;
}

// ---------------------------------------------------------------------------
// Replacement
//
// The SDK's content hash scheme: mods/<name>/textures/<hash16>.png|.dds, keyed
// by an XXH3 of level 0's guest bytes, so the key follows a texture's contents
// rather than its address. A match replaces the host texture at the image's own
// extent; the guest keeps its fetch constant and the shaders sample with
// normalized coordinates, so nothing else has to know.
//
// Colour formats only. A two channel normal map would need its own convention
// for what the image's channels mean.

using rex::graphics::TextureReplacement;
using rex::graphics::TextureReplacementData;

constexpr uint32_t kMaxReplacementExtent = 16384;

// A texture whose contents keep changing (the font atlas, a readback target)
// would otherwise dump a file per glyph.
constexpr uint32_t kMaxDumpsPerTexture = 4;

std::unique_ptr<TextureReplacement> g_replacement;
bool g_replacement_initialized = false;
uint64_t g_replaced = 0;
uint64_t g_dumped = 0;

bool ReplaceableFormat(uint32_t format) {
  return format == 3 || format == 4 || format == 6 || (format >= 18 && format <= 20);
}

// Null when no enabled mod ships textures and dumping is off, so the hash is
// only paid for when something can use it.
TextureReplacement* ActiveReplacement() {
  if (!g_replacement_initialized) {
    g_replacement_initialized = true;
    if (rex::Runtime* runtime = rex::Runtime::instance())
      g_replacement = std::make_unique<TextureReplacement>(runtime->ModOverlayRoots("textures"),
                                                           runtime->ModDumpRoot());
  }
  if (!g_replacement)
    return nullptr;
  if (g_replacement->mod_roots().empty() && !REXCVAR_GET(texture_dump_enabled))
    return nullptr;
  return g_replacement.get();
}

bool DumpSkippedSize(uint32_t width, uint32_t height) {
  const std::string sizes = REXCVAR_GET(texture_dump_skip_sizes);
  size_t start = 0;
  while (start < sizes.size()) {
    size_t end = sizes.find(',', start);
    if (end == std::string::npos)
      end = sizes.size();
    const std::string pair = sizes.substr(start, end - start);
    const size_t x = pair.find('x');
    if (x != std::string::npos && std::strtoul(pair.c_str(), nullptr, 10) == width &&
        std::strtoul(pair.c_str() + x + 1, nullptr, 10) == height)
      return true;
    start = end + 1;
  }
  return false;
}

uint32_t Crc32(uint32_t crc, const uint8_t* data, size_t bytes) {
  static uint32_t table[256];
  static bool built = false;
  if (!built) {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (uint32_t k = 0; k < 8; ++k)
        c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      table[i] = c;
    }
    built = true;
  }
  crc = ~crc;
  for (size_t i = 0; i < bytes; ++i)
    crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
  return ~crc;
}

// An RGBA8 PNG with stored deflate blocks. The deployed SDK carries no encoder,
// and a dump only has to open in an image editor.
bool WritePngRGBA(const std::filesystem::path& path, uint32_t width, uint32_t height,
                  const std::vector<uint8_t>& rgba) {
  std::vector<uint8_t> raw;
  raw.reserve((size_t(width) * 4 + 1) * height);
  for (uint32_t y = 0; y < height; ++y) {
    raw.push_back(0);
    const uint8_t* row = rgba.data() + size_t(y) * width * 4;
    raw.insert(raw.end(), row, row + size_t(width) * 4);
  }

  std::vector<uint8_t> zlib = {0x78, 0x01};
  uint32_t a = 1, b = 0;
  for (const uint8_t byte : raw) {
    a = (a + byte) % 65521;
    b = (b + a) % 65521;
  }
  for (size_t offset = 0;;) {
    const size_t length = std::min<size_t>(raw.size() - offset, 65535);
    const bool last = offset + length == raw.size();
    zlib.push_back(last ? 1 : 0);
    zlib.push_back(uint8_t(length));
    zlib.push_back(uint8_t(length >> 8));
    zlib.push_back(uint8_t(~length));
    zlib.push_back(uint8_t(~length >> 8));
    zlib.insert(zlib.end(), raw.begin() + offset, raw.begin() + offset + length);
    offset += length;
    if (last)
      break;
  }
  const uint32_t adler = (b << 16) | a;
  for (int shift = 24; shift >= 0; shift -= 8)
    zlib.push_back(uint8_t(adler >> shift));

  std::ofstream file(path, std::ios::binary);
  if (!file)
    return false;
  auto put32 = [&](uint32_t value) {
    const uint8_t bytes[4] = {uint8_t(value >> 24), uint8_t(value >> 16), uint8_t(value >> 8),
                              uint8_t(value)};
    file.write(reinterpret_cast<const char*>(bytes), 4);
  };
  auto chunk = [&](const char* type, const uint8_t* data, size_t bytes) {
    put32(uint32_t(bytes));
    file.write(type, 4);
    if (bytes != 0)
      file.write(reinterpret_cast<const char*>(data), std::streamsize(bytes));
    put32(Crc32(Crc32(0, reinterpret_cast<const uint8_t*>(type), 4), data, bytes));
  };
  static const uint8_t kSignature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
  file.write(reinterpret_cast<const char*>(kSignature), 8);
  const uint8_t header[13] = {uint8_t(width >> 24), uint8_t(width >> 16), uint8_t(width >> 8),
                              uint8_t(width), uint8_t(height >> 24), uint8_t(height >> 16),
                              uint8_t(height >> 8), uint8_t(height), 8, 6, 0, 0, 0};
  chunk("IHDR", header, sizeof(header));
  chunk("IDAT", zlib.data(), zlib.size());
  chunk("IEND", nullptr, 0);
  return bool(file);
}

// Level 0 as a tight R8G8B8A8 image, whatever host format the mirror uploads.
bool DecodeLevel0RGBA(uint8_t* memory_base, const TextureFetch& fetch, const FormatInfo& info,
                      std::vector<uint8_t>& image) {
  const uint32_t width_blocks = (fetch.width + info.block - 1) / info.block;
  const uint32_t height_blocks = (fetch.height + info.block - 1) / info.block;
  const uint32_t read_row = width_blocks * info.block_bytes;
  uint32_t origin_x = 0, origin_y = 0;
  PackedLevel0Origin(fetch, info, origin_x, origin_y);
  std::vector<uint8_t> texels;
  const bool counting = g_count_refusals;
  g_count_refusals = false;
  const bool read = ReadTexels(
      GuestPhysicalPointer(memory_base, fetch.base_address + uint32_t(Level0ByteOffset(fetch, info)),
                           SourceExtentBytes(fetch, info)),
      fetch, info, read_row, texels, origin_x, origin_y);
  g_count_refusals = counting;
  if (!read)
    return false;

  // B8G8R8A8 rows from here on.
  std::vector<uint8_t> bgra;
  uint32_t row_bytes = read_row;
  if (info.block == 4) {
    row_bytes = width_blocks * 16;
    DecodeBlockRows(texels, read_row, width_blocks, height_blocks,
                    BlockExpandForFormat(fetch.format), row_bytes, bgra);
  } else if (info.expand != Expand::kNone) {
    row_bytes = width_blocks * 4;
    ExpandRows(texels, read_row, width_blocks, height_blocks, info.expand, row_bytes, bgra, fetch);
  } else {
    bgra.swap(texels);
  }

  image.resize(size_t(fetch.width) * fetch.height * 4);
  for (uint32_t y = 0; y < fetch.height; ++y) {
    const uint8_t* source = bgra.data() + size_t(y) * row_bytes;
    uint8_t* dest = image.data() + size_t(y) * fetch.width * 4;
    for (uint32_t x = 0; x < fetch.width; ++x) {
      dest[x * 4 + 0] = source[x * 4 + 2];
      dest[x * 4 + 1] = source[x * 4 + 1];
      dest[x * 4 + 2] = source[x * 4 + 0];
      dest[x * 4 + 3] = source[x * 4 + 3];
    }
  }
  return true;
}

const char* DumpFormatName(uint32_t format) {
  switch (format) {
    case 3: return "1_5_5_5";
    case 4: return "5_6_5";
    case 6: return "8_8_8_8";
    case 18: return "DXT1";
    case 19: return "DXT2_3";
    default: return "DXT4_5";
  }
}

// Under the SDK's dump name, <hash16>_<w>x<h>_<format>.png, so the first
// sixteen characters are what to name a replacement.
void DumpTexture(TextureReplacement* replacement, uint64_t hash, uint8_t* memory_base,
                 const TextureFetch& fetch, const FormatInfo& info) {
  if (DumpSkippedSize(fetch.width, fetch.height))
    return;
  const std::filesystem::path path =
      replacement->dump_dir() / fmt::format("{:016x}_{}x{}_{}.png", hash, fetch.width,
                                            fetch.height, DumpFormatName(fetch.format));
  std::error_code ec;
  if (std::filesystem::exists(path, ec))
    return;
  std::vector<uint8_t> image;
  if (!DecodeLevel0RGBA(memory_base, fetch, info, image))
    return;
  std::filesystem::create_directories(replacement->dump_dir(), ec);
  if (WritePngRGBA(path, fetch.width, fetch.height, image))
    ++g_dumped;
}

// Upload a replacement with a full box filtered mip chain, sized by the image
// rather than the guest. Into `existing` when it already has that extent, as
// DecodeAndUpload does on a refresh.
std::unique_ptr<RenderTexture> UploadReplacement(const TextureReplacementData& data,
                                                 RenderTexture* existing, uint64_t* bytes_out) {
  ProfileZone zone(kPhaseTextureUpload);
  RenderDevice* device = PlumeDevice();
  RenderCommandQueue* queue = PlumeQueue();
  if (device == nullptr || queue == nullptr)
    return nullptr;

  const uint32_t mip_levels = Log2Ceil(std::max(data.width, data.height) + 1);
  struct Level { uint32_t width, height, row_texels; uint64_t offset; };
  std::vector<Level> levels;
  uint64_t staging_size = 0;
  for (uint32_t mip = 0, width = data.width, height = data.height; mip < mip_levels; ++mip) {
    const uint32_t row_bytes = AlignUp(width * 4, kUploadRowAlignment);
    const uint64_t offset = AlignUp(uint32_t(staging_size), 512);
    levels.push_back({width, height, row_bytes / 4, offset});
    staging_size = offset + uint64_t(row_bytes) * height;
    width = std::max(width >> 1, 1u);
    height = std::max(height >> 1, 1u);
  }

  std::unique_ptr<RenderTexture> created;
  if (existing == nullptr) {
    created = device->createTexture(RenderTextureDesc::Texture2D(
        data.width, data.height, mip_levels, RenderFormat::R8G8B8A8_UNORM));
    if (!created)
      return nullptr;
    existing = created.get();
  }
  auto staging = device->createBuffer(RenderBufferDesc::UploadBuffer(staging_size));
  auto* mapped = staging ? static_cast<uint8_t*>(staging->map()) : nullptr;
  if (mapped == nullptr)
    return nullptr;

  // DownsampleBGRA only needs alpha to be the fourth channel.
  std::vector<uint8_t> image = data.pixels, smaller;
  for (uint32_t mip = 0; mip < mip_levels; ++mip) {
    const Level& level = levels[mip];
    if (mip != 0) {
      DownsampleBGRA(image, levels[mip - 1].width, levels[mip - 1].height, smaller);
      image.swap(smaller);
    }
    for (uint32_t y = 0; y < level.height; ++y)
      std::memcpy(mapped + level.offset + size_t(y) * level.row_texels * 4,
                  image.data() + size_t(y) * level.width * 4, size_t(level.width) * 4);
  }
  staging->unmap();

  RenderCommandList* upload = UploadCommands(queue);
  if (upload == nullptr)
    return nullptr;
  upload->barriers(RenderBarrierStage::COPY,
                   RenderTextureBarrier(existing, RenderTextureLayout::COPY_DEST));
  for (uint32_t mip = 0; mip < mip_levels; ++mip) {
    const Level& level = levels[mip];
    upload->copyTextureRegion(
        RenderTextureCopyLocation::Subresource(existing, mip),
        RenderTextureCopyLocation::PlacedFootprint(staging.get(), RenderFormat::R8G8B8A8_UNORM,
                                                   level.width, level.height, 1,
                                                   level.row_texels, level.offset));
  }
  upload->barriers(RenderBarrierStage::GRAPHICS,
                   RenderTextureBarrier(existing, RenderTextureLayout::SHADER_READ));
  EndUpload(std::move(staging), staging_size);
  if (bytes_out != nullptr)
    *bytes_out = staging_size;
  return created;
}

}  // namespace

// The source pointer for an entry the mirror already holds, resolving the
// aperture at most once every kApertureRevalidateFrames. See the fields on
// MirroredTexture for why this is cached at all.
const uint8_t* EntrySourcePointer(TextureSourceRange& source, uint8_t* memory_base) {
  const bool unresolved = source.pointer == nullptr || source.pointer_frame == ~0ull;
  bool stale = unresolved || g_frame - source.pointer_frame >= kApertureRevalidateFrames;
  if (stale && !unresolved) {
    if (g_revalidation_frame != g_frame) {
      g_revalidation_frame = g_frame;
      g_revalidations = 0;
    }
    stale = g_revalidations++ < kMaxApertureRevalidationsPerFrame;
  }
  if (stale) {
    ++g_aperture_walks;
    source.pointer =
        GuestPhysicalPointer(memory_base, source.raw_address, source.bytes, &source.readable);
    source.pointer_frame = g_frame;
  } else {
    ++g_aperture_reuses;
  }
  return source.readable ? source.pointer : nullptr;
}

// Makes the next read walk the apertures again, for a source that may have
// been freed since its pointer was chosen.
void ForgetSourcePointers(MirroredTexture* entry) {
  for (TextureSourceRange& source : entry->sources)
    source.pointer_frame = ~0ull;
}

bool SourcesReadable(MirroredTexture* entry, uint8_t* memory_base) {
  for (TextureSourceRange& source : entry->sources)
    if (EntrySourcePointer(source, memory_base) == nullptr)
      return false;
  return true;
}

uint64_t HashSources(MirroredTexture* entry, uint8_t* memory_base) {
  uint64_t combined = 1469598103934665603ull;
  for (size_t i = 0; i < entry->sources.size(); ++i) {
    TextureSourceRange& source = entry->sources[i];
    const uint8_t* pointer = EntrySourcePointer(source, memory_base);
    const uint64_t hash = pointer != nullptr ? HashSource(pointer, source.bytes) : 0;
    combined ^= hash + 0x9E3779B97F4A7C15ull + (combined << 6) + (combined >> 2);
    if (i != 0)
      ++g_mip_ranges_hashed;
  }
  return combined;
}

// Arms the watch and hashes the source before an upload reads it. A write that
// lands during the upload then fires the watch and leaves the hash behind it;
// hashing after the upload recorded those bytes as uploaded and kept the old
// image until the guest wrote the texture again. False when the source is not
// readable yet and nothing was armed.
bool BaselineSources(MirroredTexture* entry, uint8_t* memory_base, const TextureFetch& fetch,
                     uint64_t& hash) {
  // The decode would run it anyway, and its writes belong in the baseline.
  ReadbackFillForRead(fetch);
  auto lock = rex::thread::global_critical_region::AcquireDirect();
  if (entry->watch_dirty.exchange(false, std::memory_order_relaxed))
    ForgetSourcePointers(entry);
  if (!SourcesReadable(entry, memory_base))
    return false;
  ArmTextureWatch(entry);
  hash = HashSources(entry, memory_base);
  return true;
}

uint64_t g_missed_writes = 0;
constexpr uint64_t kMaxMissedWriteReports = 32;

namespace {

// Swap in a texture of a different extent or format. Draws hold raw pointers
// to the old one, so it is retired rather than destroyed.
void ReplaceEntryTexture(MirroredTexture* entry, std::unique_ptr<RenderTexture> texture,
                         uint64_t bytes) {
  if (entry->texture) {
    DrawForgetTextureBindingsFor(entry->texture.get());
    FrameRetireTexture(std::move(entry->texture));
  }
  g_texture_bytes -= std::min(g_texture_bytes, entry->bytes);
  entry->texture = std::move(texture);
  entry->bytes = bytes;
  g_texture_bytes += bytes;
}

// The mip worker: builds generated chains for textures uploaded with level 0
// alone, and hands them back to the guest thread, which swaps in the full
// texture. Entries are only ever touched on the guest thread; a job carries its
// entry's address purely as a key into g_mip_pending.
struct MipJob {
  uint64_t id = 0;
  uint32_t width = 0, height = 0;
  RenderFormat format = RenderFormat::UNKNOWN;
  MipChainSource source;
  std::vector<GeneratedLevel> levels;
};

std::mutex g_mip_mutex;
std::condition_variable g_mip_wake;
std::deque<MipJob> g_mip_queue;
std::vector<MipJob> g_mip_done;
std::thread g_mip_thread;
bool g_mip_stop = false;

// Guest thread only.
uint64_t g_mip_next_id = 1;
std::unordered_map<uint64_t, MirroredTexture*> g_mip_pending;

// Swapping a finished chain in costs a texture, a staging buffer and the copy.
constexpr double kMipApplyBudgetMs = 2.0;

void MipWorker() {
  for (;;) {
    MipJob job;
    {
      std::unique_lock<std::mutex> lock(g_mip_mutex);
      g_mip_wake.wait(lock, [] { return g_mip_stop || !g_mip_queue.empty(); });
      if (g_mip_stop)
        return;
      job = std::move(g_mip_queue.front());
      g_mip_queue.pop_front();
    }
    job.levels = BuildGeneratedLevels(std::move(job.source));
    std::lock_guard<std::mutex> lock(g_mip_mutex);
    g_mip_done.push_back(std::move(job));
  }
}

void QueueMipChain(MirroredTexture* entry, const TextureFetch& fetch, const FormatInfo& info,
                   MipChainSource source) {
  if (!g_mip_thread.joinable())
    g_mip_thread = std::thread(MipWorker);
  MipJob job;
  job.id = g_mip_next_id++;
  job.width = fetch.width;
  job.height = fetch.height;
  job.format = info.host;
  job.source = std::move(source);
  entry->single_level = true;
  entry->mip_job = job.id;
  g_mip_pending[job.id] = entry;
  {
    std::lock_guard<std::mutex> lock(g_mip_mutex);
    g_mip_queue.push_back(std::move(job));
  }
  g_mip_wake.notify_one();
}

void ForgetMipChain(MirroredTexture* entry) {
  if (entry->mip_job != 0)
    g_mip_pending.erase(entry->mip_job);
  entry->mip_job = 0;
}

// Swap finished chains in, within a small per frame budget. A job whose entry
// was refreshed or evicted since is dropped.
void ApplyMipChains() {
  std::vector<MipJob> done;
  {
    std::lock_guard<std::mutex> lock(g_mip_mutex);
    if (g_mip_done.empty())
      return;
    done.swap(g_mip_done);
  }
  const auto start = std::chrono::steady_clock::now();
  size_t used = 0;
  for (; used < done.size(); ++used) {
    if (used != 0 && std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - start)
                             .count() >= kMipApplyBudgetMs)
      break;
    MipJob& job = done[used];
    const auto found = g_mip_pending.find(job.id);
    if (found == g_mip_pending.end())
      continue;
    MirroredTexture* entry = found->second;
    g_mip_pending.erase(found);
    entry->mip_job = 0;
    HitchTimer hitch(g_hitch.upload_ns, g_hitch.uploads);
    std::unique_ptr<RenderTexture> created;
    uint64_t bytes = 0;
    if (!UploadLevels(job.levels, job.width, job.height, job.format, nullptr, created, bytes))
      continue;
    ReplaceEntryTexture(entry, std::move(created), bytes);
    entry->single_level = false;
    ++g_generated_mip_textures;
  }
  if (used < done.size()) {
    std::lock_guard<std::mutex> lock(g_mip_mutex);
    g_mip_done.insert(g_mip_done.end(), std::make_move_iterator(done.begin() + used),
                      std::make_move_iterator(done.end()));
  }
}

void StopMipWorker() {
  {
    std::lock_guard<std::mutex> lock(g_mip_mutex);
    g_mip_stop = true;
    g_mip_queue.clear();
  }
  g_mip_wake.notify_one();
  if (g_mip_thread.joinable())
    g_mip_thread.join();
  g_mip_done.clear();
  g_mip_pending.clear();
  g_mip_stop = false;
}

// Bring `entry`'s host texture up to what guest memory holds now: a mod's image
// when one matches level 0's hash, else the decode. False when neither could
// be produced and the entry has nothing to show.
bool FillTexture(MirroredTexture* entry, uint8_t* memory_base, const TextureFetch& fetch,
                 const FormatInfo& info) {
  // Whatever this fills supersedes a chain still being built for the old bytes.
  ForgetMipChain(entry);
  TextureReplacement* replacement =
      ReplaceableFormat(fetch.format) ? ActiveReplacement() : nullptr;
  uint64_t hash = 0;
  const TextureReplacementData* image = nullptr;
  if (replacement != nullptr) {
    TextureSourceRange& level0 = entry->sources.front();
    auto lock = rex::thread::global_critical_region::AcquireDirect();
    const uint8_t* source = EntrySourcePointer(level0, memory_base);
    if (source != nullptr && GuestRangeReadable(source, level0.bytes))
      hash = TextureReplacement::HashGuestData(source, level0.bytes);
    lock.unlock();
    if (hash != 0)
      image = replacement->FindReplacement(hash);
    if (image != nullptr && (image->width == 0 || image->height == 0 ||
                             image->width > kMaxReplacementExtent ||
                             image->height > kMaxReplacementExtent ||
                             image->pixels.size() < size_t(image->width) * image->height * 4))
      image = nullptr;
  }

  if (image != nullptr) {
    if (entry->texture && entry->replaced && entry->replacement_hash == hash)
      return true;
    const bool fits = entry->texture && entry->replaced && entry->replaced_width == image->width &&
                      entry->replaced_height == image->height;
    uint64_t bytes = entry->bytes;
    auto created = UploadReplacement(*image, fits ? entry->texture.get() : nullptr, &bytes);
    if (fits || created) {
      if (created)
        ReplaceEntryTexture(entry, std::move(created), bytes);
      entry->replaced = true;
      entry->single_level = false;
      entry->replaced_width = image->width;
      entry->replaced_height = image->height;
      entry->replacement_hash = hash;
      ++g_replaced;
      if (g_replaced <= 32)
        REXLOG_INFO("native_renderer: replaced {}x{} fmt {} texture {:016x} with a {}x{} image",
                    fetch.width, fetch.height, fetch.format, hash, image->width, image->height);
      return true;
    }
  }

  // The decode can only refresh in place a texture it made itself, and with
  // every level it is going to write.
  RenderTexture* existing =
      entry->replaced || entry->single_level ? nullptr : entry->texture.get();
  uint64_t bytes = 0;
  MipChainSource deferred;
  g_defer_mip_chain = entry->texture ? nullptr : &deferred;
  g_deferred_mip_chain = false;
  auto created = DecodeAndUpload(memory_base, fetch, info, existing, &bytes);
  g_defer_mip_chain = nullptr;
  if (created) {
    ReplaceEntryTexture(entry, std::move(created), bytes);
    entry->replaced = false;
    entry->single_level = false;
    if (g_deferred_mip_chain)
      QueueMipChain(entry, fetch, info, std::move(deferred));
  } else if (existing == nullptr) {
    return false;
  }
  entry->replacement_hash = hash;
  if (replacement != nullptr && hash != 0 && REXCVAR_GET(texture_dump_enabled) &&
      entry->dumps < kMaxDumpsPerTexture) {
    ++entry->dumps;
    DumpTexture(replacement, hash, memory_base, fetch, info);
  }
  return true;
}

}  // namespace

void* TextureMirrorLookup(uint8_t* memory_base, const TextureFetch& fetch) {
  if (memory_base == nullptr || fetch.base_address == 0)
    return nullptr;

  // A resolve destination first: the frame layer already owns the image, and
  // the guest memory behind that address holds nothing the host wrote.
  if (void* resolved =
          FrameResolveTextureByAddress(fetch.base_address, fetch.width, fetch.height,
                                       fetch.format)) {
    ++g_resolve_hits;
    return resolved;
  }

  if (fetch.width > kMaxTextureExtent || fetch.height > kMaxTextureExtent) {
    CountRefusal(g_refused_extent);
    return nullptr;
  }

  FormatInfo info;
  if (!MapTextureFormat(fetch.format, info)) {
    ++g_refused_format;
    if (fetch.format < 64 && !g_format_reported[fetch.format]) {
      g_format_reported[fetch.format] = true;
      REXLOG_DEBUG("native_renderer: texture mirror has no host format for guest format {}",
                  fetch.format);
    }
    return nullptr;
  }

  // Expanded texels depend on the fetch mapping even when the guest bytes match.
  const TextureCacheKey key{
      TextureKey(fetch.base_address, fetch.format, fetch.width, fetch.height),
      TextureInterpretation(fetch)};
  const auto found = g_texture_index.find(key);
  if (found != g_texture_index.end()) {
    MirroredTexture* candidate = found->second;
    ++g_decode_hits;
    candidate->bound_frame = g_frame;

    // A failed decode is remembered but is not final. The usual reason is that
    // the source was not readable yet: the game streams a texture into a buffer
    // some frames before it first samples it, so the first bind of an asset can
    // lose a race the second would win. Caching the failure permanently would
    // leave the texture white for the run (the two intro logos).
    //
    // Retried on every bind rather than on a timer: the readability walk is a
    // couple of VirtualQuery calls and is cheaper than the content hash the
    // success path pays. The refusal counters are frozen for the retry so they
    // count distinct textures, not binds.
    if (!candidate->texture) {
      ++g_retries;
      uint64_t hash = 0;
      const bool baseline = BaselineSources(candidate, memory_base, fetch, hash);
      g_count_refusals = false;
      const bool filled = FillTexture(candidate, memory_base, fetch, info);
      g_count_refusals = true;
      if (!filled)
        return nullptr;
      ++g_recovered;
      candidate->hashed_frame = g_frame;
      // Without a baseline the entry is unarmed, so the next bind hashes it and
      // a zero refreshes it.
      candidate->content_hash = baseline ? hash : 0;
      return candidate->texture.get();
    }

    // Has the guest replaced what is at this address? The game reuses a buffer
    // rather than allocating a new one, so the address, format and extent match
    // while the contents do not (a cutscene's texture over a menu background).
    // It also catches the font atlas being filled a glyph at a time, which is why
    // the hash has to be complete rather than sampled.
    //
    // Two ways in. A watch notification is precise and arrives between the
    // write and the next bind, which a per frame hash cannot do; the hash is the
    // periodic safety net behind it. See TextureWatch.
    const bool dirty = candidate->watch_dirty.load(std::memory_order_relaxed);
    const bool armed = candidate->watch_armed.load(std::memory_order_relaxed);
    const uint64_t since_hash = g_frame - candidate->hashed_frame;
    const bool due = armed ? since_hash >= kWatchRevalidateFrames : since_hash != 0;
    if (dirty || due) {
      // Before the hash rather than before the decode the hash may trigger: the
      // hash is what decides whether the contents changed, so hashing memory the
      // readback has not filled in yet would conclude that a render target that
      // changes every frame never changes at all.
      ReadbackFillForRead(fetch);
      uint64_t hash = 0;
      {
        // A guest free takes this lock before it revokes the pages, so the
        // readability check stays true for as long as the hash reads.
        auto lock = rex::thread::global_critical_region::AcquireDirect();
        // A free or decommit also arrives as a watch notification, and an
        // unarmed source gets none, so neither can trust a cached pointer.
        if (candidate->watch_dirty.exchange(false, std::memory_order_relaxed) || !armed)
          ForgetSourcePointers(candidate);
        if (!SourcesReadable(candidate, memory_base)) {
          // Keeps the last upload and checks again on the next bind, until the
          // guest commits the pages again or stops binding the address.
          candidate->watch_dirty.store(true, std::memory_order_relaxed);
          return candidate->texture.get();
        }
        candidate->hashed_frame = g_frame;
        // Re-armed before the source is read rather than after it, so a write
        // that lands while the hash is running sets the flag again instead of
        // being swallowed by the hash that missed it.
        ArmTextureWatch(candidate);
        hash = HashSources(candidate, memory_base);
      }
      if (hash != candidate->content_hash) {
        // The periodic hash caught a change no notification reported, so the
        // watch is missing writes and this texture was stale until now.
        if (armed && !dirty && ++g_missed_writes <= kMaxMissedWriteReports)
          REXLOG_WARN(
              "native_renderer: texture 0x{:08X} {}x{} fmt {} changed without a write "
              "notification ({} frame(s) since its last hash)",
              candidate->address, candidate->width, candidate->height, candidate->format,
              since_hash);
        ++g_refreshed;
        if (candidate->sources.size() > 1)
          ++g_mip_ranges_refreshed;
        FillTexture(candidate, memory_base, fetch, info);
        candidate->content_hash = hash;
      }
    }
    return candidate->texture.get();
  }

  auto entry = std::make_unique<MirroredTexture>();
  entry->bound_frame = g_frame;
  entry->address = fetch.base_address;
  entry->format = fetch.format;
  entry->width = fetch.width;
  entry->height = fetch.height;
  entry->key_layout = key.layout;
  entry->key_interpretation = key.interpretation;
  entry->sources = TextureSourceRanges(fetch, info);
  uint64_t hash = 0;
  const bool baseline = BaselineSources(entry.get(), memory_base, fetch, hash);
  FillTexture(entry.get(), memory_base, fetch, info);
  if (entry->texture) {
    entry->hashed_frame = g_frame;
    entry->content_hash = baseline ? hash : 0;
  }

  RenderTexture* result = entry->texture.get();
  g_texture_index.emplace(key, entry.get());
  g_textures.push_back(std::move(entry));
  return result;
}

void LogTextureMirrorSummary() {
  REXLOG_DEBUG(
      "native_renderer: textures decoded={} (generated mips {}) cached={} holding={} MiB evicted={} (budget {}) "
      "refreshed={} hashed={} MiB | binds resolve={} cache={} | "
      "refused format={} extent={} unmapped={} upload={} | retries={} recovered={} | "
      "replaced={} dumped={}",
      g_decoded, g_generated_mip_textures, g_textures.size(), g_texture_bytes / (1024 * 1024), g_textures_evicted,
      g_textures_evicted_budget, g_refreshed, g_hash_bytes / (1024 * 1024), g_resolve_hits,
      g_decode_hits, g_refused_format, g_refused_extent, g_refused_unmapped, g_refused_upload,
      g_retries, g_recovered, g_replaced, g_dumped);

  REXLOG_DEBUG("native_renderer:   aperture walks={} reused={}", g_aperture_walks,
              g_aperture_reuses);

  size_t armed = 0;
  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    armed = g_watches.size();
  }
  REXLOG_DEBUG("native_renderer:   write watches armed={} live={} notifications={} missed={}",
              g_watch_arms, armed, g_watch_hits, g_missed_writes);
  REXLOG_DEBUG("native_renderer:   mip ranges hashed={} watched={} dirtied={} refreshed={}",
              g_mip_ranges_hashed, g_mip_ranges_watched, g_mip_ranges_dirtied,
              g_mip_ranges_refreshed);
}

uint32_t TextureMirrorRebaselineSources(uint32_t address, uint64_t bytes,
                                       uint32_t expected_address, uint8_t* memory_base) {
  if (bytes == 0 || memory_base == nullptr)
    return 0;
  const uint64_t end = uint64_t(address) + bytes;
  uint32_t count = 0;
  for (const std::unique_ptr<MirroredTexture>& entry : g_textures) {
    if (entry == nullptr || entry->sources.empty() || !entry->texture)
      continue;
    bool overlaps = false;
    uint64_t source_bytes = 0;
    for (const TextureSourceRange& source : entry->sources) {
      source_bytes += source.bytes;
      const uint64_t source_end = uint64_t(source.address) + source.bytes;
      overlaps |= source_end > address && source.address < end;
    }
    if (!overlaps)
      continue;
    // The destination's own image is not a conflict with itself: the guest binds
    // a resolved thumbnail as a texture, which is the whole reason a resolve
    // destination is reachable from here at all. Matched on the base address
    // alone, because a bind whose extent also agrees is served by
    // FrameResolveTextureByAddress and never reaches this cache.
    if (entry->address == expected_address)
      continue;

    ++count;
    if (g_rebaselines_reported < kMaxRebaselineReports) {
      ++g_rebaselines_reported;
      REXLOG_DEBUG(
          "native_renderer: readback re-baselined cached texture 0x{:08X} {}x{} fmt {} ({} byte(s), "
          "last bound in frame {} of {}) under resolve destination 0x{:08X}",
          entry->address, entry->width, entry->height, entry->format, source_bytes,
          entry->bound_frame, g_frame, expected_address);
    }

    // Ours, so it says nothing about the guest having rewritten the texture.
    entry->watch_dirty.store(false, std::memory_order_relaxed);
    bool readable = true;
    for (TextureSourceRange& source : entry->sources) {
      source.pointer =
          GuestPhysicalPointer(memory_base, source.raw_address, source.bytes, &source.readable);
      source.pointer_frame = g_frame;
      readable &= source.readable;
    }
    if (readable) {
      entry->content_hash = HashSources(entry.get(), memory_base);
      entry->hashed_frame = g_frame;
    }
    // The fill's own writes tripped the watch, which disarms it. Re-armed here
    // against the new baseline, so a genuine guest write still refreshes.
    ArmTextureWatch(entry.get());
  }
  return count;
}

// Eviction.
//
// The cache is keyed by guest layout, so it does not grow within an area but
// across them, and over a long session it holds every texture the run has
// bound: host and device memory nothing will read again.
//
// Two rules, because entry count and memory are different questions.
//
// Age: an entry nothing has bound for a while belongs to an area the game has
// left, and dropping it costs a decode if it comes back. The floor leaves the
// ordinary case untouched, since a cache that has not grown past the ~390
// working set has nothing worth reclaiming.
//
// Budget: this bounds memory, and it is in bytes because entry count says
// nothing about footprint when a 32x32 icon and a 2048x2048 background are one
// entry each. Over budget, the least recently bound go until it fits, so the
// mirror tracks the size of the scene rather than of the session.
constexpr size_t kEvictFloor = 1024;
constexpr uint64_t kEvictAfterFrames = 1800;

// Never evicted, whatever the budget says: re-decoding costs a synchronous
// upload and fence wait, so shedding the frames the game is actually drawing
// would trade memory for a stall every frame.
constexpr uint64_t kEvictKeepFrames = 120;

static void DropTextureWatches(MirroredTexture* entry) {
  std::lock_guard<std::mutex> lock(g_watch_mutex);
  for (size_t i = 0; i < g_watches.size();) {
    if (g_watches[i].entry != entry) {
      ++i;
      continue;
    }
    g_watches[i] = g_watches.back();
    g_watches.pop_back();
  }
  // The pages stay protected. An unmatched fault costs one notification that
  // finds nothing and unprotects the range it was given, which is cheaper than
  // taking the memory subsystem's lock here for a texture nobody is reading.
}

static void EvictTexture(size_t index) {
  std::unique_ptr<MirroredTexture>& entry = g_textures[index];
  // First: these hold a raw pointer to the entry and are reached from a guest
  // thread taking a write fault, not from here.
  DropTextureWatches(entry.get());
  ForgetMipChain(entry.get());
  if (entry->texture) {
    // The draw path caches descriptor sets on raw texture pointers, and a later
    // allocation landing on this one's address would compare equal.
    DrawForgetTextureBindingsFor(entry->texture.get());
    FrameRetireTexture(std::move(entry->texture));
  }
  g_texture_index.erase(TextureCacheKey{entry->key_layout, entry->key_interpretation});
  g_texture_bytes -= std::min(g_texture_bytes, entry->bytes);
  ++g_textures_evicted;
  // Order carries no meaning here, and the index names the entry rather than its
  // position, so the cheap erase is also the safe one.
  if (index + 1 != g_textures.size())
    g_textures[index] = std::move(g_textures.back());
  g_textures.pop_back();
}

static void EvictStaleTextures() {
  if (g_textures.empty())
    return;

  const int32_t budget_mb = REXCVAR_GET(native_texture_budget_mb);
  const uint64_t budget = budget_mb > 0 ? uint64_t(budget_mb) << 20 : 0;
  const bool over_budget = budget != 0 && g_texture_bytes > budget;
  if (g_textures.size() <= kEvictFloor && !over_budget)
    return;

  // Oldest bind first, so the budget sheds what the game is least likely to ask
  // for again. Decided in full before anything is dropped, because EvictTexture
  // reorders the cache under an index.
  std::vector<uint32_t> order(g_textures.size());
  std::iota(order.begin(), order.end(), 0u);
  std::sort(order.begin(), order.end(), [](uint32_t a, uint32_t b) {
    return g_textures[a]->bound_frame < g_textures[b]->bound_frame;
  });

  std::vector<bool> drop(g_textures.size(), false);
  uint64_t live = g_texture_bytes;
  const bool floor_reached = g_textures.size() > kEvictFloor;
  for (const uint32_t index : order) {
    const MirroredTexture* entry = g_textures[index].get();
    if (entry == nullptr)
      continue;
    const uint64_t age = g_frame - entry->bound_frame;
    if (age < kEvictKeepFrames)
      break;  // Sorted by age, so nothing after this is older either.
    const bool stale = floor_reached && age >= kEvictAfterFrames;
    if (!stale) {
      if (budget == 0 || live <= budget)
        break;
      ++g_textures_evicted_budget;
    }
    drop[index] = true;
    live -= std::min(live, entry->bytes);
  }

  // Back to front: EvictTexture fills the hole from the end, which only ever
  // moves an entry this pass has already been past.
  for (size_t i = g_textures.size(); i-- > 0;) {
    if (drop[i])
      EvictTexture(i);
  }
}

void TextureMirrorBeginFrame() {
  ++g_frame;
  // Before the frame's first bind, so nothing evicted here is a texture a draw
  // in this frame has already been handed.
  EvictStaleTextures();
  ApplyMipChains();
  g_texture_generated_mips.store(NativeRenderGeneratedMips(), std::memory_order_relaxed);
}

void ShutdownTextureMirror() {
  // The watch records point at entries about to be destroyed, and the heap can
  // still call back until the registration is dropped.
  if (g_watch_handle != nullptr) {
    if (rex::memory::Memory* memory = rex::system::kernel_memory())
      memory->UnregisterPhysicalMemoryInvalidationCallback(g_watch_handle);
    g_watch_handle = nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    g_watches.clear();
  }
  StopMipWorker();
  g_texture_index.clear();
  g_textures.clear();
  g_replacement.reset();
  g_replacement_initialized = false;
  // Dropped rather than flushed: the queue is already idle and the device is
  // going away, so a batch left open has nothing left to copy into.
  g_upload_batch = UploadBatch{};
  g_upload_in_flight.clear();
}

}  // namespace eternalsonata
