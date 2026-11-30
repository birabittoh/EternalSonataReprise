// eternalsonata - status/pause menu option strip. See option_strip.cpp.
#pragma once

#include <cstdint>
#include <string>

namespace option_strip {

// Called from the sub_821F2F38 hook in eternalsonata_options.cpp, which owns
// that hook because a guest function can only be hooked once. `list` is the
// display list the interpreter is about to walk: for the status menu that is a
// writable stack copy, not the shipped list. Does nothing for other screens.
// Returns a longer heap copy to walk instead when the strip grows past eleven
// entries, or 0.
std::uint32_t MaybeEditOptionStrip(std::uint8_t* base, std::uint32_t list);

// Called from the sub_8223B780 hook in eternalsonata_options.cpp, which owns
// that hook. Returns a guest string address for the Achievements hover label
// while the strip is asking for the moved slot, or 0 to fall through.
std::uint32_t AchievementsLabelOverride(std::uint8_t* base, std::uint32_t sid);

// The same for the Scrapbook entry, when the strip has one.
std::uint32_t ScrapbookLabelOverride(std::uint8_t* base, std::uint32_t sid);

// The entry's own name, in the language the menu is drawn in, so the screen it
// opens can head itself with the same word.
std::string AchievementsWord(const std::uint8_t* base);

// A mod's [language.strings] translation of `key` for the selected language,
// encoded for the text block the menu is drawn from; empty when there is none.
std::string ModText(const std::uint8_t* base, const char* key);

}  // namespace option_strip
