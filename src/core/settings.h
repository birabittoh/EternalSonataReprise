// eternalsonata - ReXGlue Recompiled Project
//
// Game-curated settings: the game's own defaults for SDK cvars, and a small
// player-facing settings overlay (Fullscreen, Frame Rate, ..., plus a collapsed
// Advanced section) that replaces the SDK's developer settings panel on F4
// when `settings_manager_enabled = true`. See rex::cvar::SetDefaultValue,
// rex::cvar::SaveConfigSubset, and rex::ui::DrawCvarWidget in the SDK for the
// generic mechanism this builds on.

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <rex/ui/imgui_dialog.h>

namespace rex::ui {
class ImGuiDrawer;
class Window;
}  // namespace rex::ui

namespace rex::input {
class InputSystem;
}  // namespace rex::input

namespace rex::system {
class ModRegistry;
}  // namespace rex::system

namespace eternalsonata {

// Overrides the SDK's built-in cvar defaults with the game's own. Call once,
// before rex::ReXApp::SetupEnvironment() (i.e. before any config file is
// loaded), so a saved config or CLI/env override still takes precedence.
void ApplySettingDefaults();

// Render resolution as discrete steps, shared by the F4 overlay's slider and
// the native Options screen's gauge so the two cannot drift. Backed by
// `render_scale` (30% to 200% in tens). Menus move the row by option index and
// draw the percentage. Setters persist.
int RenderScaleOptionCount();
int RenderScaleOptionPercent(int index);
int RenderScaleOptionIndex();
void SetRenderScaleOption(int index);
int RenderScalePercent();
void SetRenderScalePercent(int percent);

// camera_fov_scale as discrete steps, in the same shape as the render scale
// above so the F4 overlay's slider and the native Options screen's gauge stay
// in step. Percentages, matching the cvar's own 0.5 to 2.0 range. The setter
// persists.
int CameraFovOptionCount();
int CameraFovOptionPercent(int index);
int CameraFovOptionIndex();
void SetCameraFovOption(int index);
int CameraFovPercent();
void SetCameraFovPercent(int percent);

// display_gamma as discrete steps, same shape as the camera field of view above.
// DisplayGamma is the live value the present blit applies, clamped to the cvar's
// range; above 1 brightens.
int DisplayGammaOptionCount();
const char* DisplayGammaOptionLabel(int index);
int DisplayGammaOptionIndex();
void SetDisplayGammaOption(int index);
float DisplayGamma();

// audio_volume as the percentage the overlay's slider shows. The setter persists
// unless told not to, for a caller that saves once a held direction is let go.
int MasterVolumePercent();
void SetMasterVolumePercent(int percent, bool save = true);

// A balance multiplier cvar (enemy_exp_multiplier, ...) as the discrete steps
// the overlay's slider moves through. Zero steps for any other cvar. The setter
// persists.
int MultiplierOptionCount(const char* cvar);
double MultiplierOptionValue(const char* cvar, int index);
int MultiplierOptionIndex(const char* cvar);
void SetMultiplierOption(const char* cvar, int index);

// Enumerates GPU plugins and (if built with Vulkan) Vulkan physical devices
// once, caching the results for CreateSettingsDialog. Both enumerations load
// GPU plugin DLLs / query the driver, so this is meant to run once at
// startup (e.g. from OnPostSetup) rather than every time the settings
// overlay is opened.
void InitSettingsCaches();

// Persists the "basic" settings (Fullscreen, Frame Rate, ...) to the same file
// the overlay writes, using the path captured by CreateSettingsDialog. Exists
// so settings changed outside the overlay - notably the native Fullscreen and
// Frame Rate rows added to the game's own Options screen in
// eternalsonata_options.cpp - survive a restart. No-op if CreateSettingsDialog
// has not run yet.
void SaveUserSettings();

// Writes the window's current size to the window_width/window_height cvars so
// the next launch comes up at it. Called from the renderer's extent debounce,
// which is the only place a resize is already known to have settled; calling it
// per frame would rewrite the file while the window is still being dragged.
// No-op while fullscreen, or before BindSettingsTargets has run.
void PersistWindowSize();

// Just the window and file PersistWindowSize needs, for the start screen that
// runs before BindSettingsTargets.
void BindWindowTarget(rex::ui::Window* window, std::filesystem::path user_settings_path);

// Binds the window and settings file that SaveUserSettings and the resolution
// path act on. Call this at startup (OnPostSetup). The F4 overlay is created
// lazily, so capturing these in CreateSettingsDialog alone leaves the native
// Options rows unable to apply or persist anything until the overlay has been
// opened once - which is exactly how it behaved before this existed.
void BindSettingsTargets(rex::ui::Window* window,
                         std::filesystem::path user_settings_path);

// Whether a cvar changed this session still needs a relaunch to take effect,
// the same state the F4 overlay's "Some changes require a restart to take
// effect." banner reads. IsCvarPendingRestart asks about one cvar (used by the
// native Options rows to mark themselves), AnyCvarPendingRestart about every
// cvar this settings UI owns. Only cvars actually changed at runtime count: a
// saved preference loaded at boot is not pending anything.
bool IsCvarPendingRestart(const char* name);
bool AnyCvarPendingRestart();

// Relaunches the game and closes this instance, so the next launch picks up the
// restart-scoped cvars changed this session. Safe to call from the guest CPU
// thread (the window close is marshalled onto the UI thread). Returns false, and
// does nothing, if the relaunch could not be started or BindSettingsTargets has
// not run yet.
bool RestartNow();

// RestartNow, but the relaunch opens the start screen to pick another game version.
bool RestartIntoStartScreen();

// Closes the game, marshalled like RestartNow. False before BindSettingsTargets.
bool QuitNow();

// The self-update the F4 overlay and the in-game Options row both show. The
// first call starts the check; kNone covers unsupported, unchecked, up to date
// and failed.
enum class UpdateState { kNone, kAvailable, kDownloading, kReady };
struct UpdateStatus {
  UpdateState state = UpdateState::kNone;
  std::string version;  // empty unless kAvailable
  int percent = -1;     // kDownloading, or -1 when the size is unknown
};
UpdateStatus GetUpdateStatus();
// Starts downloading the available update. No-op in any other state.
void StartUpdateDownload();
// Launches the staged update and closes the game. False if it could not start.
bool ApplyUpdateAndRestart();

// Queues work on the window's UI thread. False before BindSettingsTargets.
bool CallInWindowThread(std::function<void()> work);

// Applies the frame-rate cap end to end: updates the frame_rate cvar
// ("30"/"60"/"adaptive"/"unlocked") and persists. The value itself is applied
// by the host limiter in eternalsonata_framerate.cpp, which reads the cvar
// directly. Prefer SetFrameRateOption below for anything menu-shaped.
void SetFrameRateSetting(const char* value);

// The Frame Rate presets as an ordered list. Both the overlay's Frame Rate
// slider and the native Options screen's Frame Rate row draw this same list so
// they cannot drift. FrameRateOptionLabel is the text shown ("30 FPS",
// "Adaptive", ...), FrameRateOptionIndex the entry the cvar currently holds,
// and SetFrameRateOption writes and persists it.
int FrameRateOptionCount();
const char* FrameRateOptionLabel(int index);
int FrameRateOptionIndex();
void SetFrameRateOption(int index);

// One entry in the Language list: the six the game shipped with, followed by
// anything mods added (see RegisterLanguageListeners).
//
//   `id`       stringified XLanguage value, as stored by the user_language cvar
//   `label`    display text for the F4 overlay's combo ("English")
//   `code`     two-letter form the native Options screen's Text row draws
//   `btx_slot` the BTX language block this language's in-game text lives in, as
//              a fourcc *with* its trailing space ("ESP "). The guest picks its
//              block by a boot-latched index, so a mod-added language does not
//              get a block of its own; it piggybacks on an existing one, and
//              this says which. See ApplyBootLanguageDonorSlot.
struct LanguageOption {
  const char* id;
  const char* label;
  const char* code;
  const char* btx_slot;
};

// How many entries the Language list can hold in total, built-ins included.
// The cap is the native Options screen's Text row, not memory: its values are
// drawn side by side sharing one row's width (see eternalsonata_options_api.h),
// and ETERNALSONATA_MAX_ROW_VALUES is where that stops being legible.
// Registrations past the cap are dropped with a warning.
int MaxLanguageOptions();

// One entry in the *voice* list, which is deliberately a separate list from the
// text one above: the game ships two voice languages and five text ones, they
// are selected by different mechanisms, and a player is free to mix them (mod
// text with Japanese voice, stock English text with a mod voice).
//
//   `id`         value stored by the voice_language cvar ("jpn", "usa", or
//                whatever a mod called itself)
//   `label`      display text for the F4 overlay
//   `code`       two-letter form the native Options screen's Voice row draws
//   `suffix`     the guest filename suffix this language's banks carry, with its
//                leading underscore: "" for Japanese, "_usa" for English, and
//                its own for a mod. Voice banks have no language directory and
//                no language field; the suffix on `btldata\voice\pcNNN.csf` is
//                the whole of the selection (see the sub_8210D380 hook in
//                eternalsonata_hooks.cpp).
//   `guest_byte` what the guest's own selector byte holds for this language, 0
//                or 1, or -1 for a mod language the guest knows nothing about.
struct VoiceLanguageOption {
  const char* id;
  const char* label;
  const char* code;
  const char* suffix;
  int guest_byte;
};

// The suffix has to fit the 32-byte path field of an index.vmtoc record
// alongside `btldata\voice\` (14), the longest bank name (6, "bosfga") and
// `.csf` (4), so eight bytes including its leading underscore. Registrations
// with a longer one are refused rather than served from a truncated record.
constexpr size_t kMaxVoiceSuffixBytes = 8;

// How many entries the voice list can hold. Same reasoning and the same cap as
// MaxLanguageOptions: the Voice row draws its values side by side.
int MaxVoiceLanguageOptions();

// Adds a voice language, for the declarative `[[voice_language]]` block in a
// mod's assets.toml and for the "settings.voice_language_option" event. `suffix`
// is normalised to exactly one leading underscore. Returns false, and warns, on
// an empty field, a duplicate id or suffix, an over-long suffix, or a full list.
bool RegisterModVoiceLanguage(std::string_view id, std::string_view label, std::string_view code,
                              std::string_view suffix);

// The two built-in voice languages followed by the mod-added ones, in
// registration order. Same ownership rules as GetLanguageOptions.
std::vector<VoiceLanguageOption> GetVoiceLanguageOptions();

// The voice_language cvar as an ordered list, for the Voice row in the game's
// own Options screen and for the F4 overlay. Index 0..VoiceLanguageCount()-1,
// with the same unknown-id fallback to entry 0 that UserLanguageIndex has.
int VoiceLanguageCount();
const char* VoiceLanguageCode(int index);
const char* VoiceLanguageLabel(int index);
int VoiceLanguageIndex();
void SetVoiceLanguageSetting(int index);

// Has the guest reload its voice banks for the current selection, on its main
// thread and outside battle. The stock Options handler does this itself when
// it moves the byte; every other way of changing the language needs this.
void RequestVoiceBankReload();

// The two directions between a list index and the guest's own selector byte.
// They are NOT the same number: the list is ordered the way the Options screen
// draws the row (English, then Japanese) while the byte counts the other way,
// which is why the game places that row's highlight at `200 * (byte ^ 1)`.
// Anything touching both has to go through these rather than assume.
// VoiceLanguageGuestByte returns -1 for a mod language, which the guest has no
// byte value for; VoiceLanguageIndexForGuestByte falls back to entry 0.
int VoiceLanguageGuestByte(int index);
int VoiceLanguageIndexForGuestByte(int guest_byte);

// VoiceLanguageIndex as last set, safe to read from the guest thread.
int ActiveVoiceLanguageIndex();

// The guest keys its voice bank caches on its selector byte, which a mod
// language leaves at its donor's value. While one is active the voice hooks
// put this key in the byte instead, one per mod language, so switching between
// them invalidates the caches. -1 for the shipped two. Any nonzero byte makes
// the path builders try `_usa` first, which the path hook then rewrites.
constexpr int kModVoiceKeyBase = 0x80;
int ActiveVoiceKey();

// The filename suffix the path hook appends, or nullptr for the two voice
// languages the game ships, whose own selector byte decides.
const char* ActiveVoiceSuffix();

// Subscribes to the four mod-registry events a translation mod publishes.
// Must run after Runtime exists but before any mod's OnCreateDialogs, i.e. from
// OnPostLoadXexImage, which the SDK calls immediately before it loads mod
// plugins. All four are first-wins with a WARN on duplicates, and drop
// malformed payloads with a WARN.
//
//   "settings.language_option"  adds a Language entry.
//       payload.u64   = the XLanguage id
//       payload.bytes = ASCII "Label" or "Label|CODE|SLOT" (see
//                       RegisterModLanguage; the short form derives the code
//                       from the label and leaves the slot unclaimed)
//   "settings.language_slot"    claims the BTX block a language's text lives in.
//       payload.u64   = the XLanguage id
//       payload.bytes = the BTX fourcc without its trailing space ("ESP")
//   "settings.native_string"    translates one string this project authors.
//       payload.u64   = the XLanguage id
//       payload.bytes = UTF-8 "key=value"
//   "settings.ui_string"        sets one string of the ImGui overlays, in a shipped
//       language or a mod one.
//       payload.u64   = the XLanguage id
//       payload.bytes = UTF-8 "section.key=value", the section and key of
//                       res/lang/en.toml (for example "settings.rate_30=...")
//   "settings.voice_language_option"  adds a Voice entry. Independent of the
//       three above: a mod may add a voice language, a text language, or both.
//       payload.u64   = unused
//       payload.bytes = ASCII "id|Label|CODE|SUFFIX" (see
//                       RegisterModVoiceLanguage; CODE and SUFFIX may be
//                       omitted, in which case the code is derived from the
//                       label and the suffix from the id)
//
// Keys for the last one: `resolution_label`, `fov_label`, `framerate_label`,
// `text_label` and `overworld_model_label` for the rows this project adds to the game's own
// Options screen, and `achv_name_<id>`, `achv_desc_<id>`,
// `achv_desc_locked_<id>` for the F7 achievements overlay and its unlock toast.
// `<id>` is AchievementInfo::id, never the row's position. The status menu's
// Achievements screen reads `achievements_menu`, `achievements_title`,
// `achievements_tab_{progression,other,custom}` and `achievements_reveal`.
void RegisterLanguageListeners(rex::system::ModRegistry* registry);

// Records one translated string directly, for the declarative
// `[language.strings]` table in a mod's assets.toml. Shares its storage and its
// first-wins rule with the "settings.native_string" event above, so a mod may
// use either route. Returns false, and warns, on a duplicate or an empty field.
bool RegisterNativeString(uint32_t language_id, std::string_view key, std::string_view value);

// Adds a Language entry directly, for the declarative `[[language]]` block in a
// mod's assets.toml (see eternalsonata_asset_system.h). `slot` is a BTX fourcc
// with or without its trailing space, and may be empty to leave the language
// pointing at no block of its own. Returns false, and warns, on a duplicate id,
// a slot another language already claimed, or a full list.
bool RegisterModLanguage(std::string_view id, std::string_view label, std::string_view code,
                         std::string_view slot);

// The built-in languages followed by the mod-added ones, in registration order.
// Rebuilt on each call, so it is always current no matter when the caller runs
// relative to the mods. The returned pointers are owned by the registry and
// live for the process.
std::vector<LanguageOption> GetLanguageOptions();

// A mod-published translation for `key` in XLanguage `language_id`, as UTF-8,
// or nullptr if none was registered. Owned by the registry, valid for the
// process. Callers drawing into the game's own screens have to transcode: the
// guest font is single-byte (see assets::TranscodeToGameEncoding).
const char* FindNativeString(uint32_t language_id, std::string_view key);

// The user_language cvar as an ordered list, for the native Text row in the
// game's Options screen. Index 0..UserLanguageCount()-1; UserLanguageCode
// returns the two-letter form the row draws ("EN", "DE", ...), and
// UserLanguageIndex the entry currently selected (the first one with text if
// unrecognised: a mod that added a language and was then disabled leaves its id
// behind in the config, and that has to read as the first entry rather than
// clamp to the last).
// SetUserLanguageSetting writes and persists it, and moves the guest's own
// language with it, so it applies live.
int UserLanguageCount();
const char* UserLanguageCode(int index);

// Whether entry `index` has text in the release being run. A mod-added language
// always does; a built-in one needs its BTX block filled, which PAL does for
// all of them, the USA release only for English and Japanese, and the JP
// release only for Japanese. The menus list VisibleUserLanguages, in list
// order, and keep speaking list indices everywhere else.
bool UserLanguageAvailable(int index);
std::vector<int> VisibleUserLanguages();
// Whether any language other than Japanese has text in this release.
bool WesternTextAvailable();

// When the boot language has no text in this release, points the guest at the
// first language that has some for the run without persisting, so the config keeps the player's
// choice for when the release that has it comes back. Call after
// BindAssetSystem and before the guest boots.
void ApplyUnavailableLanguageFallback();
const char* UserLanguageLabel(int index);
int UserLanguageIndex();
void SetUserLanguageSetting(int index);

// The id the player selected, which is not always what the cvar holds: the
// donor override and the unavailable fallback point the live cvar elsewhere.
std::string SelectedLanguageId();

// The XLanguage id of the selected entry. This is the id a translation mod's
// "settings.native_string" payloads have to carry for the labels this project
// draws into the game's own screens to come out translated.
uint32_t UserLanguageId();

// The same for the entry BootUserLanguageIndex names.
uint32_t BootUserLanguageId();

// Points the guest at the donor BTX block when the boot language is one a mod
// added. The guest resolves its language straight out of the user_language cvar
// (the SDK's kernel reads it for XConfig, the XDBF locale and the achievement
// store alike), and it has no idea a mod invented XLanguage 9. So the live cvar
// is rewritten, without persisting, to the built-in language that owns the same
// BTX block. The player's actual selection is remembered separately, so both
// menus keep showing the language they chose.
//
// Call once at startup, after the mods have registered and before the guest
// boots. No-op when the boot language is a built-in one.
void ApplyBootLanguageDonorSlot();

// The user_language entry the process *started* with, latched once (at
// InitSettingsCaches time) and stable for the rest of the run. The guest boots
// in it, so the donor override and the achievement catalogue follow it. Same
// index space as UserLanguageIndex.
int BootUserLanguageIndex();

// Scales every ImGui overlay except the SDK's touch controls, whose layout is in
// window pixels. Constructing it registers it with the drawer, and it applies
// ui_scale once per frame from then on, so keep it alive for the whole session.
std::unique_ptr<rex::ui::ImGuiDialog> CreateUiScaleApplier(rex::ui::ImGuiDrawer* drawer);

// The ui_scale cvar, clamped, for overlays that size things in fixed pixels.
float UiScale();

// Creates the curated settings overlay. `user_settings_path` is where the
// friendly settings (Fullscreen, Frame Rate, ...) are persisted;
// `app_config_path` is the SDK's normal cvar config file, loaded at boot. `window` is used
// by the "Restart Now" button on the pending-restart banner: it relaunches
// the process (rex::platform::process::Relaunch) then requests `window`
// close so the new instance picks up the just-changed cvars. `input_system`
// is forwarded to the SDK's own rex::ui::SettingsDialog, opened on demand
// via the "Advanced (Developer) Settings" button, so its gamepad rebind
// capture works the same as it does from F4; may be null.
std::unique_ptr<rex::ui::ImGuiDialog> CreateSettingsDialog(
    rex::ui::ImGuiDrawer* drawer, rex::ui::Window* window,
    std::filesystem::path user_settings_path, std::filesystem::path app_config_path,
    rex::input::InputSystem* input_system = nullptr);

}  // namespace eternalsonata
