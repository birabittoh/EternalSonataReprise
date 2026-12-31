// eternalsonata - Save state: observing the game's save flow, for mods.
//
// Everything here was derived from the retail xex. The short version:
//
//   * The pause menu's Save entry is gated on byte_8243C360, "the party is
//     standing at a save point". Nothing in default.xex writes it; the field
//     scripts do. sub_821E51B0 latches it into byte_8243FBFB when the menu
//     opens, and sub_82236678 (the menu build) is the only consumer: with the
//     flag clear it clamps the menu's selectable-entry count to nine and greys
//     the entry past that, which is Save, the menu's last one.
//     EternalSonataCanSave reports that gate and
//     EternalSonataSetSaveAlwaysAllowed forces it.
//
//   * sub_82241190(ctrl, slot) is the save. It gathers every live global the
//     save holds into the save controller's buffers, registers them with
//     sub_8223DB40, and hands the lot to sub_8223DF80, which spawns a content
//     worker thread running sub_8223DC58. It returns 0 if the job could not be
//     started at all. `slot` is 0..9 and is the NN of the "savecontentNN"
//     container the write lands in.
//
//   * sub_8223DC58 is that worker. It writes every registered buffer through
//     XamContentCreateEx and returns 1 on success, 0 on failure (also left in
//     dword_824409E8 as 1 or 2). It is generic - loads and other content jobs
//     run through it too - so a completion is only attributed to a save when
//     this file knows a save is outstanding.
//
//   * The displayed play clock comes from the u32 at 0x82565780. It advances
//     at 300 ticks per second. sub_8220F3E0 caps it at 107999700 ticks, divides
//     by 300, and sub_8220F340 formats the result as HH:MM:SS.
//
// So the three events are: sub_82241190 entry (started), its own zero return
// (failed, nothing was written), and the worker's result (completed/failed).
//
// Threading. The two hooks run on different guest threads - the save starts on
// whichever thread drove the menu and finishes on the spawned worker - so the
// small amount of state here is under a mutex, and the events are published
// from those threads rather than marshalled onto the frame tick. That is
// documented in eternalsonata_save_api.h; subscribers have to be thread-safe.

#include "generated/eternalsonata_init.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#include <SDL3/SDL.h>

#include <rex/filesystem.h>
#include <rex/hook.h>
#include <rex/memory/utils.h>
#include <rex/runtime.h>
#include <rex/string/utf8.h>
#include <rex/system/kernel_state.h>
#include <rex/system/mod_plugin.h>
#include <rex/system/mod_registry.h>
#include <rex/system/xam/content_manager.h>

#include "eternalsonata_save_api.h"
#include "save_record.h"
#include "save_system.h"
#include "eternalsonata_asset_container.h"
#include "settings.h"
#include "cloud_saves.h"

namespace eternalsonata {
namespace {

// ---------------------------------------------------------------------------
// Guest addresses
// ---------------------------------------------------------------------------

// "The party is standing at a save point." Written by the field scripts, read
// by sub_821E51B0 when the pause menu opens.
constexpr uint32_t kAtSavePointAddr = 0x8243C360u;
// The pause menu's own copy of it, latched on open. Read here as well as the
// source flag because a mod (save_anywhere) may be forcing only one of them,
// and either one being set means the menu offers Save.
constexpr uint32_t kMenuSaveEnabledAddr = 0x8243FBFBu;

// u32 play clock in 300 Hz ticks. sub_8220F3E0 divides this by 300 before
// sub_8220F340 formats HH:MM:SS, clamping at 99:59:59 first.
constexpr uint32_t kPlayTimeTicksAddr = 0x82565780u;
constexpr uint32_t kPlayTimeTicksPerSecond = 300u;
constexpr uint32_t kPlayTimeMaxSeconds = ETERNALSONATA_PLAY_TIME_MAX_SECONDS;

// Symbol 545: save location id written into the slot header by sub_82241190
// (zeroed by the guest when kAtSavePointAddr is 0).
constexpr uint32_t kSaveLocationAddr = 0x8243C364u;
// Guest BTX table for save_locations (ids 0..78 on 360, 0..86 on PS3).
constexpr uint32_t kSaveLocationsBlockAddr = 0x822F43F8u;
// Host-reserved location ids 240..249 (one per save slot) for saves made away
// from a save point in areas not present in the game's save_locations table.
constexpr uint32_t kCustomLocationIdBase = 240u;
constexpr uint32_t kCustomLocationCapacity = 128u;
constexpr size_t kCustomLocationMaxBytes = 95u;

// The game's own save-slot count; sub_82241190 and sub_822404E8 both refuse a
// slot above 9.
constexpr int kSlotCount = ETERNALSONATA_SAVE_SLOT_COUNT;

// Container naming. The game writes one content package per slot, named after
// the slot number, which is how a container on disk maps back to a slot.
constexpr std::string_view kContainerPrefix = "savecontent";

// XContentType::kSavedGame is 1, and the content manager files a type under a
// directory named after that value in hex.
constexpr std::string_view kSavedGameTypeDir = "00000001";

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

std::mutex g_mutex;
rex::Runtime* g_runtime = nullptr;

// Set by EternalSonataSetSaveAlwaysAllowed. Read from the pause-menu-build
// hook on a guest thread, hence the atomic.
std::atomic<bool> g_force_save_allowed{false};

// Guarded by g_mutex.
bool g_save_running = false;
int g_save_slot = -1;       // slot of the save in flight, or of the last one
int g_last_slot = -1;       // slot of the last save this run
int g_state = ETERNALSONATA_SAVE_STATE_NONE;
// Pending custom location label requested by a mod for the next save.
std::string g_pending_location_name;
// Label captured for the save currently in flight (empty if none).
std::string g_inflight_location_name;
// Per-slot guest string buffers for CustomSaveLocationTextFor (ids 240..249).
std::array<uint32_t, kSlotCount> g_custom_loc_guest_addr{};
std::array<bool, kSlotCount> g_custom_loc_loaded{};
std::array<std::string, kSlotCount> g_custom_loc_text{};
std::array<uint32_t, kSlotCount> g_custom_loc_lang{};

rex::memory::Memory* Mem() {
  return g_runtime ? g_runtime->memory() : nullptr;
}

uint8_t ReadGuestByte(uint32_t address) {
  auto* memory = Mem();
  if (!memory) {
    return 0;
  }
  const auto* host = memory->TranslateVirtual<const uint8_t*>(address);
  return host ? *host : 0;
}

uint32_t ReadGuestU32(uint32_t address) {
  auto* memory = Mem();
  if (!memory) {
    return 0;
  }
  const auto* host = memory->TranslateVirtual<const uint8_t*>(address);
  return host ? rex::memory::load_and_swap<uint32_t>(host) : 0;
}

void WriteGuestByte(uint32_t address, uint8_t value) {
  auto* memory = Mem();
  if (!memory) {
    return;
  }
  auto* host = memory->TranslateVirtual<uint8_t*>(address);
  if (host) {
    *host = value;
  }
}

void WriteGuestU32(uint32_t address, uint32_t value) {
  auto* memory = Mem();
  if (!memory) {
    return;
  }
  auto* host = memory->TranslateVirtual<uint8_t*>(address);
  if (host) {
    rex::memory::store_and_swap<uint32_t>(host, value);
  }
}

void WriteGuestCString(uint32_t address, const std::string& text, uint32_t capacity) {
  auto* memory = Mem();
  if (!memory || !address || capacity == 0) {
    return;
  }
  auto* host = memory->TranslateVirtual<uint8_t*>(address);
  if (!host) {
    return;
  }
  const size_t n = std::min<size_t>(text.size(), capacity - 1);
  if (n > 0) {
    std::memcpy(host, text.data(), n);
  }
  host[n] = 0;
}

constexpr uint32_t kGuestLanguageIndexAddr = 0x8243D370u;
constexpr uint32_t kUnknownLanguageId = 0xFFFFFFFFu;

std::string SaveLocationSlug(std::string_view label) {
  std::string slug;
  slug.reserve(label.size());
  bool prev_sep = true;
  for (unsigned char ch : label) {
    if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) {
      slug.push_back(static_cast<char>((ch >= 'A' && ch <= 'Z') ? (ch - 'A' + 'a') : ch));
      prev_sep = false;
    } else if (!prev_sep) {
      slug.push_back('_');
      prev_sep = true;
    }
  }
  while (!slug.empty() && slug.back() == '_') {
    slug.pop_back();
  }
  return slug;
}

std::string ResolveGuestCustomLocation(std::string_view raw_label, uint32_t lang_id) {
  if (raw_label.empty()) {
    return {};
  }
  const std::string slug = SaveLocationSlug(raw_label);
  if (!slug.empty()) {
    if (const char* raw_loc = FindNativeString(lang_id, "save_location_raw." + slug);
        raw_loc && *raw_loc) {
      return std::string(raw_loc);
    }
    if (const char* localized = FindNativeString(lang_id, "save_location." + slug);
        localized && *localized) {
      static constexpr const char* kFourcc[7] = {"JPN ", "USA ", "GBR ", "FRA ",
                                                 "ITA ", "DEU ", "ESP "};
      const uint32_t guest_lang = ReadGuestU32(kGuestLanguageIndexAddr);
      const char* fourcc = kFourcc[guest_lang < 7u ? guest_lang : 1u];
      std::string encoded;
      std::string error;
      if (assets::TranscodeToGameEncoding(localized, fourcc, encoded, &error) &&
          !encoded.empty()) {
        return encoded;
      }
    }
  }
  return std::string(raw_label);
}

std::string SanitizeLocationLabel(const char* raw) {
  if (!raw) {
    return {};
  }
  std::string out;
  for (const char* p = raw; *p; ++p) {
    if (*p == '\r') {
      continue;
    }
    if (*p == '\n') {
      if (!out.empty() && out.back() != ' ') {
        out += ": ";
      }
      continue;
    }
    out.push_back(*p);
  }
  while (!out.empty() && (out.front() == ' ' || out.front() == '\t')) {
    out.erase(out.begin());
  }
  while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) {
    out.pop_back();
  }
  return out;
}

std::string ReadSlotLocationFromDisk(int slot) {
  const std::filesystem::path dir = SaveContainerDirectory(slot);
  if (dir.empty()) {
    return {};
  }
  std::ifstream in(dir / "reprise.txt");
  if (!in) {
    return {};
  }
  constexpr std::string_view kPrefix = "save.location_name = ";
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.size() >= kPrefix.size() && line.compare(0, kPrefix.size(), kPrefix) == 0) {
      return line.substr(kPrefix.size());
    }
  }
  return {};
}

bool GuestReadable(uint32_t address) {
  auto* memory = Mem();
  if (!memory) {
    return false;
  }
  auto* heap = memory->LookupHeap(address);
  return heap && heap->QueryRangeAccess(address, address) != rex::memory::PageAccess::kNoAccess;
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

// Published on the shared mod registry bus rather than through a callback
// list of our own, so a mod subscribes by name with nothing linked. Called
// with g_mutex NOT held: a subscriber may call back into this file (e.g.
// EternalSonataGetSaveState from its handler), and Publish runs subscribers
// outside the registry's own lock too.
void PublishSaveEvent(const char* event_name, int slot, double reason) {
  rex::Runtime* runtime = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    runtime = g_runtime;
  }
  if (!runtime) {
    return;
  }
  auto* registry = runtime->mod_registry();
  if (!registry) {
    return;
  }
  rex::system::ModRegistry::EventPayload payload;
  payload.u64 = static_cast<uint64_t>(slot);
  payload.f64 = reason;
  registry->Publish(event_name, payload);
}

void OnSaveStarted(int slot) {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_save_running = true;
    g_save_slot = slot;
    g_last_slot = slot;
    g_state = ETERNALSONATA_SAVE_STATE_RUNNING;
    g_inflight_location_name.clear();
  }
  // Publish before capturing the host record so a mod's save.started handler
  // can set EternalSonataSetSaveLocation / EternalSonataSetSaveLocationName
  // before both CaptureSaveRecord() and sub_82241190 run.
  PublishSaveEvent(ETERNALSONATA_SAVE_EVENT_STARTED, slot, 0.0);
}

// `reason` is 0 for a success, or one of ETERNALSONATA_SAVE_FAIL_*. Returns
// without publishing anything if no save was outstanding, which is what makes
// the shared content worker's completions safe to hook: a load finishing while
// no save is in flight is not our event.
void OnSaveFinished(bool succeeded, double reason) {
  int slot = -1;
  std::string saved_label;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_save_running) {
      return;
    }
    g_save_running = false;
    slot = g_save_slot;
    g_state = succeeded ? ETERNALSONATA_SAVE_STATE_COMPLETED : ETERNALSONATA_SAVE_STATE_FAILED;
    saved_label = std::move(g_inflight_location_name);
    g_inflight_location_name.clear();
  }
  if (succeeded) {
    CommitSaveRecord(slot);
    if (slot >= 0 && slot < kSlotCount) {
      std::lock_guard<std::mutex> lock(g_mutex);
      g_custom_loc_text[static_cast<size_t>(slot)] = saved_label;
      g_custom_loc_loaded[static_cast<size_t>(slot)] = true;
      const uint32_t lang_id = UserLanguageId();
      g_custom_loc_lang[static_cast<size_t>(slot)] = lang_id;
      const uint32_t addr = g_custom_loc_guest_addr[static_cast<size_t>(slot)];
      if (addr) {
        WriteGuestCString(addr, ResolveGuestCustomLocation(saved_label, lang_id),
                          kCustomLocationCapacity);
      }
    }
  }
  PublishSaveEvent(
      succeeded ? ETERNALSONATA_SAVE_EVENT_COMPLETED : ETERNALSONATA_SAVE_EVENT_FAILED, slot,
      reason);
}

// ---------------------------------------------------------------------------
// Save containers on disk
// ---------------------------------------------------------------------------

rex::system::xam::ContentManager* ContentManager() {
  auto* kernel_state = rex::system::kernel_state();
  return kernel_state ? kernel_state->content_manager() : nullptr;
}

uint64_t CurrentXuid() {
  auto* kernel_state = rex::system::kernel_state();
  if (!kernel_state) {
    return 0;
  }
  auto* profile = kernel_state->user_profile();
  return profile ? profile->xuid() : 0;
}

// Where this profile's save containers live: the directory holding one
// savecontentNN/ per slot.
//
// The layout is <user data root>/<profile>/<title id>/00000001/<container>/,
// but what the <profile> level is named - the profile's display name, its xuid
// in hex - is the content manager's own business and is not exposed, so that
// one level is searched rather than reconstructed. The current profile's name
// and xuid are tried first so a machine with several profiles still resolves
// to the right one; the scan is only the fallback.
//
// Note that ContentManager::ResolveGameUserContentPath is a different tree,
// <root>/<title id>/profile/<user name>, and holds no save containers.
std::filesystem::path SaveContainerRoot() {
  auto* kernel_state = rex::system::kernel_state();
  if (!kernel_state || !g_runtime) {
    return {};
  }
  std::filesystem::path root = g_runtime->user_data_root();
  if (root.empty()) {
    return {};
  }
  std::error_code ec;
  root = std::filesystem::absolute(root, ec);
  if (ec) {
    return {};
  }

  char title[16];
  std::snprintf(title, sizeof(title), "%08X", kernel_state->title_id());
  const std::filesystem::path tail =
      std::filesystem::path(title) / std::filesystem::path(kSavedGameTypeDir);

  auto* profile = kernel_state->user_profile();
  if (profile) {
    const std::string name = profile->name();
    if (!name.empty() && std::filesystem::is_directory(root / name / tail, ec)) {
      return root / name / tail;
    }
    char xuid[24];
    std::snprintf(xuid, sizeof(xuid), "%016llX",
                  static_cast<unsigned long long>(profile->xuid()));
    if (std::filesystem::is_directory(root / xuid / tail, ec)) {
      return root / xuid / tail;
    }
  }

  // No profile level at all, in case a host files saves straight under the
  // root.
  if (std::filesystem::is_directory(root / tail, ec)) {
    return root / tail;
  }

  for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
    if (ec) {
      break;
    }
    if (!entry.is_directory(ec)) {
      continue;
    }
    std::filesystem::path candidate = entry.path() / tail;
    if (std::filesystem::is_directory(candidate, ec)) {
      return candidate;
    }
  }
  return {};
}

// "savecontent07" -> 7. -1 for anything that is not one of the game's own
// containers, so a stray directory is still listed but carries no slot.
int32_t SlotFromContainerName(std::string_view file_name) {
  if (file_name.size() != kContainerPrefix.size() + 2 ||
      file_name.compare(0, kContainerPrefix.size(), kContainerPrefix) != 0) {
    return -1;
  }
  const char tens = file_name[kContainerPrefix.size()];
  const char ones = file_name[kContainerPrefix.size() + 1];
  if (tens < '0' || tens > '9' || ones < '0' || ones > '9') {
    return -1;
  }
  const int32_t slot = (tens - '0') * 10 + (ones - '0');
  return slot < kSlotCount ? slot : -1;
}

// A file timestamp as seconds since the Unix epoch.
//
// file_time_type's own epoch is unspecified, and the standard conversion,
// std::chrono::clock_cast, is not available everywhere this builds: the NDK's
// libc++ does not ship it, and the SDK's rex::chrono::clock_cast has no
// conversion defined for the filesystem clock. Measuring the offset between
// the two clocks right now works on every toolchain. It is only as accurate as
// the gap between the two now() calls, which is far below the one-second
// resolution reported.
uint64_t ToUnixSeconds(std::filesystem::file_time_type file_time) {
  const auto file_now = std::filesystem::file_time_type::clock::now();
  const auto system_now = std::chrono::system_clock::now();
  const auto system_time =
      system_now +
      std::chrono::duration_cast<std::chrono::system_clock::duration>(file_time - file_now);
  const auto seconds =
      std::chrono::duration_cast<std::chrono::seconds>(system_time.time_since_epoch()).count();
  return seconds > 0 ? static_cast<uint64_t>(seconds) : 0;
}

// Total bytes and newest write time of every file in a container directory.
// Both are best effort: a container that cannot be walked reports zeros rather
// than failing the whole listing.
void MeasureContainer(const std::filesystem::path& dir, uint64_t* out_size,
                      uint64_t* out_modified) {
  *out_size = 0;
  *out_modified = 0;
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec)) {
    return;
  }
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (ec) {
      break;
    }
    if (!entry.is_regular_file(ec)) {
      continue;
    }
    const uintmax_t size = entry.file_size(ec);
    if (!ec) {
      *out_size += static_cast<uint64_t>(size);
    }
    const auto write_time = entry.last_write_time(ec);
    if (ec) {
      continue;
    }
    const uint64_t seconds = ToUnixSeconds(write_time);
    if (seconds > *out_modified) {
      *out_modified = seconds;
    }
  }
}

void CopyTruncated(char* dest, size_t dest_size, std::string_view source) {
  if (!dest || dest_size == 0) {
    return;
  }
  const size_t count = std::min(source.size(), dest_size - 1);
  std::memcpy(dest, source.data(), count);
  dest[count] = '\0';
}

// Every save container the current profile has, ordered by slot (unknown-slot
// containers last, in the order the content manager returned them).
std::vector<EternalSonataSaveSlot> CollectSaves() {
  std::vector<EternalSonataSaveSlot> saves;
  auto* content = ContentManager();
  if (!content) {
    return saves;
  }

  const uint64_t xuid = CurrentXuid();
  // The game selects the HDD (device 1) at boot, which is what its containers
  // are filed under; falling back to 0 covers a host that files them under
  // "any device" instead.
  auto listed = content->ListContent(1, xuid, rex::system::XContentType::kSavedGame);
  if (listed.empty()) {
    listed = content->ListContent(0, xuid, rex::system::XContentType::kSavedGame);
  }

  const std::filesystem::path dir = SaveContainerRoot();
  for (const auto& data : listed) {
    EternalSonataSaveSlot slot{};
    slot.struct_size = static_cast<uint32_t>(sizeof(EternalSonataSaveSlot));
    const std::string file_name = data.file_name();
    slot.slot = SlotFromContainerName(file_name);
    CopyTruncated(slot.file_name, sizeof(slot.file_name), file_name);
    CopyTruncated(slot.display_name, sizeof(slot.display_name),
                  rex::string::to_utf8(data.display_name()));
    if (!dir.empty()) {
      MeasureContainer(dir / file_name, &slot.size_bytes, &slot.modified_time);
    }
    saves.push_back(slot);
  }

  std::stable_sort(saves.begin(), saves.end(),
                   [](const EternalSonataSaveSlot& a, const EternalSonataSaveSlot& b) {
                     const int32_t lhs = a.slot < 0 ? kSlotCount : a.slot;
                     const int32_t rhs = b.slot < 0 ? kSlotCount : b.slot;
                     return lhs < rhs;
                   });
  return saves;
}

bool Bound() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_runtime != nullptr;
}

}  // namespace

// ---------------------------------------------------------------------------
// Internal interface
// ---------------------------------------------------------------------------

void BindSaveSystem(rex::Runtime* runtime) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_runtime = runtime;
  g_pending_location_name.clear();
  g_inflight_location_name.clear();
  g_custom_loc_guest_addr.fill(0);
  g_custom_loc_loaded.fill(false);
  g_custom_loc_lang.fill(kUnknownLanguageId);
  for (auto& text : g_custom_loc_text) {
    text.clear();
  }
}

void SaveLocationRecord(std::map<std::string, std::string>& record) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_inflight_location_name.empty()) {
    record["save.location_name"] = g_inflight_location_name;
  }
}

uint32_t CustomSaveLocationTextFor(uint32_t block, uint32_t sid) {
  if (block != kSaveLocationsBlockAddr || sid < kCustomLocationIdBase ||
      sid >= kCustomLocationIdBase + static_cast<uint32_t>(kSlotCount)) {
    return 0;
  }
  const int slot = static_cast<int>(sid - kCustomLocationIdBase);
  const size_t idx = static_cast<size_t>(slot);

  bool need_load = false;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_runtime) {
      return 0;
    }
    need_load = !g_custom_loc_loaded[idx];
  }
  std::string disk_label;
  if (need_load) {
    disk_label = ReadSlotLocationFromDisk(slot);
  }

  std::lock_guard<std::mutex> lock(g_mutex);
  auto* memory = Mem();
  if (!memory) {
    return 0;
  }
  if (!g_custom_loc_loaded[idx]) {
    g_custom_loc_text[idx] = std::move(disk_label);
    g_custom_loc_loaded[idx] = true;
  }
  bool need_write = false;
  if (!g_custom_loc_guest_addr[idx]) {
    const uint32_t addr = memory->SystemHeapAlloc(kCustomLocationCapacity, 0x20);
    if (!addr) {
      return 0;
    }
    g_custom_loc_guest_addr[idx] = addr;
    need_write = true;
  }
  const uint32_t lang_id = UserLanguageId();
  if (need_write || g_custom_loc_lang[idx] != lang_id) {
    const std::string text = ResolveGuestCustomLocation(g_custom_loc_text[idx], lang_id);
    WriteGuestCString(g_custom_loc_guest_addr[idx], text, kCustomLocationCapacity);
    g_custom_loc_lang[idx] = lang_id;
  }
  return g_custom_loc_guest_addr[idx];
}

std::filesystem::path SaveContainerDirectory(int slot) {
  const std::filesystem::path root = SaveContainerRoot();
  if (root.empty() || slot < 0 || slot >= kSlotCount) {
    return {};
  }
  char name[16];
  std::snprintf(name, sizeof(name), "%.*s%02d", static_cast<int>(kContainerPrefix.size()),
                kContainerPrefix.data(), slot);
  return root / name;
}

// ---------------------------------------------------------------------------
// Container thumbnail
//
// The game hands XamContentSetThumbnail a canned PNG out of AppKeep.bmd, so every
// container shows the same half transparent title strip. The save's real picture
// is the second block the job writes: a linear 320 wide image of 4 byte pixels,
// alpha first.

constexpr uint32_t kThumbWidth = 320;
constexpr uint32_t kThumbMaxHeight = 512;

struct SaveThumbnail {
  uint32_t height = 0;
  std::vector<uint8_t> rgba;
};

// `request` is the guest struct sub_8223DC58 receives: [1] job kind (3 is a
// load), [4] the canned thumbnail, [7]/[8] the block list of {pointer, size, ..}.
SaveThumbnail CaptureSaveThumbnail(uint32_t request) {
  SaveThumbnail out;
  auto* memory = Mem();
  if (!memory || !request || ReadGuestU32(request + 4) == 3 || !ReadGuestU32(request + 16) ||
      ReadGuestU32(request + 32) < 2) {
    return out;
  }
  const uint32_t blocks = ReadGuestU32(request + 28);
  const uint32_t pointer = ReadGuestU32(blocks + 16);
  const uint32_t size = ReadGuestU32(blocks + 20);
  const uint32_t height = size / (kThumbWidth * 4);
  if (!pointer || !height || height > kThumbMaxHeight || size != height * kThumbWidth * 4) {
    return out;
  }
  const auto* src = memory->TranslateVirtual<const uint8_t*>(pointer);
  if (!src) {
    return out;
  }
  out.height = height;
  out.rgba.resize(size);
  for (uint32_t i = 0; i < kThumbWidth * height; ++i) {
    out.rgba[i * 4 + 0] = src[i * 4 + 1];
    out.rgba[i * 4 + 1] = src[i * 4 + 2];
    out.rgba[i * 4 + 2] = src[i * 4 + 3];
    out.rgba[i * 4 + 3] = 255;
  }
  return out;
}

void WriteSaveThumbnail(int slot, SaveThumbnail& thumbnail) {
  const std::filesystem::path dir = SaveContainerDirectory(slot);
  if (dir.empty() || thumbnail.rgba.empty()) {
    return;
  }
  SDL_Surface* surface = SDL_CreateSurfaceFrom(static_cast<int>(kThumbWidth),
                                               static_cast<int>(thumbnail.height),
                                               SDL_PIXELFORMAT_RGBA32, thumbnail.rgba.data(),
                                               static_cast<int>(kThumbWidth * 4));
  if (!surface) {
    return;
  }
  SDL_SavePNG(surface, rex::path_to_utf8(dir / "__thumbnail.png").c_str());
  SDL_DestroySurface(surface);
}

}  // namespace eternalsonata

// ---------------------------------------------------------------------------
// Guest hooks
// ---------------------------------------------------------------------------

// sub_82241190(ctrl, slot) -> bool: gather the live game state and start the
// write. A zero return means the job never got off the ground, so nothing will
// reach the content worker and the failure has to be reported here.
REX_EXTERN(__imp__sub_82241190);
REX_HOOK_RAW(sub_82241190) {
  // The original clobbers r4, so take the slot before running it.
  const u32 slot = ctx.r4.u32;
  const bool forced_away =
      eternalsonata::g_force_save_allowed.load(std::memory_order_relaxed) &&
      eternalsonata::GuestReadable(eternalsonata::kAtSavePointAddr) &&
      eternalsonata::ReadGuestByte(eternalsonata::kAtSavePointAddr) == 0 &&
      eternalsonata::GuestReadable(eternalsonata::kSaveLocationAddr);
  // A loaded save brings its own location back, Game Clear or another slot's
  // reserved id included. Clear it, so only a save.started handler can set one.
  if (forced_away) {
    eternalsonata::WriteGuestU32(eternalsonata::kSaveLocationAddr, 0);
  }

  eternalsonata::OnSaveStarted(static_cast<int>(slot));

  // When saving away from a save point (with the gate forced), sub_82241190
  // would zero kSaveLocationAddr because kAtSavePointAddr is 0. If a mod set a
  // custom location label or a non-zero location id, temporarily assert
  // kAtSavePointAddr for this call so the slot header preserves it. Both go
  // back to 0 afterwards, as the original leaves them.
  bool location_forced = false;
  std::string pending_label;
  {
    std::lock_guard<std::mutex> lock(eternalsonata::g_mutex);
    pending_label = std::move(eternalsonata::g_pending_location_name);
    eternalsonata::g_pending_location_name.clear();
  }
  if (forced_away && eternalsonata::ReadGuestByte(eternalsonata::kAtSavePointAddr) == 0) {
    if (!pending_label.empty() && slot < static_cast<u32>(eternalsonata::kSlotCount)) {
      eternalsonata::WriteGuestU32(eternalsonata::kSaveLocationAddr,
                                   eternalsonata::kCustomLocationIdBase + slot);
      eternalsonata::WriteGuestByte(eternalsonata::kAtSavePointAddr, 1);
      location_forced = true;
      std::lock_guard<std::mutex> lock(eternalsonata::g_mutex);
      eternalsonata::g_inflight_location_name = std::move(pending_label);
    } else if (eternalsonata::ReadGuestU32(eternalsonata::kSaveLocationAddr) != 0) {
      eternalsonata::WriteGuestByte(eternalsonata::kAtSavePointAddr, 1);
      location_forced = true;
    }
  }

  eternalsonata::CaptureSaveRecord();
  __imp__sub_82241190(ctx, base);

  if (location_forced) {
    eternalsonata::WriteGuestByte(eternalsonata::kAtSavePointAddr, 0);
    eternalsonata::WriteGuestU32(eternalsonata::kSaveLocationAddr, 0);
  }

  if (!(ctx.r3.u32 & 0xFF)) {
    eternalsonata::OnSaveFinished(false,
                                  static_cast<double>(ETERNALSONATA_SAVE_FAIL_NOT_STARTED));
  }
}

// sub_82236678(root, page) -> void: the pause menu build, and the only thing
// that reads the save gate:
//
//     if (!byte_8243FBFB) {
//       sub_822004E0(root, 0, 9);                 // nine selectable entries
//       sub_82179160(&gfx, obj[132], -6710887);   // and the last one greyed
//     }
//
// The flags are rewritten by the field scripts on their own schedule, so this
// is the one place a forced gate can be set without racing them.
REX_EXTERN(__imp__sub_82236678);
REX_HOOK_RAW(sub_82236678) {
  if (eternalsonata::g_force_save_allowed.load(std::memory_order_relaxed)) {
    // The build reads only this menu-local latch. The source flag also drives
    // field interaction, so changing it makes every A press open Save.
    REX_STORE_U8(eternalsonata::kMenuSaveEnabledAddr, 1);
  }
  __imp__sub_82236678(ctx, base);
}

// sub_8223DC58(request) -> bool: the content worker body, on its own guest
// thread. Generic across content jobs; OnSaveFinished ignores it unless a save
// is actually outstanding.
REX_EXTERN(__imp__sub_8223DC58);
REX_HOOK_RAW(sub_8223DC58) {
  std::lock_guard<std::mutex> content(eternalsonata::SaveContentMutex());
  // The job's buffers may be freed once it returns, so copy the picture first.
  bool saving = false;
  int slot = -1;
  {
    std::lock_guard<std::mutex> lock(eternalsonata::g_mutex);
    saving = eternalsonata::g_save_running;
    slot = eternalsonata::g_save_slot;
  }
  eternalsonata::SaveThumbnail thumbnail;
  if (saving) {
    thumbnail = eternalsonata::CaptureSaveThumbnail(ctx.r3.u32);
  }

  __imp__sub_8223DC58(ctx, base);

  const bool succeeded = (ctx.r3.u32 & 0xFF) != 0;
  if (succeeded) {
    eternalsonata::WriteSaveThumbnail(slot, thumbnail);
  }
  eternalsonata::OnSaveFinished(
      succeeded, succeeded ? 0.0 : static_cast<double>(ETERNALSONATA_SAVE_FAIL_WRITE));
}

// ---------------------------------------------------------------------------
// Public C ABI (eternalsonata_save_api.h)
// ---------------------------------------------------------------------------

extern "C" REX_MOD_PLUGIN_EXPORT uint32_t EternalSonataSaveAbiVersion(void) {
  return ETERNALSONATA_SAVE_ABI_VERSION;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataCanSave(void) {
  using namespace eternalsonata;
  if (!Bound() || !GuestReadable(kAtSavePointAddr)) {
    return ETERNALSONATA_SAVE_ERR_UNAVAILABLE;
  }
  // With the gate forced the menu offers Save wherever the player is, whatever
  // the guest flags happen to read as between menus.
  if (g_force_save_allowed.load(std::memory_order_relaxed)) {
    return 1;
  }
  return (ReadGuestByte(kAtSavePointAddr) || ReadGuestByte(kMenuSaveEnabledAddr)) ? 1 : 0;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetSaveAlwaysAllowed(int enabled) {
  using namespace eternalsonata;
  if (!Bound()) {
    return ETERNALSONATA_SAVE_ERR_UNAVAILABLE;
  }
  g_force_save_allowed.store(enabled != 0, std::memory_order_relaxed);
  return ETERNALSONATA_SAVE_OK;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetPlayTime(void) {
  using namespace eternalsonata;
  if (!Bound() || !GuestReadable(kPlayTimeTicksAddr)) {
    return ETERNALSONATA_SAVE_ERR_UNAVAILABLE;
  }
  return static_cast<int>(
      std::min(ReadGuestU32(kPlayTimeTicksAddr) / kPlayTimeTicksPerSecond,
               kPlayTimeMaxSeconds));
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetPlayTime(int seconds) {
  using namespace eternalsonata;
  if (!Bound() || !GuestReadable(kPlayTimeTicksAddr)) {
    return ETERNALSONATA_SAVE_ERR_UNAVAILABLE;
  }
  const uint32_t clamped =
      static_cast<uint32_t>(std::clamp(seconds, 0, static_cast<int>(kPlayTimeMaxSeconds)));
  WriteGuestU32(kPlayTimeTicksAddr, clamped * kPlayTimeTicksPerSecond);
  return ETERNALSONATA_SAVE_OK;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataAddPlayTime(int seconds) {
  using namespace eternalsonata;
  if (!Bound() || !GuestReadable(kPlayTimeTicksAddr)) {
    return ETERNALSONATA_SAVE_ERR_UNAVAILABLE;
  }
  const int64_t current = ReadGuestU32(kPlayTimeTicksAddr) / kPlayTimeTicksPerSecond;
  const int result = static_cast<int>(
      std::clamp<int64_t>(current + seconds, 0, kPlayTimeMaxSeconds));
  WriteGuestU32(kPlayTimeTicksAddr,
                static_cast<uint32_t>(result) * kPlayTimeTicksPerSecond);
  return result;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataIsSaveAlwaysAllowed(void) {
  using namespace eternalsonata;
  return g_force_save_allowed.load(std::memory_order_relaxed) ? 1 : 0;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataIsSaveInProgress(void) {
  using namespace eternalsonata;
  if (!Bound()) {
    return ETERNALSONATA_SAVE_ERR_UNAVAILABLE;
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_save_running ? 1 : 0;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetSaveState(void) {
  using namespace eternalsonata;
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_state;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetLastSaveSlot(void) {
  using namespace eternalsonata;
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_last_slot;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetSaveSlotCount(void) {
  return ETERNALSONATA_SAVE_SLOT_COUNT;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataListSaves(EternalSonataSaveSlot* out, int max) {
  using namespace eternalsonata;
  if (max < 0 || (max > 0 && !out)) {
    return ETERNALSONATA_SAVE_ERR_INVALID_ARGUMENT;
  }
  if (!Bound() || !ContentManager()) {
    return ETERNALSONATA_SAVE_ERR_UNAVAILABLE;
  }

  std::vector<EternalSonataSaveSlot> saves;
  try {
    saves = CollectSaves();
  } catch (const std::exception&) {
    return ETERNALSONATA_SAVE_ERR_IO;
  }

  // Sizing call: how many there are, without writing anything.
  if (!out || max == 0) {
    return static_cast<int>(saves.size());
  }

  const int count = std::min(static_cast<int>(saves.size()), max);
  for (int i = 0; i < count; ++i) {
    out[i] = saves[static_cast<size_t>(i)];
  }
  return count;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetSaveDirectory(char* out, int max) {
  using namespace eternalsonata;
  if (!out || max <= 0) {
    return ETERNALSONATA_SAVE_ERR_INVALID_ARGUMENT;
  }
  if (!Bound() || !ContentManager()) {
    return ETERNALSONATA_SAVE_ERR_UNAVAILABLE;
  }

  const std::filesystem::path dir = SaveContainerRoot();
  if (dir.empty()) {
    return ETERNALSONATA_SAVE_ERR_IO;
  }
  const std::string utf8 = rex::path_to_utf8(dir);
  if (static_cast<int>(utf8.size()) + 1 > max) {
    return ETERNALSONATA_SAVE_ERR_INVALID_ARGUMENT;
  }
  std::memcpy(out, utf8.data(), utf8.size());
  out[utf8.size()] = '\0';
  return static_cast<int>(utf8.size());
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetSaveLocationName(const char* name) {
  using namespace eternalsonata;
  if (!Bound()) {
    return ETERNALSONATA_SAVE_ERR_UNAVAILABLE;
  }
  std::string sanitized = SanitizeLocationLabel(name);
  if (sanitized.size() > kCustomLocationMaxBytes) {
    return ETERNALSONATA_SAVE_ERR_INVALID_ARGUMENT;
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  g_pending_location_name = std::move(sanitized);
  return ETERNALSONATA_SAVE_OK;
}
