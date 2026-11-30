// eternalsonata - the status menu's Achievements screen. See achievements_menu.cpp.
#pragma once

#include <cstdint>

#include "generated/eternalsonata_init.h"

namespace achievements_menu {

// True while the Music gallery is standing in for the Achievements screen.
bool Active();

// Drops the cached row tables, so the screen is rebuilt from the host
// catalogue the next time it is opened. Called when a mod registers, removes or
// unlocks an achievement.
void InvalidateRows();

// Replaces the strip's icon art with the trophy icon in src/images/, and the
// row crystal a locked row draws with a grey one. Registers asset patches, so it
// must run before BindAssetSystem builds the cache.
void RegisterIcons();

// Called from the sub_8223B780 hook in eternalsonata_options.cpp, which owns
// that hook. While a row of the Achievements screen is being built, answers the
// row title lookup with the achievement's own name. Returns a guest string
// address, or 0 to fall through.
std::uint32_t RowTitleOverride(std::uint8_t* base, std::uint32_t blob,
                               std::uint32_t sid);

// True while this screen or the Scrapbook is up and the lookup is the Music
// gallery's heading, which the caller then resolves for TitleOverrideFor.
bool WantsTitleSwap(std::uint32_t blob, std::uint32_t sid);

// The resolved heading with its word replaced and its markup kept. Returns a
// guest string address, or 0 to leave `result` alone.
std::uint32_t TitleOverrideFor(std::uint8_t* base, std::uint32_t result);

// Shrinks the heading TitleOverrideFor named once it is built, when its word is
// wider than the plate. Called every tick; does the work once per build.
void FitHeading(PPCContext& ctx, std::uint8_t* base);

// Called from the sub_821F2F38 hook in eternalsonata_options.cpp, which owns
// that hook. While the Achievements screen is up, hands the interpreter an
// edited copy of the Music gallery's display list with the playback button
// prompts taken out. Returns the replacement list address, or 0 to leave the
// incoming one alone.
std::uint32_t MaybeSwapScreenList(std::uint8_t* base, std::uint32_t list);

// One of the seven per language Music gallery lists.
bool IsMusicScreenList(std::uint32_t list);

// Paints out the gallery tab whose widget id sits at `widget_offset` of the
// screen object (1544, 1548 or 1552).
void HideTabFrame(PPCContext& ctx, std::uint8_t* base, std::uint32_t widget_offset);

}  // namespace achievements_menu
