// eternalsonata - ReXGlue Recompiled Project
//
// This file is yours to edit. 'rexglue migrate' will NOT overwrite it.
// Customize your app by overriding virtual hooks from rex::ReXApp.

#pragma once

#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>

#include <imgui.h>
#include <rex/cvar.h>
#include <rex/input/input_system.h>
#include <rex/rex_app.h>
#include <rex/system/flags.h>
#include <rex/system/kernel_state.h>
#include <rex/ui/imgui_theme.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/overlay/hint_toast.h>
#include <rex/ui/window.h>
#include <rex/version.h>

#include "achievement_translation.h"
#include "achievements_menu.h"
#include "button_glyphs.h"
#include "companion_system.h"
#include "battle_system.h"
#include "enemy_system.h"
#include "eternalsonata_asset_system.h"
#include "field_player_model_override.h"
#include "fonts.generated.h"
#include "game_data.h"
#include "force_load_area.h"
#include "ps3_item_tables.h"
#include "ps3_music_tabs.h"
#include "ps3_piano_music.h"
#include "guest_image.h"
#include "guest_profiler.h"
#include "active_input.h"
#if REX_PLATFORM_ANDROID
#include "android_gpu_driver.h"
#endif
#include "discord_social_sdk.h"
#include "fast_forward_key.h"
#include "host_menu.h"
#include "equipment_system.h"
#include "flag_system.h"
#include "game_settings.h"
#include "item_system.h"
#include "host_timer_resolution.h"
#include "icon.generated.h"
#include "intro_screen.h"
#include "save_slots.h"
#include <rex/ui/ui_text.h>
#include "ui_text.h"
#include "music_system.h"
#include "native_renderer.h"
#include "native_renderer_overlay.h"
#include "input_overlay.h"
#include "character_roster.h"
#include "costume_system.h"
#include "native_renderer_plume.h"
#include "native_renderer_profile.h"
#include "native_renderer_shader_debug.h"
#include "party_arrays.h"
#include "party_system.h"
#include "photo_system.h"
#include "room_presence.h"
#include "target.h"
#include "overworld_system.h"
#include "save_system.h"
#include "cutscene_system.h"
#include "settings.h"
#include "piano_music_system.h"
#include "touch_controls_overlay.h"
#include "touch_layout.h"

class EternalsonataApp : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  static std::unique_ptr<rex::ui::WindowedApp> Create(
      rex::ui::WindowedAppContext& ctx) {
    return std::unique_ptr<EternalsonataApp>(new EternalsonataApp(ctx, "eternalsonata", PPCImageConfig));
  }

  bool SetupEnvironment() override {
    // Game defaults for SDK cvars must land before the SDK loads any config
    // file, so a saved/CLI/env override still wins.
    eternalsonata::ApplySettingDefaults();

    if (!rex::ReXApp::SetupEnvironment())
      return false;

    // User-facing settings (Fullscreen, Resolution) live in their own file,
    // separate from the advanced cvars in the app's normal config, and are
    // loaded last so they win over both.
    if (std::filesystem::exists(user_settings_path()))
      rex::cvar::LoadConfig(user_settings_path());

    // Both config files are loaded by now, so the cvar holds the user's value.
    // Has to land before the guest starts: the audio thread arms its 5 ms
    // periodic timer early, and the period it gets is whatever the host tick
    // rate is at that moment. See host_timer_resolution.h.
    eternalsonata::ApplyHostTimerResolution();

    return true;
  }

  // Game data is resolved here rather than in SetupEnvironment because the
  // window exists by now, so extraction can report progress through the same
  // loading screen the mod asset build uses.
  std::optional<rex::PathConfig> OnFinalizePaths(
      const rex::PathConfig& defaults, std::function<void(rex::PathConfig)> resume) override {
    // Before the start screen, which can sit open for a long while.
    window()->SetIcon(eternalsonata::kIconPNG, eternalsonata::kIconPNGSize);
    window()->SetTitle("Eternal Sonata: Reprise");
    // The overlays record into the host frame, so the renderer needs the drawer
    // that produces them; both are live once presentation is set up.
    eternalsonata::PlumeSetOverlayDrawer(imgui_drawer());
    eternalsonata::PlumeSetPipelineCachePath(user_data_root() / "cache" / "pipelines.bin");
    eternalsonata::InitNativeRenderer(window());
    // Applies ui_scale to the F-key overlays, the start screen's included.
    ui_scale_applier_ = eternalsonata::CreateUiScaleApplier(imgui_drawer());
    eternalsonata::BindIntroScreen(imgui_drawer(), &app_context(), user_data_root());
    eternalsonata::BindWindowTarget(window(), user_settings_path());

    eternalsonata::GameDataOptions options;
    options.config_path = config_path();
    options.start_screen_flag = eternalsonata::StartScreenFlagPath(user_settings_path());
    options.user_settings_path = user_settings_path();
    options.game_data_root = defaults.game_data_root;
    // The F4 Language row saves through it too, start screen or not.
    // So the start screen lists the languages mods add.
    eternalsonata::ScanModLanguagesEarly();
    eternalsonata::BindIntroLanguageConfig(user_settings_path());
    if (eternalsonata::UsePreparedGameData(options))
      return FinishGameDataPaths();

    // Asynchronous, so the main loop runs and feeds the intro screen input.
    eternalsonata::AskForGameData(options, app_context(), [this, resume](bool ready) {
      if (!ready) {
        // Teardown takes a moment; nothing is left to show meanwhile.
        window()->Hide();
        app_context().QuitFromUIThread();
        return;
      }
      resume(FinishGameDataPaths());
    });
    return std::nullopt;
  }

  // The runtime mounts the picked version folder. game_data_root stays the
  // library root, since the SDK settings save every cvar to the config.
  rex::PathConfig FinishGameDataPaths() {
    eternalsonata::ReleaseIntroScreen();
    RefreshPathDefaultsIfCvarsChanged();
    rex::PathConfig paths = resolved_path_defaults();
    paths.game_data_root = eternalsonata::SelectedGameDirectory();
    eternalsonata::DetectTarget(paths.game_data_root);
    return paths;
  }

  // Closing from the intro quits through it; during the install phases the UI
  // thread is busy, so closing waits for them to finish.
  bool OnWindowCloseRequested() override {
    if (eternalsonata::IsExtractingGameData()) {
      REXLOG_INFO("Close requested while installing game files; ignoring until it finishes");
      return false;
    }
    if (eternalsonata::RequestIntroQuit())
      return false;
    return true;
  }

  void OnConfigureFonts(ImFontAtlas* atlas) override {
    atlas->AddFontDefault();

    // Sans serif, like the controller's own button letters.
    static const ImWchar face_button_glyphs[] = {'0', '9', 'A', 'Z', 0};
    ImFontConfig face_button_cfg;
    face_button_cfg.FontDataOwnedByAtlas = false;
    face_button_cfg.OversampleH = face_button_cfg.OversampleV = 2;
    std::strncpy(face_button_cfg.Name, "Touch controls", sizeof(face_button_cfg.Name));
    atlas->AddFontFromMemoryTTF(const_cast<unsigned char*>(eternalsonata::kRobotoMediumTTF),
                                static_cast<int>(eternalsonata::kRobotoMediumTTFSize), 96.0f,
                                &face_button_cfg, face_button_glyphs);

    // Large enough to stay sharp when the loading screen scales it down; the
    // atlas is static, so scaling up would blur. Added before the last font,
    // which the SDK makes the overlays' default.
    static const ImWchar latin_glyphs[] = {0x0020, 0x00FF, 0};
    ImFontConfig loading_cfg;
    loading_cfg.FontDataOwnedByAtlas = false;
    std::strncpy(loading_cfg.Name, eternalsonata::kIntroFontName, sizeof(loading_cfg.Name));
    atlas->AddFontFromMemoryTTF(const_cast<unsigned char*>(eternalsonata::kPTSerifRegularTTF),
                                static_cast<int>(eternalsonata::kPTSerifRegularTTFSize), 64.0f,
                                &loading_cfg, latin_glyphs);
    // The start screen draws with it and can switch to Japanese. The atlas is
    // baked once, so only the characters its text uses, not every kanji at 64px.
    static ImVector<ImWchar> intro_glyphs;
    if (intro_glyphs.empty()) {
      ImFontGlyphRangesBuilder builder;
      builder.AddText(eternalsonata::IntroGlyphText().c_str());
      builder.AddText(eternalsonata::SaveTextGlyphs().c_str());
      builder.BuildRanges(&intro_glyphs);
    }
    MergeJapaneseFont(atlas, 64.0f, intro_glyphs.Data);
    // Fonts of mod languages, for glyphs the ones above lack. The ranges have
    // to outlive the bake; merge into both the 64px launcher font and 16px
    // overlay font so Saves and Mods screens render mod-language text.
    static std::deque<ImVector<ImWchar>> mod_glyphs;
    const auto& mod_fonts = eternalsonata::ModLanguageFonts();
    if (mod_glyphs.empty() && !mod_fonts.empty()) {
      for (const auto& font : mod_fonts) {
        ImFontGlyphRangesBuilder builder;
        builder.AddText(font.glyphs.c_str());
        mod_glyphs.emplace_back();
        builder.BuildRanges(&mod_glyphs.back());
      }
    }
    for (size_t i = 0; i < mod_fonts.size() && i < mod_glyphs.size(); ++i) {
      if (mod_glyphs[i].Size <= 1) continue;
      ImFontConfig merge;
      merge.MergeMode = true;
      atlas->AddFontFromFileTTF(mod_fonts[i].path.string().c_str(), 64.0f, &merge,
                                mod_glyphs[i].Data);
    }

    ImFontConfig cfg;
    cfg.FontDataOwnedByAtlas = false;
    atlas->AddFontFromMemoryTTF(const_cast<unsigned char*>(eternalsonata::kPTSerifRegularTTF),
                                static_cast<int>(eternalsonata::kPTSerifRegularTTFSize), 16.0f, &cfg);
    // Otherwise only the language names the settings list.
    if (REXCVAR_GET(user_language) == 2)
      MergeJapaneseFont(atlas, 16.0f, atlas->GetGlyphRangesJapanese());
    else
      MergeJapaneseFont(atlas, 16.0f, intro_glyphs.Data);
    for (size_t i = 0; i < mod_fonts.size() && i < mod_glyphs.size(); ++i) {
      if (mod_glyphs[i].Size <= 1) continue;
      ImFontConfig merge;
      merge.MergeMode = true;
      atlas->AddFontFromFileTTF(mod_fonts[i].path.string().c_str(), 16.0f, &merge,
                                mod_glyphs[i].Data);
    }
  }

  // Into the font added last. The overlays and the unlock toast draw
  // achievement names, which are Japanese when the game boots in Japanese.
  // Only when needed, since the kana and kanji ranges grow the atlas
  // considerably. Uses whatever the system ships.
  static void MergeJapaneseFont(ImFontAtlas* atlas, float size, const ImWchar* ranges) {
    static constexpr const char* kCandidates[] = {
        "C:\\Windows\\Fonts\\YuGothM.ttc",
        "C:\\Windows\\Fonts\\meiryo.ttc",
        "C:\\Windows\\Fonts\\msgothic.ttc",
        "/System/Library/Fonts/Hiragino Sans GB.ttc",
    };
    for (const char* path : kCandidates) {
      std::error_code ec;
      if (!std::filesystem::exists(path, ec))
        continue;
      ImFontConfig merge;
      merge.MergeMode = true;
      atlas->AddFontFromFileTTF(path, size, &merge, ranges);
      return;
    }
    // Android's CJK font is CFF2, which the rasterizer cannot draw.
    ImFontConfig embedded;
    embedded.MergeMode = true;
    embedded.FontDataOwnedByAtlas = false;
    atlas->AddFontFromMemoryTTF(const_cast<unsigned char*>(eternalsonata::kNotoSansJPSubsetTTF),
                                static_cast<int>(eternalsonata::kNotoSansJPSubsetTTFSize), size,
                                &embedded, ranges);
  }

  // The overlay's whole color palette is mathematically derived (see
  // rex::ui::ApplyAccentTheme) from this single accent.
  static constexpr ImVec4 kDefaultAccentColor = ImVec4(0x4F / 255.0f, 0x28 / 255.0f, 0x06 / 255.0f, 1.00f);

  void OnConfigureStyle(ImGuiStyle& imgui_style, rex::ui::Style& ui_style) override {
    (void)ui_style;
    rex::ui::ApplyAccentTheme(imgui_style, kDefaultAccentColor);
  }

  void OnPreSetup(rex::RuntimeConfig& config) override {
    rex::ui::SetUiTextProvider(&eternalsonata::SdkUiText);
    // Identifies this project to the SDK's mod manager overlay ("All" tab)
    // as the goopie.xyz `recompName` to query the public mod catalog for
    config.catalog_name = "eternalsonata";

    // Lets the SDK's AutoUpdater (F1 mod manager overlay) check
    // github.com/birabittoh/EternalSonataReprise's Releases for a newer build
    // and offer to download + apply it. "{tag}"/"{platform}" are substituted
    // by the SDK; {platform} is the SDK's own naming (win-amd64 etc.), which
    // is what the CI matrix publishes.
    config.update_asset_format = "eternalsonata-{tag}-{platform}";
    config.update_repo = "birabittoh/EternalSonataReprise";
    // Empty (updater off) unless CMake found a version; see CMakeLists.txt.
    config.game_version = ETERNALSONATA_VERSION;
    // Called after FinishGameDataPaths has latched the picked version.
    config.game_targets = eternalsonata::GameTargets;

    // The startup toast is shown from OnPreLaunchModule instead, in the
    // interface language, which mods can still add to until then.

    // Whatever plugin the config names, this project renders the guest itself.
    // Clearing it here, the last point before ReXApp decides whether to call
    // LoadGpuPlugin, leaves the SDK headless; the cvars a plugin would have
    // registered are registered by the native renderer instead.
    config.gpu_plugin.clear();
    eternalsonata::RegisterNativeRendererCvars();
  }

  void OnLoadXexImage(std::string& xex_image) override {
    xex_image = eternalsonata::MountGuestImage(runtime()->file_system());
  }

  // Runs after Runtime exists and immediately before the SDK loads mod plugins
  // and dispatches their OnCreateDialogs, which is the one window in which
  // these subscriptions are guaranteed to be in place before the first mod
  // publishes. A translation mod adds its language, claims a BTX slot and
  // translates this project's own option labels through these three events;
  // see settings.h.
  void OnPostLoadXexImage() override {
    eternalsonata::RegisterLanguageListeners(runtime()->mod_registry());

    // The achievements are a status menu screen now, so the SDK's imgui overlay
    // does not need a key of its own. Dropped here because it is the last point
    // before mod plugins load: a mod asking for F7 after this gets it, instead
    // of being reassigned around a bind nothing reaches.
    rex::ui::SetBindKey("bind_achievements", "");
  }

  void OnPreLaunchModule() override {
    // The game's own UI chrome is 23 BTX blobs inside the executable image, not
    // an asset the VFS can overlay, so those text patches are written into
    // guest memory instead of served from the cache. Here rather than in
    // OnPostSetup because the image has to be loaded first; still before the
    // guest runs, and the strings are only read once it does.
    eternalsonata::ApplyXexTextPatches(runtime());

    // One-shot toast shown top-left as the game starts.
    if (imgui_drawer()) {
      startup_hint_ = std::make_unique<rex::ui::HintToastDialog>(imgui_drawer());
      startup_hint_->Show(
          eternalsonata::Tr("settings", "startup_hint", eternalsonata::UiModeButtonName()));
    }
  }

  // Detached overlay mode: with no GPU plugin the SDK creates no presenter and
  // asks the app for a drawer instead. Returning null here is what left the
  // window without F3/F4 and every other overlay. See native_renderer_overlay.h.
  std::unique_ptr<rex::ui::ImmediateDrawer> OnCreateImmediateDrawer() override {
    return eternalsonata::CreatePlumeImmediateDrawer();
  }

  void OnPostSetup() override {
    // Languages a mod declared in its assets.toml rather than in C++. This has
    // to land before InitSettingsCaches, which latches the boot language: a
    // language registered after the latch would not be selectable this run.
    // Mods that publish the event instead already ran, back in OnCreateDialogs.
    eternalsonata::ScanModLanguages(runtime());

    // Twelve party slots: the CRT copies the save path uses run natively and
    // have to see the relocated arrays too.
    eternalsonata::InitPartyArrays(runtime());
    eternalsonata::ApplyPs3ItemTables();
    eternalsonata::ApplyPs3PianoMusic();
    eternalsonata::ApplyPs3MusicTabs();

    // Seed the GPU plugin/Vulkan device lists once here rather than every
    // time the F4 settings overlay is opened (see settings.cpp).
    eternalsonata::InitSettingsCaches();

    // With the language list final and the boot language latched, point the
    // guest at the donor BTX block if the player booted into a mod's language.
    // Before BindAssetSystem, which resolves that mod's text patches through
    // the same slot, and before the guest reads user_language at all.
    eternalsonata::ApplyBootLanguageDonorSlot();

    // The F7 achievements overlay and the unlock toast draw the catalogue the
    // SDK read out of the guest XDBF, which has entries for the five shipped
    // languages only. Overlay this language's translations onto it now that the
    // mods have published them.
    eternalsonata::ApplyAchievementTranslations(runtime());

    // Bind the window/settings file now rather than waiting for the F4 overlay
    // to be constructed, so the native Fullscreen row in the game's own Options
    // screen can apply and persist from a cold start.
    eternalsonata::BindSettingsTargets(window(), user_settings_path());

    // Wire the F3 debug overlay's "Guest" FPS line to the real guest present
    // rate. Count guest frames at the per-swap boundary; the SDK's runtime
    // uses the same callback to tick the mod registry, so chain through to
    // keep that behavior while counting. The provider is only invoked while
    // the F3 overlay is open (ImGui draw thread), so the window below is
    // single-threaded; the swap counter itself is atomic.
    auto on_guest_frame = [this] {
      runtime()->mod_registry()->DispatchTick();
      button_glyphs::Update();
      guest_swap_count_.fetch_add(1, std::memory_order_relaxed);
    };
    auto* gs = runtime()->graphics_system();
    if (gs) {
      gs->SetHostSwapCallback(on_guest_frame);
    }
    // The native renderer loads no GPU plugin, so there is no graphics system to
    // fire that callback and the same work is driven from its swap hook. Only
    // one of the two is ever live.
    eternalsonata::SetGuestFrameCallback(on_guest_frame);
    SetGuestFrameStats([this]() {
      rex::ui::FrameStats stats;
      const uint64_t count = guest_swap_count_.load(std::memory_order_relaxed);
      const auto now = std::chrono::steady_clock::now();

      // Trailing-window average over ~1s of wall time. The guest swap rate is
      // usually close to the host ImGui draw rate, so a per-frame delta
      // aliases (each UI frame catches 0 or 1 swaps -> the displayed value
      // flickers between 0 and the real rate); averaging over a window fixes
      // that.
      stats_samples_.push_back({now, count});
      const auto window = std::chrono::duration<double>(kStatsWindowSec);
      while (stats_samples_.size() > 1 &&
             std::chrono::duration<double>(now - stats_samples_.front().first) > window) {
        stats_samples_.pop_front();
      }
      const double dt = std::chrono::duration<double>(now - stats_samples_.front().first).count();
      const uint64_t frames = count - stats_samples_.front().second;
      if (dt > 0.0 && frames > 0) {
        stats.fps = static_cast<double>(frames) / dt;
        stats.frame_time_ms = dt / static_cast<double>(frames) * 1000.0;
      }
      stats.frame_count = count;
      return stats;
    });

    // The line the frame rate above does not answer: whether the frame is
    // waiting on us or on the GPU. Both halves are measured by the native
    // renderer -- the fence wait and the queue's own timestamp pair -- so the
    // verdict is a measurement, not a guess, and it is the first thing to read
    // before changing anything for speed.
    //
    // The perf-counters section (frame time graph, draw/vert/stall counts,
    // XMA, dispatch, threading, caches) only ever reads emulated-Xenos and
    // XMA-decoder counters, which nothing here touches.
    SetDebugOverlayShowPerfCounters(false);
    SetDebugOverlayDetails([]() {
      const auto bound = eternalsonata::GetFrameBoundStats();
      const bool gpu_bound = bound.verdict[0] == 'G';
      const bool present_bound = bound.verdict[0] == 'P';
      const ImVec4 colour = present_bound ? ImVec4(0.6f, 0.8f, 1.0f, 1.0f)
                            : gpu_bound   ? ImVec4(1.0f, 0.7f, 0.3f, 1.0f)
                                          : ImVec4(1.0f, 0.5f, 0.5f, 1.0f);
      ImGui::TextColored(colour, "%s", bound.verdict);
      ImGui::Text("CPU: %.2f ms busy + %.2f ms fence wait", bound.cpu_ms, bound.wait_ms);
      if (bound.gpu_valid) {
        ImGui::Text("GPU: %.2f ms", bound.gpu_ms);
      } else {
        ImGui::TextUnformatted("GPU: not timed");
      }
      ImGui::Text("Frame: %.2f ms", bound.frame_ms);
      const std::string& release = eternalsonata::TargetRelease();
      ImGui::Separator();
      ImGui::Text("Release: %s", release.empty() ? "unknown" : release.c_str());
      constexpr const char* kGameVersion = ETERNALSONATA_VERSION;
      ImGui::Text("Version: %s%s", kGameVersion[0] ? "v" : "", kGameVersion[0] ? kGameVersion : "unknown");
      ImGui::Separator();
      const std::string presence = eternalsonata::GetRoomPresence().PresenceString();
      ImGui::Text("Xbox presence: %s", presence.empty() ? "(none)" : presence.c_str());
    });

    // Discord Rich Presence: reports the field area the player is currently
    // in, updated once per guest frame (area id read from byte_8244B500 and
    // translated through the cfdata name table). See src/room_presence.h/.cpp.
    auto* ks = rex::system::kernel_state();
    eternalsonata::GetRoomPresence().Bind(ks, runtime());

    // Party state for mods: EternalSonataAddCharacterToParty and the rest of
    // src/eternalsonata_party_api.h answer "unavailable" until this runs.
    eternalsonata::BindPartySystem(runtime());

    // Battle state for mods: src/eternalsonata_battle_api.h answers
    // "unavailable" until this runs.
    eternalsonata::BindBattleSystem(runtime());
    eternalsonata::BindOverworldSystem(runtime());
    eternalsonata::BindCutsceneSystem(runtime());

    // Enemy stats and the rebalance overrides for mods:
    // src/eternalsonata_enemy_api.h answers "unavailable" until this runs.
    eternalsonata::BindEnemySystem(runtime());

    // Save state for mods: src/eternalsonata_save_api.h answers "unavailable"
    // and publishes no save event until this runs.
    eternalsonata::BindSaveSystem(runtime());

    // Granular asset replacement: collects every enabled mod's assets/ tree,
    // builds one patched image per container and serves it ahead of the mods'
    // own game/ overlays. Before the guest starts, because it remounts the game
    // data partition. See eternalsonata_asset_system.h.
    // The status menu's Trophies entry draws over the old Status icon, which is
    // an appkeep.bmd texture: register the patch before the cache is built.
    achievements_menu::RegisterIcons();
    button_glyphs::Register();

    eternalsonata::BindAssetSystem(runtime());

    // Needs the mods' text patches, which BindAssetSystem just collected.
    eternalsonata::ApplyUnavailableLanguageFallback();

    // Photo album for mods: src/eternalsonata_photo_api.h answers
    // "unavailable" and publishes no photo event until this runs.
    eternalsonata::BindPhotoSystem(runtime());

    // Piano Music unlock state for mods: src/eternalsonata_piano_music_api.h
    // answers "unavailable" and publishes no event until this runs.
    eternalsonata::BindPianoMusicSystem(runtime());

    // Music menu (OST gallery) for mods: src/eternalsonata_music_api.h answers
    // "unavailable" and publishes no event until this runs.
    eternalsonata::BindMusicSystem(runtime());

    // Inventory and Item Set for mods: src/eternalsonata_item_api.h answers
    // "unavailable" and publishes no event until this runs.
    eternalsonata::BindItemSystem(runtime());

    // Equipment for mods: src/eternalsonata_equipment_api.h answers
    // "unavailable" and publishes no event until this runs.
    eternalsonata::BindEquipmentSystem(runtime());

    // Companion app mirror: reads the systems bound above, so it comes last.
    eternalsonata::BindCompanionSystem(runtime(), imgui_drawer(), user_data_root());

    // The game's own Options settings for mods: src/eternalsonata_settings_api.h
    // answers "unavailable" and publishes no event until this runs.
    eternalsonata::BindGameSettings(runtime());

    // The script progress flags for mods: src/eternalsonata_flag_api.h answers
    // "unavailable" and publishes no event until this runs.
    eternalsonata::BindFlagSystem(runtime());

    // Modded characters declared in assets.toml, before the costumes that may
    // name them.
    eternalsonata::ScanModCharacters(runtime());

    // Costumes for mods (src/api/eternalsonata_costume_api.h), and the ones
    // mods declare in assets.toml. Before the guest, which puts them on.
    eternalsonata::BindCostumeSystem(runtime());

    // Debug tool: force-loads a field area via the F4 settings overlay's
    // "Force Load Area..." button. See force_load_area.h.
    eternalsonata::GetForceLoadArea().Bind(runtime());

    // Debug tool: per-frame override of the field leader's model handle,
    // driven by the same overlay's "Overworld Model" combo.
    eternalsonata::FieldPlayerModelOverride::Bind(runtime());

    WireShaderDebugger();

    // Guest-side frame profiler, shown and hidden by F3 alongside the SDK's own
    // debug overlay: that one says how fast the frame is, this one says why.
    // Constructed unconditionally because constructing an ImGuiDialog is what
    // registers it for input; it draws nothing, and samples nothing, until F3
    // turns it on. See src/guest_profiler.h.
    guest_profiler_overlay_ = eternalsonata::CreateGuestProfilerOverlay(imgui_drawer());

    // Constructed unconditionally, same reasoning as the profiler overlay
    // above: the constructor is what registers the back/gamepad-Back binds.
    host_menu_ = std::make_unique<eternalsonata::HostMenu>(window());

    fast_forward_key_ = eternalsonata::CreateFastForwardKey(window());
    active_input_ = eternalsonata::CreateActiveInputTracker(
        window(), static_cast<rex::input::InputSystem*>(runtime()->input_system()));

    // On-screen pad. Registered on every platform; the touch_controls cvar (on
    // by default only on Android) decides whether it is shown.
    if (auto* input_sys = static_cast<rex::input::InputSystem*>(runtime()->input_system())) {
      input_overlay_ = eternalsonata::CreateInputOverlay(imgui_drawer(), input_sys);
      auto touch = std::make_unique<eternalsonata::touch::TouchInputDriver>(nullptr, 0);
      touch->Setup();
      touch->SetLayoutProvider(&eternalsonata::BuildTouchLayout);
      touch_controls_overlay_ = std::make_unique<eternalsonata::touch::TouchControlsOverlay>(
          imgui_drawer(), touch.get(), input_sys);
      input_sys->AddDriver(std::move(touch));
    }
  }

  // The host swap chain follows the window. Only records the request: this
  // arrives on the UI thread, and every other swap chain call happens on the
  // guest thread at present time.
  void OnWindowPixelSizeChanged(uint32_t pixel_width, uint32_t pixel_height) override {
    eternalsonata::PlumeNotifyResize(pixel_width, pixel_height);
  }

  void OnShutdown() override {
    eternalsonata::ShutdownCompanionSystem();
    // Tear the host renderer down before the window goes away.
    eternalsonata::ShutdownPlumeBackend();
#if REX_PLATFORM_ANDROID
    // A deliberate quit, even seconds after starting, is no failed driver start.
    eternalsonata::MarkRendererStarted();
#endif

    // Stop the Discord presence worker and clear the presence on exit.
#if ES_DISCORD_RPC
    rex::discord_rpc::Stop();
#endif

    // Hand the process-wide timer tick back to the host.
    eternalsonata::ReleaseHostTimerResolution();
  }

  std::unique_ptr<rex::ui::ImGuiDialog> OnCreateUserSettingsOverlay() override {
    // No runtime yet on the start screen.
    auto* input = runtime() ? static_cast<rex::input::InputSystem*>(runtime()->input_system())
                            : nullptr;
    return eternalsonata::CreateSettingsDialog(imgui_drawer(), window(), user_settings_path(),
                                               config_path(), input);
  }

 private:
  // Points the SDK's F2 shader debugger at the native renderer instead of at
  // the emulated command processor, which does not exist in this build. The
  // overlay's whole data model is "a list of shaders, by hash"; this renderer's
  // shaders are the closed set in guest_shaders.bin, addressed by guest table
  // slot, so the override presents a slot where a hash would go. See
  // src/native_renderer_shader_debug.h.
  void WireShaderDebugger() {
    ShaderDebuggerOverride override;
    override.snapshot_provider = [] { return eternalsonata::GuestShaderSnapshot(); };
    override.details_provider = [](uint64_t id) { return eternalsonata::GuestShaderDetails(id); };
    override.disable_setter = [](uint64_t id, bool disabled) {
      eternalsonata::SetGuestShaderDisabled(id, disabled);
    };
    // Replacing a compiled blob under a live pipeline is not offered: the
    // pipeline cache hands out objects that the frame's command list only reads
    // at execute time, so swapping one mid-frame would retroactively change
    // draws already recorded against it. Leaving the callback unset makes the
    // dialog's "Load binary..." fail loudly rather than corrupt a frame.
    override.profiling_toggle = [](bool enabled) {
      eternalsonata::SetGuestShaderProfiling(enabled);
    };
    override.profiling_resetter = [] { eternalsonata::ResetGuestShaderProfiling(); };
    SetShaderDebuggerOverride(std::move(override));

    // The dialog persists the disable flags, but only applies them as the user
    // toggles a row. Reading the same file here means a shader switched off in
    // a previous session is off from the first frame, without the overlay ever
    // being opened.
    eternalsonata::SetGuestShaderBlacklist(
        rex::ui::ShaderDebuggerDialog::ReadShaderBlacklistFromToml(runtime()->ModDumpRoot() /
                                                                  "shaders.toml"));
  }

  std::filesystem::path user_settings_path() const { return user_data_root() / "settings.toml"; }

  // F3's guest-side half. Owned here so it lives as long as the drawer does.
  std::unique_ptr<rex::ui::ImGuiDialog> guest_profiler_overlay_;

  // F8 device list, backed by the SDK's generic input snapshot API.
  std::unique_ptr<rex::ui::ImGuiDialog> input_overlay_;
  std::unique_ptr<rex::ui::ImGuiDialog> touch_controls_overlay_;
  std::unique_ptr<rex::ui::HintToastDialog> startup_hint_;
  std::unique_ptr<rex::ui::ImGuiDialog> ui_scale_applier_;

  // Back-button entry point into the F-key overlays on touch-only devices.
  // See host_menu.h.
  std::unique_ptr<eternalsonata::HostMenu> host_menu_;
  std::unique_ptr<eternalsonata::FastForwardKey> fast_forward_key_;
  std::unique_ptr<eternalsonata::ActiveInputTracker> active_input_;

  // Guest frame present count, bumped by the per-swap callback (any thread).
  std::atomic<uint64_t> guest_swap_count_{0};
  // Trailing window of (wall time, swap count) samples for the F3 "Guest" FPS
  // line, keeping only samples within kStatsWindowSec (ImGui thread only).
  static constexpr double kStatsWindowSec = 1.0;
  std::deque<std::pair<std::chrono::steady_clock::time_point, uint64_t>> stats_samples_;
};
