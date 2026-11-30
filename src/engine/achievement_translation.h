// eternalsonata - ReXGlue Recompiled Project
//
// Translates the achievement catalogue into the language the process booted in,
// from the strings mods published (see settings.h's RegisterLanguageListeners
// and the declarative [language.strings] table in assets.toml).
//
// The catalogue comes from achievement_text.generated.h, generated from the
// XLast metadata in assets/default.xex plus the committed Japanese rows, so the
// guest image's XDBF is not read for text. A language a mod invented falls back
// to its donor's strings.

#pragma once

#include <cstdint>

#include <rex/runtime.h>
#include <rex/system/achievement_manager.h>

namespace eternalsonata {

// Registers the achievement icons and translates the catalogue into the boot
// language. Call from OnPostSetup, after the mods have registered and after
// ApplyBootLanguageDonorSlot.
void ApplyAchievementTranslations(rex::Runtime* runtime);

// Rebuilds the catalogue's text in XLanguage `language`: the title's own table
// for it (or its donor's), then every label, description and locked description
// a mod translated, then the mod-registered achievements. The F7 overlay, the
// unlock toast and the status menu all read this catalogue. Called again
// whenever the player switches language.
void RetranslateAchievements(uint32_t language);

// Resolves a mod-registered achievement's text in `language`. False when `info`
// is not one. Defined in achievement_system.cpp, which keeps what was registered.
bool TranslateCustomAchievement(rex::system::AchievementInfo& info, uint32_t language);

}  // namespace eternalsonata
