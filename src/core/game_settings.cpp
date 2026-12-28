// eternalsonata - The game's own Options settings: reading, writing and
// announcing them, plus the mod-facing API.
//
// Everything here was derived from the retail xex; docs/settings.md is the
// long form. The short version:
//
//   * sub_821E7090 resets every one of them in fifteen lines, which is what
//     shows the block is exactly 0x8243FBF8..0x8243FC06 and nothing else. The
//     same block is written verbatim by sub_821E5A38 (new game), sub_821E5F58
//     and sub_821DD4D0 (title-screen resets) and sub_820FDFC0.
//
//   * The labels come from the Options display list at 0x8202F388 read against
//     the executable's own BTX blob at 0x82031A00: text id 40 "Battle Camera"
//     with ON/OFF beside the bar sub_82200FE8 places from byte_8243FBFC, id 35
//     "Attack Button" with A/B beside byte_8243FC01, id 37 "Volume" over the
//     three sliders "Music" / "Sound Effects" / "Voice", id 201 "Subtitles"
//     and id 42 "Voice" with English/Japanese. So the volume channels are
//     Music, Sound Effects, Voice in address order, which also matches
//     sub_821E6EA8's channel 1 being the one that touches five mixer bytes.
//
//   * byte_8243FBFD is the odd one out: three values, no row on any display
//     list, and its Stereo / Mono / 5.1ch Surround strings (text ids 134..136)
//     are referenced by nothing. It is the cut Audio Output setting; it still
//     round-trips through the menu scratch and the save, so it is exposed.
//
//   * byte_8243FBF8[0..2] are the controller ports of players 1..3, 0..3 each.
//     sub_82202CB0 is the player-controls screen and reassigns any player
//     whose port has no pad, so this is the one setting the game will overrule.
//
// The whole block sits inside the 2324 bytes sub_82241190 writes from
// 0x8243F3E8, so all of it is saved and the save/load hook already covers it.
//
// Threading. The exported entry points are called from mods, i.e. usually from
// the ImGui draw thread. Everything is a plain guest-memory load or store
// except the volumes, which must go through the game's mixer routine and so go
// through guest_main_thread.h and answer QUEUED. The events are published from
// the mod registry's frame tick.

#include "generated/eternalsonata_init.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/hook.h>
#include <rex/memory/utils.h>
#include <rex/runtime.h>
#include <rex/system/mod_plugin.h>
#include <rex/system/flags.h>
#include <rex/system/mod_registry.h>

#include "eternalsonata_asset_system.h"
#include "eternalsonata_settings_api.h"
#include "game_settings.h"
#include "guest_main_thread.h"
#include "settings.h"

REXCVAR_DEFINE_BOOL(force_japanese_font, false, "Eternal Sonata",
                    "Draw western text with the Japanese font")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(skip_intro, false, "Eternal Sonata",
                    "Skip the Bandai Namco and tri-Crescendo logos at boot and go straight to "
                    "the title menu");

namespace eternalsonata {
namespace {

// ---------------------------------------------------------------------------
// Guest addresses
// ---------------------------------------------------------------------------

constexpr uint32_t kControllerP1 = 0x8243FBF8u;  // and +1, +2 for players 2/3
constexpr uint32_t kBattleCamera = 0x8243FBFCu;
constexpr uint32_t kAudioOutput = 0x8243FBFDu;
constexpr uint32_t kVolumeMusic = 0x8243FBFEu;   // and +1, +2: SFX, Voice
constexpr uint32_t kAttackButton = 0x8243FC01u;
constexpr uint32_t kSubtitles = 0x8243FC05u;     // BYTE1(dword_8243FC04)
constexpr uint32_t kVoiceLanguage = 0x8243FC06u; // BYTE2, 0 = Japanese

// dword_8243D370, outside the block: the BTX block every text lookup reads,
// indexed in this order.
constexpr uint32_t kTextLanguage = 0x8243D370u;
constexpr const char* kTextLanguageSlots[] = {"JPN ", "USA ", "GBR ", "FRA ",
                                              "ITA ", "DEU ", "ESP "};

// The whole block, for the readability probe.
constexpr uint32_t kBlockStart = kControllerP1;
constexpr uint32_t kBlockBytes = (kVoiceLanguage - kControllerP1) + 1u;

// sub_821E6EA8(channel, percent): scales percent to the mixer's 0..127, writes
// it to every mixer byte the channel owns and to the setting byte, then
// commits with sub_82141FE0. Writing the setting byte alone would only change
// what the menu draws.
REX_IMPORT(__imp__sub_821E6EA8, g_set_volume, u32(u32, u32));

// sub_821D3208(fonts, language) is how the game sets dword_8243D370 at boot:
// it also swaps between the Japanese font and the western one when the
// language crosses that line, which a plain store does not.
REX_IMPORT(__imp__sub_821D3208, g_set_text_language, void(u32, u32));
constexpr uint32_t kFontSystem = 0x82555690u;

constexpr int kSettingCount = ETERNALSONATA_SETTING_COUNT;

// ---------------------------------------------------------------------------
// Host state
// ---------------------------------------------------------------------------

std::mutex g_mutex;  // guards everything below
rex::Runtime* g_runtime = nullptr;

// Last observed values, for the event poll. `g_have_snapshot` is false before
// the first tick and after a load, which is what makes a restored save adopt
// silently instead of republishing everything it holds.
bool g_have_snapshot = false;
std::array<int, kSettingCount> g_snapshot{};

// PAL initializes its own selector after the host has read settings.toml. The
// first live frame applies the configured built-in voice, then later byte
// changes are choices made through the game's Options row.
bool g_voice_guest_synced = false;
// How many of the game's own settings resets are running (see the hooks at the
// end of this file), so Tick does not take the factory default they write into
// the Voice byte for a choice the player made. A count, because sub_821DD4D0
// calls sub_820FDFC0 and then writes the default again.
int g_voice_resets_active = 0;

rex::memory::Memory* Mem() { return g_runtime ? g_runtime->memory() : nullptr; }

bool Readable(uint32_t address, uint32_t span) {
  auto* memory = Mem();
  if (!memory) {
    return false;
  }
  auto* heap = memory->LookupHeap(address);
  return heap && heap->QueryRangeAccess(address, address + span - 1) !=
                     rex::memory::PageAccess::kNoAccess;
}

bool BlockReadable() { return Readable(kBlockStart, kBlockBytes); }

uint8_t ReadGuestByte(uint32_t address) {
  auto* memory = Mem();
  if (!memory) {
    return 0;
  }
  auto* host = memory->TranslateVirtual<const uint8_t*>(address);
  return host ? *host : uint8_t{0};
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

// ---------------------------------------------------------------------------
// The settings table
// ---------------------------------------------------------------------------

struct SettingInfo {
  // Guest address of the byte, or 0 for a setting the host owns.
  uint32_t address;
  int min;
  int max;
  // Volume channel for sub_821E6EA8, or -1 for a setting that is a plain byte.
  int volume_channel;
};

constexpr SettingInfo kSettings[kSettingCount] = {
    /* BATTLE_CAMERA  */ {kBattleCamera, 0, 1, -1},
    /* ATTACK_BUTTON  */ {kAttackButton, 0, 1, -1},
    /* VOLUME_MUSIC   */ {kVolumeMusic + 0u, 0, 100, 0},
    /* VOLUME_SFX     */ {kVolumeMusic + 1u, 0, 100, 1},
    /* VOLUME_VOICE   */ {kVolumeMusic + 2u, 0, 100, 2},
    /* SUBTITLES      */ {kSubtitles, 0, 1, -1},
    /* VOICE_LANGUAGE */ {0u, 0, 0, -1},  // dynamic, see LanguageSettingMax
    /* AUDIO_OUTPUT   */ {kAudioOutput, 0, 2, -1},
    /* CONTROLLER_P1  */ {kControllerP1 + 0u, 0, 3, -1},
    /* CONTROLLER_P2  */ {kControllerP1 + 1u, 0, 3, -1},
    /* CONTROLLER_P3  */ {kControllerP1 + 2u, 0, 3, -1},
    /* TEXT_LANGUAGE  */ {0u, 0, 0, -1},  // dynamic, see LanguageSettingMax
};

bool ValidSetting(int setting) {
  return setting >= 0 && setting < kSettingCount;
}

// Neither language setting is a byte in the block: a mod language borrows a
// donor's BTX block or bank suffix and leaves the guest's selector reading as
// the donor, so the cvar is the only thing that knows the real answer. The API
// speaks the host's list index for both.

bool LanguageSetting(int setting) {
  return setting == ETERNALSONATA_SETTING_VOICE_LANGUAGE ||
         setting == ETERNALSONATA_SETTING_TEXT_LANGUAGE;
}

// Inclusive, and it grows as mods register.
int LanguageSettingMax(int setting) {
  const int count = setting == ETERNALSONATA_SETTING_VOICE_LANGUAGE ? VoiceLanguageCount()
                                                                    : UserLanguageCount();
  return count > 0 ? count - 1 : 0;
}

int ReadLanguageSetting(int setting) {
  return setting == ETERNALSONATA_SETTING_VOICE_LANGUAGE ? VoiceLanguageIndex()
                                                         : UserLanguageIndex();
}

// Called without g_mutex held; takes it only for the guest byte.
void WriteLanguageSetting(int setting, int value) {
  if (setting == ETERNALSONATA_SETTING_TEXT_LANGUAGE) {
    SetUserLanguageSetting(value);
    return;
  }

  SetVoiceLanguageSetting(value);
  // Returning to one of the game's own two also moves its selector byte, as the
  // native Voice row does; a mod language has no byte and skips this.
  const int guest_byte = VoiceLanguageGuestByte(value);
  if (guest_byte >= 0) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (BlockReadable()) {
      WriteGuestByte(kVoiceLanguage, static_cast<uint8_t>(guest_byte));
    }
  }
  RequestVoiceBankReload();
}

}  // namespace

void WriteGuestTextLanguage(const char* btx_slot) {
  if (!btx_slot)
    return;
  for (uint32_t i = 0; i < std::size(kTextLanguageSlots); ++i) {
    if (std::string_view(kTextLanguageSlots[i]) != btx_slot)
      continue;
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      auto* memory = Mem();
      auto* host = memory ? memory->TranslateVirtual<uint8_t*>(kTextLanguage) : nullptr;
      if (host)
        rex::memory::store_and_swap<uint32_t>(host, i);
    }
    // Queued even from the guest thread: the Options row calls this from
    // inside a guest hook, where a nested guest call is not safe.
    PostToGuestMainThread([i] { g_set_text_language(kFontSystem, i); });
    return;
  }
}

namespace {

int SettingMin(int setting) { return LanguageSetting(setting) ? 0 : kSettings[setting].min; }

int SettingMax(int setting) {
  return LanguageSetting(setting) ? LanguageSettingMax(setting) : kSettings[setting].max;
}

// The volumes and the controller ports are numbers and have no names. The
// literals are the game's own strings for these rows, repeated rather than read
// out of the BTX blob, which is in the player's language.
const char* ValueName(int setting, int value) {
  switch (setting) {
    case ETERNALSONATA_SETTING_BATTLE_CAMERA:
    case ETERNALSONATA_SETTING_SUBTITLES:
      return value == 0 ? "OFF" : "ON";
    case ETERNALSONATA_SETTING_ATTACK_BUTTON:
      return value == 0 ? "A" : "B";
    case ETERNALSONATA_SETTING_AUDIO_OUTPUT:
      return value == 0 ? "Stereo" : value == 1 ? "Mono" : "5.1ch Surround";
    case ETERNALSONATA_SETTING_VOICE_LANGUAGE:
      return VoiceLanguageLabel(value);
    case ETERNALSONATA_SETTING_TEXT_LANGUAGE:
      return UserLanguageLabel(value);
    default:
      return nullptr;
  }
}

// Audio Output's stored byte is not its menu index: sub_82200FE8 turns the
// byte into a column with 0 -> 1, 1 -> 0, 2 -> 2 and anything else -> 1, and
// sub_82201DA8 inverts that on the way back out. The API speaks the column,
// because that is the order the three names are in.
int AudioOutputFromByte(uint8_t raw) {
  switch (raw) {
    case 1:
      return 0;
    case 2:
      return 2;
    default:
      return 1;
  }
}

uint8_t AudioOutputToByte(int value) {
  switch (value) {
    case 0:
      return 1;
    case 2:
      return 2;
    default:
      return 0;
  }
}

// Caller holds g_mutex and, for a setting that is a guest byte, has checked
// BlockReadable().
int ReadSetting(int setting) {
  if (LanguageSetting(setting)) {
    return ReadLanguageSetting(setting);
  }
  const uint8_t raw = ReadGuestByte(kSettings[setting].address);
  if (setting == ETERNALSONATA_SETTING_AUDIO_OUTPUT) {
    return AudioOutputFromByte(raw);
  }
  const auto& info = kSettings[setting];
  int value = static_cast<int>(raw);
  // The bytes are whatever the guest last stored; clamp rather than hand a mod
  // a value outside the range it was told to expect.
  if (value < info.min) {
    value = info.min;
  }
  if (value > info.max) {
    value = info.max;
  }
  return value;
}

// ---------------------------------------------------------------------------
// Volumes
// ---------------------------------------------------------------------------

// Runs `work` where guest calls are legal: right here if we are already on the
// guest main thread, otherwise on its next frame. See guest_main_thread.h.
int RunOnGuestThread(std::function<int()> work) {
  if (OnGuestMainThread()) {
    return work();
  }
  PostToGuestMainThread([work] { work(); });
  return ETERNALSONATA_SETTING_QUEUED;
}

// Guest thread only.
int SetVolumeOnGuestThread(int channel, int percent) {
  g_set_volume(static_cast<uint32_t>(channel), static_cast<uint32_t>(percent));
  return ETERNALSONATA_SETTING_OK;
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

// Published on the shared mod registry bus rather than through a callback list
// of our own, so a mod subscribes by name with nothing linked. Called with
// g_mutex NOT held: a subscriber may call straight back into this file from
// its handler.
void PublishChanged(int setting, int value) {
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
  payload.u64 = static_cast<uint64_t>(setting);
  payload.f64 = static_cast<double>(value);
  registry->Publish(ETERNALSONATA_SETTING_EVENT_CHANGED, payload);
}

// Runs once per guest frame off the mod registry's tick.
void Tick() {
  // sub_821D3208 only reloads the fonts when the kind it picks changes, and
  // EternalSonataFontKind picks by this cvar, so rerun it on the language
  // already set.
  static bool japanese_font = REXCVAR_GET(force_japanese_font);
  if (REXCVAR_GET(force_japanese_font) != japanese_font) {
    japanese_font = REXCVAR_GET(force_japanese_font);
    PostToGuestMainThread([] {
      uint32_t language;
      {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto* memory = Mem();
        if (!memory)
          return;
        language = rex::memory::load_and_swap<uint32_t>(
            memory->TranslateVirtual<uint8_t*>(kTextLanguage));
      }
      g_set_text_language(kFontSystem, language);
    });
  }

  std::vector<std::pair<int, int>> changed;
  int guest_voice_index = -1;
  bool reload_voice = false;

  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!BlockReadable()) {
      // Guest memory went away under us (shutdown); start clean next time.
      g_have_snapshot = false;
      return;
    }

    const int configured_voice = VoiceLanguageIndex();
    const int configured_byte = VoiceLanguageGuestByte(configured_voice);
    if (!g_voice_guest_synced) {
      if (configured_byte >= 0 && ReadGuestByte(kVoiceLanguage) != configured_byte) {
        WriteGuestByte(kVoiceLanguage, static_cast<uint8_t>(configured_byte));
        REXLOG_INFO("[settings] applied configured voice '{}' to PAL selector {}",
                    VoiceLanguageCode(configured_voice), configured_byte);
        reload_voice = true;
      }
      g_voice_guest_synced = true;
    } else if (configured_byte >= 0 && g_voice_resets_active == 0 &&
               ReadGuestByte(kVoiceLanguage) != configured_byte) {
      guest_voice_index = VoiceLanguageIndexForGuestByte(ReadGuestByte(kVoiceLanguage));
    }

    std::array<int, kSettingCount> state{};
    for (int i = 0; i < kSettingCount; ++i) {
      state[static_cast<size_t>(i)] = ReadSetting(i);
    }

    if (g_have_snapshot) {
      for (int i = 0; i < kSettingCount; ++i) {
        const auto slot = static_cast<size_t>(i);
        if (state[slot] != g_snapshot[slot]) {
          changed.emplace_back(i, state[slot]);
        }
      }
    }

    g_snapshot = state;
    g_have_snapshot = true;
  }

  if (guest_voice_index >= 0) {
    SetVoiceLanguageSetting(guest_voice_index);
  }
  if (reload_voice) {
    RequestVoiceBankReload();
  }

  for (const auto& [setting, value] : changed) {
    PublishChanged(setting, value);
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// Internal interface
// ---------------------------------------------------------------------------

void BindGameSettings(rex::Runtime* runtime) {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_runtime = runtime;
    g_have_snapshot = false;
    g_voice_guest_synced = false;
  }
  if (runtime && runtime->mod_registry()) {
    runtime->mod_registry()->RegisterTick([] { Tick(); });
  }
}

void NotifyGameSettingsSaveLoaded() {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_have_snapshot = false;
  g_voice_guest_synced = false;
}

}  // namespace eternalsonata

// ---------------------------------------------------------------------------
// The game's own settings resets
// ---------------------------------------------------------------------------
//
// sub_821E5A38 (new game), sub_821E5F58 and sub_821DD4D0 (title-screen resets)
// and sub_820FDFC0 write the whole Options block back to its factory values,
// Voice included (1, English). Going back to the title after a game over is
// one of them. Tick cannot tell that write from a press on the Voice row, so
// without this it copied English into the voice_language cvar, and the save
// loaded right after was then overridden with it: a player on Japanese voices
// was switched to English by every game over.
//
// The cvar is what the player chose, so each reset puts the configured voice
// back into the byte as soon as it returns. Tick stands down for the length of
// the call: it runs on the command-processor thread and could otherwise see
// the default before it is undone.
namespace {

template <typename Call>
void AroundSettingsReset(const char* name, Call call) {
  {
    std::lock_guard<std::mutex> lock(eternalsonata::g_mutex);
    ++eternalsonata::g_voice_resets_active;
  }
  call();
  bool reload = false;
  {
    std::lock_guard<std::mutex> lock(eternalsonata::g_mutex);
    --eternalsonata::g_voice_resets_active;
    const int configured = eternalsonata::VoiceLanguageIndex();
    const int byte = eternalsonata::VoiceLanguageGuestByte(configured);
    if (byte >= 0 && eternalsonata::BlockReadable() &&
        eternalsonata::ReadGuestByte(eternalsonata::kVoiceLanguage) != byte) {
      eternalsonata::WriteGuestByte(eternalsonata::kVoiceLanguage, static_cast<uint8_t>(byte));
      REXLOG_INFO("[settings] {} reset the voice to its default; kept configured '{}'", name,
                  eternalsonata::VoiceLanguageCode(configured));
      reload = true;
    }
  }
  if (reload) {
    eternalsonata::RequestVoiceBankReload();
  }
}

}  // namespace

REX_EXTERN(__imp__sub_821E5A38);
REX_EXTERN(__imp__sub_821E5F58);
REX_EXTERN(__imp__sub_821DD4D0);
REX_EXTERN(__imp__sub_820FDFC0);

REX_HOOK_RAW(sub_821E5A38) {
  AroundSettingsReset("sub_821E5A38", [&] { __imp__sub_821E5A38(ctx, base); });
}

REX_HOOK_RAW(sub_821E5F58) {
  AroundSettingsReset("sub_821E5F58", [&] { __imp__sub_821E5F58(ctx, base); });
}

REX_HOOK_RAW(sub_821DD4D0) {
  AroundSettingsReset("sub_821DD4D0", [&] { __imp__sub_821DD4D0(ctx, base); });
}

REX_HOOK_RAW(sub_820FDFC0) {
  AroundSettingsReset("sub_820FDFC0", [&] { __imp__sub_820FDFC0(ctx, base); });
}

// ---------------------------------------------------------------------------
// Public C ABI (eternalsonata_settings_api.h)
// ---------------------------------------------------------------------------

extern "C" REX_MOD_PLUGIN_EXPORT uint32_t EternalSonataSettingsAbiVersion(void) {
  return ETERNALSONATA_SETTINGS_ABI_VERSION;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetSetting(int setting) {
  using namespace eternalsonata;
  if (!ValidSetting(setting)) {
    return ETERNALSONATA_SETTING_ERR_INVALID_SETTING;
  }
  if (LanguageSetting(setting)) {
    return ReadLanguageSetting(setting);
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!BlockReadable()) {
    return ETERNALSONATA_SETTING_ERR_UNAVAILABLE;
  }
  return ReadSetting(setting);
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetSettingRange(int setting, int* min,
                                                                 int* max) {
  using namespace eternalsonata;
  if (!ValidSetting(setting)) {
    return ETERNALSONATA_SETTING_ERR_INVALID_SETTING;
  }
  if (min) {
    *min = SettingMin(setting);
  }
  if (max) {
    *max = SettingMax(setting);
  }
  return ETERNALSONATA_SETTING_OK;
}

extern "C" REX_MOD_PLUGIN_EXPORT const char* EternalSonataGetSettingValueName(int setting,
                                                                             int value) {
  using namespace eternalsonata;
  if (!ValidSetting(setting) || value < SettingMin(setting) || value > SettingMax(setting)) {
    return nullptr;
  }
  return ValueName(setting, value);
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetSetting(int setting, int value) {
  using namespace eternalsonata;
  int channel = -1;
  if (!ValidSetting(setting)) {
    return ETERNALSONATA_SETTING_ERR_INVALID_SETTING;
  }
  if (LanguageSetting(setting)) {
    if (value < SettingMin(setting) || value > SettingMax(setting)) {
      return ETERNALSONATA_SETTING_ERR_INVALID_VALUE;
    }
    WriteLanguageSetting(setting, value);
    return ETERNALSONATA_SETTING_OK;
  }
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto& info = kSettings[setting];
    if (value < SettingMin(setting) || value > SettingMax(setting)) {
      return ETERNALSONATA_SETTING_ERR_INVALID_VALUE;
    }
    if (!BlockReadable()) {
      return ETERNALSONATA_SETTING_ERR_UNAVAILABLE;
    }
    if (info.volume_channel < 0) {
      const uint8_t raw = setting == ETERNALSONATA_SETTING_AUDIO_OUTPUT
                              ? AudioOutputToByte(value)
                              : static_cast<uint8_t>(value);
      WriteGuestByte(info.address, raw);
      return ETERNALSONATA_SETTING_OK;
    }
    channel = info.volume_channel;
  }
  // Outside the lock: the work may run here and there is guest code in it.
  return RunOnGuestThread(
      [channel, value] { return SetVolumeOnGuestThread(channel, value); });
}

// sub_82132A08 forces a text index below 1, Japanese, to USA. Keep block 0
// when the player asked for Japanese; sub_8212D908 also maps unknown language
// ids to 0, and those stay English.
extern "C++" bool EternalSonataKeepJapaneseText(PPCRegister& r4);

bool EternalSonataKeepJapaneseText(PPCRegister& r4) {
  return r4.s32 == 0 && REXCVAR_GET(user_language) == 2;
}

// sub_82247D50 builds a save row, and only gives it the three party portraits
// when the text is Japanese. The row reads its whole layout by that same index,
// so building every row with Japanese's layout shows them in any language; the
// text keeps its own font size, which the function looks up separately.
// sub_82245638 places the row's save preview by the global instead, so it is
// moved to Japanese's spot too, clear of the portraits.
REXCVAR_DEFINE_BOOL(save_row_portraits, false, "Eternal Sonata",
                    "Show the party portraits on save rows in every language, using the "
                    "Japanese row layout")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace {

// The rest of the layout only needs fixing where western text meets it.
bool WesternSaveRow() {
  return REXCVAR_GET(save_row_portraits) &&
         eternalsonata::ReadGuestByte(eternalsonata::kTextLanguage + 3) != 0;
}

}  // namespace

extern "C++" void EternalSonataSaveRowLayout(PPCRegister& index);

void EternalSonataSaveRowLayout(PPCRegister& index) {
  if (REXCVAR_GET(save_row_portraits))
    index.u64 = 0;
}

// Japanese's layout leaves 100px between the play time label and the time,
// which a western label fills; its time is moved right to make room.
extern "C++" void EternalSonataSaveRowTimeX(PPCRegister& f1);

void EternalSonataSaveRowTimeX(PPCRegister& f1) {
  if (WesternSaveRow())
    f1.f64 += 40.0;
}

// Japanese's separator under the play time is 440px from x=620, past the
// row's edge; give it the 390px of the one below it.
extern "C++" void EternalSonataSaveRowSeparatorWidth(PPCRegister& r6);

void EternalSonataSaveRowSeparatorWidth(PPCRegister& r6) {
  if (WesternSaveRow())
    r6.u64 = 390;
}

// Western location names wrap, and a box with no height shows only the last
// line; take the chapter line's room and give it two lines.
extern "C++" void EternalSonataSaveRowLocationHeight(PPCRegister& f0);

void EternalSonataSaveRowLocationHeight(PPCRegister& f0) {
  if (WesternSaveRow())
    f0.f64 = 100.0;
}

// Its 620px run past the row from x=620; end it with the separators.
extern "C++" void EternalSonataSaveRowLocationWidth(PPCRegister& f13);

void EternalSonataSaveRowLocationWidth(PPCRegister& f13) {
  if (WesternSaveRow())
    f13.f64 = 390.0;
}

// The chapter line and its separator, parked far below the list.
extern "C++" void EternalSonataSaveRowHide(PPCRegister& f2);

void EternalSonataSaveRowHide(PPCRegister& f2) {
  if (WesternSaveRow())
    f2.f64 = 10000.0;
}

// The item count builders embed 0xD7 directly, bypassing localized text.
extern "C++" void EternalSonataQuantityPrefix(PPCRegister& character);

void EternalSonataQuantityPrefix(PPCRegister& character) {
  if (REXCVAR_GET(force_japanese_font) ||
      eternalsonata::ReadGuestByte(eternalsonata::kTextLanguage + 3) == 0)
    character.u64 = 'x';
}

// sub_821D3208 picks the Japanese font (kind 0) only for Japanese text.
extern "C++" void EternalSonataFontKind(PPCRegister& r28);

void EternalSonataFontKind(PPCRegister& r28) {
  if (REXCVAR_GET(force_japanese_font))
    r28.u64 = 0;
}

// sub_821D0300 reads one character. With the Japanese font it takes a byte
// from 0x80 up as a Shift-JIS lead, so a western accented letter is invalid,
// and the text measuring loop never steps past it. Read it as one byte, as the
// western font does; control bytes keep their -1.
extern "C++" void EternalSonataFontCharacter(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5);

void EternalSonataFontCharacter(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5) {
  if (!REXCVAR_GET(force_japanese_font))
    return;
  auto* memory = eternalsonata::Mem();
  if (!memory)
    return;
  const uint8_t c = *memory->TranslateVirtual<const uint8_t*>(r4.u32);
  if (c < 0x80 || c == 0xFF)
    return;
  rex::memory::store_and_swap<uint16_t>(memory->TranslateVirtual<uint8_t*>(r5.u32), c);
  r3.u64 = 1;
}

// The tutorial sizes its hint box to this exact width, but the box's word wrap
// needs more room under the Japanese font. The hint then breaks onto a second
// line the box cannot scroll to, and the battle waits on it forever.
extern "C++" void EternalSonataHintWidth(PPCRegister& r3);

void EternalSonataHintWidth(PPCRegister& r3) {
  if (REXCVAR_GET(force_japanese_font) && static_cast<int32_t>(r3.u32) > 0)
    r3.u64 = r3.u32 + 40;
}

// sub_821D5CC0 overwrites a character its font lacks with '@' or Shift-JIS
// 0x81A1 and reads it again. A font without those, such as one that failed to
// load, loops forever, so step past a character that is already the fallback.
extern "C++" bool EternalSonataSkipMissingGlyph(PPCRegister& r1, PPCRegister& r27);

bool EternalSonataSkipMissingGlyph(PPCRegister& r1, PPCRegister& r27) {
  auto* memory = eternalsonata::Mem();
  if (!memory)
    return false;
  const uint32_t cursor_slot = r1.u32 + 0x54;
  const uint32_t cursor = rex::memory::load_and_swap<uint32_t>(
      memory->TranslateVirtual<const uint8_t*>(cursor_slot));
  const uint8_t* text = memory->TranslateVirtual<const uint8_t*>(cursor);
  const bool fallback =
      r27.u32 == 1 ? text[0] == '@' : text[0] == 0x81 && text[1] == 0xA1;
  if (!fallback)
    return false;
  rex::memory::store_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(cursor_slot),
                                        cursor + r27.u32);
  return true;
}

// TITLE_TASK__Init loads title.bmd, whose effect only offers PAL's western
// logos; for Japanese text load the Japanese release's, with Trusty Bell.
namespace {

constexpr uint32_t kWesternTitlePath = 0x8208332Cu;  // "title.bmd"

// The title task's fields, from TITLE_TASK__Init and sub_821333C0.
constexpr uint32_t kTitleFile = 48;        // sub_8210C9D8's loader; +4 is the buffer
constexpr uint32_t kTitleFilePending = 84;  // nonzero while the read is in flight
constexpr uint32_t kTitleState = 372;       // 1 is the boot logos, 2 the menu
constexpr uint32_t kTitleScript = 380;      // the logo script's u16 cursor
constexpr uint32_t kTitleWait = 384;        // frames left on the logo script's current step
constexpr uint32_t kTitleFade = 388;        // float alpha of the full screen fade
constexpr uint32_t kTitleFadeStep = 392;    // float added to it per frame
constexpr uint32_t kTitleLogo = 456;        // the logo sprite drawn this frame, 0 for none
constexpr uint32_t kTitleEffects = 464;
constexpr uint32_t kTitleEffect = 10640;
constexpr uint32_t kTitleCursor = 10644;
constexpr uint32_t kTitleOnLabels = 0x8238EBD4u;  // "NEON", "LOON", "OPON" by cursor

// Which file the title task holds, and whether it is loading the other one.
bool g_title_japanese = false;
bool g_title_reloading = false;

bool WantJapaneseTitle() {
  return eternalsonata::JapaneseTitleServed() &&
         eternalsonata::ReadGuestByte(eternalsonata::kTextLanguage + 3) == 0;
}

uint32_t TitlePath(bool japanese) {
  static uint32_t path = 0;
  auto* memory = eternalsonata::Mem();
  if (!japanese || !memory)
    return kWesternTitlePath;
  if (!path) {
    static constexpr char kPath[] = "title_jpn.bmd";
    path = memory->SystemHeapAlloc(sizeof(kPath), 0x20);
    if (!path)
      return kWesternTitlePath;
    std::memcpy(memory->TranslateVirtual<char*>(path), kPath, sizeof(kPath));
  }
  return path;
}

}  // namespace

extern "C++" void EternalSonataJapaneseTitle(PPCRegister& r4);

void EternalSonataJapaneseTitle(PPCRegister& r4) {
  g_title_reloading = false;
  r4.u64 = TitlePath(WantJapaneseTitle());
  g_title_japanese = r4.u32 != kWesternTitlePath;
}

// sub_82133CA0 ticks the title task. A language change on the menu swaps the
// file: the effect is torn down and the other file read while the task idles
// in state 4, then the effect is rebuilt as sub_821333C0's state 2 builds it,
// without restarting the music.
REX_EXTERN(__imp__sub_82133CA0);

REX_HOOK_RAW(sub_82133CA0) {
  const uint32_t task = ctx.r3.u32;
  PPCContext call = ctx;
  if (g_title_reloading) {
    const uint32_t handle = REX_LOAD_U32(task + kTitleFile);
    if (!(handle && handle != 0xFFFFFFFFu && REX_LOAD_U32(task + kTitleFilePending))) {
      call.r3.u32 = task + kTitleFile;
      sub_8210CBB8(call, base);
      const uint32_t file = REX_LOAD_U32(task + kTitleFile + 4);
      uint32_t effect = 0;
      if (file && REX_LOAD_U32(file) == 0x424D4420u && REX_LOAD_U32(file + 8) > 3)
        effect = file + REX_LOAD_U32(file + 28);
      call.r3.u32 = task + kTitleEffects;
      call.r4.u32 = effect;
      call.r5.u64 = call.r6.u64 = call.r7.u64 = call.r8.u64 = 0;
      sub_820CC310(call, base);
      const uint32_t id = call.r3.u32;
      REX_STORE_U32(task + kTitleEffect, id);
      call.r3.u32 = task + kTitleEffects;
      call.r4.u32 = id;
      call.r5.u32 = REX_LOAD_U32(kTitleOnLabels + 4 * REX_LOAD_U32(task + kTitleCursor));
      sub_820CCE28(call, base);
      REX_STORE_U32(task + kTitleState, 2);
      g_title_reloading = false;
    }
  } else if (REX_LOAD_U32(task + kTitleState) == 2 && WantJapaneseTitle() != g_title_japanese) {
    g_title_japanese = !g_title_japanese;
    call.r3.u32 = task + kTitleEffects;
    call.r4.u32 = REX_LOAD_U32(task + kTitleEffect);
    sub_820CC420(call, base);
    REX_STORE_U32(task + kTitleEffect, 0xFFFFFFFFu);
    call.r3.u32 = REX_LOAD_U32(task + kTitleFile + 4);
    sub_82113FD0(call, base);
    REX_STORE_U32(task + kTitleFile + 4, 0);
    call.r3.u32 = task + kTitleFile;
    call.r4.u32 = TitlePath(g_title_japanese);
    sub_8210C9D8(call, base);
    call.r3.u32 = task + kTitleFile;
    call.r4.u64 = 16;
    call.r5.u64 = 0;
    sub_8210CD20(call, base);
    REX_STORE_U32(task + kTitleState, 4);
    g_title_reloading = true;
  } else if (REXCVAR_GET(skip_intro) && REX_LOAD_U32(task + kTitleState) == 1) {
    // sub_821338E0's Start skip, but through the yields too, since each one
    // draws a logo. A step that rewinds is waiting on boot loading.
    REX_STORE_U32(task + kTitleWait, 0);
    while (REX_LOAD_U32(task + kTitleState) == 1) {
      const uint32_t pc = REX_LOAD_U32(task + kTitleScript);
      call.r3.u32 = task;
      call.r4.u64 = 1;
      sub_821335E0(call, base);
      if (REX_LOAD_U32(task + kTitleScript) == pc) {
        // Black instead of the white the script faded to.
        REX_STORE_U32(task + kTitleLogo, 0);
        REX_STORE_U32(task + kTitleFade, 0);
        REX_STORE_U32(task + kTitleFadeStep, 0);
        break;
      }
    }
  }
  __imp__sub_82133CA0(ctx, base);
}
