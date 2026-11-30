// eternalsonata - ReXGlue Recompiled Project
//
// Public C ABI letting mods add their own rows to the game's native Options
// screen (the one reachable from both the main menu and the in-game status
// screen - see eternalsonata_options.cpp, they are the same screen).
//
// A mod does NOT link against this project. Copy this header into the mod and
// resolve the entry points at runtime out of the host executable, the same way
// EternalSonataIsBattleActive is used (see room_presence.cpp):
//
//     auto reg = reinterpret_cast<EternalSonataRegisterOptionRowFn>(
//         GetProcAddress(GetModuleHandle(nullptr), "EternalSonataRegisterOptionRow"));
//     if (reg) { ... }
//
// Always null-check: a mod built against a newer host must still load on an
// older one. Check EternalSonataOptionsAbiVersion() before using anything
// added after version 1.
//
// Call from the mod's OnModuleLaunched(). Registration is only guaranteed to
// take effect if it happens before the player first opens Options; rows
// registered later appear the next time the screen is built.

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Bumped whenever anything below changes meaning. Additive changes bump the
// version; existing entry points keep their signature.
#define ETERNALSONATA_OPTIONS_ABI_VERSION 5u

// Options is paged with LB/RB. Page 1 is the Options screen proper (volumes,
// subtitles, languages), page 2 the button-configuration screen with the
// control rows below it, page 3 graphics, page 4 display, page 5 balance,
// page 6 battle timing, page 7 platform and page 8 system (Discord, updates,
// Quit Game). Mod rows get pages of their own from page 9 on (ETERNALSONATA_PAGE_MODS + n): a row registered
// by a mod goes to the first of them with room, and a new page opens whenever
// the last one fills, so there is no limit on how many rows mods add. Move a
// row with EternalSonataSetOptionRowPage. Version 4 hosts start mods pages at
// page 6, version 3 hosts at page 5, version 2 hosts at page 3, version 1 hosts
// put mod rows on page 2.
enum {
  ETERNALSONATA_PAGE_GAME = 0,
  ETERNALSONATA_PAGE_CONTROLS = 1,
  ETERNALSONATA_PAGE_GRAPHICS = 2,
  ETERNALSONATA_PAGE_DISPLAY = 3,
  ETERNALSONATA_PAGE_BALANCE = 4,
  ETERNALSONATA_PAGE_BATTLE = 5,
  ETERNALSONATA_PAGE_PLATFORM = 6,
  ETERNALSONATA_PAGE_SYSTEM = 7,
  ETERNALSONATA_PAGE_MODS = 8
};

// Language slots. The first six match the Options display lists the game ships
// (see kOptionsListByLang in eternalsonata_options.cpp); the rest are for
// languages a mod added, which take the next free slot in registration order.
// Slot n is the n'th entry of settings.h's GetLanguageOptions(), so a mod that
// wants to translate a row into a language it added should ask which slot that
// language ended up in rather than assuming one.
//
// The count is capped by ETERNALSONATA_MAX_ROW_VALUES rather than by memory:
// the built-in Text row draws one value per language side by side on one line,
// and that is where they stop fitting.
enum {
  ETERNALSONATA_LANG_EN = 0,
  ETERNALSONATA_LANG_DE = 1,
  ETERNALSONATA_LANG_FR = 2,
  ETERNALSONATA_LANG_ES = 3,
  ETERNALSONATA_LANG_IT = 4,
  ETERNALSONATA_LANG_JA = 5,
  ETERNALSONATA_LANG_BUILTIN_COUNT = 6,
  ETERNALSONATA_LANG_COUNT = 9
};

// Returns the currently selected value, as a 0-based index into the `values`
// array the row was registered with. Called when the screen is built and
// whenever the highlight needs repositioning, so it must be cheap and must not
// block. `user` is the pointer passed to EternalSonataRegisterOptionRow.
typedef int (*EternalSonataOptionGetFn)(void* user);

// Applies a newly chosen value. Called on the guest thread that is running the
// menu, from inside the cursor-update hook - do not block, and do not re-enter
// the options API from here.
typedef void (*EternalSonataOptionSetFn)(int index, void* user);

// Registers one row. Returns the new row's index (>= 0), or -1 if the row was
// rejected: null/empty label, value_count outside 1..ETERNALSONATA_MAX_ROW_VALUES,
// or null callbacks.
//
// `label` and the strings in `values` are copied; the caller keeps ownership.
// Text is single-byte (CP1252/Latin-1), NOT UTF-8 - the game's font draws one
// glyph per byte, so a UTF-8 accented character renders as two garbled glyphs.
// Write "\xE9" rather than "é".
//
// `label` is used for every language. Call EternalSonataSetOptionRowLabel for
// each language you actually translate; untranslated languages keep `label`.
// The same goes for values: the strings given here are used in every language
// until EternalSonataSetOptionValue translates one. The built-in rows leave
// theirs untranslated, since FPS figures and resolution names conventionally
// are - but a row whose values are words should not be showing them in English
// on an Italian menu.
//
// Keep values short. They are drawn side by side on one line, sharing about
// 630px. Columns are spaced evenly when that fits (200px each for two or three
// values, ~157px for four, ~126px for five) and follow the values' own lengths
// when it does not. Either way the budget is finite - that is why the built-in
// Text row draws "EN" / "DE" / ... rather than language names. A label has
// about 13 characters before it reaches the value column.
//
// Row capacity is per page, and it is the game's, not ours: a selectable
// group's item array is pre-allocated with 10 slots, of which page 1's stock
// Subtitles and Voice rows take 2 and page 2's three button rows take 3. That
// leaves ETERNALSONATA_MAX_OPTION_ROWS rows on page 1 and one fewer on page 2,
// built-in rows included. Pages 3 on have no stock rows and hold
// ETERNALSONATA_MAX_MODS_PAGE_ROWS, which is what fits above the hint line.
// Registration only fails on bad arguments, since a full mods page just opens
// the next one.
#define ETERNALSONATA_MAX_OPTION_ROWS 8
#define ETERNALSONATA_MAX_MODS_PAGE_ROWS 9
#define ETERNALSONATA_MAX_ROW_VALUES 9

typedef int (*EternalSonataRegisterOptionRowFn)(const char* label,
                                               const char* const* values,
                                               int value_count,
                                               EternalSonataOptionGetFn get,
                                               EternalSonataOptionSetFn set,
                                               void* user);

// Overrides `row`'s label for one language. Returns false for an unknown row
// index, an out-of-range language, or a null label. Safe to call after
// registration and after the screen has been built - labels are rewritten on
// every Options entry, so a change takes effect the next time it opens.
typedef int (*EternalSonataSetOptionRowLabelFn)(int row, int language,
                                                const char* label);

// Sets one value of one row for one language: its text, its highlight bar
// width, or both. Returns false for an unknown row or value index, an
// out-of-range language, or a negative width.
//
// `text` may be null to change only the width - two languages can spell a value
// the same and still need different bars. A language left unset falls back to
// the string the row was registered with, exactly as labels do.
//
// `bar_width` is in thousandths of the game's own highlight bar, and applies
// while this value is the selected one, so a row's bar resizes as the player
// moves through its values. 0 (the default) means "work it out": the row gets
// one width covering its longest value, which is 150 thousandths per character
// with a floor of 450. Reach for an explicit width when that estimate reads
// wrong - it assumes a fixed-width font, and the game's is not.
//
// Safe to call after registration and after the screen has been built: values
// are rewritten on every Options entry, so a change shows up the next time it
// opens.
typedef int (*EternalSonataSetOptionValueFn)(int row, int value, int language,
                                             const char* text, int bar_width);

// Moves `row` to another page (ETERNALSONATA_PAGE_*, or ETERNALSONATA_PAGE_MODS
// + n). Returns false for an unknown row, a destination page that is already
// full, or a mods page past the one after the last that has rows (it could not
// be reached with RB).
// Safe to call any time; the move shows up the next time each page is built.
typedef int (*EternalSonataSetOptionRowPageFn)(int row, int page);

// Writes the readout drawn beside a slider for step `index` into `out` (NUL
// terminated, at most `out_size` bytes, single-byte text like labels) and
// returns its length. Keep it under ETERNALSONATA_MAX_SLIDER_TEXT characters;
// a longer one is not drawn. Same threading rules as EternalSonataOptionGetFn.
typedef int (*EternalSonataOptionTextFn)(int index, char* out, int out_size, void* user);

#define ETERNALSONATA_MAX_SLIDER_STEPS 1001
#define ETERNALSONATA_MAX_SLIDER_TEXT 31

// Registers a slider row (ABI version 3): the game's own volume gauge, moved
// one step per left/right and repeating while a direction is held. get/set
// speak a step index from 0 to `steps` - 1, and the gauge fills in proportion
// to it. `text` may be null, in which case the readout is the step index.
// Returns the row index, or -1 for a null/empty label, null get/set, or
// `steps` outside 2..ETERNALSONATA_MAX_SLIDER_STEPS. Placement, labels and
// paging work as for EternalSonataRegisterOptionRow; a slider has no values,
// so EternalSonataSetOptionValue refuses it.
// Registers an ON/OFF row (ABI version 3) drawn with the game's own localised
// ON and OFF, like the built-in toggles. `get` returns non-zero for ON; `set`
// receives 1 for ON and 0 for OFF. Returns the row index, or -1 for a
// null/empty label or null get/set. Placement, labels and paging work as for
// EternalSonataRegisterOptionRow.
typedef int (*EternalSonataToggleGetFn)(void* user);
typedef void (*EternalSonataToggleSetFn)(int on, void* user);
typedef int (*EternalSonataRegisterOptionToggleFn)(const char* label,
                                                  EternalSonataToggleGetFn get,
                                                  EternalSonataToggleSetFn set,
                                                  void* user);

typedef int (*EternalSonataRegisterOptionSliderFn)(const char* label, int steps,
                                                  EternalSonataOptionGetFn get,
                                                  EternalSonataOptionSetFn set,
                                                  EternalSonataOptionTextFn text,
                                                  void* user);

// Host ABI version, so a mod can tell what it is talking to.
typedef uint32_t (*EternalSonataOptionsAbiVersionFn)(void);

#ifdef __cplusplus
}  // extern "C"
#endif
