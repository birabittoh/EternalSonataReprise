#include "generated/eternalsonata_init.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "eternalsonata_options_api.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <rex/cvar.h>
#include <rex/system/mod_plugin.h>

#include "eternalsonata_asset_container.h"
#include "eternalsonata_hooks_internal.h"
#include "field_player_model_override.h"
#include "item_system.h"
#include "achievements_menu.h"
#include "option_strip.h"
#include "party_shop_menu.h"
#include "party_status_menu.h"
#include "companion_system.h"
#include "party_system.h"
#include "ps3_item_tables.h"
#include "ps3_piano_music.h"
#include "scrapbook_menu.h"
#include "save_system.h"
#include "score_piece_marks.h"
#include "settings.h"
#include "ui_text.h"
#include "ui_language.h"

// Cvars read below. Defined (and persisted) in settings.cpp. The rows' own
// values go through the settings.cpp accessors or the cvar registry.
REXCVAR_DECLARE(bool, menu_scan);

// ---------------------------------------------------------------------------
// Native option rows in the Options screen
// ---------------------------------------------------------------------------
//
// Screens are static display lists walked by sub_821F2F38 (full derivation in
// docs/debug-hooks.md §14): a stream of variable-length records, each tagged
// at +0 with `type = index * 100`, dispatched through word_82082428 and ended
// by a record whose type is 0xFFFF. A text label is type 200, 0x28 bytes, with
// a BTX string id at +4 and absolute X/Y at +8/+0xC.
//
// Because every record carries its own absolute position, rows can simply be
// appended: we copy the Options list, add a label + N value text records per
// row before a fresh terminator, and point the interpreter at the copy. The
// records use synthetic string ids that no BTX block defines, and the
// sub_8223B780 hook below answers them directly - so no game data is repacked
// and no asset has to be rebuilt.
//
// Rows are registry-driven (Rows() below): each has a label, an ordered
// list of values (drawn side by side, exactly as the stock two-option rows
// do), and get/set callbacks that resolve to whichever index is active. A
// value can either author its own literal text (for values with no stock
// analogue, e.g. "60 FPS") or reuse a stock BTX id (for "Si"/"NO", which stay
// localised for free). See docs/debug-hooks.md §14 for the underlying RE.

namespace {

// The Options display list is duplicated once per language - same byte
// layout, different address - rather than sharing one list with
// language-independent string ids the way BTX text lookups do. Live-tested
// 2026-08-06 by watching sub_821F2F38's actual argument per language (ids
// found empirically, not derivable from the language byte's own switch below -
// this is a different value entirely, an argument computed by the screen's
// caller). Indexed by LanguageIndex() below: en, de, fr, es, it, ja. The
// Japanese ones were read off sub_821EC050's language switch instead.
constexpr u32 kOptionsListByLang[6] = {
    0x8202F388u,  // en
    0x820723F8u,  // de
    0x82068648u,  // fr
    0x8206D520u,  // es
    0x8205E880u,  // it
    0x82059970u,  // ja
};
constexpr u32 kOptionsListBytes = 0x868u;  // up to, excluding, its terminator

// The Japanese Options list carries two extra 0xC byte type 707 records near
// its top; everything after them is the other lists' layout, so every offset
// into page 1 is measured from past them.
constexpr u32 kOptionsListLead[6] = {0, 0, 0, 0, 0, 0x18u};

// The button-configuration screen - the *second* page of Options, reached with
// RB - is built by the very same interpreter. sub_822028C8 (menu state 6) calls
// sub_821EC050(root, 20, 0), and sub_821EC050 is a 25-way jump table
// (word_82082468, base loc_821EC160) whose every arm picks a display list by
// language and hands it to sub_821F2F38. Screen 8 is Options, screen 20 is the
// button config; the arm for 20 is at 0x821ECB88 and the five addresses below
// are read straight out of it, in the same language order as
// kOptionsListByLang.
//
// This is what makes page 2 tractable at all: it is not a special
// programmatically-built screen, it is a display list exactly like page 1, so
// the splice that already works there works here unchanged. (sub_822028C8 does
// go on to *position* three objects itself, but only the three stock rows'
// value markers - ids 0/1/2 - which is why our records must never renumber
// them; see the ordering rule in EnsurePageRows.)
constexpr u32 kButtonsListByLang[6] = {
    0x8202FBF8u,  // en
    0x82072C68u,  // de
    0x82068EB8u,  // fr
    0x8206DD90u,  // es
    0x8205F108u,  // it
    0x8205A1F8u,  // ja
};
constexpr u32 kButtonsListBytes = 0x460u;

// Splice point: just past the whole Subtitles row group - its label
// (0x8205EF64), the "Si" and "NO" value records, and the type-600 underline -
// i.e. guest 0x8205EFEC. Subtitles is the closest analogue to what we are
// adding (a boolean row), so inserting here puts our records in exactly the
// drawing state the real rows are in. Appending at the end of the list instead
// made the label render offset from its own cursor position.
constexpr u32 kInsertOffset = 0x76Cu;

// Page 2's splice point: 0x408, immediately after the last record that draws
// anything and immediately before the selection block ({2101, 1500, group id,
// 1502 x3, 1501, 1503}). The record ending right there is the type-200 hint
// line at record y 490, so our records inherit a plain text drawing state -
// the same condition the page-1 splice point was chosen for.
//
// Page 2's own three rows sit at record y 25/75/125, and the hint line at 490,
// so rows appended from 175 down have room for six before they would collide.
constexpr u32 kButtonsInsertOffset = 0x408u;
constexpr u32 kTextRecord = 200u;          // type 200 = text label
constexpr u32 kTextRecordBytes = 0x28u;
// Type 100 is a whole family: its handler at 0x821F35DC sub-dispatches on
// `type - 100` across 21 shapes (word_820823E0). Plain 100 is the highlight
// bar, {100, sprite, height, y, 1000, 1000, -1}, 0x1C bytes.
//
// `+4` is NOT an X coordinate. The handler at 0x821F3610 loads it with `lwz`
// and passes it to sub_821EF0E8 as an integer, while `+8` and `+0xC` go
// through fcfid into floats - so +4 is a sprite/resource id, and a bar carries
// no authored X at all (the row handler positions it). Writing a coordinate
// there makes sub_821EF0E8 fail, and it stores its -1 into the id array while
// still bumping the count - which crashes the per-frame walk a few seconds
// later. Reuse the game's own sprite id.
constexpr u32 kIconRecord = 100u;
constexpr u32 kIconRecordBytes = 0x1Cu;

// Type 600 is the grey rule between rows: {600, x, y, width}, 0x10 bytes,
// emitted last in a row's group. The stock Subtitles one at 0x75C is
// {600, 120, 328, 950} against a row whose text sits at y=285 - so a rule is
// drawn 43px below its own row's text and spans the full menu width, whatever
// that row's label and values are.
//
// They separate rather than underline: every stock row group ends with one
// EXCEPT the last row of a section (the row at y=335, the one directly above
// ours, has no 600 record). So each rule is really "above the next row", which
// is why we emit ours above each row rather than below - that gives the
// previously-last stock row the separator it now needs, and correctly leaves
// no rule under our own bottom row.
//
// A 600 record creates no entry in the screen's id array (that is the "creates
// nothing at all" note above - it is a draw command, not an object), which is
// why adding these is safe: unlike a type-100 record they cannot renumber the
// highlight bars.
constexpr u32 kSepRecordOffset = 0x75Cu;
constexpr u32 kSepRecordBytes = 0x10u;
constexpr u32 kSepYOffset = 0x08u;  // y within the record

// The bar is a **type-110** record - the 100 family, subtype 10 - at list
// offset 0x6C4: {110, 234, 490, 285, 1000, 1000, -1}. Sprite 234, x 490 (the
// left option's column) and y 285 (the row's own display y). It sits *before*
// the row's text, because the bar draws behind it.
//
// Two wrong turns, recorded so they are not repeated:
//   - type 600 ({600, 120, 328, 950} at 0x75C) creates nothing at all - the id
//     count did not even move. It is the underline, as originally named.
//   - type 100 subtype 0 ({100, 350, ...} at 0x76C) is the small subtitle
//     ICON, one per row. Right family, wrong subtype.
// Only the 100 family creates entries in the id array; text (200) and 600 do
// not, which is why our three text records never disturbed the row indices.
// Clone the whole stock block, not just the bar record. A bar on its own comes
// out visibly darker than the stock ones: the {2101, 2100, 1} record before it
// sets the draw state the type-100 family handler branches on (the r27 test at
// 0x821F3610), and the {2} after it restores that state. Emitting the bar
// outside the pair leaves it drawing with whatever blend the preceding icon
// record left behind.
constexpr u32 kBarRecordOffset = 0x6B8u;  // {2101,2100,1} + bar + {2}
constexpr u32 kBarRecordBytes = 0x2Cu;
// The 1 in {2100, 1} picks which of the screen's parent objects the bar hangs
// from, and the close animation slides those parents, not the bars. The
// interpreter skips a 2100 past the screen's parent count, so page 2, which
// has only parent 0, got parentless bars that stayed put while it closed.
constexpr u32 kBarBlockParentOffset = 0x08u;

// The volume gauge, as page 1 draws its three: a **type-1200** record,
// {1200, x, y, max}, 0x10 bytes, immediately followed by the **type-300**
// record that draws the number beside it, {300, initial value, x, y, ...},
// 0x1C bytes. One 0x2C clone from list offset 0x3E0 covers both.
//
// x/y are in the same space a text record's are (the Music label sits at y 135,
// its gauge at 133). The number's own x/y must be moved with the gauge's or it
// stays at the stock 1020/133, off in the corner of the screen.
//
// The pair is bracketed by two **type-3000** records, {3000, layer}, which set
// the layer bias sub_821F1B48 builds the object with; the interpreter zeroes
// that byte on entry, so a gauge outside the pair draws on the wrong layer.
constexpr u32 kSliderRecordOffset = 0x3E0u;
constexpr u32 kSliderRecordBytes = 0x2Cu;
// The gauge's maximum, and the only thing its bar geometry is scaled by:
// sub_8220F4A8 turns it into pixels per unit once, at creation, so a maximum
// written to the object afterwards moves the readout but not the bar. The
// type-1200 dispatch at 0x821F5CE0 hands this field over as both the maximum
// and the starting value.
constexpr u32 kSliderMaxOffset = 0x0Cu;
constexpr u32 kSliderXOffset = 0x04u;
constexpr u32 kSliderYOffset = 0x08u;
constexpr u32 kSliderNumXOffset = 0x18u;
constexpr u32 kSliderNumYOffset = 0x1Cu;
// sub_821F00F0 lays the number's box out for this many characters, 1 to 10.
// The stock 3 is exactly "100", one short of "100%".
constexpr u32 kSliderNumWidthOffset = 0x28u;
constexpr u32 kSliderNumWidth = 4u;
constexpr u32 kSliderNumWidthMax = 10u;
constexpr u32 kLayerRecord = 3000u;
constexpr u32 kLayerRecordBytes = 0x08u;
constexpr u32 kSliderLayer = 3u;  // what the stock pair opens with
// A gauge's record y against its row's text y, from the stock Music row.
constexpr int32_t kSliderRecordDY = -2;
// Each kind appends its object id to a `-1`-terminated table on the screen, so
// ours are the last entries of each, the same rule the highlight bars follow.
// The gauge table has three slots, counted at +1540, and sub_821F1B48 refuses a
// fourth gauge; past that ours go to a table of our own (see GaugeIds).
//
// The menu manager's heap caps the total across every screen at once; it is
// grown for us, see kVolContHeapSize.
constexpr u32 kScreenSliderIds = 1528u;
constexpr u32 kScreenSliderNumIds = 644u;
constexpr u32 kScreenSliderCount = 3u;
constexpr u32 kScreenSliderCountByte = 1540u;
constexpr u32 kScreenNumberMax = 48u;  // sub_821F00F0 refuses a 49th
// The number is written by sub_821D3AC8(registry, object, value), which formats
// it as decimal into +8 of a node on the chain at dword_82557568 (linked at
// +932, keyed by the object at +0) and marks the node dirty.
constexpr u32 kTextNodeHead = 0x82557568u;
constexpr u32 kTextNodeNext = 932u;
constexpr u32 kTextNodeBuffer = 8u;
constexpr u32 kTextNodeWalkMax = 4096u;
constexpr u32 kNumberRegistry = 0x82555690u;
// sub_821D2600 copies the text to +8; the next field is the position at +408.
constexpr u32 kReadoutMaxChars = 400u;
// The text box's width and height, (size + 4) * chars / 2 and size + 5.
constexpr u32 kTextNodeWidth = 844u;
constexpr u32 kTextNodeHeight = 846u;
static_assert(ETERNALSONATA_MAX_SLIDER_TEXT < kReadoutMaxChars, "a mod readout fits the buffer");
// Live gauge object: maximum, current value.
constexpr u32 kSliderObjMaxOffset = 100u;
constexpr u32 kSliderObjValueOffset = 104u;
// Vertical correction applied to every bar, on top of the record-to-runtime
// offset. It began as the compensation for the bar's height scale (see below)
// and now also absorbs the taller quad these bars are given (kBarQuadHalfHeight),
// which a top-anchored sprite does not centre for us.
constexpr int32_t kBarShrinkFixup = 24;

// The same, horizontally, applied to every bar. The quad starts at x 0 and
// grows rightwards, so the bar's left edge does not move when it is resized,
// and it sits a few pixels left of where the values read best.
constexpr int32_t kBarOffsetX = 6;
constexpr u32 kBarBlockXOffset = 0x14u;   // the bar record's x within the block
constexpr u32 kBarBlockYOffset = 0x18u;   // the bar record's y within the block
// +0x10 / +0x14 of a type-100-family record are a size scale in thousandths
// (the stock records carry 1000, and the two at list offset 0x580 carry 949).
constexpr u32 kBarBlockWOffset = 0x1Cu;
constexpr u32 kBarBlockHOffset = 0x20u;
// Bar placement, taken from the game rather than measured.
//
// sub_82200FE8 is the Options screen init, and it places every bar itself with
// sub_82178A88 - an instant set - so the y authored in the display-list record
// never decides where a bar ends up. That is why the record's y could not be
// made to agree with the runtime one: there are two coordinate spaces, and the
// record is in neither.
//
//   slot   init x                         init y   handler y (sub_82201620)
//   +84    base + 200*(1-byte_8243FBFC)      895      155
//   +88    base + 200*dword_8243F368         945      205
//   +92    base + 200*(BYTE2(FC04)^1)       1205      465
//   +120   base + 200*(1-BYTE1(FC04))       1155      415
//
// The two spaces differ by a constant 740 on every row. Rows follow Subtitles
// (415) and Voce (465) on the same 50px pitch, so row r's handler-space y is
// 515 + 50*r and its init-space y is that + 740. The x formula is the same in
// both spaces: base + 200 * value_index.
//
// Bar size: 650 x 800 thousandths of the stock bar, measured against the real
// rows. +0x10 / +0x14 of a type-100-family record are that scale (the stock
// records carry 1000; the two at list offset 0x580 carry 949).
// Dumping the stock Subtitles bar object next to ours (see DumpHighlightBars)
// showed them identical but for two things: y, differing by exactly the 100 of
// two row pitches, and the scale at +0x4C/+0x50 - 1.0/1.0 stock against our
// 0.65/0.80. So the leftover "few pixels too high" is entirely the height
// scale: the sprite is anchored at its top, so shrinking it lifts the bottom
// edge and the bar's centre rises by (1 - scale) * height / 2. The correction
// is 7px, settled against the real rows - close to the 5px a 50px-tall bar
// would predict, so the sprite is a little taller than the row pitch. Applied
// to every y value so they stay in step.
constexpr int32_t kBarHeight = 800;

// Where the thousandths a bar record carries end up on the object itself: its
// x scale. Read back live (a 450-thousandths record showed 0.45 here) while
// chasing why our bars spawned off-position. Writing it is what lets a bar
// change width as the selection moves - see MoveOptionBar.
constexpr u32 kBarObjScaleXOffset = 0x4Cu;

// There is NO horizontal twin of kBarShrinkFixup, and that is a measured
// result rather than an oversight. The obvious model - sprite anchored at its
// left edge, so narrowing it pulls its centre left by (1 - scale) * width / 2,
// exactly as narrowing it vertically raises the centre - was tried and is
// wrong: applied to every row it threw the Text row far right and moved
// Resolution visibly off too, when Resolution had been correct without it. So
// the bar and its value share a left edge, whatever the bar's width scale, and
// the width scale does not move it.
//
// What remains is a per-row nudge, below, for the one row where the bar still
// does not sit where it should.

// Moving the bar. sub_82201620 does exactly this on every value change:
//   sub_82179F78(&dword_824CF500, id, &{x, y, 0}, 0.0, 14.0, 14.0, 14.0)
// with r10 = 15 (the call site at 0x82201B34 sets it; it lands in the params
// block as a mode field, so it is not optional). The two float constants are
// flt_82016120 = 0.0 and flt_820AAC3C = 14.0, read out of the image.
//
// x = base + 200 * value_index, where base is language dependent, and the
// runtime y is the record's display y + 130 (stock: record 285 -> move 415).
constexpr u32 kTextRegistry = 0x824CF500u;
constexpr u32 kBarMoveMode = 15u;
constexpr double kBarMoveSpeed = 14.0;
constexpr int32_t kBarColumnStride = 200;
constexpr u32 kLanguage = 0x8243D370u;

constexpr u32 kListTerminator = 0x0000FFFFu;

// Row layout: 50px pitch, matching the stock rows' own pitch on both pages.
constexpr int32_t kRowYStep = 50;
constexpr int32_t kRowXLabel = 120;   // same in every language (verified: label x doesn't shift)
// The value column's *base* x is per-language (Italian/French 490, English
// 440, ... - confirmed 2026-08-06 by diffing the stock Subtitles record
// across languages), so it is read at runtime from that very record rather
// than hardcoded; hardcoding it (as this constant briefly was) is what put
// every non-Italian/French row's values visibly right of the real column.
// The 200px stride between columns does not shift, only the base does.
constexpr u32 kSubtitlesValue1Offset = 0x70Cu;  // "Yes" text record, right after Subtitles' label
// A row's synthetic BTX ids are laid out label-then-values inside one stride
// of kRowSidStride, so the stride is what caps values per row.
constexpr u32 kMaxRowValues = ETERNALSONATA_MAX_ROW_VALUES;

// Hard ceiling on rows *per page*, set by the game rather than by us: a
// selectable group's item array is pre-allocated with 10 slots (see the cursor
// hook near the end of this file), and each page's stock rows already occupy
// some of them. Registration past a page's share is refused.
constexpr u32 kSelectableSlots = 10;
constexpr u32 kMaxOptionRows = ETERNALSONATA_MAX_OPTION_ROWS;

// ---------------------------------------------------------------------------
// The two pages
// ---------------------------------------------------------------------------
//
// Options is two pages: the Options screen proper (menu state 3, LB/RB paired
// with) and the button-configuration screen (state 7). Both are display lists
// walked by sub_821F2F38, so one implementation drives both; everything that
// differs between them is a field below.
//
// Which page is on screen is read every frame from byte_8243F3C0, the menu
// state machine's own state byte (sub_821DCC08 dispatches on it). That is the
// only honest signal available: screens are pushed and popped without being
// rebuilt - LB from page 2 just pops the depth, nothing re-runs the
// interpreter - so a flag edge-triggered off the build hook goes stale the
// moment the player pages back and forth.
constexpr u32 kMenuState = 0x8243F3C0u;
constexpr u8 kStateOptionRows = 3;   // sub_82201620, page 1's row handler
constexpr u8 kStateOptionSlider = 11;  // sub_82201FB0, page 1's slider handler
constexpr u8 kStateButtons = 7;      // sub_82202CB0, page 2's handler

// Every page from kPageGraphics on is a rebuild of the button screen (see the
// page turn hooks at the end of this file), so they share page 2's lists and
// state bytes. Graphics, Balance and Platform are ours; from kPageMods on they belong to
// mods, and there are as many as their rows need.
enum PageId {
  kPageOptions = 0,
  kPageButtons = 1,
  kPageGraphics = 2,
  kPageDisplay = 3,
  kPageBalance = 4,
  kPageBattle = 5,
  kPagePlatform = 6,
  kPageSystem = 7,
  kPageMods = 8
};
constexpr int kFixedPages = kPageGraphics;  // pages with lists of their own
static_assert(int{kPageMods} == int{ETERNALSONATA_PAGE_MODS}, "page ids are the ABI's");
static_assert(int{kPageGraphics} == int{ETERNALSONATA_PAGE_GRAPHICS}, "page ids are the ABI's");
static_assert(int{kPageDisplay} == int{ETERNALSONATA_PAGE_DISPLAY}, "page ids are the ABI's");
static_assert(int{kPageBalance} == int{ETERNALSONATA_PAGE_BALANCE}, "page ids are the ABI's");
static_assert(int{kPageBattle} == int{ETERNALSONATA_PAGE_BATTLE}, "page ids are the ABI's");
static_assert(int{kPagePlatform} == int{ETERNALSONATA_PAGE_PLATFORM}, "page ids are the ABI's");
static_assert(int{kPageSystem} == int{ETERNALSONATA_PAGE_SYSTEM}, "page ids are the ABI's");

// A page drawn over page 2's screen with its button rows hidden.
bool IsExtraPage(int page) { return page >= kPageGraphics; }

struct PageLayout {
  // Display list, one address per language (same order as LanguageIndex).
  const u32* lists;
  u32 list_bytes;       // up to, excluding, the terminator
  u32 insert_offset;    // where our text/separator records are spliced in
  // Stock bytes copied between our text records and our bar records. Bars
  // create entries in the screen's id array and the game indexes that array
  // positionally, so every stock object-creating record must be emitted before
  // ours. On page 1 that means stepping over the icon record that sits at the
  // splice point; on page 2 the splice point is already past the last one.
  u32 bar_skip_bytes;
  u32 group_id;         // selectable group holding the page's rows
  u32 stock_rows;       // rows the group ships with
  // Y of the group's last stock selectable item on the main menu, which is the
  // screen every constant here was measured against. Not used to *find* the
  // group (the live value is read for that); it is the reference the live one
  // is compared against, so a screen that sits elsewhere shifts the bars by the
  // difference. See BarY.
  int32_t stock_item_yn;
  int32_t first_row_y;    // record y of our first row
  // Cue id played when one of our rows changes value. The stock handlers
  // disagree - sub_82201620 plays 5 on page 1, sub_82202CB0 plays 4 on page 2 -
  // but our rows are the same kind of row on both pages, so they deliberately
  // play page 1's cue everywhere. Page 2's own cue belongs to its button
  // remapping, which is a different interaction. Kept per page so a row can go
  // back to matching its screen if that ever reads better.
  u32 change_sfx;
  u32 bar_parent;  // parent object the page's own bars hang from
};

constexpr PageLayout kPages[] = {
    // Page 1: rows appended below Voce (record y 335, 385; menu_layouts.txt
    // moves the stock rows down one pitch to fit Master Volume).
    {kOptionsListByLang, kOptionsListBytes, kInsertOffset, kIconRecordBytes, 2,
     2, 530, 435, 5, 1},
    // Page 2: rows appended below the three button rows (record y 25/75/125,
    // selectable items at 165/215/265).
    {kButtonsListByLang, kButtonsListBytes, kButtonsInsertOffset, 0, 1, 3, 265,
     175, 5, 0},
    // Pages 3 on: page 2's screen with its button rows hidden, so rows start
    // where those did and the group holds only ours. stock_item_yn is the item
    // one pitch above the first row.
    {kButtonsListByLang, kButtonsListBytes, kButtonsInsertOffset, 0, 1, 0, 115,
     25, 5, 0},
};

const PageLayout& Layout(int page) { return kPages[std::min(page, int{kPageGraphics})]; }

// An extra page starts its rows where page 2's button rows were, which leaves
// room for one more above the hint line than the other pages have.
constexpr u32 kModsPageMaxRows = ETERNALSONATA_MAX_MODS_PAGE_ROWS;
static_assert(kModsPageMaxRows <= kSelectableSlots, "a group holds 10 items");

u32 PageMaxRows(int page) {
  if (IsExtraPage(page)) {
    return kModsPageMaxRows;
  }
  return std::min(kSelectableSlots - Layout(page).stock_rows, kMaxOptionRows);
}


// Synthetic BTX ids, far above any real entry (the xex block defines 211) so
// they can never collide with a genuine lookup. Row r's label is
// kRowSidBase + kRowSidStride*r; its value i is one past that, +i.
constexpr u32 kRowSidBase = 900u;
constexpr u32 kRowSidStride = 12u;
// The last id of a row's stride is its "(Restart)" marker (see
// kLabelRestartMarker), so a stride has to hold the label, every value, and
// that one extra string.
constexpr u32 kRowSidMarker = kRowSidStride - 1u;
static_assert(kMaxRowValues + 2 <= kRowSidStride,
              "a row's label, values and restart marker must fit inside one "
              "synthetic-id stride");

// Row labels are authored text with no stock BTX analogue, so each language
// carries its own, from the [options] table of res/lang.
// Two different counts, and conflating them reads past the end of the slot
// tables below.
//
// kGuestListCount is the game's: six display lists per page, one per shipped
// language (kOptionsListByLang / kButtonsListByLang). It is fixed forever,
// because the lists are addresses in the xex.
//
// kLanguageCount is ours: how many languages a row can carry a translated label
// or value for, which now includes the ones mods add (see settings.h's
// GetLanguageOptions). A mod-added language still *draws* through one of the
// six guest lists, the one its donor BTX slot belongs to.
constexpr int kGuestListCount = static_cast<int>(std::size(kOptionsListByLang));
constexpr int kLanguageCount = ETERNALSONATA_LANG_COUNT;
static_assert(kGuestListCount == ETERNALSONATA_LANG_BUILTIN_COUNT,
              "the built-in language slots are the game's own display lists");

// A key into the [options] table of res/lang. The text is UTF-8 there and is
// brought down to each slot's block encoding when a row is built.
struct LocalizedLabel {
  const char* key;
};

constexpr int kJapanese = ETERNALSONATA_LANG_JA;

// The res/lang code and BTX block of each built-in slot, in display list order.
constexpr const char* kSlotCode[kGuestListCount] = {"en", "de", "fr", "es", "it", "ja"};
constexpr const char* kSlotBlock[kGuestListCount] = {"USA ", "DEU ", "FRA ", "ESP ", "ITA ", "JPN "};

const char* LabelUtf8(const LocalizedLabel& label, int lang) {
  if (!label.key || lang < 0 || lang >= kGuestListCount) {
    return nullptr;
  }
  return eternalsonata::TrIn(kSlotCode[lang], "options", label.key);
}

bool HasText(const LocalizedLabel& label, int lang) { return LabelUtf8(label, lang) != nullptr; }

std::string LabelText(const LocalizedLabel& label, int lang) {
  const char* utf8 = LabelUtf8(label, lang);
  if (!utf8) {
    return "";
  }
  std::string out, error;
  if (!eternalsonata::assets::TranscodeToGameEncoding(utf8, kSlotBlock[lang], out, &error)) {
    REXLOG_WARN("[options] cannot encode [options] {} for slot {}: {}", label.key, lang, error);
    return "";
  }
  return out;
}

// Which language is active is derived from *which of the 6 known list
// addresses matched* (see kOptionsListByLang), not from dword_8243D370's own
// switch - that byte's numbering doesn't correspond to XLanguage kernel ids in
// any way that was confirmed reliable (verified Italian, guessed the other
// three, and two of those guesses were wrong - see 2026-08-06 in
// docs/debug-hooks.md). Address matching sidesteps the guess entirely: the
// list address is what sub_821F2F38 actually branches on, so matching against
// it directly is ground truth, not an inference from an unrelated byte.
// Both pages' tables are in the same language order, so one lookup answers
// "which page is this list, and in which language" at once. Returns false for
// every other screen in the game, which is the overwhelming majority.
bool ClassifyList(u32 list_addr, int* page, int* lang_idx) {
  for (int p = 0; p < kFixedPages; ++p) {
    for (int i = 0; i < kGuestListCount; ++i) {
      if (kPages[p].lists[i] == list_addr) {
        *page = p;
        *lang_idx = i;
        return true;
      }
    }
  }
  return false;
}

constexpr LocalizedLabel kLabelResolution = {"resolution"};
constexpr LocalizedLabel kLabelFrameRate = {"frame_rate"};
constexpr LocalizedLabel kLabelGamma = {"gamma"};
constexpr LocalizedLabel kLabelAnisotropy = {"anisotropy"};
constexpr LocalizedLabel kLabelMsaa = {"msaa"};
constexpr LocalizedLabel kLabelFxaa = {"fxaa"};
constexpr LocalizedLabel kLabelOutlines = {"outlines"};
constexpr LocalizedLabel kLabelFullscreen = {"fullscreen"};
constexpr LocalizedLabel kLabelGeneratedMips = {"generated_mips"};
constexpr LocalizedLabel kLabelVsync = {"vsync"};
constexpr LocalizedLabel kLabelRenderFilter = {"render_filter"};
constexpr LocalizedLabel kLabelDiscord = {"discord"};
constexpr LocalizedLabel kLabelStartScreenAtLaunch = {"start_screen_launch"};
constexpr LocalizedLabel kLabelRangedBuffer = {"ranged_buffer"};
constexpr LocalizedLabel kLabelStartPositions = {"start_positions"};
constexpr LocalizedLabel kLabelUpdate = {"update"};
constexpr LocalizedLabel kLabelUpdateDownload = {"update_download"};
constexpr LocalizedLabel kLabelUpdateDownloading = {"update_downloading"};
constexpr LocalizedLabel kLabelUpdateRestart = {"update_restart"};
constexpr LocalizedLabel kLabelUpdatePrompt = {"update_prompt"};
constexpr LocalizedLabel kLabelCompanion = {"companion"};
constexpr LocalizedLabel kLabelCompanionPair = {"companion_pair"};
constexpr LocalizedLabel kLabelCompanionPaired = {"companion_paired"};
constexpr LocalizedLabel kLabelCompanionPrompt = {"companion_prompt"};
constexpr LocalizedLabel kLabelCompanionUnpairPrompt = {"companion_unpair_prompt"};
constexpr LocalizedLabel kLabelButtonGlyphs = {"button_glyphs"};
// Which release's formula prices a photo.
constexpr LocalizedLabel kLabelPhotoPricing = {"photo_pricing"};
constexpr LocalizedLabel kLabelProgressionCurves = {"progression_curves"};
constexpr LocalizedLabel kLabelRightTrigger = {"right_trigger"};
constexpr LocalizedLabel kLabelBattleOverview = {"battle_overview"};
constexpr LocalizedLabel kLabelRtCamera = {"rt_camera"};
constexpr LocalizedLabel kLabelRtSpecial = {"rt_special"};
constexpr LocalizedLabel kLabelValueAuto = {"value_auto"};
constexpr LocalizedLabel kLabelJapaneseFont = {"japanese_font"};
constexpr LocalizedLabel kLabelSavePortraits = {"save_portraits"};
constexpr LocalizedLabel kLabelSkipIntro = {"skip_intro"};
constexpr LocalizedLabel kLabelExp = {"exp"};
constexpr LocalizedLabel kLabelBenchExp = {"bench_exp"};
constexpr LocalizedLabel kLabelDownedExp = {"downed_exp"};
constexpr LocalizedLabel kLabelGold = {"gold"};
constexpr LocalizedLabel kLabelPhotoPrice = {"photo_price"};
constexpr LocalizedLabel kLabelEnemyHp = {"enemy_hp"};
constexpr LocalizedLabel kLabelEnemyDamage = {"enemy_damage"};
constexpr LocalizedLabel kLabelAutoParry = {"auto_parry"};
constexpr LocalizedLabel kLabelTacticalTime = {"tactical_time"};
constexpr LocalizedLabel kLabelActionTime = {"action_time"};
constexpr LocalizedLabel kLabelEnemyActionTime = {"enemy_action_time"};
constexpr LocalizedLabel kLabelValueUnlimited = {"value_unlimited"};
constexpr LocalizedLabel kLabelPartyLevel = {"party_level"};
constexpr LocalizedLabel kLabelPartyLevelEncore = {"party_level_encore"};
constexpr LocalizedLabel kLabelPartyLevelAlways = {"party_level_always"};
// The volume block's new first entry, drawn in the column Music sits in.
constexpr LocalizedLabel kLabelMasterVolume = {"master_volume"};
// A gauge readout for a setting that is switched off.
constexpr LocalizedLabel kLabelValueOff = {"value_off"};
// Long range aiming, one row per axis. Same length budget as kLabelText.
constexpr LocalizedLabel kLabelAimInvertX = {"aim_invert_x"};
constexpr LocalizedLabel kLabelAimInvertY = {"aim_invert_y"};
// Kept short on purpose: a label shares its row with the value column at
// x=440, so it has roughly 320px, about 13 characters, before the two would
// touch. The stock labels ("Sottotitoli", "Auflösung") sit inside the same
// budget.
constexpr LocalizedLabel kLabelText = {"text"};
// Which model walks the overworld: the game's own (always Allegretto) or
// whoever leads the active party. Same budget note as kLabelText.
constexpr LocalizedLabel kLabelOverworldModel = {"overworld_model"};
constexpr LocalizedLabel kLabelOverworldDefault = {"overworld_default"};
constexpr LocalizedLabel kLabelOverworldLeader = {"overworld_leader"};
// The Exit row's two values say everything, so its label is blank.
constexpr LocalizedLabel kLabelExit = {nullptr};
constexpr LocalizedLabel kLabelQuitGame = {"quit_game"};
constexpr LocalizedLabel kLabelChangeVersion = {"change_version"};
// The questions the Exit row asks first. "\n" is the BTX line break; the
// Yes/No choice is appended from the game's own confirm string.
constexpr LocalizedLabel kLabelQuitPrompt = {"quit_prompt"};
constexpr LocalizedLabel kLabelVersionPrompt = {"version_prompt"};
// Asked before the Unlock Key package picker opens. The DLC name stays English.
constexpr LocalizedLabel kLabelDlcPrompt = {"dlc_prompt"};

// Drawn to the right of a row whose setting only takes effect on the next
// launch and has actually been changed this session - the same state the F4
// overlay's "Some changes require a restart to take effect." banner reads (see
// settings.h's IsCvarPendingRestart). This screen has no free area for a banner
// of its own, and a player who never opens the overlay would otherwise have no
// way to learn that the value they just picked has not taken hold yet.
//
// Kept to about seven characters in every language on purpose: the marker is
// squeezed into whatever is left between the end of the row's label and the
// value column, and a longer word simply would not fit on the shorter rows
// (see MarkerRecordX, which drops the marker rather than overlapping a value).
constexpr LocalizedLabel kLabelRestartMarker = {"restart_marker"};

// The Text row is the one row whose highlight does not land on its value on
// its own. Two corrections, both settled by eye (see OptionRow::bar_nudge_x):
//
//   * +10 constant, confirmed: the first code sits dead centre in its bar.
//     (An earlier +20 was visibly right of it.)
//   * -3 per step, bracketed rather than derived. With no step correction the
//     bar drifted right as the value index grew; with -6 it drifted left by
//     about as much, the last code nearly escaping its bar. The truth is
//     between them, so this is the midpoint.
//
// The drift itself means the bar's effective stride and the text's disagree by
// a couple of percent, even though both are the same ColumnStride value - so
// the record-to-runtime mapping is not quite the pure +40 offset the stock
// rows suggest. Worth understanding properly if a third many-valued row ever
// appears; until then only a row with five values makes it visible at all,
// which is why every other row keeps both terms at 0. A formula applied to all
// rows was tried and measured to be wrong.
// The two aiming rows: their values are much shorter than the row width, so
// the bar's left edge lands left of where "ON"/"OFF" read best.
constexpr int32_t kBooleanBarNudge = 8;

constexpr int32_t kTextBarNudge = 10;
constexpr int32_t kTextBarNudgeStep = -3;

// One entry per value a row can hold.
//
// `literal` is per language, exactly like a row's label: slot 0 is the fallback
// every empty slot falls back to, so a value registered once still renders in
// every language. Most values are the same everywhere (FPS figures, resolution
// names and the like are conventionally left untranslated), which is why one
// string is enough for the built-in rows - but a row whose values are words
// ("On"/"Off") has no business showing them in English on an Italian menu.
//
// A slot left empty in *every* language means reuse the stock BTX string
// `btx_id` instead, which is localised for free - that is how a boolean row
// would get the game's own "Si"/"NO".
//
// `bar_width` overrides how wide the highlight bar is while this value is
// selected, in thousandths of the stock bar, per language: a word that is short
// in one language and long in another needs a different bar in each. 0 means
// "work it out", which is what every value that has not asked for anything
// specific uses - see BarWidthFor.
struct OptionValue {
  std::string literal[kLanguageCount];
  int32_t bar_width[kLanguageCount] = {};
  u32 btx_id = 0;
};

// The language everything we draw onto these screens is written in. The guest
// follows user_language live (see SetUserLanguageSetting), so this does too.
int DrawLanguage() {
  // The interface language, in the Text row's order, when it differs from the
  // game's; a mod language is only reachable through the latter.
  static constexpr int kFromBtx[] = {5, 0, 0, 2, 4, 1, 3};
  const u32 game = eternalsonata::GameTextLanguage();
  const u32 ui = eternalsonata::UiTextLanguage(game);
  if (ui != game && ui < std::size(kFromBtx))
    return kFromBtx[ui];
  return std::clamp(eternalsonata::UserLanguageIndex(), 0, kLanguageCount - 1);
}

// A value's text in the language being drawn, falling back to slot 0. Empty
// means the value has no text of its own and rides `btx_id` instead.
const std::string& ValueText(const OptionValue& value, int lang) {
  return value.literal[lang].empty() ? value.literal[0] : value.literal[lang];
}

struct OptionRow {
  // Per-language label. Slot 0 (English) is the fallback: any slot left empty
  // is drawn using it, so a mod that only registers one label still renders in
  // every language.
  std::string label[kLanguageCount];
  std::vector<OptionValue> values;
  std::function<int()> get_index;                    // active value, 0-based
  std::function<void(u8*, int)> set_index;           // apply a newly selected value
  // Horizontal correction for the highlight bar, in runtime pixels: the bar
  // for value i is nudged by bar_nudge_x + i * bar_nudge_step_x. Both are zero
  // for every row whose bar already lines up.
  //
  // Two terms because the Text row needed two: a constant part (its bar sat
  // slightly left of the first code) and a part that grew with the value index
  // (each further code drifted a little further right). A drift that grows per
  // step means the bar's stride and the text's stride disagree slightly, even
  // though both are computed from the same ColumnStride - so it is the
  // record-to-runtime mapping that is not the pure +40 offset the stock rows
  // suggest, and this is the empirical stand-in until that is understood.
  // Settled by eye against the real rows, like kBarShrinkFixup.
  int32_t bar_nudge_x = 0;
  int32_t bar_nudge_step_x = 0;
  // Which page the row is drawn on. The built-in rows pick their page
  // explicitly; a mod row goes to the first mods page with room.
  int page = kPageOptions;
  // A slider row draws the game's own volume gauge instead of a list of values:
  // no `values`, no highlight bar, and get_index/set_index speak a step index.
  bool slider = false;
  // How many steps the gauge has, and what each one puts on it; without a
  // display hook the step index is drawn as is.
  int slider_steps = 0;
  std::function<int(int)> slider_display;
  // The readout beside the gauge for a step, in place of the number and its
  // percent sign.
  std::function<std::string(int)> slider_text;
  // Pixels to nudge the readout right of where the stock number sits.
  int32_t readout_dx = 0;
  // What the gauge reads as full, or zero to keep the 100 the cloned record
  // carries. A row whose values run past 100 (render resolution reaches 200%)
  // has to raise it, or both the bar and the readout clamp.
  int slider_max = 0;
  // Whether a step plays the value change cue.
  bool slider_sound = false;
  // A runs this instead of cycling values. Without values the row also has no
  // bar; with values left/right still pick one and A acts on it.
  std::function<void(u8*)> action;
  // The row is left out of its page while this says false; unset means always
  // shown. Asked at every screen build.
  std::function<bool()> visible;
  // The cvar this row writes, when that cvar only takes effect on the next
  // launch (rex::cvar::Lifecycle::kRequiresRestart). Non-null means the row
  // draws the restart marker once the cvar has actually been changed this
  // session. Null - the common case, and every row whose value applies live -
  // means the row never marks itself.
  const char* restart_cvar = nullptr;
};

// Whether `row`'s setting is waiting on a relaunch right now. Asked at every
// screen build, so the marker appears the next time the player opens Options
// after changing the value: the display list is only walked on entry (see the
// sub_821F2F38 hook), so nothing on it can appear while the screen is up.
bool RowPendingRestart(const OptionRow& row) {
  return row.restart_cvar != nullptr &&
         eternalsonata::IsCvarPendingRestart(row.restart_cvar);
}

// The registry proper. Rows are appended in registration order and drawn top
// to bottom in that order. Never shrinks: a row index handed out by
// RegisterOptionRow stays valid for the process lifetime.
// A deque so appending never moves a row the guest side holds a reference to.
using RowStore = std::deque<OptionRow>;
RowStore& Rows();

u32 RowCount() { return static_cast<u32>(Rows().size()); }

// Bar width in thousandths, from the longest value string a row can show.
//
// This replaces two hand-tuned constants (750 for the "1080p"/"1440p"
// resolution row, 900 for "30 FPS"/"60 FPS"), both settled by eye against the
// real rows. They agree on exactly 150 per character - 750/5 and 900/6 - so
// this formula reproduces both of the known-good widths bit for bit while
// giving mod rows a sane default instead of a number they would have to guess.
// A fit through two points is a hypothesis, not a law: if a much longer or
// shorter value ever renders with a visibly wrong bar, this is what to revisit.
constexpr int32_t kBarWidthPerChar = 150;
constexpr int32_t kBarWidthMin = 450;

// The same estimate applied to one string rather than to a whole row's worth.
int32_t BarWidthForText(const char* text) {
  return std::max(kBarWidthMin,
                  static_cast<int32_t>(std::strlen(text)) * kBarWidthPerChar);
}

int32_t BarWidthForValues(const std::vector<OptionValue>& values, int lang) {
  size_t longest = 0;
  for (const OptionValue& v : values) {
    longest = std::max(longest, ValueText(v, lang).size());
  }
  return std::max(kBarWidthMin,
                  static_cast<int32_t>(longest) * kBarWidthPerChar);
}

// How wide the bar is while value `index` of `row` is selected, in thousandths
// of the stock bar.
//
// A value may state its own width per language (see OptionValue::bar_width),
// which is the only way to be right about a row whose values are words: the bar
// has to cover "Disattivato" in one language and "On" in another, and one width
// per row cannot do both. A value that states nothing falls back to slot 0's
// override, and failing that to the row-wide width - the longest value the row
// can show - which is what every built-in row uses and what this always did.
int32_t BarWidthFor(const OptionRow& row, int index, int lang) {
  if (index >= 0 && index < static_cast<int>(row.values.size())) {
    const OptionValue& value = row.values[index];
    if (value.bar_width[lang]) {
      return value.bar_width[lang];
    }
    if (value.bar_width[0]) {
      return value.bar_width[0];
    }
  }
  return BarWidthForValues(row.values, lang);
}

// How many bar objects `row` needs. One, always: it slides between values and
// is resized to whichever one it is under, exactly as the game's own rows
// behave.
//
// A row whose values disagreed about width used to get one pre-sized bar per
// value instead, with all but the selected one parked off-screen, so the
// Frame Rate row blinked its bars in and out where every other row slid one.
// That was on the reasoning that a bar's width is fixed when the object is
// created, the display-list interpreter having passed the record's thousandths
// to sub_821EF0E8 with nothing reading them again. The width does live on the
// object rather than in the registry the position goes through, but it is
// writable: sub_82201620 resizes the Voice row's single bar on every value
// change, and the Voice row code here already writes the same field itself.
// See SetBarScaleX.
u32 BarsForRow(const OptionRow& row, int lang) {
  // A slider row has no values to highlight; the gauge is its own indicator.
  return row.slider || row.action ? 0u : 1u;
}

// The Frame Rate row draws settings.cpp's own preset list (see
// FrameRateOptionLabel) rather than a copy of it, so this row and the overlay's
// slider are the same four states by construction: 30, 60 pinned, 60 with the
// adaptive ladder, and uncapped (wall-clock stepped).
int FrameRateGetIndex();
void FrameRateSetIndex(u8* base, int idx);
int RenderScaleGet();
void RenderScaleSet(u8* base, int percent);
int TextGetIndex();
void TextSetIndex(u8* base, int idx);
int OverworldModelGetIndex();
void OverworldModelSetIndex(u8* base, int idx);

// The Overworld Model row is the two-value face of the overlay's 12-value
// Overworld Model combo: "Default" is the game's own model, "Leader" is the
// active party's first member. The overlay's remaining ten values pin one
// specific character, which this row has no way to express - so it reports any
// of them as "Leader" (an override *is* in force) rather than as "Default",
// and only collapses the pin to follow-party if the player actually moves the
// row.

// The Battle Camera row's own value strings, read out of the Options list at
// 0x8202F388: its two type-200 records at record y 25 carry text ids 130 and
// 131, which the xex BTX blob resolves to "ON" and "OFF". Riding them keeps a
// boolean row localised for free, and identical to the stock row beside it.
constexpr u32 kSidOn = 130u;
constexpr u32 kSidOff = 131u;

// Fills `row` in from a label table and a list of literal values, the shape
// both built-in rows have. Mod rows go through the same path in
// RegisterOptionRow below, which is the point of the refactor: there is one
// row implementation, and the built-ins are just its first two clients.
// A value drawn from a label's text in every built-in slot.
OptionValue LabelValue(const LocalizedLabel& label) {
  OptionValue value;
  for (int i = 0; i < kGuestListCount; ++i) {
    value.literal[i] = LabelText(label, i);
  }
  return value;
}

void MakeLiteralRow(OptionRow& row, const LocalizedLabel& label,
                    const char* const* values, int value_count) {
  for (int i = 0; i < kLanguageCount; ++i) {
    row.label[i] = LabelText(label, i);
  }
  row.values.clear();
  for (int i = 0; i < value_count; ++i) {
    OptionValue value;
    value.literal[0] = values[i];
    row.values.push_back(std::move(value));
  }
}

// An ON/OFF row: no literals at all, so both values fall through to the stock
// strings the Battle Camera row draws. Index 0 is ON, which is the order that
// row places its own bar in (base + 200 * (1 - byte)).
void MakeBooleanRow(OptionRow& row, const LocalizedLabel& label) {
  MakeLiteralRow(row, label, nullptr, 0);
  OptionValue on;
  on.btx_id = kSidOn;
  OptionValue off;
  off.btx_id = kSidOff;
  row.values.push_back(std::move(on));
  row.values.push_back(std::move(off));
}

void SaveCvar(const char* cvar, const char* value) {
  rex::cvar::SetFlagByName(cvar, value, /*persist=*/true);
  eternalsonata::SaveUserSettings();
  REXLOG_INFO("[options] {} -> {}", cvar, value);
}

// An ON/OFF row over a bool cvar. Index 0 is ON.
void MakeBoolCvarRow(OptionRow& row, const LocalizedLabel& label, const char* cvar) {
  MakeBooleanRow(row, label);
  row.bar_nudge_x = kBooleanBarNudge;
  row.get_index = [cvar] { return rex::cvar::GetFlagByName(cvar) == "true" ? 0 : 1; };
  row.set_index = [cvar](u8*, int idx) { SaveCvar(cvar, idx == 0 ? "true" : "false"); };
}

// A row whose index picks one of a string cvar's allowed values. An unknown
// value reads as the first.
void BindChoiceCvar(OptionRow& row, const char* cvar, std::vector<const char*> ids) {
  row.get_index = [cvar, ids] {
    const std::string cur = rex::cvar::GetFlagByName(cvar);
    for (size_t i = 0; i < ids.size(); ++i) {
      if (cur == ids[i]) {
        return static_cast<int>(i);
      }
    }
    return 0;
  };
  row.set_index = [cvar, ids](u8*, int idx) {
    if (idx >= 0 && idx < static_cast<int>(ids.size())) {
      SaveCvar(cvar, ids[idx]);
    }
  };
}

// A gauge row whose fill is the step index and whose readout is `text`.
void MakeSliderRow(OptionRow& row, const LocalizedLabel& label, int steps,
                   std::function<std::string(int)> text) {
  MakeLiteralRow(row, label, nullptr, 0);
  row.slider = true;
  row.slider_steps = steps;
  row.slider_max = std::max(1, steps - 1);
  row.slider_text = std::move(text);
}

// `label` in the language being drawn, English where it has no text.
std::string DrawnLabel(const LocalizedLabel& label) {
  const int lang = DrawLanguage();
  return LabelText(label, HasText(label, lang) ? lang : 0);
}

void MakeMultiplierRow(OptionRow& row, const LocalizedLabel& label, const char* cvar,
                       bool unlimited_at_max = false) {
  const int count = eternalsonata::MultiplierOptionCount(cvar);
  MakeSliderRow(row, label, count, [cvar, count, unlimited_at_max](int idx) {
    if (unlimited_at_max && idx == count - 1) {
      return DrawnLabel(kLabelValueUnlimited);
    }
    char text[16];
    std::snprintf(text, sizeof(text), "%gx", eternalsonata::MultiplierOptionValue(cvar, idx));
    return std::string(text);
  });
  row.get_index = [cvar] { return eternalsonata::MultiplierOptionIndex(cvar); };
  row.set_index = [cvar](u8*, int idx) {
    eternalsonata::SetMultiplierOption(cvar, idx);
    REXLOG_INFO("[options] {} -> {}", cvar, eternalsonata::MultiplierOptionValue(cvar, idx));
  };
}

// A gauge over a string cvar's allowed values, the first of which reads "Off".
void MakeChoiceSliderRow(OptionRow& row, const LocalizedLabel& label, const char* cvar,
                         std::vector<const char*> ids, std::vector<const char*> texts) {
  MakeSliderRow(row, label, static_cast<int>(ids.size()), [texts](int idx) {
    if (idx <= 0) {
      return DrawnLabel(kLabelValueOff);
    }
    return std::string(idx < static_cast<int>(texts.size()) ? texts[idx] : "");
  });
  row.readout_dx = 3;
  BindChoiceCvar(row, cvar, std::move(ids));
}

// Asks the Quit Game question on the next menu tick; see QuitConfirmTick.
void RequestQuitConfirm();
void RequestVersionConfirm();
void RequestUpdateConfirm();

// The update row only exists while there is something to do about an update.
// Refreshed once per screen build, on the guest thread: reading the status
// starts the update check, which has to wait until the game is up.
bool g_update_visible = false;
size_t g_update_row = 0;
eternalsonata::UpdateState g_update_state = eternalsonata::UpdateState::kNone;

void RefreshUpdateRow(OptionRow& row) {
  const eternalsonata::UpdateStatus status = eternalsonata::GetUpdateStatus();
  g_update_state = status.state;
  g_update_visible = status.state != eternalsonata::UpdateState::kNone;
  if (!g_update_visible) {
    return;
  }
  const LocalizedLabel& verb = status.state == eternalsonata::UpdateState::kAvailable
                                   ? kLabelUpdateDownload
                                   : status.state == eternalsonata::UpdateState::kDownloading
                                         ? kLabelUpdateDownloading
                                         : kLabelUpdateRestart;
  for (int i = 0; i < kGuestListCount; ++i) {
    std::string text = LabelText(verb, HasText(verb, i) ? i : 0);
    if (status.state == eternalsonata::UpdateState::kAvailable) {
      text += " v" + status.version;
    } else if (status.state == eternalsonata::UpdateState::kDownloading && status.percent >= 0) {
      text += " " + std::to_string(status.percent) + "%";
    }
    row.values[0].literal[i] = std::move(text);
  }
}

void RequestCompanionPairing();
void RequestCompanionUnpair();

// Hidden while the companion client is off. Refreshed per screen build.
bool g_companion_visible = false;
bool g_companion_shown_paired = false;
size_t g_companion_row = 0;

void RefreshCompanionRow(OptionRow& row) {
  const eternalsonata::CompanionPairing pairing = eternalsonata::GetCompanionPairing();
  g_companion_visible = pairing.available;
  g_companion_shown_paired = pairing.paired;
  const LocalizedLabel& value = pairing.paired ? kLabelCompanionPaired : kLabelCompanionPair;
  for (int i = 0; i < kGuestListCount; ++i) {
    row.values[0].literal[i] = LabelText(value, HasText(value, i) ? i : 0);
  }
}

// 0 Quit Game, 1 Change Version: the Exit row's current value.
int g_exit_choice = 0;
// The question's text while the borrowed dialog is being built, else 0.
u32 QuitPromptOverride(PPCContext& ctx, u8* base, u32 blob, u32 sid);

// Fills in a built-in row's label for every language a mod published a
// "settings.native_string" translation for (see settings.h). The rows this
// project synthesises carry app-authored English/EFIGS labels, so a mod-added
// language would otherwise draw them in English next to its own translated
// text; and a mod is free to retranslate a built-in language's label too.
//
// Runs once, from Rows()'s lazy initialiser, which is first reached when the
// guest builds the Options screen, long after every mod has published.
// Untranslated slots are left empty and fall back to slot 0, same as always.
void TranslateBuiltinLabel(OptionRow& row, const char* key) {
  const auto languages = eternalsonata::GetLanguageOptions();
  for (int slot = 0; slot < kLanguageCount && slot < static_cast<int>(languages.size()); ++slot) {
    const auto id = uint32_t(std::strtoul(languages[slot].id, nullptr, 10));
    const char* utf8 = eternalsonata::FindNativeString(id, key);
    if (!utf8) {
      continue;
    }
    // The guest font draws one glyph per byte, so UTF-8 has to come down to the
    // block's own single-byte encoding before it reaches a guest string. A
    // character the encoding has no mapping for fails the whole label rather
    // than turning into '?' halfway through a word.
    const char* slot_fourcc = languages[slot].btx_slot ? languages[slot].btx_slot : "USA ";
    std::string encoded, error;
    if (!eternalsonata::assets::TranscodeToGameEncoding(utf8, slot_fourcc, encoded, &error)) {
      REXLOG_WARN("[options] dropping the '{}' translation for language {}: {}", key, id, error);
      continue;
    }
    row.label[slot] = std::move(encoded);
  }
}

// Built-in rows are registered lazily rather than in a static initialiser:
// RenderScalePercentMin queries the display and the getters read cvars, and
// neither is safe to touch before the app has finished starting. Lazy
// registration also fixes the ordering against mods for free - Rows() is first
// reached from the Options screen build, long after every mod DLL has had its
// OnModuleLaunched() call, so the built-ins always come first and mod rows
// follow in load order.
RowStore& Rows() {
  static RowStore rows = [] {
    RowStore initial;
    // Rows are drawn in registry order within a page.
    auto add = [&](int page) -> OptionRow& {
      OptionRow& row = initial.emplace_back();
      row.page = page;
      return row;
    };
    // Mod-published translations, applied once every row has its own label.
    std::vector<std::pair<size_t, const char*>> translations;
    auto translate = [&](const char* key) { translations.emplace_back(initial.size() - 1, key); };

    // Page 1, below the stock Subtitles and Voice rows.
    OptionRow& text = add(kPageOptions);
    MakeLiteralRow(text, kLabelText, nullptr, 0);
    for (int i : eternalsonata::VisibleUserLanguages()) {
      OptionValue value;
      value.literal[0] = eternalsonata::UserLanguageCode(i);
      text.values.push_back(std::move(value));
    }
    text.bar_nudge_x = kTextBarNudge;
    text.bar_nudge_step_x = kTextBarNudgeStep;
    text.get_index = &TextGetIndex;
    text.set_index = &TextSetIndex;
    translate("text_label");
    MakeBoolCvarRow(add(kPageSystem), kLabelStartScreenAtLaunch, "show_start_screen");
    MakeBoolCvarRow(add(kPageSystem), kLabelDiscord, "discord_activity");
    // Comes and goes with the update state; Exit stays below it.
    OptionRow& update = add(kPageSystem);
    MakeLiteralRow(update, kLabelUpdate, nullptr, 0);
    update.values.emplace_back().literal[0] = "-";
    update.action = [](u8*) {
      if (g_update_state == eternalsonata::UpdateState::kAvailable) {
        eternalsonata::StartUpdateDownload();
      } else if (g_update_state == eternalsonata::UpdateState::kReady) {
        RequestUpdateConfirm();
      }
    };
    update.get_index = [] { return 0; };
    update.set_index = [](u8*, int) {};
    update.visible = [] { return g_update_visible; };
    g_update_row = initial.size() - 1;
    OptionRow& companion = add(kPageSystem);
    MakeLiteralRow(companion, kLabelCompanion, nullptr, 0);
    companion.values.emplace_back().literal[0] = "-";
    // Asked at the press: the row's value is only refreshed per screen build.
    companion.action = [](u8*) {
      eternalsonata::GetCompanionPairing().paired ? RequestCompanionUnpair()
                                                  : RequestCompanionPairing();
    };
    companion.get_index = [] { return 0; };
    companion.set_index = [](u8*, int) {};
    companion.visible = [] { return g_companion_visible; };
    g_companion_row = initial.size() - 1;

    // Page 2, below the three button rows.
    MakeBoolCvarRow(add(kPageButtons), kLabelAimInvertX, "aim_invert_x");
    translate("aim_invert_x_label");
    MakeBoolCvarRow(add(kPageButtons), kLabelAimInvertY, "aim_invert_y");
    translate("aim_invert_y_label");
    MakeBoolCvarRow(add(kPageButtons), kLabelJapaneseFont, "force_japanese_font");
    MakeBoolCvarRow(add(kPageButtons), kLabelSavePortraits, "save_row_portraits");
    MakeBoolCvarRow(add(kPageButtons), kLabelSkipIntro, "skip_intro");
    OptionRow& overworld = add(kPageButtons);
    MakeLiteralRow(overworld, kLabelOverworldModel, nullptr, 0);
    for (const LocalizedLabel* choice : {&kLabelOverworldDefault, &kLabelOverworldLeader}) {
      overworld.values.push_back(LabelValue(*choice));
    }
    overworld.get_index = &OverworldModelGetIndex;
    overworld.set_index = &OverworldModelSetIndex;
    translate("overworld_model_label");

    // Page 3, graphics. Render Resolution draws the same steps the overlay's
    // slider does and applies live, so it carries no restart marker.
    OptionRow& resolution = add(kPageGraphics);
    MakeLiteralRow(resolution, kLabelResolution, nullptr, 0);
    resolution.slider = true;
    resolution.slider_steps = eternalsonata::RenderScaleOptionCount();
    resolution.slider_display = &eternalsonata::RenderScaleOptionPercent;
    resolution.slider_max =
        eternalsonata::RenderScaleOptionPercent(eternalsonata::RenderScaleOptionCount() - 1);
    resolution.get_index = &RenderScaleGet;
    resolution.set_index = &RenderScaleSet;
    translate("resolution_label");
    OptionRow& gamma = add(kPageGraphics);
    MakeSliderRow(gamma, kLabelGamma, eternalsonata::DisplayGammaOptionCount(), [](int idx) {
      const char* label = eternalsonata::DisplayGammaOptionLabel(idx);
      return std::string(label ? label : "");
    });
    gamma.get_index = &eternalsonata::DisplayGammaOptionIndex;
    gamma.set_index = [](u8*, int idx) { eternalsonata::SetDisplayGammaOption(idx); };
    MakeChoiceSliderRow(add(kPageGraphics), kLabelAnisotropy, "render_anisotropy",
                        {"1", "2", "4", "8", "16"}, {"", "2x", "4x", "8x", "16x"});
    MakeChoiceSliderRow(add(kPageGraphics), kLabelMsaa, "render_msaa", {"1", "2", "4", "8"},
                        {"", "2x", "4x", "8x"});
    MakeBoolCvarRow(add(kPageGraphics), kLabelFxaa, "render_fxaa");
    MakeBoolCvarRow(add(kPageGraphics), kLabelOutlines, "render_outlines");
    MakeBoolCvarRow(add(kPageGraphics), kLabelGeneratedMips, "render_generated_mips");

    // Page 4, display: how the picture reaches the screen.
    MakeBoolCvarRow(add(kPageDisplay), kLabelFullscreen, "fullscreen");
    MakeBoolCvarRow(add(kPageDisplay), kLabelVsync, "vsync");
    MakeBoolCvarRow(add(kPageDisplay), kLabelRenderFilter, "render_pixelated_scaling");
    // Labels come from settings.cpp's preset list, so the row and the overlay's
    // slider offer the same states in the same order.
    std::vector<const char*> fps_values;
    for (int i = 0; i < eternalsonata::FrameRateOptionCount(); ++i) {
      fps_values.push_back(eternalsonata::FrameRateOptionLabel(i));
    }
    OptionRow& fps = add(kPageDisplay);
    MakeLiteralRow(fps, kLabelFrameRate, fps_values.data(), static_cast<int>(fps_values.size()));
    fps.get_index = &FrameRateGetIndex;
    fps.set_index = &FrameRateSetIndex;
    translate("framerate_label");

    // Page 6, battle timing: the gauge timers.
    MakeMultiplierRow(add(kPageBattle), kLabelTacticalTime, "party_tactical_time_multiplier",
                      true);
    MakeMultiplierRow(add(kPageBattle), kLabelActionTime, "party_action_time_multiplier", true);
    MakeMultiplierRow(add(kPageBattle), kLabelEnemyActionTime, "enemy_action_time_multiplier");
    // Seconds, from Auto and Off up.
    constexpr const char* kOverview = "battle_intro_overview_time";
    OptionRow& overview = add(kPageBattle);
    MakeSliderRow(overview, kLabelBattleOverview, eternalsonata::MultiplierOptionCount(kOverview),
                  [](int idx) {
                    const double seconds = eternalsonata::MultiplierOptionValue(kOverview, idx);
                    if (seconds < 0.0) {
                      return DrawnLabel(kLabelValueAuto);
                    }
                    if (seconds == 0.0) {
                      return DrawnLabel(kLabelValueOff) + " (Xbox 360)";
                    }
                    // The PS3's own hold, 1000 ticks of 1/300 s.
                    const bool ps3 = std::abs(seconds * 300.0 - 1000.0) < 1e-6;
                    char text[24];
                    std::snprintf(text, sizeof(text), ps3 ? "%.3gs (PS3)" : "%.3gs", seconds);
                    return std::string(text);
                  });
    overview.get_index = [] { return eternalsonata::MultiplierOptionIndex(kOverview); };
    overview.set_index = [](u8*, int idx) { eternalsonata::SetMultiplierOption(kOverview, idx); };

    // Page 7, platform: which release's behaviour each system follows.
    // Auto, Xbox 360 and PS3 over a string cvar whose ids are `ids`.
    auto platform_row = [&](const LocalizedLabel& label, const char* cvar,
                            std::vector<const char*> ids) {
      OptionRow& row = add(kPagePlatform);
      MakeLiteralRow(row, label, nullptr, 0);
      row.values.push_back(LabelValue(kLabelValueAuto));
      for (const char* name : {"Xbox 360", "PS3"}) {
        OptionValue value;
        value.literal[0] = name;
        row.values.push_back(std::move(value));
      }
      BindChoiceCvar(row, cvar, std::move(ids));
    };
    platform_row(kLabelButtonGlyphs, "override_button_glyphs", {"disabled", "xbox", "ps3"});
    platform_row(kLabelPhotoPricing, "photo_price_algorithm", {"auto", "360", "ps3"});
    platform_row(kLabelProgressionCurves, "progression_curves", {"auto", "360", "ps3"});
    platform_row(kLabelRangedBuffer, "ranged_special_buffer", {"auto", "360", "ps3"});
    platform_row(kLabelStartPositions, "battle_start_positions", {"auto", "360", "ps3"});
    OptionRow& trigger = add(kPagePlatform);
    MakeLiteralRow(trigger, kLabelRightTrigger, nullptr, 0);
    trigger.values.push_back(LabelValue(kLabelValueAuto));
    trigger.values.push_back(LabelValue(kLabelRtCamera));
    trigger.values.push_back(LabelValue(kLabelRtSpecial));
    BindChoiceCvar(trigger, "right_trigger_behavior", {"auto", "camera", "special"});

    // Page 5, balance.
    MakeMultiplierRow(add(kPageBalance), kLabelExp, "enemy_exp_multiplier");
    MakeMultiplierRow(add(kPageBalance), kLabelBenchExp, "benched_exp_multiplier");
    MakeMultiplierRow(add(kPageBalance), kLabelDownedExp, "incapacitated_exp_multiplier");
    MakeMultiplierRow(add(kPageBalance), kLabelGold, "enemy_gold_multiplier");
    MakeMultiplierRow(add(kPageBalance), kLabelPhotoPrice, "photo_price_multiplier");
    MakeMultiplierRow(add(kPageBalance), kLabelEnemyHp, "enemy_hp_multiplier");
    MakeMultiplierRow(add(kPageBalance), kLabelEnemyDamage, "enemy_damage_multiplier");
    MakeBoolCvarRow(add(kPageBalance), kLabelAutoParry, "auto_parry");
    OptionRow& party_level = add(kPageBalance);
    MakeLiteralRow(party_level, kLabelPartyLevel, nullptr, 0);
    party_level.values.push_back(LabelValue(kLabelPartyLevelEncore));
    party_level.values.push_back(LabelValue(kLabelPartyLevelAlways));
    BindChoiceCvar(party_level, "party_level_select", {"encore", "always"});
    // Left/right picks what A does.
    OptionRow& exit = add(kPageSystem);
    MakeLiteralRow(exit, kLabelExit, nullptr, 0);
    for (const LocalizedLabel* choice : {&kLabelQuitGame, &kLabelChangeVersion}) {
      exit.values.push_back(LabelValue(*choice));
    }
    exit.action = [](u8*) {
      g_exit_choice == 0 ? RequestQuitConfirm() : RequestVersionConfirm();
    };
    exit.get_index = [] { return g_exit_choice; };
    exit.set_index = [](u8*, int idx) { g_exit_choice = idx; };

    // In every language including the ones mods added. The Text row's own
    // *values* stay as they are: they are two-letter language codes, which are
    // not translated.
    for (const auto& [row, key] : translations) {
      TranslateBuiltinLabel(initial[row], key);
    }
    return initial;
  }();
  return rows;
}

// Per-row guest-side state, keyed by *global* row index (a row keeps its index
// for the process lifetime, whichever page it is on), sized when a list is
// built.
std::vector<u32> g_label_addr;  // per-row label string
std::vector<std::vector<u32>> g_value_addr;  // per-row literal value strings
u32 g_strings_rows = 0;  // rows the two arrays above have been filled for
u32 g_bar_vec = 0;  // shared guest scratch for the {x, y, z} move argument
u32 g_bar_quad = 0;  // shared guest scratch for the 8 floats of a bar's quad
u32 g_shift_vec = 0;  // a stock bar's lowered {x, y, z}, see LowerStockBar
u32 g_pos_out = 0;    // where sub_8217BF28 writes an object's position
// The restart marker, shared by every row: only one language is on screen at a
// time, so one allocation serves all of them (the BTX hook hands the same
// pointer back for any row's marker id).
u32 g_marker_addr = 0;

// Everything that is per-page. The two pages are independent screens with
// independent object arrays, so nothing here can be shared between them.
struct PageState {
  u32 list = 0;         // guest address of the extended display list
  u32 list_bytes = 0;   // bytes it was allocated for; it is grown, never shrunk
  u32 built_rows = 0;   // rows on this page the current buffer was built for
  bool failed = false;
  // Registry ids of our highlight bars, per row *on this page* in page order:
  // one id for a row that slides a single bar, one per value for a row that
  // swaps between pre-sized ones (see BarsForRow). 0xFFFFFFFF until the first
  // frame after the screen is built.
  std::vector<std::vector<u32>> bar_id;
  // Gauge and number ids of each slider row, per row on this page in page
  // order, 0xFFFFFFFF for a row that is not a slider. They come from the
  // screen's own gauge/number tables, not from the array the bars come from.
  // The row group we last patched the count byte of, and the subitem array it
  // carried. Remembered because the count has to be handed back before the
  // screen is built again, and by then menu+392 lists the *incoming* screen's
  // groups, so the node can no longer be found by searching.
  u32 group_node = 0;
  u32 group_items = 0;
  std::vector<u32> slider_id;
  std::vector<u32> slider_num_id;
  bool bars_resolved = false;
  // Whether a page turn left this page's bars off-screen. Decides which y an
  // instant placement uses; see InstantBarBiasY.
  bool bars_parked = false;
  // Value each plain row's bar sits on, to catch changes made outside the menu.
  std::vector<int> shown_index;
  // How many objects the screen's id array held the instant the display list
  // had finished being walked, or 0 if that could not be read. Our bars are the
  // last `rows` of *those* - not of however many the array holds later, because
  // the page-2 screen keeps creating objects after the list is done (the party
  // members' portraits, one per party member). Reading the count later put the
  // portraits inside the range we claimed, which is how a party icon ended up
  // being slid around as if it were a highlight bar while the real bar sat on
  // the portrait's row.
  u32 list_objects = 0;
  // Y of the group's last stock selectable item, read live off the group node
  // each frame, or 0 before it has been seen. Compared against the layout's own
  // figure to place the bars; see BarY.
  int32_t stock_item_yn = 0;
  // The screen object this page's list was last built into. It is what says
  // "this page is on screen right now" (see ActivePage): a screen object is
  // allocated per list walk and freed when the screen pops, so the top of the
  // stack being this address is the page being displayed, whatever menu drove
  // it there.
  u32 screen = 0;
  // The language's value column, read out of the display list at build time
  // (it shifts per language) and reused when placing bars.
  int32_t value_base_x = 0;
  // Right edge available to a row's values, read from the row rule at build
  // time (x + width, 1070 in every language) rather than assumed.
  int32_t row_right_edge = 0;
  // Global row indices drawn on this page, top to bottom.
  std::vector<u32> rows;
};
// Grown on demand, one entry per page ever built; a deque keeps references
// stable across growth.
std::deque<PageState> g_page(kPageMods + 1);

PageState& Page(int page) {
  while (g_page.size() <= static_cast<size_t>(page)) {
    g_page.emplace_back();
  }
  return g_page[page];
}

// Page 2 and the mods pages are one guest screen: the page turn hooks name the
// page to build, and the list hook latches the one that was built.
int g_build_page = -1;
int g_buttons_page = kPageButtons;

// The UI roots, and the slot table each keeps one screen object per menu depth
// in (sub_821F2F38 allocates the 1744-byte screen object into
// 4 * (depth + 709) of whichever root it was handed).
//
// There are two, and Options is opened through both. They are separate menu
// systems, not one system in two modes: each has its own root, its own state
// byte and its own state machine.
//
//   dword_824400E4 / byte_8243F3C0 / sub_821DCC08 (12 states): the main menu
//   dword_824400DC / byte_8243F3C3 / sub_821DD220 (27 states): in-game
//
// Assuming the main-menu root here is what left the in-game screen completely
// unattended: every object id this file resolves comes out of the root's slot
// table, so in-game they were all read from the wrong screen (or from no screen
// at all), and the page could never be recognised as active either.
constexpr u32 kUiRootMenu = 0x824400E4u;
constexpr u32 kUiRootField = 0x824400DCu;
constexpr u32 kUiRoots[] = {kUiRootMenu, kUiRootField};
constexpr u32 kScreenSlotBase = 709u;

// Which of the two last built one of our screens. Everything that resolves an
// object of the Options screen goes through it, so it has to follow whichever
// menu opened the screen rather than being fixed.
u32 g_ui_root = kUiRootMenu;

// A plausible guest pointer: anywhere from the image base up. There is no upper
// bound to apply, because the 0xE0000000 aperture maps all 512 MiB of physical
// memory, so a heap object can sit anywhere below 4 GiB.
//
// This used to stop at 0xFB000000, which is not a boundary of anything. The
// main menu's UI objects happen to land under it and the in-game menu's above
// it (its root is at 0xFD28D040, physical 0x1D28D040), so every pointer check
// in this file failed during play while passing from the main menu: no screen
// object, no menu object, no group node, and therefore none of the rows'
// highlight bars placed, no gauge value written and no selectable-count patch.
// 0xFFFFFFFF is excluded because it is this UI's terminator everywhere (id
// arrays, list chains), and with no upper bound it would otherwise read as a
// pointer and be followed.
inline bool GuestPtr(u32 v) { return v >= 0x82000000u && v != 0xFFFFFFFFu; }

// The screen object currently on top of `root_ptr`'s stack, or 0.
u32 ScreenObjectOf(u8* base, u32 root_ptr) {
  const u32 root = REX_LOAD_U32(root_ptr);
  if (!GuestPtr(root)) {
    return 0;
  }
  const u32 depth = REX_LOAD_U8(root + 2833);
  const u32 screen = REX_LOAD_U32(root + 4 * (depth + kScreenSlotBase));
  return GuestPtr(screen) ? screen : 0;
}

// The screen object currently on top, or 0 if the root is not up yet.
u32 CurrentScreenObject(u8* base) { return ScreenObjectOf(base, g_ui_root); }

// Objects registered on `screen`, read out of the id array at +0x4C (terminated
// by 0xFFFFFFFF). `max` bounds the walk: page 2's screen holds far more objects
// than page 1's - its handler indexes elements 78/83/88 for the row labels
// alone - so nothing here may assume the Options screen's size.
u32 ScreenObjectIds(u8* base, u32 screen, u32* ids, u32 max) {
  u32 n = 0;
  for (; n < max; ++n) {
    const u32 id = REX_LOAD_U32(screen + 0x4C + 4 * n);
    if (id == 0xFFFFFFFFu) {
      break;
    }
    if (ids) {
      ids[n] = id;
    }
  }
  return n;
}

// Which Options page is on screen right now, or -1 for anything else. Asked
// every frame rather than latched when a screen is built: paging with LB/RB
// pushes and pops screens without rebuilding them, so a latched flag would
// survive the page it described.
//
// The screen object on top of the stack is what answers it. byte_8243F3C0 -
// sub_821DCC08's own state byte, which used to answer it alone, is only driven
// while the *main menu's* state machine owns Options; opened during play the
// screen is driven by something else entirely and the byte never takes one of
// these values. That made this return -1 for the whole visit, and since every
// other hook here runs behind it, the rows were spliced into the display list
// and then left completely unattended: no highlight bar placed (so all of them
// sat at their record coordinates in the corner, all visible at once), no gauge
// value written, and no selectable-count patch, so the cursor could not reach
// the rows. A screen object, by contrast, is allocated per list walk by
// sub_821F2F38 and freed when the screen pops, so it identifies the page no
// matter which menu opened it.
//
// The state byte is kept as a second chance: it is known-good from the main
// menu, and costs one load.
int ActivePage(u8* base) {
  // Both roots, because the page may have been opened through either and the
  // other one's stack still has whatever it was last showing on top.
  for (const u32 root_ptr : kUiRoots) {
    const u32 top = ScreenObjectOf(base, root_ptr);
    if (!top) {
      continue;
    }
    for (size_t p = 0; p < g_page.size(); ++p) {
      if (g_page[p].screen == top) {
        return static_cast<int>(p);
      }
    }
  }
  switch (REX_LOAD_U8(kMenuState)) {
    case kStateOptionRows:
    case kStateOptionSlider:
      return kPageOptions;
    case kStateButtons:
      return g_buttons_page;
    default:
      return -1;
  }
}

// ---------------------------------------------------------------------------
// Restart on leaving the main-menu Options screen
// ---------------------------------------------------------------------------
//
// A restart-scoped setting (Resolution, Text) only reaches the game on the next
// launch. Rather than leave the player to find the F4 overlay's "Restart Now"
// button, relaunch on our own once they are done with the screen - but only
// when Options was opened from the main menu. From the pause menu a relaunch
// would silently throw away whatever run is in progress, with no save prompt
// and no way for this screen to warn first; the main-menu instance has nothing
// to lose. (Rows here apply as they are moved - there is no accept button - so
// "done with the screen" is leaving it.)
//
// Which entry point is in use cannot be read back from dword_8243F358 the way
// the stock code does it, because the sub_82200FE8 hook below deliberately
// rewrites the main menu's context to non-zero to unlock page 2. So the hook
// latches the *original* argument here instead.
bool g_options_from_main_menu = false;

// When the Options screen was last known to be up, stamped by the menu's own
// per-frame cursor hook. "The player left" is then simply "that stamp stopped
// advancing", which is deliberately not the same question as "the menu state
// byte is no longer an Options state":
//
//   * the state byte passes through non-Options states (6 in particular) in the
//     middle of a perfectly ordinary LB/RB page turn, so reading it alone calls
//     a page turn an exit;
//   * and the hooks that observe the byte only run while a menu with a cursor
//     is up. An earlier version counted frames inside the cursor hook and so
//     stopped counting the moment Options closed - the relaunch then landed on
//     whatever screen the player opened next (observed: the Load Game menu),
//     which is exactly the wrong moment.
//
// The timeout is therefore checked from the present hook (OptionsTick below),
// which runs every frame no matter what is on screen.
std::chrono::steady_clock::time_point g_options_last_seen{};
constexpr auto kOptionsGoneDelay = std::chrono::milliseconds(400);

// Pad state. sub_821281B8 polls an array of 4 pad objects at 0x824BB418,
// stride 464; sub_82128310 fills each one: +424 = buttons held this frame,
// +8 = previous, +428 = newly pressed this frame, +432 = pressed-or-repeat,
// +436 = released. We want the +428 edge so one press is one toggle.
constexpr u32 kPad0 = 0x824BB418u;
constexpr u32 kPadPressed = 428u;
// +432 is the same edge plus the whole held mask re-asserted on each auto
// repeat tick (sub_82128310 counts the delay at +20 and the interval at +24),
// which is what lets the stock volume rows run while a direction is held.
constexpr u32 kPadRepeat = 432u;
constexpr u32 kBtnDPadLeft = 0x0004u;
constexpr u32 kBtnDPadRight = 0x0008u;
constexpr u32 kBtnA = 0x1000u;
// sub_82128310 also folds the left stick into synthetic bits; confirmed live:
// 0x10000/0x20000 = up/down, 0x40000/0x80000 = left/right. Matching only the
// d-pad meant stick input never reached the handler.
constexpr u32 kBtnStickLeft = 0x40000u;
constexpr u32 kBtnStickRight = 0x80000u;
constexpr u32 kLeftMask = kBtnDPadLeft | kBtnStickLeft;
constexpr u32 kRightMask = kBtnDPadRight | kBtnStickRight;

REX_IMPORT(__imp__sub_82179F78, g_move_object,
           void(double, double, double, double, u32, u32, u32, u32, u32, u32, u32, u32));

// sub_82178A88(&registry, id, &{x,y,z}, 0, 0, -1) - the instant placement the
// screen init uses, with no animation.
REX_IMPORT(__imp__sub_82178A88, g_set_object_pos, void(u32, u32, u32, u32, u32, u32));

// sub_821F6580(root, id) -> object. The id->object resolver sub_82200FE8 itself
// uses on these same ids.
REX_IMPORT(__imp__sub_821F6580, g_resolve_object, u32(u32, u32));

// sub_821796B8(&registry, id, &quad[8], 0, 0, -1) sets an object's four corner
// vertices, as {x,y} pairs in the order top-left, top-right, bottom-left,
// bottom-right.
//
// This is how a highlight bar is resized. sub_82202358 is the game's own
// version for the stock rows: it measures the value's text, adds 70, and lays
// the quad out as {0,7, W,7, 0,67, W,67}. Nothing about the object's scale is
// touched, which is why writing that scale back has no effect once the object
// exists.
REX_IMPORT(__imp__sub_821796B8, g_set_object_quad,
           void(u32, u32, u32, u32, u32, u32));
// sub_82202358 lays its quad out as 7..67. Ours is taller, and centred on the
// same 37: the stock rows' bars are shorter than the ones these rows want, and
// the quad is in object space, so growing it about its own centre changes the
// height without moving where the bar sits. Both figures below were settled
// against the real rows, and each is a single knob: kBarQuadHalfHeight is the
// height, kBarTextPad the width.
constexpr int32_t kBarQuadCentreY = 37;
constexpr int32_t kBarQuadHalfHeight = 57;
constexpr int32_t kBarQuadTop = kBarQuadCentreY - kBarQuadHalfHeight;
constexpr int32_t kBarQuadBottom = kBarQuadCentreY + kBarQuadHalfHeight;
// The margin left around the value's text. sub_82202358 uses 70 against a text
// it measures properly; ours is estimated per character, and runs a little
// short of the real glyphs, so the margin takes up the difference.
constexpr int32_t kBarTextPad = 86;
// Added per character on top of the estimate, because the shortfall grows with
// the length of the value rather than being a fixed margin. Kept here rather
// than in kValueCharPx, which lays the value columns out and would move the
// text itself if it were widened.
constexpr int32_t kBarCharExtra = 4;

// sub_8220F938(gauge) redraws a volume gauge from the value at +104.
REX_IMPORT(__imp__sub_8220F938, g_refresh_slider, u32(u32));

// sub_821D3AC8(registry, text_object, value) writes `value` as decimal into a
// text object and marks it for redraw.
REX_IMPORT(__imp__sub_821D3AC8, g_set_number, u32(u32, u32, u32));

// sub_821425D8(sound_mgr, cue_id, 0, 0) - the menu SFX trigger. Both Options
// handlers use it for every noise the screen makes: cue 3 on cancel, 4 and 5 on
// a value change (page 2 and page 1 respectively), 7 on a page turn. The
// manager is the global at dword_8243D89C, read live rather than cached
// because it is only populated once the audio system is up.
REX_IMPORT(__imp__sub_821425D8, g_play_menu_sfx, u32(u32, u32, u32, u32));
constexpr u32 kSoundManager = 0x8243D89Cu;

// Plays a menu cue, if the sound manager exists yet. A native row changing its
// value has to do this itself: the stock rows are driven by sub_82201620 /
// sub_82202CB0, which play the cue on their own, but our rows are handled
// entirely in the cursor hook below and so never reach that code.
void PlayMenuSfx(u8* base, u32 cue) {
  const u32 mgr = REX_LOAD_U32(kSoundManager);
  if (!GuestPtr(mgr)) {
    return;
  }
  g_play_menu_sfx(mgr, cue, 0, 0);
}

// Record space vs runtime space. A display-list record's x/y and the
// coordinates the game passes to sub_82178A88 / sub_82179F78 are two different
// spaces, and the offset between them is constant on both pages:
//
//   runtime x = record x + 40    (page 1 record 490 -> 530; page 2 record 670
//                                 -> the 710 origin sub_822028C8 uses)
//   runtime y = record y + 130   (page 1 record 285 -> 415; page 2 records
//                                 25/75/125 -> 155/205/255)
//
// The x relation is what replaced a hardcoded per-language 480/530 split: the
// value column is read out of the list, so it is right in every language by
// construction rather than by enumeration.
constexpr int32_t kRecordToRuntimeX = 40;
constexpr int32_t kRecordToRuntimeY = 130;

// Record y of row `row` (page-local index) on `page`.
int32_t RowRecordY(int page, u32 row) {
  return Layout(page).first_row_y + kRowYStep * static_cast<int32_t>(row);
}

// ---------------------------------------------------------------------------
// Where a row's values sit
// ---------------------------------------------------------------------------
//
// Evenly spaced columns are what the stock two-option rows use, and they are
// right until a row's values differ a lot in length: on the Frame Rate row an
// even stride left "30 FPS" and "60 FPS" swimming in space while "Unlocked"
// and "Adaptive" ran into each other. So spacing follows content - each value
// gets the room it needs, and whatever is left over is shared out as equal
// gaps.
//
// Even spacing is still used whenever it fits, so the rows that were settled
// by eye keep the exact positions they were settled at: a row falls back to
// content-aware placement only when its widest value would not fit an even
// column. Resolution (widest 110px into a 200px column) and Text (44px into
// 126px) are unaffected; Frame Rate (165px into 157px) is the row that needs
// it.
//
// The font is proportional and its metrics are not readable from here, so a
// value's width is estimated: most glyphs are about 22px in record space, and
// a handful of obviously thin ones about half that. That is coarse, but it
// only has to be good enough to rank "Unlocked" above "60 FPS", and it is only
// consulted for rows even spacing cannot serve.
constexpr int32_t kValueCharPx = 22;
constexpr int32_t kValueNarrowCharPx = 11;
constexpr int32_t kValueGapMin = 10;
// A value that reuses a stock BTX string has no literal to measure. They are
// short words like "Si"/"NO", so assume a small width rather than skipping
// them and under-counting the row.
constexpr int32_t kValueBtxWidthPx = 2 * kValueCharPx;
// The drawn width of a bar over one of those words. Not derived from a
// character count like every other bar: the per-character estimate only lands
// on 86, 138 or 164 px here, and the first is visibly short of "OFF" while the
// other two overhang it.
constexpr int32_t kBtxBarWidthPx = 118;

bool IsNarrowGlyph(char c) {
  return c == ' ' || c == 'i' || c == 'l' || c == 'j' || c == 'I' ||
         c == '.' || c == ',' || c == ':' || c == ';' || c == '!' ||
         c == '\'' || c == '(' || c == ')';
}

int32_t TextWidth(const std::string& text) {
  int32_t w = 0;
  for (const char c : text) {
    w += IsNarrowGlyph(c) ? kValueNarrowCharPx : kValueCharPx;
  }
  return w;
}

int32_t ValueWidth(const OptionValue& value) {
  const std::string& text = ValueText(value, DrawLanguage());
  if (text.empty()) {
    return kValueBtxWidthPx;
  }
  return TextWidth(text);
}

// Gap the restart marker keeps from the label on its left and the value column
// on its right. Same order as kValueGapMin, which serves the same purpose
// between two values, and deliberately small: the marker has only the slack
// between a label and the value column to live in, and on the longest row
// ("Risoluzione" + "Riavvia" in Italian) that slack is about 150px for a 130px
// word. Anything larger silently costs the marker its place.
constexpr int32_t kMarkerGapPx = 12;

// Record x for a row's restart marker, or -1 if the row has no room for it at
// all. Right-aligned against the value column so it reads as belonging to the
// label rather than to the values, but pushed right off the end of the label
// when the two would otherwise collide - on a long label the marker ends up
// sitting between them with the gap split unevenly, which is much better than
// not being drawn.
//
// A row is only given up on when the marker cannot fit between the two even
// touching both gaps, which no shipped row does; the widths here are the same
// coarse estimate the value columns use (see kValueCharPx), so the margins are
// what keeps an estimate that is a few percent off from putting text on text.
int32_t MarkerRecordX(int page, const std::string& label,
                      const std::string& marker) {
  const int32_t width = TextWidth(marker);
  const int32_t label_end = kRowXLabel + TextWidth(label);
  const int32_t right = Page(page).value_base_x - kMarkerGapPx - width;
  const int32_t left = label_end + kMarkerGapPx;
  if (left + width > Page(page).value_base_x) {
    return -1;
  }
  return std::max(left, right);
}

// Even column stride, capped so a many-valued row still ends inside the row
// rule: two or three values keep the full 200px, four get about 157px, five
// about 126px - which is why the Text row draws two-letter language codes
// rather than names.
int32_t ColumnStride(int page, size_t value_count) {
  const PageState& st = Page(page);
  if (value_count < 2 || st.row_right_edge <= st.value_base_x) {
    return kBarColumnStride;
  }
  const int32_t span = st.row_right_edge - st.value_base_x;
  return std::min<int32_t>(kBarColumnStride,
                           span / static_cast<int32_t>(value_count));
}

// x of value `index`, as an offset from the row's value column. The one
// authority on the question: the display-list records and the highlight bar
// both go through it, so a bar can never disagree with the text it highlights.
int32_t ValueColumnOffset(int page, const std::vector<OptionValue>& values,
                          u32 index) {
  if (index == 0 || values.size() < 2) {
    return 0;
  }
  const PageState& st = Page(page);
  const int32_t stride = ColumnStride(page, values.size());

  int32_t widest = 0;
  int32_t total = 0;
  for (const OptionValue& v : values) {
    const int32_t w = ValueWidth(v);
    widest = std::max(widest, w);
    total += w;
  }
  if (widest + kValueGapMin <= stride) {
    return stride * static_cast<int32_t>(index);
  }

  const int32_t span = st.row_right_edge - st.value_base_x;
  const int32_t gap =
      std::max(kValueGapMin,
               (span - total) / static_cast<int32_t>(values.size()));
  int32_t x = 0;
  for (u32 i = 0; i < index && i < values.size(); ++i) {
    x += ValueWidth(values[i]) + gap;
  }
  return x;
}

// Slides row `row` (page-local index) of `page`'s highlight bar onto
// `value_index`. Called on screen entry (so each bar starts on the active
// value) and on every change. `move` picks the mechanism: the animated slide
// the row handler uses on a value change, or the instant set the screen init
// uses when the page opens.
// Runtime x of `row`'s bar when value `index` is selected. The one authority:
// the bar records are authored from it (in the same space, see WriteBarRecord)
// and every placement below goes through it, so a bar can never disagree with
// the value it highlights.
int32_t BarX(int page, const OptionRow& row, int index) {
  return Page(page).value_base_x + kRecordToRuntimeX + kBarOffsetX +
         ValueColumnOffset(page, row.values, static_cast<u32>(index)) +
         row.bar_nudge_x + index * row.bar_nudge_step_x;
}

// Runtime y of `row`'s bar.
//
// The row records' y is a design-time constant, measured against the main
// menu's Options screen. The in-game one is not at the same height, and a bar
// is placed in absolute runtime coordinates rather than drawn by the record, so
// the two part company: the rows drew correctly during play while every bar sat
// well above its row.
//
// The group's last stock selectable item is the anchor that fixes it. It moves
// with the screen, it is already read every frame to find the group, and on the
// main menu it is exactly the figure the layout was measured against, so the
// shift is zero there and nothing about the known-good placement changes.
//
int32_t BarY(int page, u32 row) {
  const PageState& st = Page(page);
  const int32_t shift =
      st.stock_item_yn ? st.stock_item_yn - Layout(page).stock_item_yn : 0;
  return RowRecordY(page, row) + kRecordToRuntimeY + kBarShrinkFixup + shift;
}

// Extra y for placing a bar of the screen that was just built with
// sub_82178A88, which lands six rows off from where sub_82179F78 slides one to.
// It belongs to that call alone: it must not reach the slide, and a screen that
// has been left and come back to wants the plain value (see PlacePageBars).
//
// Page 2 agrees with itself from either entry point. The same disagreement is
// in the game's own code, at a different figure: sub_82200FE8 places page 1's
// stock bars at y 895/945 and its handler slides them to 155/205. The constant
// is measured, not read from the stock bar.
constexpr int32_t kInstantBarRows = 6;

int32_t InstantBarBiasY(int page) {
  return page == kPageOptions ? kInstantBarRows * kRowYStep : 0;
}

// Where a bar goes when it is not the selected one. Far off the left of a
// 1280-wide screen, on the row's own y so nothing about it changes but its
// visibility - a row with per-value bars has all but one parked here.
constexpr int32_t kBarParkedX = -4000;

// Moves one bar object, instantly or with the game's slide.
void PlaceBar(u8* base, u32 bar_id, int32_t x, int32_t y, bool move) {
  if (bar_id == 0xFFFFFFFFu || !g_bar_vec) {
    return;
  }
  const auto put = [&](u32 off, float v) {
    u32 bits;
    std::memcpy(&bits, &v, sizeof(bits));
    REX_STORE_U32(g_bar_vec + off, bits);
  };
  put(0, static_cast<float>(x));
  put(4, static_cast<float>(y));
  put(8, 0.0f);
  if (move) {
    g_move_object(0.0, kBarMoveSpeed, kBarMoveSpeed, kBarMoveSpeed, kTextRegistry,
                  bar_id, g_bar_vec, 0, 0, 0, 0, kBarMoveMode);
  } else {
    g_set_object_pos(kTextRegistry, bar_id, g_bar_vec, 0, 0, 0xFFFFFFFFu);
  }
}

// The object behind a bar's registry id, or 0.
u32 BarObject(u8* base, u32 bar_id) {
  const u32 root = REX_LOAD_U32(g_ui_root);
  if (bar_id == 0xFFFFFFFFu || !GuestPtr(root)) {
    return 0;
  }
  const u32 obj = g_resolve_object(root, bar_id);
  return GuestPtr(obj) ? obj : 0;
}

// The x scale the object was built with, from the thousandths its record
// carried, or 1.0 if it cannot be read.
float BarScaleX(u8* base, u32 bar_id) {
  const u32 obj = BarObject(base, bar_id);
  if (!obj) {
    return 1.0f;
  }
  const u32 bits = REX_LOAD_U32(obj + kBarObjScaleXOffset);
  float scale;
  std::memcpy(&scale, &bits, sizeof(scale));
  return scale > 0.0f ? scale : 1.0f;
}

// Resizes a bar to `width` drawn pixels, the way sub_82202358 resizes the stock
// ones: by rewriting the object's four corner vertices.
//
// The quad is not what gets drawn. The object's scale, baked in when it was
// built from the record's thousandths, still multiplies it, so the quad has to
// be divided by that scale to land on a given width. The stock bars carry a
// scale of 1.0, which is why sub_82202358 can use the width directly and we
// cannot.
//
// The y pair is sub_82202358's own, unscaled, for the same reason in reverse:
// the object's y scale is applied to it and already produces the height these
// bars have today, so the y correction that goes with that height (see
// kBarShrinkFixup) stays valid.
void SetBarWidth(u8* base, u32 bar_id, int32_t width) {
  if (bar_id == 0xFFFFFFFFu || !g_bar_quad || width <= 0) {
    return;
  }
  const auto put = [&](u32 slot, float v) {
    u32 bits;
    std::memcpy(&bits, &v, sizeof(bits));
    REX_STORE_U32(g_bar_quad + 4 * slot, bits);
  };
  const float w = static_cast<float>(width) / BarScaleX(base, bar_id);
  const float top = static_cast<float>(kBarQuadTop);
  const float bottom = static_cast<float>(kBarQuadBottom);
  put(0, 0.0f);  put(1, top);
  put(2, w);     put(3, top);
  put(4, 0.0f);  put(5, bottom);
  put(6, w);     put(7, bottom);
  g_set_object_quad(kTextRegistry, bar_id, g_bar_quad, 0, 0, 0xFFFFFFFFu);
}

// How wide `row`'s bar should be while `index` is selected, in pixels.
//
// sub_82202358 measures the value's text with sub_821D4598 and adds 70. Our
// values cannot be measured that way: a type-200 record creates no object, so
// there is nothing on the screen to ask. The same per-character estimate the
// value columns are laid out with stands in, which keeps the bar and the
// spacing of the text inside it consistent by construction.
int32_t BarWidthPx(const OptionRow& row, int index) {
  const int lang = DrawLanguage();
  if (index < 0 || index >= static_cast<int>(row.values.size())) {
    return 0;
  }
  const std::string& text = ValueText(row.values[index], lang);
  // A value that rides a stock BTX string has no literal to measure.
  if (text.empty()) {
    return kBtxBarWidthPx;
  }
  return TextWidth(text) + kBarTextPad +
         kBarCharExtra * static_cast<int32_t>(text.size());
}

void MoveOptionBar(u8* base, int page, u32 row, int value_index, bool move) {
  PageState& st = Page(page);
  if (row >= st.bar_id.size() || st.bar_id[row].empty() || !g_bar_vec) {
    return;
  }
  const OptionRow& def = Rows()[st.rows[row]];
  // One y for both mechanisms; the instant one is biased only for a bar of the
  // screen as built, never for one being put back on a settled screen.
  const int32_t y = BarY(page, row);
  const int32_t instant_y = st.bars_parked ? y : y + InstantBarBiasY(page);
  const u32 bar_id = st.bar_id[row][0];

  PlaceBar(base, bar_id, BarX(page, def, value_index), move ? y : instant_y,
           move);
  // Width is per value, so it is rewritten every time the bar moves. This is
  // what lets one bar serve a row whose values differ in length; the row used
  // to get a pre-sized bar per value instead, swapped in and out, which is why
  // Frame Rate blinked where every other row slid.
  SetBarWidth(base, bar_id, BarWidthPx(def, value_index));
}

// ---------------------------------------------------------------------------
// Slider rows
// ---------------------------------------------------------------------------

// Entries in one of the screen's `-1`-terminated id tables.
u32 CountIdArray(u8* base, u32 screen, u32 offset, u32 max) {
  u32 n = 0;
  while (n < max && REX_LOAD_U32(screen + offset + 4 * n) != 0xFFFFFFFFu) {
    ++n;
  }
  return n;
}

// Gauges a screen made past the three its own table holds, see the
// sub_821F1B48 hook. Freed by the sub_821ED900 hook when the screen pops.
struct SideGauges {
  u32 screen;
  std::vector<u32> ids;
};
std::vector<SideGauges> g_side_gauges;
// Whether one of our lists is being walked, and the screen its first diverted
// gauge went to.
bool g_walking_ours = false;
u32 g_walk_screen = 0;

std::vector<u32>* SideGaugesOf(u32 screen) {
  for (SideGauges& s : g_side_gauges) {
    if (s.screen == screen) {
      return &s.ids;
    }
  }
  return nullptr;
}

// Every gauge on `screen` in creation order: the screen's own table, then ours.
std::vector<u32> GaugeIds(u8* base, u32 screen) {
  std::vector<u32> ids;
  const u32 n = CountIdArray(base, screen, kScreenSliderIds, kScreenSliderCount);
  for (u32 i = 0; i < n; ++i) {
    ids.push_back(REX_LOAD_U32(screen + kScreenSliderIds + 4 * i));
  }
  if (const auto* side = SideGaugesOf(screen)) {
    ids.insert(ids.end(), side->begin(), side->end());
  }
  return ids;
}

void WriteGuestString(u8* base, u32 at, const char* s);

// The text node sub_821D3AC8 would write into for `text_obj`, or 0.
//
// Walked the way sub_821D4708 walks it: any non-null node, no address test,
// since these nodes sit outside the guest image's range and GuestPtr rejects
// them.
// The iteration cap keeps a corrupt chain from hanging a menu frame.
u32 TextNodeFor(u8* base, u32 text_obj) {
  u32 node = REX_LOAD_U32(kTextNodeHead);
  for (u32 n = 0; node && node != 0xFFFFFFFFu && n < kTextNodeWalkMax; ++n) {
    if (REX_LOAD_U32(node) == text_obj) {
      return node;
    }
    node = REX_LOAD_U32(node + kTextNodeNext);
  }
  return 0;
}

// Replaces the string sub_821D3AC8 just wrote, so the number can read "70%" or
// "Off" rather than a bare number, re-setting the flags that call sets. The
// digit test guards against the second buffer it uses for one particular
// object.
void SetReadoutText(u8* base, u32 text_obj, const std::string& text, u32 chars) {
  const u32 node = TextNodeFor(base, text_obj);
  if (!node || text.size() >= kReadoutMaxChars) {
    return;
  }
  const u32 buf = node + kTextNodeBuffer;
  const u8 first = REX_LOAD_U8(buf);
  if (first < '0' || first > '9') {
    return;
  }
  WriteGuestString(base, buf, text.c_str());
  // sub_821F00F0 sizes the box for at most ten characters.
  const u32 width = (REX_LOAD_U16(node + kTextNodeHeight) - 1u) * chars / 2u;
  if (width > REX_LOAD_U16(node + kTextNodeWidth)) {
    REX_STORE_U16(node + kTextNodeWidth, static_cast<u16>(width));
  }
  REX_STORE_U8(node + 518, 0);
  REX_STORE_U8(node + 840, 0);
  REX_STORE_U8(node + 841, 0);
  REX_STORE_U32(node + 4, 1);
  REX_STORE_U8(node + 854, 0);
  REX_STORE_U8(node + 925, 1);
}

// Puts `value` on a gauge and its readout, the way sub_82200FE8 seeds the
// volume ones: clamp to the gauge's maximum, store, redraw. An empty `text`
// leaves the number as sub_821D3AC8 writes it.
void RefreshGauge(u8* base, u32 gauge_id, u32 number_id, int value, const std::string& text,
                  u32 chars = 0) {
  const u32 root = REX_LOAD_U32(g_ui_root);
  if (gauge_id == 0xFFFFFFFFu || !GuestPtr(root)) {
    return;
  }
  const u32 obj = g_resolve_object(root, gauge_id);
  if (!GuestPtr(obj)) {
    return;
  }
  const int max = static_cast<int>(REX_LOAD_U32(obj + kSliderObjMaxOffset));
  const int shown = std::clamp(value, 0, max);
  REX_STORE_U32(obj + kSliderObjValueOffset, static_cast<u32>(shown));
  g_refresh_slider(obj);
  if (number_id == 0xFFFFFFFFu) {
    return;
  }
  // A handle, not a pointer: what sub_821F6580 hands back for a number is the
  // text registry's own id, which is what sub_821D3AC8 expects. Checking it
  // with GuestPtr rejects every one of them.
  const u32 text_obj = g_resolve_object(root, number_id);
  if (!text_obj || text_obj == 0xFFFFFFFFu) {
    return;
  }
  g_set_number(kNumberRegistry, text_obj, static_cast<u32>(shown));
  if (!text.empty()) {
    SetReadoutText(base, text_obj, text, std::max<u32>(chars, static_cast<u32>(text.size())));
  }
}

// What `row`'s readout says at step `index`.
std::string SliderReadout(const OptionRow& row, int index) {
  if (row.slider_text) {
    return row.slider_text(index);
  }
  const int value = row.slider_display ? row.slider_display(index) : index;
  return std::to_string(value) + "%";
}

u32 ReadoutWidth(const OptionRow& row);

// Draws `row`'s current step on its gauge and beside it.
void RefreshSlider(u8* base, int page, u32 row) {
  const PageState& st = Page(page);
  if (row >= st.slider_id.size() || row >= st.slider_num_id.size()) {
    return;
  }
  const OptionRow& def = Rows()[st.rows[row]];
  const int index = def.get_index();
  const int value = def.slider_display ? def.slider_display(index) : index;
  RefreshGauge(base, st.slider_id[row], st.slider_num_id[row], value,
               SliderReadout(def, index), ReadoutWidth(def));
}

// Parks every one of `page`'s bars off-screen instantly, once the cursor hook
// notices the page is no longer active. The close slide itself is carried by
// the bars' parent object (see kBarBlockParentOffset), not by this.
void HideAllPageBars(u8* base, int page) {
  PageState& st = Page(page);
  if (!g_bar_vec) {
    return;
  }
  for (const auto& ids : st.bar_id) {
    for (u32 id : ids) {
      PlaceBar(base, id, kBarParkedX, 0, /*move=*/false);
    }
  }
  st.bars_parked = true;
}

// ---------------------------------------------------------------------------
// Extra values on the game's own Voice row
// ---------------------------------------------------------------------------
//
// Every other row on these screens is one we added. This one is the game's:
// its label and its two values are stock display-list records, its highlight
// bar is a stock object, and its input is handled by sub_82201620. A mod voice
// language has to appear as a *third value on that row* rather than on a row of
// our own, because the player must be able to mix it freely with the Text row -
// mod voice with stock text, stock voice with mod text.
//
// Three things are therefore grafted onto a row we do not own:
//
//   1. a text record per extra value, spliced in with our own rows' records.
//      Records carry absolute coordinates, so one authored at the Voice row's
//      own y lands on the Voice row no matter where in the list it sits, and
//      a type-200 record creates nothing in the screen's id array, so it cannot
//      renumber the stock bars.
//   2. the stock bar, re-placed onto the extra value every frame. The guest's
//      selector byte is left at the donor's value while a mod voice language is
//      active (it has to be: it is the guest's own bank-cache key), so
//      sub_82201620 believes the donor is selected and parks the bar on the
//      donor's column. Overriding the position per frame is what puts it back,
//      and it is the same mechanism PlacePageBars already uses for our rows.
//   3. left/right on the row, taken over only for the transitions the stock
//      handler cannot make. It is not bypassed (it also drives navigation and
//      cancel for the whole screen), so instead the two direction bits are
//      masked out of the pad for the duration of the call it must not see.
constexpr u32 kVoiceRowIndex = 1;         // group sub-index, right after Subtitles
constexpr u32 kVoiceBarSlot = 92;         // screen +92, element 4 of the id array
constexpr int32_t kVoiceRecordY = 385;    // the row's own record y (Subtitles is 335)
constexpr u32 kVoiceByte = 0x8243FC06u;   // BYTE2(dword_8243FC04): 0 = Japanese
constexpr int kVoiceStockValues = 2;
// Synthetic BTX ids for the extra values, past the last id any row can claim so
// the two ranges cannot collide however many rows are registered.
// Below the rows' ids, which run on for as many rows as mods register.
constexpr u32 kVoiceSidBase = kRowSidBase - 20u;
static_assert(ETERNALSONATA_LANG_COUNT - 2 <= 20, "voice ids fit below the rows'");

// One guest string per extra value, allocated on the first build that needs it.
std::vector<u32> g_voice_addr;

// How many values the row has in total. Two unless a mod added voice languages.
int VoiceValueCount() {
  return std::min(eternalsonata::VoiceLanguageCount(),
                  static_cast<int>(kMaxRowValues));
}

bool VoiceRowExtended() { return VoiceValueCount() > kVoiceStockValues; }

// What the guest itself thinks is selected, as a *column*. Only meaningful for
// the stock two. Not the byte: the row is drawn English then Japanese while the
// byte is 0 for Japanese, which is why the game's own placement reads
// `200 * (byte ^ 1)`. The mapping lives in settings.cpp, so this cannot drift
// from the list the row is drawn out of.
int VoiceGuestIndex(u8* base) {
  return eternalsonata::VoiceLanguageIndexForGuestByte(REX_LOAD_U8(kVoiceByte) ? 1 : 0);
}

// The row's current value. While it is one of the stock two the guest's byte is
// the authority, since the game's own handler moves it; a mod value can only
// come from the cvar.
int VoiceIndex(u8* base) {
  const int active = eternalsonata::ActiveVoiceLanguageIndex();
  return active >= kVoiceStockValues ? active : VoiceGuestIndex(base);
}

// Runtime x of the row's bar for value `index`. The stock two sit on the plain
// 200px column pitch the row was authored with, so the extra ones simply
// continue it. There is no squeezing to do, because the row keeps its stock
// values' own widths whatever we add.
int32_t VoiceBarX(int page, int index) {
  return Page(page).value_base_x + kRecordToRuntimeX + kBarColumnStride * index;
}

// The stock bar object's registry id, read out of the screen's id array at the
// same offset sub_82201620 reads it from.
u32 VoiceBarId(u8* base) {
  const u32 screen = CurrentScreenObject(base);
  if (!screen) {
    return 0xFFFFFFFFu;
  }
  return REX_LOAD_U32(screen + kVoiceBarSlot);
}

// The bar object itself, or 0. Its width lives here rather than in the registry
// the position goes through, so sizing it needs the object.
u32 VoiceBarObject(u8* base) {
  const u32 bar_id = VoiceBarId(base);
  const u32 root = REX_LOAD_U32(g_ui_root);
  if (bar_id == 0xFFFFFFFFu || !GuestPtr(root)) {
    return 0;
  }
  const u32 obj = g_resolve_object(root, bar_id);
  return GuestPtr(obj) ? obj : 0;
}

// The bar's width, as an x scale in the same thousandths a type-100-family
// record carries at +0x10 (read back live at 0.45 from a 450-thousandths
// record). This row's bar is a single object that its handler resizes as the
// value changes, so the width is as much per-value state as the position is,
// and on an extra value it would otherwise keep whatever the last stock value
// left behind.
float VoiceBarScale(u8* base) {
  const u32 obj = VoiceBarObject(base);
  if (!obj) {
    return -1.0f;
  }
  const u32 bits = REX_LOAD_U32(obj + kBarObjScaleXOffset);
  float scale;
  std::memcpy(&scale, &bits, sizeof(scale));
  return scale;
}

void SetVoiceBarScale(u8* base, float scale) {
  const u32 obj = VoiceBarObject(base);
  if (!obj || !(scale > 0.0f)) {
    return;
  }
  u32 bits;
  std::memcpy(&bits, &scale, sizeof(bits));
  REX_STORE_U32(obj + kBarObjScaleXOffset, bits);
}

// The width the game itself gave each of its own two values, learned by
// watching rather than assumed. Needed because returning from an extra value to
// a stock one goes through our code, not the row handler's: the press that made
// the move was hidden from it, so it never resizes the bar back and the stock
// value would keep the extra value's width. Sampled while a stock value is
// selected, which is the only time the number on the object is the game's.
float g_voice_stock_scale[kVoiceStockValues] = {-1.0f, -1.0f};

void CaptureVoiceBarScale(u8* base, int index) {
  if (index < 0 || index >= kVoiceStockValues) {
    return;
  }
  const float scale = VoiceBarScale(base);
  if (scale > 0.0f) {
    g_voice_stock_scale[index] = scale;
  }
}

// Puts the row's bar on `index` and sizes it to the value under it. An extra
// value is sized by the same per-character estimate every other row's bar uses,
// applied to the label actually drawn; a stock value is put back to whatever the
// game last had it at, and left alone until then.
void PlaceVoiceBar(u8* base, int page, int index, bool move) {
  PlaceBar(base, VoiceBarId(base), VoiceBarX(page, index),
           kVoiceRecordY + kRecordToRuntimeY, move);
  if (index >= kVoiceStockValues) {
    const char* label = eternalsonata::VoiceLanguageLabel(index);
    if (label) {
      SetVoiceBarScale(base, static_cast<float>(BarWidthForText(label)) / 1000.0f);
    }
  } else {
    SetVoiceBarScale(base, g_voice_stock_scale[index]);
  }
}

// Writes the voice_language cvar to match `index`, through the accessor rather
// than the cvar directly so the persist happens exactly as it does from the F4
// overlay. A no-op when it already says
// so: this is reached from a per-press path, and rewriting settings.toml for a
// value that did not change would be a file write per keypress.
void VoiceSetIndex(int index) {
  if (eternalsonata::VoiceLanguageIndex() != index) {
    eternalsonata::SetVoiceLanguageSetting(index);
  }
}

// The menu object the cursor hook below reads its group state out of.
constexpr u32 kMenuRoot = 0x824400E8u;

// Which item of `group_id` the cursor is parked on, or -1 when that group is
// not the selected one. Same walk the cursor hook does for our own rows: nodes
// are chained at +48, the group's id is at +0 and its current sub-index at
// +0x2C.
int CurrentGroupRow(u8* base, u32 group_id) {
  const u32 menu = REX_LOAD_U32(kMenuRoot);
  if (!GuestPtr(menu) || REX_LOAD_U32(menu + 396) != group_id) {
    return -1;
  }
  for (u32 i = REX_LOAD_U32(menu + 392); GuestPtr(i); i = REX_LOAD_U32(i + 48)) {
    if (REX_LOAD_U32(i) == group_id) {
      return REX_LOAD_U8(i + 0x2C);
    }
  }
  return -1;
}

// ---------------------------------------------------------------------------
// Master Volume, inside the game's own volume block
// ---------------------------------------------------------------------------
//
// The block is one selectable group of three entries driven by sub_82201FB0,
// which picks the gauge by the cursor's index in the group. Master Volume
// becomes index 0: the group gets a fourth item below the stock three, added
// each frame the way our rows are added to group 2, and the handler is shown
// the index one lower while the cursor is on a stock entry.
constexpr u32 kVolumeGroupId = 3;
constexpr u8 kVolumeStockEntries = 3;
// Options list offsets, past any language lead: the "Volume" heading, whose y
// the Master entry shares, Music's label, whose column it shares, and the
// short rule under Music.
constexpr u32 kVolumeHeadingOffset = 0x308u;
constexpr u32 kMusicLabelOffset = 0x330u;
constexpr u32 kMusicRuleOffset = 0x358u;
constexpr u32 kMasterVolumeSid = kVoiceSidBase - 1u;
constexpr u32 kMasterNumberWidth = 3u;  // "100", like the stock readouts
// sub_82201FB0's own pacing: dword_8243F374 counts frames a direction is held
// on the active pad (index dword_824408EC into the 464 byte pad records), and
// a step lands on the first frame and on every frame from the twelfth.
constexpr u32 kVolumeHeldFrames = 0x8243F374u;
constexpr u32 kActivePad = 0x824408ECu;
constexpr u32 kPadStride = 464u;
constexpr u32 kPadHeld = 424u;
constexpr u32 kVolumeRepeatFrame = 12u;
// sub_82202710 places a readout this far right of its gauge and this far up.
constexpr float kNumberGaugeDX = 270.0f;
constexpr float kNumberGaugeDY = -2.0f;

u32 g_master_label_addr = 0;
u32 g_master_gauge = 0xFFFFFFFFu;
u32 g_master_number = 0xFFFFFFFFu;
// A step changes the cvar at once and writes settings.toml when the direction
// is let go, rather than once per frame while it is held.
bool g_master_unsaved = false;

u32 FindGroupNode(u8* base, u32 group_id) {
  const u32 menu = REX_LOAD_U32(kMenuRoot);
  if (!GuestPtr(menu)) {
    return 0;
  }
  for (u32 i = REX_LOAD_U32(menu + 392); GuestPtr(i); i = REX_LOAD_U32(i + 48)) {
    if (REX_LOAD_U32(i) == group_id) {
      return i;
    }
  }
  return 0;
}

// Gives the volume group its fourth item, one pitch below the stock three.
void ExtendVolumeGroup(u8* base) {
  const u32 node = FindGroupNode(base, kVolumeGroupId);
  if (!node || REX_LOAD_U8(node + 0x0C) != kVolumeStockEntries) {
    return;
  }
  const u32 items = REX_LOAD_U32(node + 8);
  if (!GuestPtr(items)) {
    return;
  }
  const u32 first = REX_LOAD_U32(items);
  const u32 last = REX_LOAD_U32(items + 4 * (kVolumeStockEntries - 1));
  const u32 added = REX_LOAD_U32(items + 4 * kVolumeStockEntries);
  if (!GuestPtr(first) || !GuestPtr(last) || !GuestPtr(added)) {
    return;
  }
  REX_STORE_U32(added + 4, REX_LOAD_U32(first + 4));
  REX_STORE_U32(added + 8, REX_LOAD_U32(last + 8) + kRowYStep);
  REX_STORE_U8(node + 0x0C, kVolumeStockEntries + 1);
  REX_STORE_U8(node + 0x0D, kVolumeStockEntries + 1);
}

void RefreshMasterVolume(u8* base) {
  RefreshGauge(base, g_master_gauge, g_master_number, eternalsonata::MasterVolumePercent(), "");
}

// sub_8217BF28(out, registry, id) -> {x, y, z}: an object's position.
REX_IMPORT(__imp__sub_8217BF28, g_object_position, u32(u32, u32, u32));
// sub_821D35E8(x, y, registry, text object) moves a readout.
REX_IMPORT(__imp__sub_821D35E8, g_place_text, u32(double, double, u32, u32));

// sub_82202710 lines the stock gauges up after the widest of their labels and
// moves each readout with its gauge. Master Volume follows Music's.
void AlignMasterVolume(u8* base) {
  const u32 screen = Page(kPageOptions).screen;
  const u32 root = REX_LOAD_U32(g_ui_root);
  if (!screen || !GuestPtr(root) || !g_bar_vec || !g_pos_out || g_master_gauge == 0xFFFFFFFFu) {
    return;
  }
  const u32 music = g_object_position(g_pos_out, kTextRegistry, REX_LOAD_U32(screen + kScreenSliderIds));
  const float x = std::bit_cast<float>(REX_LOAD_U32(music));
  const u32 master = g_object_position(g_pos_out, kTextRegistry, g_master_gauge);
  const float y = std::bit_cast<float>(REX_LOAD_U32(master + 4));
  REX_STORE_U32(g_bar_vec, std::bit_cast<u32>(x));
  REX_STORE_U32(g_bar_vec + 4, std::bit_cast<u32>(y));
  REX_STORE_U32(g_bar_vec + 8, 0);
  g_set_object_pos(kTextRegistry, g_master_gauge, g_bar_vec, 0, 0, 0xFFFFFFFFu);
  const u32 text_obj = g_master_number != 0xFFFFFFFFu ? g_resolve_object(root, g_master_number) : 0;
  if (text_obj && text_obj != 0xFFFFFFFFu) {
    g_place_text(x + kNumberGaugeDX, y + kNumberGaugeDY, kNumberRegistry, text_obj);
  }
}

// Steps Master Volume on the handler's own pacing, while the cursor is on it.
void MasterVolumeInput(u8* base) {
  const u32 pad = REX_LOAD_U32(kActivePad);
  const u32 held = REX_LOAD_U32(kPad0 + kPadStride * pad + kPadHeld);
  if (!(held & (kLeftMask | kRightMask))) {
    if (g_master_unsaved) {
      g_master_unsaved = false;
      eternalsonata::SaveUserSettings();
    }
    return;
  }
  const u32 frames = REX_LOAD_U32(kVolumeHeldFrames);
  if (frames != 1 && frames < kVolumeRepeatFrame) {
    return;
  }
  const int step = (held & kRightMask) ? 1 : -1;
  const int before = eternalsonata::MasterVolumePercent();
  const int after = std::clamp(before + step, 0, 100);
  if (after == before) {
    return;
  }
  eternalsonata::SetMasterVolumePercent(after, /*save=*/false);
  g_master_unsaved = true;
  RefreshMasterVolume(base);
}

// Hides a press from the stock handler for the duration of one call, by
// clearing the direction bits in every pad word it could be reading.
//
// All four are masked, and that is a measured requirement rather than caution:
// masking only the just-pressed (+428) and pressed-or-repeat (+432) words left
// sub_82201620 still acting on the press. It reached it some other way (the
// held word (+424) against the previous-frame word (+8) is the obvious
// candidate), and the symptom was the bar creeping off the extra value as the
// handler animated it toward the donor's column while the per-frame placement
// snapped it back. Only the two direction bits are cleared, so nothing else the
// handler does in that call is disturbed.
struct MaskedDirections {
  u8* base;
  static constexpr u32 kOffsets[] = {8, 424, kPadPressed, kPadRepeat};
  u32 saved[std::size(kOffsets)];
  explicit MaskedDirections(u8* b) : base(b) {
    const u32 keep = ~(kLeftMask | kRightMask);
    for (size_t i = 0; i < std::size(kOffsets); ++i) {
      saved[i] = REX_LOAD_U32(kPad0 + kOffsets[i]);
      REX_STORE_U32(kPad0 + kOffsets[i], saved[i] & keep);
    }
  }
  ~MaskedDirections() {
    u8* base = this->base;
    for (size_t i = 0; i < std::size(kOffsets); ++i) {
      REX_STORE_U32(kPad0 + kOffsets[i], saved[i]);
    }
  }
};

int FrameRateGetIndex() { return eternalsonata::FrameRateOptionIndex(); }

void FrameRateSetIndex(u8* base, int idx) {
  eternalsonata::SetFrameRateOption(idx);
  REXLOG_INFO("[options] frame_rate -> {}",
              eternalsonata::FrameRateOptionLabel(idx));
}

// The row's value is a step index; the percentage behind it is settings.h's
// business, so this row and the overlay's slider offer the same steps.
int RenderScaleGet() { return eternalsonata::RenderScaleOptionIndex(); }

void RenderScaleSet(u8* base, int index) {
  eternalsonata::SetRenderScaleOption(index);
  REXLOG_INFO("[options] render resolution -> {}% (cvar now {}%)",
              eternalsonata::RenderScaleOptionPercent(index),
              eternalsonata::RenderScalePercent());
}

// Text language. Applies live; the screen itself switches on its next entry.
// The row lists only the languages this release has text for, so its column is
// a position in VisibleUserLanguages rather than a list index.
int TextGetIndex() {
  const auto visible = eternalsonata::VisibleUserLanguages();
  const auto it = std::find(visible.begin(), visible.end(), eternalsonata::UserLanguageIndex());
  return it != visible.end() ? static_cast<int>(it - visible.begin()) : 0;
}

void TextSetIndex(u8* base, int column) {
  const auto visible = eternalsonata::VisibleUserLanguages();
  if (column < 0 || column >= static_cast<int>(visible.size()))
    return;
  const int idx = visible[column];
  eternalsonata::SetUserLanguageSetting(idx);
  REXLOG_INFO("[options] user_language -> {}",
              eternalsonata::UserLanguageCode(idx));
}

int OverworldModelGetIndex() {
  return eternalsonata::FieldPlayerModelOverride::Selection() ==
                 eternalsonata::FieldPlayerModelOverride::kSelectionDefault
             ? 0
             : 1;
}

void OverworldModelSetIndex(u8* base, int idx) {
  // SetSelection persists on its own, the same way the overlay's row does.
  eternalsonata::FieldPlayerModelOverride::SetSelection(
      idx == 0 ? eternalsonata::FieldPlayerModelOverride::kSelectionDefault
               : eternalsonata::FieldPlayerModelOverride::kSelectionFollowParty);
  REXLOG_INFO("[options] field_leader_model -> {}", idx == 0 ? "default" : "leader");
}

void WriteGuestString(u8* base, u32 at, const char* s) {
  for (u32 i = 0;; ++i) {
    REX_STORE_U8(at + i, static_cast<u8>(s[i]));
    if (!s[i]) {
      return;
    }
  }
}

// The stock rows' text box width. Text wider than its box wraps onto a second
// line the row has no room to show.
constexpr int32_t kTextBoxWidth = 300;

void WriteTextRecord(u8* base, u32 at, u32 id, int32_t x, int32_t y,
                     int32_t width = kTextBoxWidth) {
  REX_STORE_U32(at + 0x00, kTextRecord);
  REX_STORE_U32(at + 0x04, id);
  REX_STORE_U32(at + 0x08, static_cast<u32>(x));
  REX_STORE_U32(at + 0x0C, static_cast<u32>(y));
  REX_STORE_U32(at + 0x10, static_cast<u32>(width));
  REX_STORE_U32(at + 0x14, 48);   // height
  REX_STORE_U32(at + 0x18, 0);
  REX_STORE_U32(at + 0x1C, kTextRecordBytes);
  REX_STORE_U32(at + 0x20, 0xFFFFFFFFu);
  REX_STORE_U32(at + 0x24, 1);
}

// Clone the stock Subtitles bar record verbatim and move it to our row's y.
// Cloning rather than hand-writing keeps every field we have not identified
// (notably the width at +0xC) at whatever the game already uses.
void WriteBarRecord(u8* base, u32 at, u32 src_list, u32 parent, int32_t x,
                    int32_t y, int32_t width) {
  std::memcpy(REX_RAW_ADDR(at), REX_RAW_ADDR(src_list + kBarRecordOffset),
              kBarRecordBytes);
  REX_STORE_U32(at + kBarBlockParentOffset, parent);
  // The x the stock record carries is the value column of value 0 (490 in the
  // Italian list, the same number the Subtitles value text record holds), so
  // it answers the same question ValueColumnOffset does. Writing the row's
  // *current* value into it - in the runtime space the placement call uses, see
  // the caller - is what gets the bar created where it belongs instead of on
  // value 0, so no frame ever shows it anywhere else.
  REX_STORE_U32(at + kBarBlockXOffset, static_cast<u32>(x));
  REX_STORE_U32(at + kBarBlockYOffset, static_cast<u32>(y));
  REX_STORE_U32(at + kBarBlockWOffset, static_cast<u32>(width));
  REX_STORE_U32(at + kBarBlockHOffset, static_cast<u32>(kBarHeight));
}

// Clones a stock volume gauge onto our row, bracketed by its own layer pair.
// Cloning keeps every field we have not identified, the maximum of 100 among
// them. Returns the bytes written.
u32 WriteSliderRecords(u8* base, u32 at, u32 tpl_list, int32_t x, int32_t y,
                       int max, u32 number_width, int32_t number_dx = 0) {
  REX_STORE_U32(at + 0x00, kLayerRecord);
  REX_STORE_U32(at + 0x04, kSliderLayer);
  at += kLayerRecordBytes;
  std::memcpy(REX_RAW_ADDR(at), REX_RAW_ADDR(tpl_list + kSliderRecordOffset),
              kSliderRecordBytes);
  // The number's offset from the gauge is taken from the record being cloned
  // rather than hardcoded, so it keeps whatever gap the game itself uses.
  const int32_t num_dx =
      static_cast<int32_t>(REX_LOAD_U32(at + kSliderNumXOffset)) -
      static_cast<int32_t>(REX_LOAD_U32(at + kSliderXOffset));
  const int32_t num_dy =
      static_cast<int32_t>(REX_LOAD_U32(at + kSliderNumYOffset)) -
      static_cast<int32_t>(REX_LOAD_U32(at + kSliderYOffset));
  REX_STORE_U32(at + kSliderXOffset, static_cast<u32>(x));
  REX_STORE_U32(at + kSliderYOffset, static_cast<u32>(y));
  REX_STORE_U32(at + kSliderNumXOffset, static_cast<u32>(x + num_dx + number_dx));
  REX_STORE_U32(at + kSliderNumYOffset, static_cast<u32>(y + num_dy));
  REX_STORE_U32(at + kSliderNumWidthOffset, number_width);
  if (max > 0) {
    REX_STORE_U32(at + kSliderMaxOffset, static_cast<u32>(max));
  }
  at += kSliderRecordBytes;
  REX_STORE_U32(at + 0x00, kLayerRecord);
  REX_STORE_U32(at + 0x04, 0);
  return 2 * kLayerRecordBytes + kSliderRecordBytes;
}

// Clone the stock row separator and move it to our row's y, same reasoning as
// WriteBarRecord: cloning keeps x and width at whatever the game already uses
// (120 / 950 in every language) instead of hardcoding them here.
void WriteSeparatorRecord(u8* base, u32 at, u32 src_list, int32_t y) {
  std::memcpy(REX_RAW_ADDR(at), REX_RAW_ADDR(src_list + kSepRecordOffset),
              kSepRecordBytes);
  REX_STORE_U32(at + kSepYOffset, static_cast<u32>(y));
}

int32_t RowBarDisplayY(int page, u32 row) {
  return RowRecordY(page, row) + kBarShrinkFixup;
}

// Global row indices drawn on `page`, in registration order.
std::vector<u32> RowsOnPage(int page) {
  std::vector<u32> out;
  const RowStore& rows = Rows();
  for (u32 r = 0; r < rows.size(); ++r) {
    if (rows[r].page == page && (!rows[r].visible || rows[r].visible())) {
      out.push_back(r);
    }
  }
  return out;
}

// The selection block's records, {type, ...} in words (see docs/debug-hooks.md
// §14): begin group, one item per row, end of items, navigation links.
constexpr u32 kSelectBegin = 1500u;
constexpr u32 kSelectEnd = 1501u;
constexpr u32 kSelectItem = 1502u;
constexpr u32 kSelectLinks = 1503u;
constexpr u32 kSelectState = 2101u;
constexpr u32 kSelectItemBytes = 0x10u;
constexpr u32 kSelectItemYOffset = 0x08u;
constexpr u32 kSelectItemIdOffset = 0x0Cu;

// Page 2's own rows, which the mods pages draw over: its text and its
// controller icon ({100, sprite, x, y, sx, sy, -1}), everything above the hint
// line at record y 490. Moved off screen rather than dropped, because the
// handlers index the screen's objects by position.
constexpr int32_t kButtonsHintY = 490;

void HideButtonRows(u8* base, u32 list, u32 bytes) {
  for (u32 off = 0; off + kTextRecordBytes <= bytes; off += 4) {
    const u32 rec = list + off;
    const u32 type = REX_LOAD_U32(rec);
    u32 size = 0;
    if (type == kTextRecord && REX_LOAD_U32(rec + 0x1C) == kTextRecordBytes &&
        REX_LOAD_U32(rec + 0x20) == 0xFFFFFFFFu) {
      size = kTextRecordBytes;
    } else if (type == kIconRecord && REX_LOAD_U32(rec + 0x18) == 0xFFFFFFFFu) {
      size = kIconRecordBytes;
    } else {
      continue;
    }
    if (static_cast<int32_t>(REX_LOAD_U32(rec + 0x0C)) < kButtonsHintY) {
      REX_STORE_U32(rec + 0x08, static_cast<u32>(kBarParkedX));
    }
    off += size - 4;
  }
}

// Rewrites page 2's selection block, [src, end), with one item per mods page
// row in place of the three button rows, cloned from the first of those so the
// cursor column and pitch stay the game's. Returns the bytes written, or 0 if
// the block is not shaped as expected.
u32 WriteModsSelection(u8* base, u32 at, u32 src, u32 end, u32 rows) {
  const u32 start = at;
  u32 item = 0;
  while (src < end) {
    const u32 type = REX_LOAD_U32(src);
    u32 words = 0;
    switch (type) {
      case kSelectState:
        words = 1;
        break;
      case kSelectBegin:
        words = 2;
        break;
      case kSelectItem:
        if (!item) {
          item = src;
        }
        src += kSelectItemBytes;
        continue;
      case kSelectEnd:
        if (!item) {
          return 0;
        }
        for (u32 r = 0; r < rows; ++r) {
          std::memcpy(REX_RAW_ADDR(at), REX_RAW_ADDR(item), kSelectItemBytes);
          const int32_t y = static_cast<int32_t>(REX_LOAD_U32(item + kSelectItemYOffset));
          REX_STORE_U32(at + kSelectItemYOffset, static_cast<u32>(y + kRowYStep * static_cast<int32_t>(r)));
          REX_STORE_U32(at + kSelectItemIdOffset,
                        REX_LOAD_U32(item + kSelectItemIdOffset) + r);
          at += kSelectItemBytes;
        }
        words = 1;
        break;
      case kSelectLinks:
        words = 6;
        break;
      default:
        REXLOG_WARN("[options] mods page: unexpected record {} in the selection block",
                    type);
        return 0;
    }
    std::memcpy(REX_RAW_ADDR(at), REX_RAW_ADDR(src), 4 * words);
    at += 4 * words;
    src += 4 * words;
  }
  return at - start;
}

// The last page RB can reach: mods pages run on while each has rows.
int LastPage() {
  int last = kPageButtons;
  while (!RowsOnPage(last + 1).empty()) {
    ++last;
  }
  return last;
}

// The "1/2" in the hint line is two number records, {300, value, x, y, 40, -1,
// digits}, current page first. Both screens draw it at y 490.
constexpr u32 kNumberRecord = 300u;
constexpr u32 kNumberRecordBytes = 0x1Cu;

u32 Digits(u32 v) { return v >= 10 ? 1 + Digits(v / 10) : 1; }

void PatchPageCounter(u8* base, u32 list, u32 bytes, int page) {
  const u32 total = static_cast<u32>(LastPage() + 1);
  u32 seen = 0;
  for (u32 off = 0; off + kNumberRecordBytes <= bytes && seen < 2; off += 4) {
    const u32 rec = list + off;
    if (REX_LOAD_U32(rec) != kNumberRecord ||
        static_cast<int32_t>(REX_LOAD_U32(rec + 0x0C)) != kButtonsHintY ||
        REX_LOAD_U32(rec + 0x14) != 0xFFFFFFFFu) {
      continue;
    }
    const u32 value = seen == 0 ? static_cast<u32>(page + 1) : total;
    REX_STORE_U32(rec + 4, value);
    REX_STORE_U32(rec + 0x18, Digits(value));
    ++seen;
    off += kNumberRecordBytes - 4;
  }
  if (seen != 2) {
    REXLOG_WARN("[options] page {}: page counter not found", page + 1);
  }
}

// sub_82201620 puts the Voice bar on column `byte ^ 1` in every language, which
// matches every list but the Japanese one: that list draws Japanese (BTX 43)
// left of English (BTX 44), so the bar sat on the other label. Restores the
// English first order the handler and VoiceGuestIndex assume.
constexpr u32 kVoiceSidJapanese = 43u;
constexpr u32 kVoiceSidEnglish = 44u;

void FixVoiceValueOrder(u8* base, u32 list, u32 bytes) {
  u32 ja = 0, en = 0;
  for (u32 off = 0; off + kTextRecordBytes <= bytes && !(ja && en); off += 4) {
    const u32 rec = list + off;
    if (REX_LOAD_U32(rec) != kTextRecord ||
        static_cast<int32_t>(REX_LOAD_U32(rec + 0x0C)) != kVoiceRecordY) {
      continue;
    }
    const u32 sid = REX_LOAD_U32(rec + 4);
    if (sid == kVoiceSidJapanese) {
      ja = rec;
    } else if (sid == kVoiceSidEnglish) {
      en = rec;
    }
  }
  if (!ja || !en) {
    return;
  }
  const u32 ja_x = REX_LOAD_U32(ja + 8);
  const u32 en_x = REX_LOAD_U32(en + 8);
  if (static_cast<int32_t>(ja_x) < static_cast<int32_t>(en_x)) {
    REX_STORE_U32(ja + 8, en_x);
    REX_STORE_U32(en + 8, ja_x);
  }
}

// Allocates the guest-side label and value strings for every row registered so
// far. Page-independent: a row keeps its strings whichever page it is on, and
// rows that already have theirs are left alone.
template <typename Mem>
bool EnsureRowStrings(u8* base, Mem* mem) {
  const RowStore& rows = Rows();
  const u32 row_count = static_cast<u32>(rows.size());
  if (row_count <= g_strings_rows) {
    return true;
  }
  g_label_addr.resize(row_count, 0);
  g_value_addr.resize(row_count);
  for (u32 r = g_strings_rows; r < row_count; ++r) {
    g_label_addr[r] = mem->SystemHeapAlloc(64, 0x20);
    if (!g_label_addr[r]) {
      REXLOG_WARN("[options] native rows: guest allocation failed");
      return false;
    }
    g_value_addr[r].assign(rows[r].values.size(), 0);
    for (u32 v = 0; v < rows[r].values.size(); ++v) {
      const OptionValue& val = rows[r].values[v];
      // Allocated for a value that has text in *any* language: which of them is
      // drawn is decided per build (see EnsurePageRows), and a mod may translate
      // a value after the buffer already exists. A value with no text at all
      // rides a stock BTX string instead and needs nothing here.
      bool has_text = false;
      for (int l = 0; l < kLanguageCount && !has_text; ++l) {
        has_text = !val.literal[l].empty();
      }
      if (!has_text) {
        continue;
      }
      g_value_addr[r][v] = mem->SystemHeapAlloc(64, 0x20);
      if (!g_value_addr[r][v]) {
        REXLOG_WARN("[options] native rows: guest allocation failed");
        return false;
      }
    }
  }
  g_strings_rows = row_count;
  return true;
}

// How many characters `row`'s readout box is laid out for: its longest
// readout, so a word is not clipped.
u32 ReadoutWidth(const OptionRow& row) {
  if (!row.slider_text) {
    return kSliderNumWidth;
  }
  size_t longest = 0;
  for (int i = 0; i < row.slider_steps; ++i) {
    longest = std::max(longest, row.slider_text(i).size());
  }
  return std::max<u32>(static_cast<u32>(longest), kSliderNumWidth);
}

// Master Volume, a fourth entry at the top of the stock volume block: its label
// in the column Music sits in, a gauge cloned from Music's, and the short rule
// the block draws between its entries. menu_layouts.txt moved the stock
// entries down one pitch to make room. Returns the bytes written.
template <typename Mem>
u32 WriteMasterVolumeRecords(u8* base, Mem* mem, u32 at, u32 tpl_list) {
  const u32 start = at;
  if (!g_master_label_addr) {
    g_master_label_addr = mem->SystemHeapAlloc(64, 0x20);
  }
  if (!g_master_label_addr) {
    return 0;
  }
  WriteGuestString(base, g_master_label_addr, DrawnLabel(kLabelMasterVolume).c_str());
  const int32_t y = static_cast<int32_t>(REX_LOAD_U32(tpl_list + kVolumeHeadingOffset + 0x0C));
  const int32_t music_y = static_cast<int32_t>(REX_LOAD_U32(tpl_list + kMusicLabelOffset + 0x0C));
  WriteTextRecord(base, at, kMasterVolumeSid,
                  static_cast<int32_t>(REX_LOAD_U32(tpl_list + kMusicLabelOffset + 0x08)), y);
  at += kTextRecordBytes;
  at += WriteSliderRecords(
      base, at, tpl_list,
      static_cast<int32_t>(REX_LOAD_U32(tpl_list + kSliderRecordOffset + kSliderXOffset)),
      y + kSliderRecordDY, 0, kMasterNumberWidth);
  std::memcpy(REX_RAW_ADDR(at), REX_RAW_ADDR(tpl_list + kMusicRuleOffset), kSepRecordBytes);
  const int32_t rule_y = static_cast<int32_t>(REX_LOAD_U32(at + kSepYOffset));
  REX_STORE_U32(at + kSepYOffset, static_cast<u32>(rule_y - (music_y - y)));
  at += kSepRecordBytes;
  return at - start;
}

// Builds `page`'s extended list: every row registered onto it gets a label + N
// value text records at its own 50px-pitch row, then every row's bar record,
// appended past the last stock object-creating record (see the ordering rule
// below).
//
// The contents are rewritten on every entry rather than built once. That costs
// nothing (it is a memcpy of under 0x900 bytes) and keeps each row's value text
// in step with its cvar, since the interpreter only reads the list at screen
// construction. Rewriting every entry is also what lets a row registered by a
// mod after the first entry still appear: the buffer grows below, and the next
// build picks the new row up.
//
// Both pages are built by this one function. What differs is entirely in
// Layout(page): which list to copy, where to splice, and where the rows start.
// The *record templates* - the bar, the separator, the value column x - are
// read from the Options list on both pages, because page 2 has no rows of this
// shape to clone from; that is safe because the templates are static xex data,
// readable no matter which screen is being built.
void EnsurePageRows(u8* base, int page, int lang_idx) {
  PageState& st = Page(page);
  if (st.failed) {
    return;
  }
  auto* mem = rex::system::kernel_memory();
  if (!mem) {
    st.failed = true;
    return;
  }
  if (!EnsureRowStrings(base, mem)) {
    st.failed = true;
    return;
  }

  const PageLayout& pl = Layout(page);
  const RowStore& all = Rows();
  if (page == kPageSystem) {
    RefreshUpdateRow(Rows()[g_update_row]);
    RefreshCompanionRow(Rows()[g_companion_row]);
  }
  st.rows = RowsOnPage(page);
  const u32 row_count = static_cast<u32>(st.rows.size());

  const u32 lead = page == kPageOptions ? kOptionsListLead[lang_idx] : 0;
  const u32 list_bytes = pl.list_bytes + lead;
  const u32 insert_offset = pl.insert_offset + lead;
  u32 bytes = list_bytes + static_cast<u32>(sizeof(u32));
  for (const u32 r : st.rows) {
    // Two text records per row before its values: the label, and the restart
    // marker. The marker is only emitted while the row is actually pending, but
    // it is always budgeted for, so the buffer does not have to be resized the
    // first time a player changes a restart-scoped setting.
    bytes += 2 * kTextRecordBytes +
             static_cast<u32>(all[r].values.size()) * kTextRecordBytes +
             kSepRecordBytes + BarsForRow(all[r], DrawLanguage()) * kBarRecordBytes;
    if (all[r].slider) {
      bytes += 2 * kLayerRecordBytes + kSliderRecordBytes;
    }
  }
  // One more text record per extra value on the game's own Voice row. Budgeted
  // unconditionally on page 1 so enabling a voice mod cannot be what makes the
  // buffer too small; it is a handful of bytes.
  const u32 voice_extra =
      page == kPageOptions
          ? static_cast<u32>(std::max(0, VoiceValueCount() - kVoiceStockValues))
          : 0;
  bytes += voice_extra * kTextRecordBytes;
  if (page == kPageOptions) {
    bytes += kTextRecordBytes + 2 * kLayerRecordBytes + kSliderRecordBytes + kSepRecordBytes;
  }
  // An extra page declares one selectable item per row in place of the stock
  // three.
  if (IsExtraPage(page)) {
    bytes += row_count * kSelectItemBytes;
  }

  // Allocate on the first build, and again if a late registration made the
  // list outgrow what we have.
  if (!st.list || bytes > st.list_bytes) {
    st.list = mem->SystemHeapAlloc(bytes, 0x20);
    if (!st.list) {
      st.failed = true;
      REXLOG_WARN("[options] native rows: guest allocation failed");
      return;
    }
    st.list_bytes = bytes;
  }
  // Re-sized every build rather than only when the row count changes: how many
  // bars a row needs depends on its values, and a mod may have given one its own
  // width since the last time this page was built.
  st.bar_id.assign(row_count, {});
  st.slider_id.assign(row_count, 0xFFFFFFFFu);
  st.slider_num_id.assign(row_count, 0xFFFFFFFFu);
  for (u32 i = 0; i < row_count; ++i) {
    st.bar_id[i].assign(BarsForRow(all[st.rows[i]], DrawLanguage()),
                        0xFFFFFFFFu);
  }
  st.built_rows = row_count;
  st.bars_resolved = false;
  st.bars_parked = false;
  if (!g_bar_vec) {
    g_bar_vec = mem->SystemHeapAlloc(16, 0x20);
  }
  if (!g_bar_quad) {
    g_bar_quad = mem->SystemHeapAlloc(32, 0x20);
  }
  if (!g_shift_vec) {
    g_shift_vec = mem->SystemHeapAlloc(16, 0x20);
  }
  if (!g_pos_out) {
    g_pos_out = mem->SystemHeapAlloc(32, 0x20);
  }
  const u32 list = st.list;

  // Each page's list is per-language (see kOptionsListByLang) - same byte
  // layout at a different address - so every copy below reads from whichever
  // one is active right now rather than a single fixed address.
  const u32 src_list = pl.lists[lang_idx];
  const u32 tpl_list = kOptionsListByLang[lang_idx] + kOptionsListLead[lang_idx];
  st.value_base_x =
      static_cast<int32_t>(REX_LOAD_U32(tpl_list + kSubtitlesValue1Offset + 8));
  // How far below a row's text its separator sits, taken from the stock
  // Subtitles group (text y=285, rule y=328) rather than hardcoded, so it
  // tracks the game if the row metrics differ per language.
  const int32_t stock_row_y =
      static_cast<int32_t>(REX_LOAD_U32(tpl_list + kSubtitlesValue1Offset + 0x0C));
  const int32_t stock_sep_y =
      static_cast<int32_t>(REX_LOAD_U32(tpl_list + kSepRecordOffset + kSepYOffset));
  const int32_t sep_dy = stock_sep_y - stock_row_y;
  // How far right a row's values may run, which is what ColumnStride squeezes
  // many-valued rows into: the far end of the row rule ({600, x, y, width},
  // 120 + 950 = 1070 in every language).
  //
  // Allowing content one column past the rule was tried, on the grounds that
  // page 2 authors its own last value column at record x 970 with a 300px box.
  // It is wrong: at that edge the four-value Frame Rate row keeps the full
  // 200px spacing and its "Adaptive" runs off the screen. The rule is the real
  // boundary.
  st.row_right_edge =
      static_cast<int32_t>(REX_LOAD_U32(tpl_list + kSepRecordOffset + 0x04)) +
      static_cast<int32_t>(REX_LOAD_U32(tpl_list + kSepRecordOffset + 0x0C));

  // Labels are rewritten every entry (not just on first allocation) rather
  // than only on first allocation, so a row registered late still gets its
  // string - and matching how the values below are already rebuilt every entry
  // to stay in step with their cvars.
  //
  // Rewriting them every entry is also what moves them to a newly selected
  // language, in step with the stock strings, which are rebuilt on entry too.
  const int label_lang = DrawLanguage();
  auto row_label = [&](u32 r) -> const std::string& {
    // Slot 0 is the fallback for any language a row did not translate, so a
    // mod that registers a single label still renders everywhere.
    return all[r].label[label_lang].empty() ? all[r].label[0]
                                            : all[r].label[label_lang];
  };
  for (const u32 r : st.rows) {
    WriteGuestString(base, g_label_addr[r], row_label(r).c_str());
    // Values are per language too, and rewritten here for the same reason: a
    // mod may translate a value after its guest string was allocated.
    for (u32 v = 0; v < all[r].values.size() && v < g_value_addr[r].size(); ++v) {
      if (g_value_addr[r][v]) {
        WriteGuestString(base, g_value_addr[r][v],
                         ValueText(all[r].values[v], label_lang).c_str());
      }
    }
  }

  // The restart marker sits next to the labels, so it follows their language.
  const std::string marker =
      LabelText(kLabelRestartMarker, HasText(kLabelRestartMarker, label_lang) ? label_lang : 0);
  if (!g_marker_addr) {
    g_marker_addr = mem->SystemHeapAlloc(64, 0x20);
  }
  if (g_marker_addr) {
    WriteGuestString(base, g_marker_addr, marker.c_str());
  }

  // Insert, do not append. Records past the last row set drawing state, so a
  // row appended at the very end of the list inherits that trailing state and
  // renders in the wrong place (observed on page 1: label offset from the
  // cursor, which sat correctly at y=530). Both splice points sit right after
  // a text record, which is the state the real rows draw in.
  std::memcpy(REX_RAW_ADDR(list), REX_RAW_ADDR(src_list), insert_offset);
  if (IsExtraPage(page)) {
    HideButtonRows(base, list, insert_offset);
  }
  u32 at = list + insert_offset;
  if (page == kPageOptions) {
    at += WriteMasterVolumeRecords(base, mem, at, tpl_list);
  }

  // Mirror the Subtitles row's layout for every row: label at X=120 and
  // every value drawn side by side from the language's real value column,
  // 200px apart. On pages 1 and 2 each row's rule goes above it, separating it
  // from the stock row it follows; a mods page has none, so its rules go below
  // every row but the last.
  for (u32 i = 0; i < row_count; ++i) {
    const OptionRow& row = all[st.rows[i]];
    const u32 sid = kRowSidBase + kRowSidStride * st.rows[i];
    const int32_t y = RowRecordY(page, i);
    // A label may use everything up to the value column, not just the stock
    // box, which wraps the longer translations.
    WriteTextRecord(base, at, sid, kRowXLabel, y,
                    std::max(kTextBoxWidth, st.value_base_x - kRowXLabel - kValueGapMin));
    at += kTextRecordBytes;
    if (g_marker_addr && RowPendingRestart(row)) {
      const int32_t mx = MarkerRecordX(page, row_label(st.rows[i]), marker);
      if (mx >= 0) {
        WriteTextRecord(base, at, sid + kRowSidMarker, mx, y);
        at += kTextRecordBytes;
      } else {
        REXLOG_WARN("[options] row {}: no room for the restart marker next to '{}'",
                    st.rows[i], row_label(st.rows[i]));
      }
    }
    for (u32 v = 0; v < row.values.size(); ++v) {
      WriteTextRecord(base, at, sid + 1 + v,
                      st.value_base_x + ValueColumnOffset(page, row.values, v),
                      y);
      at += kTextRecordBytes;
    }
    // A slider row draws a gauge where its values would have been, starting at
    // the same column they do.
    if (row.slider) {
      at += WriteSliderRecords(base, at, tpl_list, st.value_base_x,
                               y + kSliderRecordDY, row.slider_max,
                               std::min(ReadoutWidth(row), kSliderNumWidthMax),
                               row.readout_dx);
    }
    if (!IsExtraPage(page)) {
      WriteSeparatorRecord(base, at, tpl_list, y - kRowYStep + sep_dy);
      at += kSepRecordBytes;
    } else if (i + 1 < row_count) {
      WriteSeparatorRecord(base, at, tpl_list, y + sep_dy);
      at += kSepRecordBytes;
    }
  }

  // The extra values on the game's own Voice row. Written here, among our own
  // rows' records, but addressed to the Voice row's own y: the interpreter
  // positions every record absolutely, so where in the list it sits decides
  // only its drawing state, which the splice point already settled.
  //
  // The label rather than the two-letter code: this row's stock values are
  // whole words in the game's own text, so a code next to them would read as a
  // different kind of thing. A mod is expected to keep it inside the 200px
  // column, same budget the stock values sit in.
  for (u32 v = 0; v < voice_extra; ++v) {
    const int index = kVoiceStockValues + static_cast<int>(v);
    const char* label = eternalsonata::VoiceLanguageLabel(index);
    if (!label) {
      continue;
    }
    if (g_voice_addr.size() <= v) {
      g_voice_addr.resize(v + 1, 0);
    }
    if (!g_voice_addr[v]) {
      g_voice_addr[v] = mem->SystemHeapAlloc(64, 0x20);
    }
    if (!g_voice_addr[v]) {
      REXLOG_WARN("[options] voice row: guest allocation failed");
      continue;
    }
    // Rewritten every build for the same reason the rows' strings are: a mod
    // may have registered its voice language after this buffer was allocated.
    WriteGuestString(base, g_voice_addr[v], label);
    WriteTextRecord(base, at, kVoiceSidBase + v,
                    st.value_base_x + kBarColumnStride * index, kVoiceRecordY);
    at += kTextRecordBytes;
  }

  // Bars last. Both handlers index their screen's id array **positionally** -
  // sub_82201620 reads elements 2/3/4 and 11 on page 1, sub_82202CB0 reads
  // elements 19/20/21 and 78/83/88 on page 2 - so a bar record emitted before
  // any stock object-creating record would renumber the stock rows and move
  // their highlights. Copy whatever stock records still sit at the splice
  // point through first (page 1's icon record; page 2 is already past the last
  // one), then append ours, so each row's bar takes the next free index and
  // nothing shifts.
  std::memcpy(REX_RAW_ADDR(at), REX_RAW_ADDR(src_list + insert_offset),
              pl.bar_skip_bytes);
  at += pl.bar_skip_bytes;
  for (u32 i = 0; i < row_count; ++i) {
    const OptionRow& row = all[st.rows[i]];
    // Exactly the position MoveOptionBar will ask for, so the bar is created
    // where it is going to stay - and, for a row that needs one bar per value,
    // each of those is created at its own value, already the right width.
    //
    // Note these are the *runtime* coordinates, record + 40/130, even though
    // this is a record: measured live (see the object dump behind this fix), a
    // bar record authored at record coordinates produces an object sitting at
    // those same numbers, while the placement call reads them 40/130 higher. The
    // two coordinate spaces meet in the object, not in the record - so a bar
    // written in record space came up 40 to the left and, since screen y runs
    // opposite to record y, 130 below where it then snapped to.
    const int value_index =
        std::clamp(row.get_index(), 0, static_cast<int>(row.values.size()) - 1);
    const int32_t bar_y = RowBarDisplayY(page, i) + kRecordToRuntimeY;
    const u32 bars = BarsForRow(row, label_lang);
    for (u32 b = 0; b < bars; ++b) {
      // One bar: it sits on the current value and slides from there. One per
      // value: each sits on its own value, and MoveOptionBar parks all but the
      // selected one on the first per-frame pass.
      const int at_value = bars == 1 ? value_index : static_cast<int>(b);
      WriteBarRecord(base, at, tpl_list, pl.bar_parent,
                     BarX(page, row, at_value), bar_y,
                     BarWidthFor(row, at_value, label_lang));
      at += kBarRecordBytes;
    }
  }
  const u32 rest = insert_offset + pl.bar_skip_bytes;
  const u32 tail =
      IsExtraPage(page)
          ? WriteModsSelection(base, at, src_list + rest, src_list + list_bytes,
                               row_count)
          : 0;
  if (tail) {
    at += tail;
  } else {
    std::memcpy(REX_RAW_ADDR(at), REX_RAW_ADDR(src_list + rest), list_bytes - rest);
    at += list_bytes - rest;
  }
  REX_STORE_U32(at, kListTerminator);
  PatchPageCounter(base, list, at - list, page);
  if (page == kPageOptions) {
    FixVoiceValueOrder(base, list, at - list);
  }

  REXLOG_INFO("[options] page {}: {} native rows built (list=0x{:08X})", page,
              row_count, list);
}

// Puts every one of `page`'s bars back on its row's current value, instantly.
// Used both at resolve time and whenever the page becomes active again after a
// page turn parked its bars off-screen. Which of the two it is decides the y,
// through PageState::bars_parked; see InstantBarBiasY.
void PlacePageBars(u8* base, int page) {
  const PageState& st = Page(page);
  const RowStore& all = Rows();
  for (u32 r = 0; r < st.rows.size(); ++r) {
    MoveOptionBar(base, page, r, all[st.rows[r]].get_index(), /*move=*/false);
    if (all[st.rows[r]].slider) {
      RefreshSlider(base, page, r);
    }
  }
  if (page == kPageOptions) {
    RefreshMasterVolume(base);
  }
}

// Which gauges and readouts on `screen` belong to `page`'s slider rows (and on
// page 1 to Master Volume, the first of ours). Run the moment the list has been
// walked: ours are the last records to create either, so they are the tail of
// each table, while anything the screen's handler creates afterwards would sit
// past them. Counting from the front hands us page 2's own player numbers.
void ResolveGauges(u8* base, int page, u32 screen) {
  PageState& st = Page(page);
  const RowStore& all = Rows();
  const std::vector<u32> gauges = GaugeIds(base, screen);
  const u32 numbers = CountIdArray(base, screen, kScreenSliderNumIds, kScreenNumberMax);
  u32 ours = page == kPageOptions ? 1 : 0;
  for (const u32 r : st.rows) {
    ours += all[r].slider ? 1 : 0;
  }
  u32 g = gauges.size() >= ours ? static_cast<u32>(gauges.size()) - ours : 0;
  u32 n = numbers >= ours ? numbers - ours : 0;
  auto next = [&](u32& gauge, u32& number) {
    gauge = g < gauges.size() ? gauges[g] : 0xFFFFFFFFu;
    const u32 at = screen + kScreenSliderNumIds + 4 * n;
    number = n < numbers ? REX_LOAD_U32(at) : 0xFFFFFFFFu;
    ++g;
    ++n;
  };
  if (page == kPageOptions) {
    next(g_master_gauge, g_master_number);
  }
  for (u32 r = 0; r < st.rows.size() && r < st.slider_id.size(); ++r) {
    if (all[st.rows[r]].slider) {
      next(st.slider_id[r], st.slider_num_id[r]);
    }
  }
  REXLOG_INFO("[options] page {}: {} gauges, {} readouts, {} ours", page + 1, gauges.size(),
              numbers, ours);
}

// Finds each of our rows' highlight bars among the screen's objects and puts it
// on the row's current value, from the first per-frame menu update after the
// screen was built.
//
// It cannot run any earlier than that. Doing it straight after the display list
// was walked - where the screen's own init places the stock bars - was tried and
// left our bars not drawn at all: the objects exist by then (their ids read back
// correctly), but positioning one before the screen has finished coming up does
// not stick. What removes the visible jump instead is authoring each bar record
// at its row's current value (see EnsurePageRows), so the bar is *created* in
// the right place and this only ever confirms it.
void ResolveBars(u8* base, int page) {
  PageState& st = Page(page);
  st.bars_resolved = true;
  const RowStore& all = Rows();
  const u32 rows = static_cast<u32>(st.rows.size());
  const u32 screen = CurrentScreenObject(base);
  if (!screen) {
    return;
  }

  // Bar records are appended after every stock object-creating record *in the
  // list*, in row order and, within a row, in value order - so our ids are the
  // last `bars` entries the list itself registered, where `bars` is however many
  // records EnsurePageRows just wrote. That is st.list_objects, captured the
  // moment the interpreter returned, not however many entries the array holds by
  // now.
  //
  // The two differ on page 2 in-game: the screen creates one portrait object per
  // party member after the list is done, so counting the whole array claimed the
  // last portraits as ours. The visible result was portraits sliding onto our
  // rows as if they were highlight bars, while the party rows kept a bar where
  // their portrait belonged - and none of it showed on the main menu, where there
  // is no party and so no portraits.
  //
  // Page 2's screen holds far more objects than page 1's (its handler indexes
  // elements 78/83/88 for the row labels alone), so the buffer is sized for the
  // bigger of the two.
  u32 ids[192];
  const u32 n = ScreenObjectIds(base, screen, ids, std::size(ids));
  // Fall back to the whole array only if the capture failed outright: a
  // wrong-but-plausible answer beats leaving the bars unplaced.
  const u32 owned = (st.list_objects && st.list_objects <= n) ? st.list_objects : n;
  u32 bars = 0;
  for (const std::vector<u32>& row_bars : st.bar_id) {
    bars += static_cast<u32>(row_bars.size());
  }
  if (owned >= bars) {
    u32 next = owned - bars;
    for (u32 r = 0; r < rows && r < st.bar_id.size(); ++r) {
      for (u32& id : st.bar_id[r]) {
        id = ids[next++];
      }
    }
  }

  std::string ids_text;
  for (const std::vector<u32>& row_bars : st.bar_id) {
    for (const u32 id : row_bars) {
      char buf[16];
      std::snprintf(buf, sizeof(buf), "%x ", id);
      ids_text += buf;
    }
    ids_text += "| ";
  }
  REXLOG_INFO("[options] page {}: {} objects ({} from the list), {} bars: {}",
              page, n, st.list_objects, bars, ids_text);

  // Placed the way the screen init places the stock ones: instantly. No settling
  // delay - sub_82178A88 is not an animation.
  PlacePageBars(base, page);
}


// Defined further down, next to the group lookup it undoes; called from the
// screen build hook above it.
void ResetRowGroup(u8* base, u32 group_id);
// Defined with the mods page hooks at the end of this file.
void ParkButtonBars(u8* base);
}  // namespace

// sub_8223B780(blob, string_id) -> char*: the BTX text lookup. Answer our
// synthetic ids ourselves and let every real id fall through untouched.
//
// This is also where a renamed character gets its new name. Every screen that
// draws a character name resolves it through here, so party_system.cpp only
// has to recognise the string the stock lookup returned and hand back its own
// (see PartyNameOverrideFor). It lives in this hook rather than its own
// because a guest function can only be hooked once.
REX_EXTERN(__imp__sub_8223B780);

namespace {

// The stock lookup, with the executable's own text in the interface language.
void LookupText(PPCContext& ctx, u8* base, bool ui_text) {
  if (ui_text) {
    const u32 game = REX_LOAD_U32(kLanguage);
    const u32 language = eternalsonata::UiTextLanguage(game);
    u32 text = 0;
    if (language != game &&
        eternalsonata::LookupBtx(ctx.r3.u32, ctx.r4.u32, language, text)) {
      ctx.r3.u32 = text;
      return;
    }
  }
  __imp__sub_8223B780(ctx, base);
}

// Runs the lookup and applies any character-name override to its result.
void BtxLookupWithNameOverrides(PPCContext& ctx, u8* base, bool ui_text) {
  LookupText(ctx, base, ui_text);
  const u32 replacement = eternalsonata::PartyNameOverrideFor(ctx.r3.u32);
  if (replacement) {
    ctx.r3.u32 = replacement;
  }
}

// Runs the stock lookup for an unrelated id, leaving the caller's arguments as
// they were. Goes straight to __imp__, so this cannot re-enter the hook.
u32 StockBtxLookup(PPCContext& ctx, u8* base, u32 blob, u32 sid, bool ui_text) {
  const u32 saved_r3 = ctx.r3.u32;
  const u32 saved_r4 = ctx.r4.u32;
  ctx.r3.u32 = blob;
  ctx.r4.u32 = sid;
  LookupText(ctx, base, ui_text);
  const u32 result = ctx.r3.u32;
  ctx.r3.u32 = saved_r3;
  ctx.r4.u32 = saved_r4;
  return result;
}

}  // namespace

REX_HOOK_RAW(sub_8223B780) {
  const u32 blob = ctx.r3.u32;
  const u32 sid = ctx.r4.u32;
  // Decided on the blob asked for, before a PS3 block takes its place.
  const bool ui_text = eternalsonata::IsUiTextBlob(blob);
  if (const u32 name = eternalsonata::PartyNameTextFor(blob, sid)) {
    ctx.r3.u32 = name;
    return;
  }
  if (const u32 prompt = QuitPromptOverride(ctx, base, blob, sid)) {
    ctx.r3.u32 = prompt;
    return;
  }
  if (const u32 costume =
          party_status_menu::CostumePromptText(base, blob, sid)) {
    ctx.r3.u32 = costume;
    return;
  }
  // The status menu's Achievements entry rides a stock string id, so this has
  // to come before anything keyed on the id alone.
  if (const u32 label = option_strip::AchievementsLabelOverride(base, sid)) {
    ctx.r3.u32 = label;
    return;
  }
  if (const u32 label = option_strip::ScrapbookLabelOverride(base, sid)) {
    ctx.r3.u32 = label;
    return;
  }
  if (const u32 text = scrapbook_menu::TextOverride(base, blob, sid)) {
    ctx.r3.u32 = text;
    return;
  }
  // A row of the Achievements screen: same reason, it rides the Music
  // gallery's own title ids.
  if (const u32 title = achievements_menu::RowTitleOverride(base, blob, sid)) {
    ctx.r3.u32 = title;
    return;
  }
  // The screen's own heading, resolved first so its markup can be kept.
  if (achievements_menu::WantsTitleSwap(blob, sid)) {
    BtxLookupWithNameOverrides(ctx, base, ui_text);
    if (const u32 heading = achievements_menu::TitleOverrideFor(base, ctx.r3.u32)) {
      ctx.r3.u32 = heading;
    }
    return;
  }
  // A mod's custom item: it has no entry in the shipped text blocks, so the
  // stock lookup would return null and the row painter would dereference it.
  if (const u32 custom = eternalsonata::CustomItemTextOverrideFor(ctx.r3.u32, sid)) {
    ctx.r3.u32 = custom;
    return;
  }
  if (const u32 loc = eternalsonata::CustomSaveLocationTextFor(ctx.r3.u32, sid)) {
    ctx.r3.u32 = loc;
    return;
  }
  // PS3 mode reads Crescendo's and Serenade's items and magic from the PS3's
  // own text blocks.
  if (const u32 ps3 = eternalsonata::Ps3TextBlockFor(ctx.r3.u32)) {
    ctx.r3.u32 = ps3;
  }
  if (sid == kMasterVolumeSid && g_master_label_addr) {
    ctx.r3.u32 = g_master_label_addr;
    return;
  }
  // Checked before the row range: the voice ids sit above it, so a plain
  // `>= kRowSidBase` test would divide them into a row index past the end.
  if (sid >= kVoiceSidBase && sid - kVoiceSidBase < g_voice_addr.size() &&
      g_voice_addr[sid - kVoiceSidBase]) {
    ctx.r3.u32 = g_voice_addr[sid - kVoiceSidBase];
    return;
  }
  if (sid >= kRowSidBase) {
    const u32 rel = sid - kRowSidBase;
    const u32 row = rel / kRowSidStride;
    const u32 sub = rel % kRowSidStride;
    if (row < RowCount()) {
      const OptionRow& def = Rows()[row];
      if (sub == 0) {
        if (row < g_label_addr.size() && g_label_addr[row]) {
          ctx.r3.u32 = g_label_addr[row];
          return;
        }
      } else if (sub == kRowSidMarker) {
        // One shared string for every row's marker; only rows that are actually
        // pending emit a record pointing at it (see EnsurePageRows).
        if (g_marker_addr) {
          ctx.r3.u32 = g_marker_addr;
          return;
        }
      } else if (sub - 1 < def.values.size()) {
        const u32 v = sub - 1;
        const OptionValue& val = def.values[v];
        if (!ValueText(val, DrawLanguage()).empty()) {
          if (row < g_value_addr.size() && v < g_value_addr[row].size() &&
              g_value_addr[row][v]) {
            ctx.r3.u32 = g_value_addr[row][v];
            return;
          }
        } else {
          // Reuse the game's own string so it reads correctly in whatever
          // language is active: rewrite r4 and let the stock lookup do the
          // work, keeping localisation free.
          //
          // NOTE: an earlier attempt marked the inactive option by prefixing
          // the game's "<g>" tag (seen in strings like "<g>You have no score
          // pieces."). That tag is NOT interpreted here - it rendered
          // literally, which is why the dimmed option appeared shifted three
          // characters right. Every option is therefore drawn plain;
          // indicating which one is active still needs the game's own
          // highlight mechanism (see docs §14, open work).
          ctx.r4.u32 = val.btx_id;
          BtxLookupWithNameOverrides(ctx, base, ui_text);
          return;
        }
      }
    }
  }
  BtxLookupWithNameOverrides(ctx, base, ui_text);
}

// sub_821F2F38(a1, list, ...): the display-list interpreter. Swap the Options
// list for our extended copy; every other screen is left alone.
REX_EXTERN(__imp__sub_821F2F38);

REX_HOOK_RAW(sub_821F2F38) {
  // The interpreter runs once per screen build - measured: once per entry, not
  // per frame, so the display list is a build step and nothing in it can
  // animate. Anything that moves while a screen is up (the cursor, the value
  // highlight) is a live object driven elsewhere.
  //
  // The list address identifies both the page and the language. Note this is
  // NOT used as a "which page is showing" signal: pages are pushed and popped
  // without rebuilding, so that question is answered per frame from the menu
  // state byte instead.
  int page = 0;
  int lang_idx = 0;
  // The status menu's option strip: a different screen, and its list is the
  // stack copy sub_821EC050 made, so it is edited in place, and swapped only
  // when it has to grow.
  if (const u32 swapped = option_strip::MaybeEditOptionStrip(base, ctx.r4.u32)) {
    ctx.r4.u32 = swapped;
  }
  // The Achievements screen borrows the Music gallery's list; this hands the
  // interpreter an edited copy rather than the shipped, read-only one.
  if (const u32 swapped =
          achievements_menu::MaybeSwapScreenList(base, ctx.r4.u32)) {
    ctx.r4.u32 = swapped;
  }
  if (const u32 swapped = scrapbook_menu::MaybeSwapScreenList(base, ctx.r4.u32)) {
    ctx.r4.u32 = swapped;
  }
  if (const u32 swapped =
          party_status_menu::MaybeSwapStatusList(base, ctx.r4.u32)) {
    ctx.r4.u32 = swapped;
  }
  if (const u32 swapped = party_shop_menu::MaybeSwapShopList(base, ctx.r4.u32)) {
    ctx.r4.u32 = swapped;
  }
  if (const u32 swapped = eternalsonata::Ps3PianoMusicList(ctx.r4.u32)) {
    ctx.r4.u32 = swapped;
  }

  // r3 is the root the screen is being built into, and it is the only place
  // that is stated outright: which of the two menu systems is running Options
  // cannot be inferred afterwards. Latched before the call, which clobbers r3
  // with the return value.
  const u32 built_root = ctx.r3.u32;

  const bool ours = ClassifyList(ctx.r4.u32, &page, &lang_idx);
  if (ours && page == kPageButtons) {
    if (g_build_page >= 0) {
      page = g_build_page;
    }
    g_buttons_page = page;
    g_build_page = -1;
  }
  if (ours) {
    ResetRowGroup(base, Layout(page).group_id);
    if (page == kPageOptions) {
      ResetRowGroup(base, kVolumeGroupId);
    }
    EnsurePageRows(base, page, lang_idx);
    if (Page(page).list) {
      ctx.r4.u32 = Page(page).list;
    }
  }
  g_walking_ours = ours;
  g_walk_screen = 0;
  __imp__sub_821F2F38(ctx, base);
  g_walking_ours = false;
  scrapbook_menu::ScreenBuilt(base, built_root);
  // Which root was handed the screen, as one of the two known ones.
  u32 built_root_ptr = 0;
  for (const u32 root_ptr : kUiRoots) {
    if (REX_LOAD_U32(root_ptr) == built_root) {
      built_root_ptr = root_ptr;
      break;
    }
  }
  // Follow it, so every object this file resolves afterwards comes out of the
  // right slot table.
  if (ours && built_root_ptr) {
    g_ui_root = built_root_ptr;
  }
  // Screen objects are heap blocks, freed when a screen pops, so an address can
  // be handed straight back to a later screen. Every one of them is allocated
  // right here, which makes this the one place a page's recorded address can be
  // retired before it starts answering for somebody else's screen.
  const u32 screen =
      ScreenObjectOf(base, built_root_ptr ? built_root_ptr : g_ui_root);
  if (screen) {
    for (PageState& st : g_page) {
      if (st.screen == screen) {
        st.screen = 0;
      }
    }
  }
  if (!ours) {
    return;
  }
  Page(page).screen = screen;
  REXLOG_INFO("[options] page {}: built by root 0x{:08X} ({}), screen 0x{:08X}",
              page, built_root,
              built_root_ptr == kUiRootField
                  ? "in-game"
                  : (built_root_ptr == kUiRootMenu ? "main menu" : "unknown"),
              screen);
  // Everything the list creates is registered by the time it returns, and our
  // bar records are the last of those - so this count, taken here and nowhere
  // later, is the boundary between the objects we own and the ones the screen's
  // own handler goes on to create afterwards (see PageState::list_objects).
  Page(page).list_objects =
      screen ? ScreenObjectIds(base, screen, nullptr, 256) : 0;
  if (screen) {
    ResolveGauges(base, page, screen);
  }
}

namespace eternalsonata_hooks {

// Runs every frame from the present hook. Fires at most once per visit to the
// Options screen: the latch is cleared whether or not anything turned out to be
// pending, so no later trip through the menus can relaunch out of nowhere.
void OptionsTick() {
  if (!g_options_from_main_menu ||
      std::chrono::steady_clock::now() - g_options_last_seen <
          kOptionsGoneDelay) {
    return;
  }
  g_options_from_main_menu = false;
  if (!eternalsonata::AnyCvarPendingRestart()) {
    return;
  }
  if (eternalsonata::RestartNow()) {
    REXLOG_INFO("[options] main-menu Options left with a restart-scoped change; "
                "relaunching");
  }
}

}  // namespace eternalsonata_hooks

// ---------------------------------------------------------------------------
// Highlight-bar dump
// ---------------------------------------------------------------------------
//
// sub_82201620 (the Options row input handler) reaches a row's highlight bar as
// `*(u32*)(root[709] + N)` with N = 84/88/92 for the page-1 rows, 120 for
// Subtitles and 92 for Voice - where `root` is dword_824400E4 and `[709]` is
// the same `4 * (page + 709)` slot sub_821F2F38 allocates the 1744-byte screen
// object into. Walk that chain and dump what is actually there: the object's
// vtable identifies its class, which is what a new bar would have to be built
// as. Runs once per Options entry, gated behind menu_scan.
namespace {

constexpr u32 kBarOffsets[] = {84, 88, 92, 120};

void DumpHighlightBars(u8* base, int page) {
  const u32 root = REX_LOAD_U32(g_ui_root);
  if (!GuestPtr(root)) {
    return;
  }
  const u32 depth = REX_LOAD_U8(root + 2833);
  const u32 screen = REX_LOAD_U32(root + 4 * (depth + kScreenSlotBase));
  REXLOG_INFO("[bar] root=0x{:08X} depth={} screen=0x{:08X}", root, depth,
              screen);
  if (!GuestPtr(screen)) {
    return;
  }

  // The four "bar" offsets are not separate fields at all: 84/88/92/120 are
  // simply elements 2/3/4/11 of one array of registry ids at +0x4C, filled in
  // display-list order. Log the array and its count byte directly, so a
  // controlled A/B can be read straight out of the log.
  u32 n = 0;
  std::string ids;
  for (; n < 24; ++n) {
    const u32 id = REX_LOAD_U32(screen + 0x4C + 4 * n);
    if (id == 0xFFFFFFFFu) {
      break;
    }
    ids += fmt::format("{:02X} ", id);
  }
  REXLOG_INFO("[bar] count@0x17C={} ids@0x4C({})= {}",
              REX_LOAD_U8(screen + 0x17C), n, ids);

  // Resolve the stock Subtitles bar and row 0's (Resolution's), and dump
  // both. Comparing the two objects field by field is how the residual
  // vertical offset gets fixed exactly: whatever field differs by something
  // other than the 50px row pitch is the one the height scale is disturbing.
  const u32 stock_id = REX_LOAD_U32(screen + 120);
  for (int which = 0; which < 2; ++which) {
    const bool have_ours =
        !Page(page).bar_id.empty() && !Page(page).bar_id[0].empty();
    const u32 id =
        which ? (have_ours ? Page(page).bar_id[0][0] : 0xFFFFFFFFu) : stock_id;
    if (id == 0xFFFFFFFFu) {
      continue;
    }
    const u32 obj = g_resolve_object(root, id);
    REXLOG_INFO("[bar] {} bar id=0x{:X} obj=0x{:08X}", which ? "ours" : "stock",
                id, obj);
    if (!GuestPtr(obj)) {
      continue;
    }
    for (u32 o = 0; o < 0x80; o += 0x10) {
      REXLOG_INFO("[bar]   +0x{:02X}: {:08X} {:08X} {:08X} {:08X}", o,
                  REX_LOAD_U32(obj + o), REX_LOAD_U32(obj + o + 4),
                  REX_LOAD_U32(obj + o + 8), REX_LOAD_U32(obj + o + 12));
    }
  }

  for (const u32 off : kBarOffsets) {
    const u32 obj = REX_LOAD_U32(screen + off);
    if (!GuestPtr(obj)) {
      REXLOG_INFO("[bar] screen+{:3} = 0x{:08X} (not an object)", off, obj);
      continue;
    }
    // +0 is the vtable on every object in this UI (sub_820E64F0 sets it), so
    // it is the class fingerprint - and it is a static address, which means it
    // can be looked up in IDA to find the constructor and thence the record
    // handler that builds one.
    const u32 vtable = REX_LOAD_U32(obj);
    REXLOG_INFO("[bar] screen+{:3} -> obj=0x{:08X} vtable=0x{:08X}", off, obj,
                vtable);
    for (u32 row = 0; row < 0x60; row += 0x10) {
      REXLOG_INFO("[bar]   +0x{:02X}: {:08X} {:08X} {:08X} {:08X}", row,
                  REX_LOAD_U32(obj + row), REX_LOAD_U32(obj + row + 4),
                  REX_LOAD_U32(obj + row + 8), REX_LOAD_U32(obj + row + 12));
    }
  }

  // Dump the whole 1744-byte screen object. The four known slots hold small
  // integers, not pointers - they are registry ids (sub_82179F78 forwards its
  // second argument straight to sub_821771F8 as an id), so the rest of the
  // struct is where any *other* per-row id lives. Diffing this file with and
  // without the probe bar record is what identifies our row's id.
  static int s_dump_index = 0;
  char path[128];
  std::snprintf(path, sizeof(path), "logs/screen_dump_%d.txt", s_dump_index++);
  FILE* f = std::fopen(path, "w");
  if (!f) {
    return;
  }
  std::fprintf(f, "# screen object 0x%08X (1744 bytes)\n", screen);
  for (u32 o = 0; o < 1744; o += 16) {
    std::fprintf(f, "+0x%04X  %08X %08X %08X %08X\n", o, REX_LOAD_U32(screen + o),
                 REX_LOAD_U32(screen + o + 4), REX_LOAD_U32(screen + o + 8),
                 REX_LOAD_U32(screen + o + 12));
  }
  std::fclose(f);
  REXLOG_INFO("[bar] screen object written to {}", path);
}

// The menu object every selectable group is chained off.
constexpr u32 kMenuObject = 0x824400E8u;

// Locates `page`'s row group among the menu's group nodes. Returns the node, or
// 0. On success `arr` receives its subitem pointer array and `stock_yn` the y
// of its last stock item.
//
// A group is identified by its id *and* by the shape of its stock items, never
// by its count byte, and never by where the items absolutely sit. Both pages'
// groups are walked from the same list, so the id alone would not tell them
// apart; what does is that a row group's stock items run top to bottom at the
// row pitch.
//
// Absolute coordinates were tried for that second test (430/480 on page 1,
// 165/265 on page 2). They are wrong for the same reason the bars' own y was:
// the in-game screen does not sit where the main menu's does.
//
// The count byte used to stand in for the shape check as well, on the grounds
// that it also made the patch idempotent. That was its own version of the same
// bug: a re-opened screen can hand back a group node still carrying the count a
// previous visit wrote into it, so the node stopped matching. Idempotence comes
// from the caller writing by value instead: re-running it every frame writes
// the same numbers, and heals a stale node the first frame it is seen.
u32 FindRowGroup(u8* base, u32 menu, int page, u32* arr, int32_t* stock_yn) {
  const PageLayout& pl = Layout(page);
  for (u32 i = REX_LOAD_U32(menu + 392); GuestPtr(i);
       i = REX_LOAD_U32(i + 48)) {
    if (REX_LOAD_U32(i) != pl.group_id) {
      continue;
    }
    // Only bounds the array walk; a group of ours always sits inside it,
    // patched or not.
    const u32 count = REX_LOAD_U8(i + 0x0C);
    if (count < pl.stock_rows || count > kSelectableSlots) {
      continue;
    }
    const u32 items = REX_LOAD_U32(i + 8);
    if (!GuestPtr(items)) {
      continue;
    }
    // A page with no stock rows (a mods page) is anchored one pitch above its
    // first item, which is where its own list put that item.
    const u32 last = pl.stock_rows ? pl.stock_rows - 1 : 0;
    const u32 s0 = REX_LOAD_U32(items);
    const u32 sn = REX_LOAD_U32(items + 4 * last);
    if (!GuestPtr(s0) || !GuestPtr(sn)) {
      continue;
    }
    const int32_t y0 = static_cast<int32_t>(REX_LOAD_U32(s0 + 8));
    int32_t yn = static_cast<int32_t>(REX_LOAD_U32(sn + 8));
    if (yn - y0 != kRowYStep * static_cast<int32_t>(last)) {
      continue;
    }
    if (!pl.stock_rows) {
      yn -= kRowYStep;
    }
    if (arr) {
      *arr = items;
    }
    if (stock_yn) {
      *stock_yn = yn;
    }
    return i;
  }
  return 0;
}

// Puts a row group back into the state sub_821FFC48 created it in, right
// before the screen that fills it is built again.
//
// The group is a 48 entry block plus a pointer array into it, and the array is a
// permutation, not an identity: tearing a screen down removes the group's items
// one at a time, each removal shifting the survivors down and parking the
// removed entry at the end of the count. Our rows never carry an id (they are
// positioned by hand into entries the game has not handed out), so the teardown
// skips them, walks them to the front of the array, and leaves the count sitting
// on them. The next build then hands the game's own rows the entries our rows
// used to occupy, and everything we place off the "last stock item" lands a row
// block low - once per revisit, cumulative with the row count.
//
// Rewriting the array to identity and stamping every entry back to its creation
// sentinel is the whole fix: the incoming build starts from a virgin group, so
// array position means what the rest of this file assumes it means (stock rows
// first, ours after). On a first visit it is a no-op.
constexpr u32 kGroupBlockSlots = 48;  // sub_821FFC48: 768 bytes of 16

void ResetRowGroup(u8* base, u32 group_id) {
  const u32 menu = REX_LOAD_U32(kMenuObject);
  if (!GuestPtr(menu)) {
    return;
  }
  for (u32 group = REX_LOAD_U32(menu + 392); GuestPtr(group);
       group = REX_LOAD_U32(group + 48)) {
    if (REX_LOAD_U32(group) != group_id) {
      continue;
    }
    const u32 blk = REX_LOAD_U32(group + 4);
    const u32 arr = REX_LOAD_U32(group + 8);
    if (!GuestPtr(blk) || !GuestPtr(arr)) {
      return;
    }
    for (u32 k = 0; k < kGroupBlockSlots; ++k) {
      const u32 entry = blk + 16 * k;
      REX_STORE_U32(arr + 4 * k, entry);
      REX_STORE_U32(entry, 0xFFFFFFFFu);
      REX_STORE_U32(entry + 4, 10000u + k);
      REX_STORE_U32(entry + 8, 10000u + k);
      REX_STORE_U32(entry + 12, 0xFFFFFFFFu);
    }
    REX_STORE_U8(group + 0x0C, 0);
    REX_STORE_U8(group + 0x0D, 0);
    REX_STORE_U8(group + 0x0E, 0xFF);
    REX_STORE_U8(group + 0x0F, 0);
    REX_STORE_U8(group + 0x10, 0);
    REX_STORE_U8(group + 0x12, 0);
    REX_STORE_U32(group + 0x14, 0xFFFFFFFFu);
    REX_STORE_U32(group + 0x18, 0xFFFFFFFFu);
    REX_STORE_U32(group + 0x1C, 0xFFFFFFFFu);
    REX_STORE_U32(group + 0x20, 0xFFFFFFFFu);
    REX_STORE_U32(group + 0x28, 0xFFFFFFFFu);
    REX_STORE_U8(group + 0x2C, 0);
    return;
  }
}

// ---------------------------------------------------------------------------
// Quit Game confirmation
// ---------------------------------------------------------------------------
//
// Borrows the photo album's trash dialog. sub_82206028 builds it into the
// album object: +0 picks the BTX id (0 = 166), +36 is its built flag and
// +3024/+3028/+3032 the frame, choice box and text ids. sub_822062D0 removes
// those ids again. The Yes/No itself is markup in the string (<a1>, <a2>,
// <Q1>), so the text manager runs the choice and the menu only polls it.
REX_EXTERN(__imp__sub_82206028);
REX_EXTERN(__imp__sub_822062D0);
// Shows (1) or hides (0) the root's menu cursor; the album hides it around its dialog.
REX_EXTERN(__imp__sub_821F65C8);
// Leaves the Unlock Key screen and gives the menu its input back.
REX_EXTERN(__imp__sub_8222B260);

constexpr u32 kStockConfirmSid = 166;
constexpr u32 kAlbumObjectBytes = 3040;
constexpr u32 kAlbumBuilt = 36;
constexpr u32 kAlbumTextId = 3032;
constexpr u32 kQuitPromptBytes = 256;
// What sub_82206AF8 reads back: the text node's choice record, whose +420 is
// the answer (0 undecided, 1 the first choice), and the node's cached copy.
constexpr u32 kTextNodeChoice = 888;
constexpr u32 kTextNodeAnswerCopy = 896;
constexpr u32 kChoiceAnswer = 420;
// sub_82200540 hands the screen no input while +425 is clear. A negative +428
// holds it off; a positive one counts down by 5 per tick, then input resumes.
constexpr u32 kMenuInputEnabled = 425;
constexpr u32 kMenuInputHold = 428;
// Long enough to swallow the press that answered the dialog.
constexpr u32 kMenuInputResume = 10;
constexpr u32 kSfxCancel = 3;
constexpr u32 kSfxConfirm = 5;
// Ticks to wait for the text node before calling the dialog lost.
constexpr int kQuitNodeGrace = 60;

enum class QuitConfirm { kIdle, kRequested, kOpen };
QuitConfirm g_quit_confirm = QuitConfirm::kIdle;
// The same dialog also asks the DLC question; the root is whichever menu opened it.
enum class ConfirmKind { kQuit, kDlc, kVersion, kUpdate, kCompanion, kCompanionUnpair };
ConfirmKind g_confirm_kind = ConfirmKind::kQuit;
ConfirmKind g_requested_kind = ConfirmKind::kQuit;
u32 g_confirm_root = kUiRootMenu;

bool g_quit_prompt_building = false;
u32 g_quit_album = 0;
u32 g_quit_prompt = 0;
int g_quit_ticks = 0;

void RequestConfirm(ConfirmKind kind) {
  if (g_quit_confirm == QuitConfirm::kIdle) {
    g_requested_kind = kind;
    g_quit_confirm = QuitConfirm::kRequested;
  }
}

void RequestQuitConfirm() { RequestConfirm(ConfirmKind::kQuit); }
void RequestVersionConfirm() { RequestConfirm(ConfirmKind::kVersion); }
void RequestUpdateConfirm() { RequestConfirm(ConfirmKind::kUpdate); }
void RequestCompanionUnpair() { RequestConfirm(ConfirmKind::kCompanionUnpair); }

// The pairing question needs the server's code first, so the press only asks
// for one and the menu tick opens the dialog once it is in.
constexpr int kCompanionWaitTicks = 600;
int g_companion_wait = 0;
std::string g_companion_url;
std::string g_companion_code;

void RequestCompanionPairing() {
  if (g_quit_confirm == QuitConfirm::kIdle && g_companion_wait == 0) {
    eternalsonata::BeginCompanionPairing();
    g_companion_wait = kCompanionWaitTicks;
  }
}

void CompanionWaitTick(u8* base) {
  if (g_companion_wait == 0) {
    return;
  }
  const eternalsonata::CompanionPairing pairing = eternalsonata::GetCompanionPairing();
  if (!pairing.url.empty()) {
    g_companion_wait = 0;
    g_companion_url = pairing.url;
    g_companion_code = pairing.code;
    RequestConfirm(ConfirmKind::kCompanion);
  } else if (pairing.failed || pairing.paired || --g_companion_wait == 0) {
    g_companion_wait = 0;
    REXLOG_INFO("[options] companion pairing gave no code");
    PlayMenuSfx(base, kSfxCancel);
  }
}

// The pairing QR, above the dialog. Its texture is made the way the album makes
// its thumbnails (sub_821F9F38): a type 6 handle on a descriptor naming a
// tiled A8R8G8B8 surface, filled through LockRect. The image object is the one
// sub_821EF0E8 makes for any image, given the handle instead of an image id.
REX_EXTERN(__imp__sub_820F8D80);  // descriptor init
REX_EXTERN(__imp__sub_82176398);  // handle from a descriptor
REX_EXTERN(__imp__sub_8217BED0);  // handle to object; +4 is the D3D texture
REX_EXTERN(__imp__sub_8225DE58);  // LockRect
REX_EXTERN(__imp__sub_8225C460);  // UnlockRect
REX_EXTERN(__imp__sub_821EF0E8);  // image object
REX_EXTERN(__imp__sub_821ECC98);  // removes a screen object; kind 2 is an image
REX_EXTERN(__imp__sub_82176BD0);  // frees a handle
REX_EXTERN(__imp__sub_821EED00);  // window frame, as the dialog's own boxes

constexpr u32 kQrSide = 192;
constexpr u32 kQrFormat = 0x18280186;  // D3DFMT_A8R8G8B8, tiled
constexpr u32 kQrScratchBytes = 0x200;
// In the scratch block: the descriptor, LockRect's output and rect, the scale.
constexpr u32 kQrDesc = 0;
constexpr u32 kQrLocked = 0x100;
constexpr u32 kQrRect = 0x110;
constexpr u32 kQrScale = 0x120;
// Descriptor fields sub_821F9F38 sets after sub_820F8D80.
constexpr u32 kDescFlags = 0x04;
constexpr u32 kDescWidth = 0x50;
constexpr u32 kDescHeight = 0x54;
constexpr u32 kDescFormat = 0x58;
constexpr u32 kDescWidthF = 0x64;
constexpr u32 kDescHeightF = 0x68;
// The layer byte the dialog is built under (sub_82206028).
constexpr u32 kUiBuildLayer = 0xB12;
constexpr u8 kDialogLayer = 10;
// The QR sits in a frame of its own, centred above the dialog's, whose border
// starts at about y 322 for a two line question.
constexpr u32 kQrPad = 8;
constexpr u32 kQrFrameSide = kQrSide + 2 * kQrPad;
constexpr u32 kQrFrameX = 640 - kQrFrameSide / 2;
constexpr u32 kQrFrameY = 322 - 12 - kQrFrameSide;
constexpr double kQrX = kQrFrameX + kQrPad;
constexpr double kQrY = kQrFrameY + kQrPad;
// Inverted: the text's cream on the frame's own fill, which shows through the
// transparent rest. Transparent texels keep the colour so filtering does not
// darken the module edges.
constexpr u32 kQrInk = 0xFFFFF2B8;
constexpr u32 kQrClear = 0x00FFF2B8;
// Y swaps to ink on parchment, for phones that do not read inverted codes.
constexpr u32 kQrPaperInk = 0xFF2A1A0A;
constexpr u32 kQrPaper = 0xFFF6ECD0;
constexpr u32 kBtnY = 0x8000u;
constexpr u32 kSfxCursor = 4;
bool g_qr_paper = false;
constexpr u32 kQrQuiet = 2;  // modules
// sub_821EF0E8's stack arguments: the slot (0xFF for the next free one) and
// whether r4 is an image id to translate rather than a handle.
constexpr u32 kArgSlot = 0x57;
constexpr u32 kArgTranslate = 0x5F;

u32 g_qr_scratch = 0;
u32 g_qr_texture = 0xFFFFFFFFu;
u32 g_qr_image = 0xFFFFFFFFu;
u32 g_qr_frame = 0xFFFFFFFFu;

// Xenos 2D tiled byte offset of texel (x, y) on a surface `width` texels wide
// (a multiple of 32), from xenia's texture_util.cc.
u32 TiledOffset(u32 x, u32 y, u32 width, u32 log2_bpp) {
  u32 macro = ((y >> 5) * (width >> 5)) << (log2_bpp + 7);
  u32 micro = ((y & 6) << 2) << log2_bpp;
  const u32 outer = macro + ((micro & ~0xFu) << 1) + (micro & 0xF) +
                    ((y & 8) << (3 + log2_bpp)) + ((y & 1) << 4);
  macro = (x >> 5) << (log2_bpp + 7);
  micro = (x & 7) << log2_bpp;
  const u32 offset = outer + macro + ((micro & ~0xFu) << 1) + (micro & 0xF);
  return ((offset & ~0x1FFu) << 3) + ((offset & 0x1C0) << 2) + (offset & 0x3F) +
         ((y & 16) << 7) + (((((y & 8) >> 2) + (x >> 3)) & 3) << 6);
}

u32 CallGuestRet(PPCContext& ctx, u8* base, void (*fn)(PPCContext&, u8*), u32 r3, u32 r4 = 0,
                 u32 r5 = 0, u32 r6 = 0, u32 r7 = 0) {
  PPCContext call = ctx;
  call.r3.u64 = r3;
  call.r4.u64 = r4;
  call.r5.u64 = r5;
  call.r6.u64 = r6;
  call.r7.u64 = r7;
  fn(call, base);
  return call.r3.u32;
}

// Texels are big endian ARGB words.
bool FillQr(PPCContext& ctx, u8* base, u32 texture, const std::string& text) {
  int side = 0;
  const std::vector<uint8_t> modules = eternalsonata::CompanionQrModules(text, &side);
  const u32 cells = static_cast<u32>(side) + 2 * kQrQuiet;
  if (modules.empty() || cells > kQrSide) {
    REXLOG_WARN("[options] companion QR: {} modules do not fit", side);
    return false;
  }
  const u32 cell = kQrSide / cells;
  const u32 margin = (kQrSide - cell * cells) / 2 + kQrQuiet * cell;
  // Heap addresses, below the image GuestPtr accepts.
  auto valid = [](u32 v) { return v != 0 && v != 0xFFFFFFFFu; };
  const u32 object = CallGuestRet(ctx, base, __imp__sub_8217BED0, kTextRegistry, texture);
  const u32 d3d = valid(object) ? REX_LOAD_U32(object + 4) : 0;
  if (!valid(d3d)) {
    REXLOG_WARN("[options] companion QR: handle {:#x} object {:#x} has no texture", texture,
                object);
    return false;
  }
  const u32 rect = g_qr_scratch + kQrRect;
  REX_STORE_U32(rect, 0);
  REX_STORE_U32(rect + 4, 0);
  REX_STORE_U32(rect + 8, kQrSide);
  REX_STORE_U32(rect + 12, kQrSide);
  const u32 locked = g_qr_scratch + kQrLocked;
  REX_STORE_U32(locked + 4, 0);
  CallGuestRet(ctx, base, __imp__sub_8225DE58, d3d, 0, locked, rect, 0);
  const u32 bits = REX_LOAD_U32(locked + 4);
  if (!bits) {
    REXLOG_WARN("[options] companion QR: texture {:#x} did not lock", d3d);
    return false;
  }
  const u32 size = static_cast<u32>(side);
  for (u32 y = 0; y < kQrSide; ++y) {
    for (u32 x = 0; x < kQrSide; ++x) {
      bool dark = false;
      if (x >= margin && y >= margin) {
        const u32 mx = (x - margin) / cell;
        const u32 my = (y - margin) / cell;
        dark = mx < size && my < size && modules[my * size + mx];
      }
      const u32 texel = g_qr_paper ? (dark ? kQrPaperInk : kQrPaper) : (dark ? kQrInk : kQrClear);
      REX_STORE_U32(bits + TiledOffset(x, y, kQrSide, 2), texel);
    }
  }
  CallGuestRet(ctx, base, __imp__sub_8225C460, d3d, 0);
  return true;
}

std::string ReadGuestText(u8* base, u32 at, u32 max) {
  std::string out;
  for (u32 i = 0; i < max; ++i) {
    const char c = static_cast<char>(REX_LOAD_U8(at + i));
    if (!c) {
      break;
    }
    out.push_back(c);
  }
  return out;
}

// The row's value text object copied its string when the page was built, so a
// pairing change while the page is open rewrites that copy, found by content.
void RedrawCompanionValue(u8* base) {
  if (g_companion_row >= g_value_addr.size() || g_value_addr[g_companion_row].empty() ||
      !g_value_addr[g_companion_row][0]) {
    return;
  }
  const u32 source = g_value_addr[g_companion_row][0];
  const std::string before = ReadGuestText(base, source, 64);
  OptionRow& row = Rows()[g_companion_row];
  RefreshCompanionRow(row);
  const std::string after = ValueText(row.values[0], DrawLanguage());
  if (before.empty() || after == before || after.size() >= 64) {
    return;
  }
  WriteGuestString(base, source, after.c_str());
  u32 node = REX_LOAD_U32(kTextNodeHead);
  for (u32 n = 0; node && node != 0xFFFFFFFFu && n < kTextNodeWalkMax; ++n) {
    const u32 buf = node + kTextNodeBuffer;
    if (ReadGuestText(base, buf, 64) == before) {
      WriteGuestString(base, buf, after.c_str());
      const u32 width = (REX_LOAD_U16(node + kTextNodeHeight) - 1u) *
                        static_cast<u32>(after.size()) / 2u;
      if (width > REX_LOAD_U16(node + kTextNodeWidth)) {
        REX_STORE_U16(node + kTextNodeWidth, static_cast<u16>(width));
      }
      // The flags SetReadoutText resets to have the node laid out again.
      REX_STORE_U8(node + 518, 0);
      REX_STORE_U8(node + 840, 0);
      REX_STORE_U8(node + 841, 0);
      REX_STORE_U32(node + 4, 1);
      REX_STORE_U8(node + 854, 0);
      REX_STORE_U8(node + 925, 1);
      return;
    }
    node = REX_LOAD_U32(node + kTextNodeNext);
  }
}

// Kind 2 is an image, 3 a frame (see sub_822062D0).
void RemoveScreenObject(PPCContext& ctx, u8* base, u32 kind, u32& id) {
  if (id == 0xFFFFFFFFu) {
    return;
  }
  PPCContext call = ctx;
  call.r3.u64 = REX_LOAD_U32(g_confirm_root);
  call.r4.u64 = kind;
  call.r5.u64 = id;
  call.r6.s64 = -1;
  __imp__sub_821ECC98(call, base);
  id = 0xFFFFFFFFu;
}

void HideCompanionQr(PPCContext& ctx, u8* base) {
  RemoveScreenObject(ctx, base, 2, g_qr_image);
  RemoveScreenObject(ctx, base, 3, g_qr_frame);
  if (g_qr_texture != 0xFFFFFFFFu) {
    CallGuestRet(ctx, base, __imp__sub_82176BD0, kTextRegistry, g_qr_texture);
    g_qr_texture = 0xFFFFFFFFu;
  }
}

void ShowCompanionQr(PPCContext& ctx, u8* base, const std::string& url) {
  HideCompanionQr(ctx, base);
  auto* mem = rex::system::kernel_memory();
  if (!g_qr_scratch && mem) {
    g_qr_scratch = mem->SystemHeapAlloc(kQrScratchBytes, 0x20);
  }
  if (!g_qr_scratch) {
    return;
  }
  const u32 desc = g_qr_scratch + kQrDesc;
  CallGuestRet(ctx, base, __imp__sub_820F8D80, desc, 6);
  REX_STORE_U8(desc, 6);
  REX_STORE_U32(desc + kDescFlags, REX_LOAD_U32(desc + kDescFlags) | 0x400);
  REX_STORE_U32(desc + kDescWidth, kQrSide);
  REX_STORE_U32(desc + kDescHeight, kQrSide);
  REX_STORE_U32(desc + kDescFormat, kQrFormat);
  REX_STORE_U32(desc + kDescWidthF, std::bit_cast<u32>(static_cast<float>(kQrSide)));
  REX_STORE_U32(desc + kDescHeightF, std::bit_cast<u32>(static_cast<float>(kQrSide)));
  g_qr_texture = CallGuestRet(ctx, base, __imp__sub_82176398, kTextRegistry, 0, desc);
  if (g_qr_texture == 0xFFFFFFFFu || !FillQr(ctx, base, g_qr_texture, url)) {
    REXLOG_WARN("[options] companion QR: texture not made");
    HideCompanionQr(ctx, base);
    return;
  }

  const u32 ui = REX_LOAD_U32(g_confirm_root);
  const u8 layer = REX_LOAD_U8(ui + kUiBuildLayer);
  REX_STORE_U8(ui + kUiBuildLayer, kDialogLayer);
  {
    PPCContext call = ctx;
    call.r3.u64 = ui;
    call.r4.u64 = 4;
    call.r5.u64 = kQrFrameX;
    call.r6.u64 = kQrFrameY;
    call.r7.u64 = kQrFrameSide;
    call.r8.u64 = kQrFrameSide;
    call.r9.u64 = 0;
    call.r10.u64 = 0;
    __imp__sub_821EED00(call, base);
    g_qr_frame = call.r3.u32;
  }

  const u32 scale = g_qr_scratch + kQrScale;
  REX_STORE_U32(scale, std::bit_cast<u32>(1.0f));
  REX_STORE_U32(scale + 4, std::bit_cast<u32>(1.0f));
  PPCContext call = ctx;
  call.r1.u64 = ctx.r1.u32 - 0x100u;
  REX_STORE_U32(call.r1.u32, ctx.r1.u32);
  REX_STORE_U8(call.r1.u32 + kArgSlot, 0xFF);
  REX_STORE_U8(call.r1.u32 + kArgTranslate, 0);
  call.r3.u64 = ui;
  call.r4.u64 = g_qr_texture;
  call.f1.f64 = kQrX;
  call.f2.f64 = kQrY;
  call.r7.u64 = scale;
  call.r8.s64 = -1;
  call.r9.u64 = 0;
  call.r10.u64 = 1;
  // One layer up, over the frame's fill.
  REX_STORE_U8(ui + kUiBuildLayer, kDialogLayer + 1);
  __imp__sub_821EF0E8(call, base);
  REX_STORE_U8(ui + kUiBuildLayer, layer);
  g_qr_image = call.r3.u32;
  if (g_qr_image == 0xFFFFFFFFu) {
    REXLOG_WARN("[options] companion QR: no image object");
  }
}

// Our question followed by the stock string's own Yes/No tail, so the choices
// stay in the game's words in every language.
u32 WriteQuitPrompt(u8* base, u32 stock) {
  std::string tail;
  if (stock) {
    std::string text;
    for (u32 i = 0; i < kQuitPromptBytes; ++i) {
      const char c = static_cast<char>(REX_LOAD_U8(stock + i));
      if (!c) {
        break;
      }
      text.push_back(c);
    }
    const size_t at = text.find("\\n<l5>");
    if (at != std::string::npos) {
      tail = text.substr(at);
    }
  }
  if (tail.empty()) {
    tail = "\\n<l5><a1>Yes\\n<a2>No<Q1>";
  }
  const int lang = DrawLanguage();
  const LocalizedLabel& label =
      g_confirm_kind == ConfirmKind::kDlc               ? kLabelDlcPrompt
      : g_confirm_kind == ConfirmKind::kVersion         ? kLabelVersionPrompt
      : g_confirm_kind == ConfirmKind::kUpdate          ? kLabelUpdatePrompt
      : g_confirm_kind == ConfirmKind::kCompanion       ? kLabelCompanionPrompt
      : g_confirm_kind == ConfirmKind::kCompanionUnpair ? kLabelCompanionUnpairPrompt
                                                        : kLabelQuitPrompt;
  std::string text = LabelText(label, HasText(label, lang) ? lang : 0);
  if (const size_t at = text.find("{code}"); at != std::string::npos) {
    text.replace(at, 6, g_companion_code);
  }
  text += tail;
  text.resize(std::min<size_t>(text.size(), kQuitPromptBytes - 1));
  WriteGuestString(base, g_quit_prompt, text.c_str());
  return g_quit_prompt;
}

// Both album routines name the main menu root outright, while Options opened
// in game lives on the field root, so the root they see is swapped for the call.
// Run on the hook's own ctx: the build reaches other hooks that call into the
// guest themselves.
void CallAlbumRoutine(PPCContext& ctx, u8* base,
                      void (*routine)(PPCContext&, u8*), u32 arg = 0) {
  const u32 saved_root = REX_LOAD_U32(kUiRootMenu);
  REX_STORE_U32(kUiRootMenu, REX_LOAD_U32(g_confirm_root));
  const PPCContext saved = ctx;
  ctx.r3.u64 = g_quit_album;
  ctx.r4.u64 = arg;
  routine(ctx, base);
  ctx = saved;
  REX_STORE_U32(kUiRootMenu, saved_root);
}

// 0 while undecided, 1 for Yes, anything else for No, or -1 with no text node.
int QuitAnswer(u8* base) {
  const u32 text_obj = g_resolve_object(REX_LOAD_U32(g_confirm_root),
                                        REX_LOAD_U32(g_quit_album + kAlbumTextId));
  const u32 node = text_obj ? TextNodeFor(base, text_obj) : 0;
  if (!node) {
    return -1;
  }
  const u32 choice = REX_LOAD_U32(node + kTextNodeChoice);
  if (choice && choice != 0xFFFFFFFFu) {
    REX_STORE_U32(node + kTextNodeAnswerCopy, REX_LOAD_U32(choice + kChoiceAnswer));
  }
  return static_cast<int>(REX_LOAD_U32(node + kTextNodeAnswerCopy));
}

void OpenQuitConfirm(PPCContext& ctx, u8* base, u32 menu, ConfirmKind kind, u32 root) {
  auto* mem = rex::system::kernel_memory();
  if (!g_quit_album && mem) {
    g_quit_album = mem->SystemHeapAlloc(kAlbumObjectBytes, 0x20);
    g_quit_prompt = mem->SystemHeapAlloc(kQuitPromptBytes, 0x20);
  }
  if (!g_quit_album || !g_quit_prompt) {
    REXLOG_WARN("[options] quit confirm: guest allocation failed");
    return;
  }
  for (u32 i = 0; i < kAlbumObjectBytes; i += 4) {
    REX_STORE_U32(g_quit_album + i, 0);
  }
  g_confirm_kind = kind;
  g_confirm_root = root;
  g_quit_prompt_building = true;
  CallAlbumRoutine(ctx, base, __imp__sub_82206028);
  g_quit_prompt_building = false;
  if (!REX_LOAD_U8(g_quit_album + kAlbumBuilt)) {
    REXLOG_WARN("[options] quit confirm: dialog was not built");
    return;
  }
  CallAlbumRoutine(ctx, base, __imp__sub_821F65C8, 0);
  if (kind == ConfirmKind::kCompanion) {
    ShowCompanionQr(ctx, base, g_companion_url);
  }
  REX_STORE_U8(menu + kMenuInputEnabled, 0);
  REX_STORE_U32(menu + kMenuInputHold, 0xFFFFFFFFu);
  g_quit_ticks = 0;
  g_quit_confirm = QuitConfirm::kOpen;
  REXLOG_INFO("[options] quit confirm opened");
}

u32 QuitPromptOverride(PPCContext& ctx, u8* base, u32 blob, u32 sid) {
  if (!g_quit_prompt_building || sid != kStockConfirmSid) {
    return 0;
  }
  return WriteQuitPrompt(base, StockBtxLookup(ctx, base, blob, sid, eternalsonata::IsUiTextBlob(blob)));
}

bool ConfirmPoll(PPCContext& ctx, u8* base, u32 menu);

// Runs once per menu tick. True while the dialog owns the input.
bool QuitConfirmTick(PPCContext& ctx, u8* base, int page) {
  const u32 menu = REX_LOAD_U32(kMenuObject);
  CompanionWaitTick(base);
  // Pairing finishes on the phone, so the row can go stale with no press here.
  if (page == kPageSystem && g_companion_visible &&
      eternalsonata::GetCompanionPairing().paired != g_companion_shown_paired) {
    RedrawCompanionValue(base);
  }
  if (g_quit_confirm == QuitConfirm::kRequested) {
    g_quit_confirm = QuitConfirm::kIdle;
    if (page >= 0 && GuestPtr(menu)) {
      OpenQuitConfirm(ctx, base, menu, g_requested_kind, g_ui_root);
    }
  }
  return ConfirmPoll(ctx, base, menu);
}

// Closes the dialog once answered. True while it still owns the input.
bool ConfirmPoll(PPCContext& ctx, u8* base, u32 menu) {
  if (g_quit_confirm != QuitConfirm::kOpen) {
    return false;
  }
  ++g_quit_ticks;
  const int answer = QuitAnswer(base);
  // Pairing finishes on the phone, which is the answer the question waits for.
  const bool paired = g_confirm_kind == ConfirmKind::kCompanion &&
                      eternalsonata::GetCompanionPairing().paired;
  // Latched on our own observation, like the row input: the pressed mask stays
  // set for a whole guest frame.
  static u32 s_prev_pressed = 0;
  const u32 pressed = REX_LOAD_U32(kPad0 + kPadPressed);
  const u32 fresh = pressed & ~s_prev_pressed;
  s_prev_pressed = pressed;
  if (g_confirm_kind == ConfirmKind::kCompanion && (fresh & kBtnY) &&
      g_qr_texture != 0xFFFFFFFFu) {
    g_qr_paper = !g_qr_paper;
    FillQr(ctx, base, g_qr_texture, g_companion_url);
    PlayMenuSfx(base, kSfxCursor);
  }
  if (!paired && (answer == 0 || (answer < 0 && g_quit_ticks < kQuitNodeGrace))) {
    return true;
  }
  HideCompanionQr(ctx, base);
  CallAlbumRoutine(ctx, base, __imp__sub_822062D0);
  CallAlbumRoutine(ctx, base, __imp__sub_821F65C8, 1);
  g_quit_confirm = QuitConfirm::kIdle;
  if (g_confirm_kind == ConfirmKind::kDlc) {
    // The Unlock Key screen only ticks with input on, so it cannot finish
    // itself: Yes carries on into the picker, anything else leaves the screen.
    if (answer == 1 && GuestPtr(menu)) {
      REX_STORE_U8(menu + kMenuInputEnabled, 1);
      REX_STORE_U32(menu + kMenuInputHold, 0);
    }
    if (answer != 1 || !eternalsonata::ResumeInstallDlc(ctx, base)) {
      const PPCContext saved = ctx;
      ctx.r3.u64 = 0;
      __imp__sub_8222B260(ctx, base);
      ctx = saved;
      PlayMenuSfx(base, kSfxCancel);
    }
    return true;
  }
  if (GuestPtr(menu)) {
    REX_STORE_U32(menu + kMenuInputHold, kMenuInputResume);
  }
  if (paired) {
    REXLOG_INFO("[options] companion paired, dialog closed");
    PlayMenuSfx(base, kSfxConfirm);
    RedrawCompanionValue(base);
  } else if (answer == 1 && g_confirm_kind == ConfirmKind::kVersion) {
    REXLOG_INFO("[options] version change confirmed");
    eternalsonata::RestartIntoStartScreen();
  } else if (answer == 1 && g_confirm_kind == ConfirmKind::kUpdate) {
    REXLOG_INFO("[options] update restart confirmed");
    eternalsonata::ApplyUpdateAndRestart();
  } else if (answer == 1 && g_confirm_kind == ConfirmKind::kCompanion) {
    eternalsonata::OpenCompanionLink(g_companion_url);
    RedrawCompanionValue(base);
  } else if (answer == 1 && g_confirm_kind == ConfirmKind::kCompanionUnpair) {
    REXLOG_INFO("[options] companion unpaired");
    eternalsonata::UnpairCompanion();
    RedrawCompanionValue(base);
  } else if (g_confirm_kind == ConfirmKind::kCompanion ||
             g_confirm_kind == ConfirmKind::kCompanionUnpair) {
    PlayMenuSfx(base, kSfxCancel);
    RedrawCompanionValue(base);
  } else if (answer == 1) {
    REXLOG_INFO("[options] quit confirmed");
    eternalsonata::QuitNow();
  } else {
    REXLOG_INFO("[options] quit cancelled (answer {})", answer);
    PlayMenuSfx(base, kSfxCancel);
  }
  return true;
}

}  // namespace

// The root holding the screen on top, in-game first.
static u32 TopScreenRoot(u8* base) {
  for (const u32 root_ptr : {kUiRootField, kUiRootMenu}) {
    if (ScreenObjectOf(base, root_ptr)) {
      return root_ptr;
    }
  }
  return kUiRootMenu;
}

void eternalsonata::AskInstallDlc(PPCContext& ctx, u8* base) {
  const u32 menu = REX_LOAD_U32(kMenuObject);
  if (g_quit_confirm == QuitConfirm::kIdle && GuestPtr(menu)) {
    OpenQuitConfirm(ctx, base, menu, ConfirmKind::kDlc, TopScreenRoot(base));
  }
}

// Every gauge on a menu screen costs one 108 byte element out of the menu
// manager's own sub-heap, and the game sizes that heap ("CampVolCont", at
// mgr+944) for exactly the three volume rows it shipped with: 768 bytes, which
// the allocator turns into four blocks of 160. The fourth is the Resolution
// row's, so a fifth gauge gets a null and takes sub_821F1B48's failure path,
// which frees three registry entries it never created and leaves the screen
// walking a dangling object.
//
// Growing the heap here is the whole fix: it is carved out of the 348 MB
// GlobalHeap by size alone, with no upper bound and no other reader of that
// number, so every allocation and free after this keeps running through the
// game's own code.
constexpr u32 kVolContHeapStockSize = 768u;
constexpr u32 kVolContHeapSize = 4096u;

// sub_8212DA18 gives both .fnt files one unnamed 5 MiB heap, and a font that
// does not fit is silently left empty. Keep enough headroom for larger mod
// fonts without starving later allocations from the shared game arena.
constexpr u32 kFontHeap = 0x82553890u;
constexpr u32 kFontHeapStockSize = 5u << 20;
constexpr u32 kFontHeapSize = 12u << 20;

REX_EXTERN(__imp__sub_82112240);
REX_HOOK_RAW(sub_82112240) {
  if (ctx.r3.u32 == kFontHeap && ctx.r4.u32 == kFontHeapStockSize) {
    ctx.r4.u32 = kFontHeapSize;
    __imp__sub_82112240(ctx, base);
    REXLOG_INFO("[font] font heap grown to {} MiB: {}", kFontHeapSize >> 20,
                ctx.r3.u32 ? "ok" : "failed");
    return;
  }
  const u32 name_ptr = ctx.r5.u32;
  // Names live either in the image or on a heap, so this is wider than
  // GuestPtr; the point is only to reject the null some callers pass.
  if (ctx.r4.u32 == kVolContHeapStockSize && name_ptr >= 0x30000000u &&
      name_ptr < 0xFF000000u) {
    char name[16] = {};
    for (u32 i = 0; i + 1 < sizeof(name); ++i) {
      name[i] = static_cast<char>(REX_LOAD_U8(name_ptr + i));
      if (!name[i]) {
        break;
      }
    }
    if (std::string_view(name) == "CampVolCont") {
      ctx.r4.u32 = kVolContHeapSize;
      REXLOG_INFO("[options] CampVolCont heap grown to {} bytes for {} gauges",
                  kVolContHeapSize, kVolContHeapSize / 160);
    }
  }
  __imp__sub_82112240(ctx, base);
}

// sub_821F1B48(root, x, y, max, ...) makes a gauge and records its id in the
// top screen's three slot table, refusing a fourth. While one of our lists is
// walked a full table is lent out empty for the call, and the new id goes to
// our own table instead.
REX_EXTERN(__imp__sub_821F1B48);

REX_HOOK_RAW(sub_821F1B48) {
  const u32 root = ctx.r3.u32;
  const u32 screen =
      GuestPtr(root) ? REX_LOAD_U32(root + 4 * (REX_LOAD_U8(root + 2833) + kScreenSlotBase)) : 0;
  if (!g_walking_ours || !GuestPtr(screen) ||
      REX_LOAD_U8(screen + kScreenSliderCountByte) < kScreenSliderCount) {
    __imp__sub_821F1B48(ctx, base);
    return;
  }
  // A screen object is freed and reused; whatever an earlier one left is stale.
  if (g_walk_screen != screen) {
    g_walk_screen = screen;
    std::erase_if(g_side_gauges, [screen](const SideGauges& s) { return s.screen == screen; });
    g_side_gauges.push_back({screen, {}});
  }
  u32 saved[kScreenSliderCount];
  for (u32 i = 0; i < kScreenSliderCount; ++i) {
    saved[i] = REX_LOAD_U32(screen + kScreenSliderIds + 4 * i);
  }
  const u8 count = REX_LOAD_U8(screen + kScreenSliderCountByte);
  REX_STORE_U32(screen + kScreenSliderIds, 0xFFFFFFFFu);
  REX_STORE_U8(screen + kScreenSliderCountByte, 0);
  __imp__sub_821F1B48(ctx, base);
  const u32 id = ctx.r3.u32;
  for (u32 i = 0; i < kScreenSliderCount; ++i) {
    REX_STORE_U32(screen + kScreenSliderIds + 4 * i, saved[i]);
  }
  REX_STORE_U8(screen + kScreenSliderCountByte, count);
  if (id != 0xFFFFFFFFu) {
    SideGaugesOf(screen)->push_back(id);
  }
}

// sub_821ED900(root) pops the top screen, freeing every object its tables
// list. Ours are freed first the same way its gauge loop frees one: detached
// from the screen's parent, unregistered with its three sprites, destroyed, and
// its slot in the root's element table cleared.
REX_EXTERN(__imp__sub_821ED900);
REX_EXTERN(__imp__sub_82178438);
REX_EXTERN(__imp__sub_82176BD0);
REX_EXTERN(__imp__sub_8220F428);
REX_EXTERN(__imp__sub_82113FD0);

namespace {

constexpr u32 kRootElements = 1504u;     // 256 entries of 20 bytes
constexpr u32 kRootElementCount = 1508u;
constexpr u32 kRootElementSlots = 256u;
constexpr u32 kRootParentBase = 379u;    // root + 4 * (depth + 379): the parent

void CallGuest(PPCContext& ctx, u8* base, void (*fn)(PPCContext&, u8*), u32 r3, u32 r4 = 0,
               u32 r5 = 0) {
  const PPCContext saved = ctx;
  ctx.r3.u64 = r3;
  ctx.r4.u64 = r4;
  ctx.r5.u64 = r5;
  fn(ctx, base);
  ctx = saved;
}

void FreeSideGauge(PPCContext& ctx, u8* base, u32 root, u32 id) {
  const u32 list = REX_LOAD_U32(root + kRootElements);
  if (!GuestPtr(list)) {
    return;
  }
  for (u32 k = 0; k < kRootElementSlots; ++k) {
    const u32 ent = list + 20 * k;
    if (REX_LOAD_U32(ent + 8) != id) {
      continue;
    }
    const u32 obj = REX_LOAD_U32(ent + 16);
    const u32 depth = REX_LOAD_U8(root + 2833);
    if (REX_LOAD_U8(ent + 4) && GuestPtr(obj)) {
      CallGuest(ctx, base, __imp__sub_82178438, kTextRegistry,
                REX_LOAD_U32(root + 4 * (depth + kRootParentBase)), REX_LOAD_U32(obj));
    }
    CallGuest(ctx, base, __imp__sub_82176BD0, kTextRegistry, id);
    if (GuestPtr(obj)) {
      if (REX_LOAD_U8(obj + 12)) {
        for (const u32 off : {4u, 8u, 0u}) {
          CallGuest(ctx, base, __imp__sub_82176BD0, kTextRegistry, REX_LOAD_U32(obj + off));
        }
        CallGuest(ctx, base, __imp__sub_8220F428, obj);
      }
      CallGuest(ctx, base, __imp__sub_82113FD0, obj);
    }
    REX_STORE_U32(ent + 16, 0);
    REX_STORE_U8(ent + 12, 0);
    REX_STORE_U32(ent, 0xFFFFFFFFu);
    REX_STORE_U32(ent + 8, 0xFFFFFFFFu);
    REX_STORE_U8(root + kRootElementCount, REX_LOAD_U8(root + kRootElementCount) - 1);
    return;
  }
}

}  // namespace

REX_HOOK_RAW(sub_821ED900) {
  const u32 root = ctx.r3.u32;
  const u32 screen =
      GuestPtr(root) ? REX_LOAD_U32(root + 4 * (REX_LOAD_U8(root + 2833) + kScreenSlotBase)) : 0;
  if (screen) {
    for (auto it = g_side_gauges.begin(); it != g_side_gauges.end(); ++it) {
      if (it->screen != screen) {
        continue;
      }
      const std::vector<u32> ids = std::move(it->ids);
      g_side_gauges.erase(it);
      for (const u32 id : ids) {
        FreeSideGauge(ctx, base, root, id);
      }
      break;
    }
  }
  __imp__sub_821ED900(ctx, base);
}

// sub_82201FB0: the volume block's handler, page 1's state 11. It picks the
// gauge by the cursor's index, so it is shown the index one lower on a stock
// entry, and on Master Volume one it ignores while it still runs the page turn
// and cancel. Master Volume is stepped on the frame count it keeps.
REX_EXTERN(__imp__sub_82201FB0);

REX_HOOK_RAW(sub_82201FB0) {
  const u32 node = FindGroupNode(base, kVolumeGroupId);
  if (!node || REX_LOAD_U8(node + 0x0C) <= kVolumeStockEntries) {
    __imp__sub_82201FB0(ctx, base);
    return;
  }
  const u8 index = REX_LOAD_U8(node + 0x2C);
  const u8 shown = index == 0 ? kVolumeStockEntries : static_cast<u8>(index - 1);
  REX_STORE_U8(node + 0x2C, shown);
  __imp__sub_82201FB0(ctx, base);
  if (REX_LOAD_U8(node + 0x2C) == shown) {
    REX_STORE_U8(node + 0x2C, index);
  }
  if (index == 0 && REX_LOAD_U32(REX_LOAD_U32(kMenuObject) + 396) == kVolumeGroupId) {
    MasterVolumeInput(base);
  }
}

// The stock Subtitles and Voice bars are placed by code at their old rows'
// y, one pitch above where menu_layouts.txt moved them. Their two placements,
// instant (sub_82178A88) and animated (sub_82179F78), are lowered while the
// screen init or the row handler is running.
constexpr u32 kSubtitlesBarSlot = 120;
bool g_shift_stock_bars = false;

struct ShiftStockBars {
  ShiftStockBars() { g_shift_stock_bars = true; }
  ~ShiftStockBars() { g_shift_stock_bars = false; }
};

// Points r5's {x, y, z} at a lowered copy when it places one of those bars.
void LowerStockBar(PPCContext& ctx, u8* base) {
  const u32 screen = Page(kPageOptions).screen;
  if (!g_shift_stock_bars || !screen || !g_shift_vec) {
    return;
  }
  const u32 id = ctx.r4.u32;
  if (id != REX_LOAD_U32(screen + kSubtitlesBarSlot) && id != REX_LOAD_U32(screen + kVoiceBarSlot)) {
    return;
  }
  const u32 vec = ctx.r5.u32;
  REX_STORE_U32(g_shift_vec, REX_LOAD_U32(vec));
  const float y = std::bit_cast<float>(REX_LOAD_U32(vec + 4)) + static_cast<float>(kRowYStep);
  REX_STORE_U32(g_shift_vec + 4, std::bit_cast<u32>(y));
  REX_STORE_U32(g_shift_vec + 8, REX_LOAD_U32(vec + 8));
  ctx.r5.u64 = g_shift_vec;
}

REX_EXTERN(__imp__sub_82178A88);
REX_HOOK_RAW(sub_82178A88) {
  LowerStockBar(ctx, base);
  __imp__sub_82178A88(ctx, base);
}

REX_EXTERN(__imp__sub_82179F78);
REX_HOOK_RAW(sub_82179F78) {
  score_piece_marks::MirrorSlide(ctx, base);
  LowerStockBar(ctx, base);
  __imp__sub_82179F78(ctx, base);
}

// sub_821F62B8 is the per-frame cursor update for the menu. We piggyback on it
// to keep the native rows selectable (the screen resets the group's count on
// every rebuild) and to handle input while the cursor sits on one of them.
REX_EXTERN(__imp__sub_821F62B8);

REX_HOOK_RAW(sub_821F62B8) {
  const u32 tick_root = ctx.r3.u32;
  __imp__sub_821F62B8(ctx, base);

  // One line per root this ever ticks for. The main menu and the in-game menu
  // are separate systems (see kUiRoots), so whether this one function drives
  // both is not something to assume.
  static u32 s_ticked[2] = {};
  for (u32& seen : s_ticked) {
    if (seen == tick_root) {
      break;
    }
    if (!seen) {
      seen = tick_root;
      REXLOG_INFO("[options] menu tick runs for root 0x{:08X}", tick_root);
      break;
    }
  }

  const int page = ActivePage(base);
  const bool confirming = QuitConfirmTick(ctx, base, page);
  static int s_last_active_page = -1;
  if (page < 0) {
    if (s_last_active_page >= 0) {
      HideAllPageBars(base, s_last_active_page);
      s_last_active_page = -1;
    }
    return;
  }
  // A page turn parks the outgoing page's bars off-screen, either through the
  // branch above (LB/RB passes through a frame that is neither page) or here.
  // Nothing re-runs the incoming page's setup - LB from page 2 just pops the
  // menu depth - so the bars have to be put back on their rows explicitly, or
  // they stay parked until the next value change slides one back in from
  // off-screen.
  const bool page_changed = page != s_last_active_page;
  if (page_changed && s_last_active_page >= 0) {
    HideAllPageBars(base, s_last_active_page);
  }
  s_last_active_page = page;
  g_options_last_seen = std::chrono::steady_clock::now();
  PageState& st = Page(page);
  if (!st.list) {
    return;
  }
  const PageLayout& pl = Layout(page);
  const RowStore& all = Rows();
  const u32 rows = static_cast<u32>(st.rows.size());

  // Found before anything is placed, not after: the group's last stock item is
  // what the bars are positioned against (see BarY), so reading it later would
  // leave the first frame's placement using the previous screen's anchor.
  const u32 menu = REX_LOAD_U32(kMenuObject);
  u32 group_items = 0;
  int32_t stock_yn = 0;
  const u32 group =
      GuestPtr(menu) ? FindRowGroup(base, menu, page, &group_items, &stock_yn)
                     : 0;
  if (group) {
    st.stock_item_yn = stock_yn;
  }
  if (page == kPageOptions) {
    ExtendVolumeGroup(base);
  }

  // Normally already done at build time (see the sub_821F2F38 hook), which is
  // what keeps the bars from being seen anywhere but on their row's value. This
  // is the fallback for a screen that somehow reached its first frame without
  // the list having been walked through our hook.
  if (!st.bars_resolved) {
    ResolveBars(base, page);
    if (REXCVAR_GET(menu_scan)) {
      DumpHighlightBars(base, page);
    }
  }
  // Re-placed for a few frames rather than once: a page turn is animated, and
  // a position written before the incoming screen has settled does not always
  // stick (the same reason ResolveBars cannot run at list-walk time).
  static int s_replace_frames = 0;
  if (page_changed) {
    s_replace_frames = 8;
  }
  if (s_replace_frames > 0) {
    --s_replace_frames;
    PlacePageBars(base, page);
  }
  {
    PageState& sync = Page(page);
    sync.shown_index.resize(rows, -1);
    for (u32 r = 0; r < rows; ++r) {
      const OptionRow& row = all[st.rows[r]];
      if (row.slider || row.action || row.values.empty()) {
        continue;
      }
      const int idx = row.get_index();
      if (sync.shown_index[r] >= 0 && sync.shown_index[r] != idx) {
        MoveOptionBar(base, page, r, idx, /*move=*/false);
      }
      sync.shown_index[r] = idx;
    }
  }
  // sub_822028C8 places page 2's own bars while the screen is still coming up,
  // where parking them does not stick yet.
  if (IsExtraPage(page)) {
    ParkButtonBars(base);
  }
  // The stock Voice bar, whenever an extra value is selected. Every frame, not
  // once: sub_82201620 believes the donor language is selected (the byte is
  // left at the donor's value, since it is the guest's own bank-cache key) and
  // parks the bar on the donor's column on any input it handles. Instant rather
  // than animated, so a per-frame correction cannot fight its own slide; the
  // one move that should animate is written by the input hook itself.
  if (page == kPageOptions && VoiceRowExtended()) {
    const int voice = VoiceIndex(base);
    if (voice >= kVoiceStockValues) {
      PlaceVoiceBar(base, page, voice, /*move=*/false);
    } else {
      // On one of the game's own values the bar is entirely the game's, which
      // makes this the only moment its width can be read for what it is. Kept
      // so returning here from an extra value can put that width back.
      CaptureVoiceBarScale(base, voice);
    }
  }
  if (!GuestPtr(menu)) {
    return;
  }

  // Give the page's row group `rows` more items. Each node is {id @ +0, subitem
  // block @ +4, subitem pointer array @ +8, count byte @ +0x0C (mirrored at
  // +0x0D), current index @ +0x2C, next @ +0x30}. The array is pre-allocated
  // with kSelectableSlots slots; unused ones are parked at the sentinel
  // (10000 + i, 10000 + i), so no allocation is needed - only a position and a
  // bigger count.
  //
  // Those slots, minus the page's stock rows, are the hard ceiling on how many
  // rows a page can hold - which is what PageMaxRows enforces at registration
  // time. Writing past the array would run into whatever follows it in guest
  // memory, so the count below is clamped rather than trusted.
  bool matched = false;
  if (group) {
    const u32 n = std::min<u32>(rows, PageMaxRows(page));
    u32 srow[kSelectableSlots];
    matched = true;
    for (u32 r = 0; r < n; ++r) {
      const u32 s = REX_LOAD_U32(group_items + 4 * (pl.stock_rows + r));
      if (!GuestPtr(s)) {
        matched = false;
        break;
      }
      srow[r] = s;
    }
    if (matched) {
      // The cursor column x is per-language (confirmed by diffing the raw
      // display lists 2026-08-06: Italian/French author 550, English 500), so
      // it has to be read from a stock row rather than hardcoded - a mismatch
      // here is what made Down-navigation skip straight over the new rows in
      // English/German/Spanish despite the count byte being patched correctly.
      const u32 opt_x = REX_LOAD_U32(REX_LOAD_U32(group_items) + 4);
      for (u32 r = 0; r < n; ++r) {
        const int32_t y = stock_yn + kRowYStep * static_cast<int32_t>(r + 1);
        REX_STORE_U32(srow[r] + 4, opt_x);
        REX_STORE_U32(srow[r] + 8, static_cast<u32>(y));
      }
      st.group_node = group;
      st.group_items = group_items;
      const u32 count = REX_LOAD_U8(group + 0x0C);
      const u8 want = static_cast<u8>(pl.stock_rows + n);
      if (count != want) {
        REX_STORE_U8(group + 0x0C, want);
        REX_STORE_U8(group + 0x0D, want);
        REXLOG_INFO("[options] page {}: {} native rows made selectable "
                    "(node=0x{:08X}, count {} -> {}, stock item y {})",
                    page, n, group, count, want, stock_yn);
      }
      // A node carried over from a visit that had more rows can leave the
      // cursor parked past the last item, where navigation has nothing to move
      // to.
      if (REX_LOAD_U8(group + 0x2C) >= want) {
        REX_STORE_U8(group + 0x2C, static_cast<u8>(want - 1));
      }
    }
  }

  // The rows are spliced into the display list by a hook that never consults
  // this group, so a miss here is invisible except as rows the cursor refuses
  // to reach. Say so once per visit rather than leaving it silent.
  static std::vector<bool> s_warned;
  if (s_warned.size() <= static_cast<size_t>(page)) {
    s_warned.resize(page + 1, false);
  }
  if (page_changed) {
    s_warned[page] = false;
  }
  if (!matched && rows && !s_warned[page]) {
    s_warned[page] = true;
    REXLOG_WARN("[options] page {}: no row group (id {}) matched; {} native "
                "rows are drawn but not selectable",
                page, pl.group_id, rows);
  }

  // Handle input, but only while the cursor is actually parked on one of our
  // rows: the page's group selected and its sub-index at or past the stock
  // rows. Neither handler has anything of its own for those indices -
  // sub_82201620 stops at 2 and sub_82202CB0 at 3 - so nothing else consumes
  // the press.
  // The just-pressed mask stays set for a whole guest frame, so latch on our
  // own observation of the transition - this stays correct even if the cursor
  // update runs more than once per frame. The repeat mask is latched the same
  // way: it is clear between ticks, so the transition is one step per tick.
  //
  // Both are read before any of the checks below, so a frame this hook bails
  // out of still advances them; a latch left stale across a page turn would
  // swallow the next transition that matched it.
  static u32 s_prev_pressed = 0;
  const u32 pressed = REX_LOAD_U32(kPad0 + kPadPressed);
  const u32 fresh = pressed & ~s_prev_pressed;
  s_prev_pressed = pressed;

  static u32 s_prev_repeat = 0;
  const u32 repeat_now = REX_LOAD_U32(kPad0 + kPadRepeat);
  const u32 repeat = repeat_now & ~s_prev_repeat;
  s_prev_repeat = repeat_now;
  if (confirming) {
    return;
  }

  const u32 active_group = REX_LOAD_U32(menu + 396);
  if (active_group != pl.group_id) {
    return;
  }
  for (u32 i = REX_LOAD_U32(menu + 392);
       GuestPtr(i); i = REX_LOAD_U32(i + 48)) {
    if (REX_LOAD_U32(i) != pl.group_id) {
      continue;
    }
    const u8 row = REX_LOAD_U8(i + 0x2C);

    if (row < pl.stock_rows || row - pl.stock_rows >= rows) {
      return;
    }
    const u32 opt_row = row - pl.stock_rows;
    const OptionRow& def = all[st.rows[opt_row]];
    if (def.action) {
      if (fresh & kBtnA) {
        PlayMenuSfx(base, pl.change_sfx);
        def.action(base);
        return;
      }
      if (def.values.empty()) {
        return;
      }
    }

    // A slider row's steps stand in for its values, and it takes the repeat
    // mask so holding a direction walks the gauge the way the stock volume
    // rows do. A value row keeps the plain press edge: its handful of values
    // would otherwise fly past under one held press.
    const u32 step = def.slider ? repeat : fresh;
    const int value_count =
        def.slider ? def.slider_steps : static_cast<int>(def.values.size());
    if (value_count < 1) {
      return;
    }
    const int cur = std::clamp(def.get_index(), 0, value_count - 1);
    int next = cur;

    // Match how a real two-option row behaves: left steps toward the first
    // value, right toward the last (clamped at the ends, not wrapping) - for
    // a boolean row that is exactly "left picks Si, right picks NO". A cycles
    // forward through every value, wrapping.
    if (step & kLeftMask) {
      if (cur > 0) {
        next = cur - 1;
      }
    } else if (step & kRightMask) {
      if (cur < value_count - 1) {
        next = cur + 1;
      }
    } else if (fresh & kBtnA && !def.action) {
      next = (cur + 1) % value_count;
    }

    if (next != cur) {
      def.set_index(base, next);
      if (def.slider) {
        RefreshSlider(base, page, opt_row);
      } else if (!def.action) {
        MoveOptionBar(base, page, opt_row, next, /*move=*/true);
        Page(page).shown_index.resize(st.rows.size(), -1);
        Page(page).shown_index[opt_row] = next;
      }
      if (!def.slider || def.slider_sound) {
        PlayMenuSfx(base, pl.change_sfx);
      }
    }
    return;
  }
}

// sub_82200298 reports where the selected item is, and sub_821F62B8 draws the
// cursor 50px left of it. An action row has no values, so its cursor goes
// beside the label instead. Only the reported position moves: navigation pairs
// items by their own x, so the item itself keeps the value column's.
REX_EXTERN(__imp__sub_82200298);

REX_HOOK_RAW(sub_82200298) {
  const u32 out_x = ctx.r4.u32;
  __imp__sub_82200298(ctx, base);

  const int page = ActivePage(base);
  if (page < 0) {
    return;
  }
  const PageState& st = Page(page);
  const PageLayout& pl = Layout(page);
  const u32 menu = REX_LOAD_U32(kMenuObject);
  if (!GuestPtr(menu) || !GuestPtr(st.group_items) ||
      REX_LOAD_U32(menu + 396) != pl.group_id) {
    return;
  }
  for (u32 i = REX_LOAD_U32(menu + 392); GuestPtr(i); i = REX_LOAD_U32(i + 48)) {
    if (REX_LOAD_U32(i) != pl.group_id) {
      continue;
    }
    const u32 row = REX_LOAD_U8(i + 0x2C);
    if (row < pl.stock_rows || row - pl.stock_rows >= st.rows.size() ||
        !Rows()[st.rows[row - pl.stock_rows]].action) {
      return;
    }
    const OptionRow& def = Rows()[st.rows[row - pl.stock_rows]];
    if (!def.values.empty()) {
      // Values stay in their columns; the cursor sits before the chosen one.
      const int idx = std::clamp(def.get_index(), 0, static_cast<int>(def.values.size()) - 1);
      const float x = std::bit_cast<float>(REX_LOAD_U32(out_x)) +
                      static_cast<float>(ValueColumnOffset(page, def.values, idx));
      REX_STORE_U32(out_x, std::bit_cast<u32>(x));
      return;
    }
    // Keep the gap the stock cursor leaves before its value column.
    const int32_t value_x =
        static_cast<int32_t>(REX_LOAD_U32(REX_LOAD_U32(st.group_items) + 4));
    const int32_t x = value_x - (st.value_base_x - kRowXLabel);
    REX_STORE_U32(out_x, std::bit_cast<u32>(static_cast<float>(x)));
    return;
  }
}

// sub_82201620: page 1's row input handler, and the owner of the Voice row.
// Hooked rather than bypassed (it also drives navigation and cancel for the
// whole screen), so the only thing taken from it is the presses it cannot
// answer: any left/right while the row is on a value the game does not have.
//
// It stays a no-op unless a mod actually added a voice language, which is the
// normal case: with two values the row behaves exactly as it shipped.
REX_EXTERN(__imp__sub_82201620);

REX_HOOK_RAW(sub_82201620) {
  ShiftStockBars shift;
  if (!VoiceRowExtended() ||
      CurrentGroupRow(base, kPages[kPageOptions].group_id) !=
          static_cast<int>(kVoiceRowIndex)) {
    __imp__sub_82201620(ctx, base);
    return;
  }

  // A latch of our own rather than the cursor hook's: the two run at different
  // points in the frame and sharing one would let whichever ran first eat the
  // other's edge.
  static u32 s_prev_pressed = 0;
  const u32 pressed = REX_LOAD_U32(kPad0 + kPadPressed);
  const u32 fresh = pressed & ~s_prev_pressed;
  s_prev_pressed = pressed;

  const int count = VoiceValueCount();
  const int cur = VoiceIndex(base);
  int next = cur;
  // Left steps toward the first value, right toward the last, clamped at both
  // ends, exactly how the row already behaves between its stock two.
  if (fresh & kLeftMask) {
    next = std::max(0, cur - 1);
  } else if (fresh & kRightMask) {
    next = std::min(count - 1, cur + 1);
  }

  // The stock handler may only see a move that stays inside its own two values.
  // Anything else and it would drive the byte (and the bar) somewhere of its
  // own: from an extra value it believes the donor is selected, so a left press
  // it sees would take the row to Japanese rather than back one column.
  const bool ours = cur >= kVoiceStockValues || next >= kVoiceStockValues;
  if (ours) {
    MaskedDirections masked(base);
    __imp__sub_82201620(ctx, base);
  } else {
    __imp__sub_82201620(ctx, base);
    // The handler owns this move; follow it rather than predicting it, and keep
    // the cvar in step so the F4 overlay and the config agree with the row.
    //
    // Only on an actual press. A config naming one stock voice language while
    // the guest's saved byte names the other is a harmless disagreement (both
    // mean "no mod voice", and the path hook stands down either way), but
    // "correcting" it just because the cursor passed over the row would
    // rewrite settings.toml for nothing.
    if (fresh & (kLeftMask | kRightMask)) {
      VoiceSetIndex(VoiceGuestIndex(base));
    }
    return;
  }

  if (next == cur) {
    return;
  }
  if (next < kVoiceStockValues) {
    // Back onto one of the game's own values. The byte has to be written here:
    // while an extra value was selected it was left at the donor's, which is
    // not necessarily the value being returned to (a session that *booted* into
    // a mod voice language never went through Japanese to get there). Through
    // the mapping, not the column index; the two count opposite ways.
    const int byte = eternalsonata::VoiceLanguageGuestByte(next);
    if (byte >= 0) {
      REX_STORE_U8(kVoiceByte, static_cast<u8>(byte));
    }
  }
  PlaceVoiceBar(base, kPageOptions, next, /*move=*/true);
  VoiceSetIndex(next);
  // The stock handler reloads the banks itself; this move bypassed it.
  eternalsonata::RequestVoiceBankReload();
  PlayMenuSfx(base, kPages[kPageOptions].change_sfx);
}

// ---------------------------------------------------------------------------
// Mod-facing registration API
// ---------------------------------------------------------------------------
//
// Exported for mod DLLs loaded into this same process, resolved with
// GetProcAddress(GetModuleHandle(nullptr), ...) - the same pattern
// EternalSonataIsBattleActive uses. Contract and usage: eternalsonata_options_api.h.
//
// The built-in Resolution and Frame Rate rows are not special-cased anywhere:
// they are registered through the same OptionRow shape mod rows land in (see
// Rows()), so anything that works for them works for a mod, and a bug in the
// row path shows up in the shipped rows rather than only in mod code.
//
// Threading: registration is expected from a mod's OnModuleLaunched(), which
// runs during startup, before the Options screen can be opened. The mutex
// below only covers two mods registering at once; safety against the guest
// thread reading the registry mid-append comes from Rows() being a deque, whose
// appends never move an existing row.

namespace {
std::mutex g_registry_mutex;

// The first mods page with room; there is always one, since a new page opens
// whenever the last fills.
int FirstModPageWithRoom() {
  int page = kPageMods;
  while (RowsOnPage(page).size() >= PageMaxRows(page)) {
    ++page;
  }
  return page;
}
}  // namespace

extern "C" REX_MOD_PLUGIN_EXPORT uint32_t EternalSonataOptionsAbiVersion(void) {
  return ETERNALSONATA_OPTIONS_ABI_VERSION;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataRegisterOptionRow(
    const char* label, const char* const* values, int value_count,
    EternalSonataOptionGetFn get, EternalSonataOptionSetFn set, void* user) {
  if (!label || !*label || !values || !get || !set) {
    REXLOG_WARN("[options] mod row rejected: null argument");
    return -1;
  }
  if (value_count < 1 || value_count > static_cast<int>(kMaxRowValues)) {
    REXLOG_WARN("[options] mod row '{}' rejected: {} values, limit is {}", label,
                value_count, kMaxRowValues);
    return -1;
  }
  for (int i = 0; i < value_count; ++i) {
    if (!values[i]) {
      REXLOG_WARN("[options] mod row '{}' rejected: null value {}", label, i);
      return -1;
    }
  }

  std::lock_guard<std::mutex> lock(g_registry_mutex);
  RowStore& rows = Rows();
  const int page = FirstModPageWithRoom();
  rows.emplace_back();
  OptionRow& row = rows.back();
  // Slot 0 is the fallback every other language falls back to, so one label is
  // enough; EternalSonataSetOptionRowLabel fills in real translations.
  row.label[0] = label;
  row.values.reserve(static_cast<size_t>(value_count));
  for (int i = 0; i < value_count; ++i) {
    // Same fallback rule as the label: slot 0 stands in for every language the
    // mod does not translate with EternalSonataSetOptionValue.
    OptionValue value;
    value.literal[0] = values[i];
    row.values.push_back(std::move(value));
  }
  row.page = page;
  row.get_index = [get, user] { return get(user); };
  row.set_index = [set, user](u8*, int idx) { set(idx, user); };

  const int index = static_cast<int>(rows.size()) - 1;
  REXLOG_INFO("[options] mod row '{}' registered as row {} on page {} ({} values)",
              label, index, page + 1, value_count);
  return index;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataRegisterOptionToggle(
    const char* label, EternalSonataToggleGetFn get, EternalSonataToggleSetFn set, void* user) {
  if (!label || !*label || !get || !set) {
    REXLOG_WARN("[options] mod toggle rejected: null argument");
    return -1;
  }
  std::lock_guard<std::mutex> lock(g_registry_mutex);
  RowStore& rows = Rows();
  const int page = FirstModPageWithRoom();
  rows.emplace_back();
  OptionRow& row = rows.back();
  MakeBooleanRow(row, {nullptr});
  row.label[0] = label;
  row.page = page;
  row.bar_nudge_x = kBooleanBarNudge;
  // Value 0 is ON.
  row.get_index = [get, user] { return get(user) ? 0 : 1; };
  row.set_index = [set, user](u8*, int idx) { set(idx == 0 ? 1 : 0, user); };

  const int index = static_cast<int>(rows.size()) - 1;
  REXLOG_INFO("[options] mod toggle '{}' registered as row {} on page {}", label, index,
              page + 1);
  return index;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataRegisterOptionSlider(
    const char* label, int steps, EternalSonataOptionGetFn get, EternalSonataOptionSetFn set,
    EternalSonataOptionTextFn text, void* user) {
  if (!label || !*label || !get || !set) {
    REXLOG_WARN("[options] mod slider rejected: null argument");
    return -1;
  }
  if (steps < 2 || steps > ETERNALSONATA_MAX_SLIDER_STEPS) {
    REXLOG_WARN("[options] mod slider '{}' rejected: {} steps, allowed 2..{}", label, steps,
                ETERNALSONATA_MAX_SLIDER_STEPS);
    return -1;
  }

  std::lock_guard<std::mutex> lock(g_registry_mutex);
  RowStore& rows = Rows();
  const int page = FirstModPageWithRoom();
  rows.emplace_back();
  OptionRow& row = rows.back();
  row.label[0] = label;
  row.page = page;
  row.slider = true;
  row.slider_steps = steps;
  row.slider_max = steps - 1;
  if (text) {
    row.slider_text = [text, user](int index) {
      char out[ETERNALSONATA_MAX_SLIDER_TEXT + 1] = {};
      text(index, out, static_cast<int>(sizeof(out)), user);
      out[ETERNALSONATA_MAX_SLIDER_TEXT] = 0;
      return std::string(out);
    };
  } else {
    row.slider_text = [](int index) { return std::to_string(index); };
  }
  row.get_index = [get, user] { return get(user); };
  row.set_index = [set, user](u8*, int idx) { set(idx, user); };

  const int index = static_cast<int>(rows.size()) - 1;
  REXLOG_INFO("[options] mod slider '{}' registered as row {} on page {} ({} steps)", label,
              index, page + 1, steps);
  return index;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetOptionRowLabel(
    int row, int language, const char* label) {
  if (!label || language < 0 || language >= kLanguageCount) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(g_registry_mutex);
  RowStore& rows = Rows();
  if (row < 0 || static_cast<size_t>(row) >= rows.size()) {
    return 0;
  }
  rows[static_cast<size_t>(row)].label[language] = label;
  return 1;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetOptionValue(
    int row, int value, int language, const char* text, int bar_width) {
  if (language < 0 || language >= kLanguageCount || bar_width < 0) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(g_registry_mutex);
  RowStore& rows = Rows();
  if (row < 0 || static_cast<size_t>(row) >= rows.size()) {
    return 0;
  }
  OptionRow& def = rows[static_cast<size_t>(row)];
  if (value < 0 || static_cast<size_t>(value) >= def.values.size()) {
    return 0;
  }
  OptionValue& val = def.values[static_cast<size_t>(value)];
  // A null `text` means "leave the wording alone, I am only setting the width",
  // which is the whole point of the two being one call: a value that reads the
  // same in two languages can still need two different bars.
  if (text) {
    val.literal[language] = text;
  }
  val.bar_width[language] = bar_width;
  return 1;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetOptionRowPage(int row,
                                                                  int page) {
  std::lock_guard<std::mutex> lock(g_registry_mutex);
  // A page past the one after the last would never be reached with RB.
  if (page < 0 || page > LastPage() + 1) {
    return 0;
  }
  RowStore& rows = Rows();
  if (row < 0 || static_cast<size_t>(row) >= rows.size()) {
    return 0;
  }
  OptionRow& def = rows[static_cast<size_t>(row)];
  if (def.page == page) {
    return 1;
  }
  // The destination page has its own capacity, and the row is not on it yet,
  // so the check is against the page as it stands.
  if (RowsOnPage(page).size() >= PageMaxRows(page)) {
    REXLOG_WARN("[options] row {} not moved: page {} already holds {} rows", row,
                page, PageMaxRows(page));
    return 0;
  }
  def.page = page;
  // Both pages have to rebuild: the row leaves one list and joins the other,
  // and each list is only rewritten when its own screen is next built - which
  // is exactly what the row-count check in EnsurePageRows notices.
  return 1;
}

// ---------------------------------------------------------------------------
// Second Options page on the main menu
// ---------------------------------------------------------------------------
//
// There is only one Options screen; what differs between the two ways in is a
// single context argument. `sub_82200FE8(ctx, a2)` is the Options screen init
// (state 1 of the menu state machine at sub_821DCC08, dispatched on
// byte_8243F3C0 through the 12-entry table at 0x82082608). Its first two
// stores are:
//
//     dword_8243F358 = ctx;
//     dword_8243F360 = (ctx == 0);
//
// The in-game (pause / status screen) entry passes a non-zero ctx; the main
// menu passes 0. Everything about "one page vs two" falls out of those two
// globals:
//
//   * Page turn trigger. Both Options input handlers - sub_82201620 (state 3,
//     the row handler) at 0x82201D3C and sub_82201FB0 (state 11, the slider
//     handler) at 0x82202040 - end with the identical guard
//         if (!dword_8243F360 && (buttons & 0x200)) { byte_8243F3C0 = 6; ... }
//     0x200 is RB. State 6 is sub_822028C8, which builds screen 20 (the button
//     configuration page) - that *is* page 2. Its own handler, sub_82202CB0
//     (state 7), returns to page 1 on 0x100 (LB). With ctx == 0 the guard is
//     false in both handlers, so RB does nothing and page 2 is unreachable.
//
//   * Page turn prompt. sub_82200FE8 ends with a block gated on
//     `if (!dword_8243F358)` - i.e. the main-menu path only - that tears down
//     the three objects at screen slots 108/112/116 (sub_82179160 with a null
//     action) and fades six more (452/456/460/464/656/660) to alpha 0 via
//     sub_821D3768(reg, obj, 0) - that call's third argument is a colour whose
//     high byte becomes the alpha at object+480. Those nine objects are the
//     on-screen "RB - change page" hint, hidden precisely because the trigger
//     is off.
//
//   * Page 2 labels. sub_822028C8 uses dword_8243F358 again to choose between
//     the real per-command BTX names (ids resolved through the table at
//     dword_8243FC08) and the generic ids 138+. With a stale/empty command
//     table the lookup yields 0 and it falls back to the generic ids anyway,
//     so this branch degrades safely outside gameplay.
//
// So forcing ctx non-zero on the main-menu call opens the trigger, keeps the
// hint visible, and gives page 2 the same presentation it has in-game - no
// display list, asset, or state-machine change needed. Page 2's own screen is
// built fresh from the root+2840 slot table, independent of page 1's objects.
//
// The one piece of stock behaviour that is keyed off ctx == 0 and must be
// preserved is the first-call early out at the top of sub_82200FE8:
//
//     if (!ctx) { bool first = (byte_824409D6 == 0); byte_824409D6 = 1;
//                 if (first) return; }
//
// which delays the main-menu Options build by one frame the very first time it
// is opened. The hook replicates it verbatim before rewriting ctx, so that
// timing is unchanged.
static constexpr bool kUnlockMainMenuOptionsPage2 = true;

// Options screen init. r3 = context (0 from the main menu, non-zero in-game).
constexpr u32 kOptionsFirstBuildFlag = 0x824409D6u;

REX_EXTERN(__imp__sub_82200FE8);

REX_HOOK_RAW(sub_82200FE8) {
  // Latched from the *original* argument, before the rewrite below hides it:
  // this is the only remaining signal for which entry point opened the screen,
  // and MaybeRestartAfterOptions depends on it.
  g_options_from_main_menu = ctx.r3.u32 == 0;
  g_options_last_seen = std::chrono::steady_clock::now();

  if (kUnlockMainMenuOptionsPage2 && ctx.r3.u32 == 0) {
    // Stock one-frame delay on the first main-menu open, reproduced exactly.
    if (REX_LOAD_U8(kOptionsFirstBuildFlag) == 0) {
      REX_STORE_U8(kOptionsFirstBuildFlag, 1);
      return;
    }
    ctx.r3.u32 = 1;
  }
  {
    ShiftStockBars shift;
    __imp__sub_82200FE8(ctx, base);
  }
  AlignMasterVolume(base);
  RefreshMasterVolume(base);
}

// ---------------------------------------------------------------------------
// Options pages for mod rows
// ---------------------------------------------------------------------------
//
// The game has no screen past page 2 to borrow, so every mods page is page 2
// built again (state 6, sub_822028C8) with a flag telling the list hook which
// page to splice in, and with the button rows hidden. Getting there reuses the
// game's own page turn: RB is handed to the stock handler as LB, which runs
// state 10 (pop back to page 1), and the state machine hook then sends it
// straight on to state 6 instead of letting page 1 take input. LB from a mods
// page is the same trip to the page before it.
//
// There are as many mods pages as their rows fill. With no mod rows there are
// none, and RB on page 2 stays inert.
namespace {

constexpr u32 kMenuPressed = 448;  // menu object: buttons pressed this frame
constexpr u32 kMenuCancel = 444;   // -1 unless the screen is being cancelled
constexpr u32 kMenuPageTurnTimer = 428;
constexpr u32 kBtnLB = 0x100u;
constexpr u32 kBtnRB = 0x200u;
constexpr u8 kStateButtonsBuild = 6;   // sub_822028C8
constexpr u8 kStatePageBack = 10;      // pops page 2, lands on state 3 or 11
// sub_822028C8 names page 2's rows after the party (portraits included) when
// this is non-zero, which a mods page must not do.
constexpr u32 kOptionsContext = 0x8243F358u;
// Root fields both page turns write: the transition's direction, and the
// timer page 1's RB starts. Copied from sub_82201620's RB branch.
constexpr u32 kRootTurnDirection = 0x668;
constexpr u32 kTurnDirectionForward = 2;
constexpr u32 kTurnTimerForward = 20;
// The first three objects of the button screen are its row highlights, which
// both sub_822028C8 and sub_82202CB0 place every time they run.
constexpr u32 kButtonBarCount = 3;

// The page state 10 should hand over to, or -1 to leave it on page 1.
int g_page_turn_to = -1;

void ParkButtonBars(u8* base) {
  if (!IsExtraPage(g_buttons_page)) {
    return;
  }
  const u32 screen = Page(g_buttons_page).screen;
  if (!screen) {
    return;
  }
  u32 ids[kButtonBarCount];
  const u32 n = ScreenObjectIds(base, screen, ids, kButtonBarCount);
  for (u32 i = 0; i < n; ++i) {
    PlaceBar(base, ids[i], kBarParkedX, 0, /*move=*/false);
  }
}

}  // namespace

REX_EXTERN(__imp__sub_82202CB0);

REX_HOOK_RAW(sub_82202CB0) {
  const u32 menu = REX_LOAD_U32(kMenuObject);
  const int page = ActivePage(base);
  if (!GuestPtr(menu) || page < kPageButtons) {
    __imp__sub_82202CB0(ctx, base);
    return;
  }
  const u32 pressed = REX_LOAD_U32(menu + kMenuPressed);
  const bool cancelling = REX_LOAD_U32(menu + kMenuCancel) != 0xFFFFFFFFu;

  u32 handed = pressed;
  if (!cancelling && (pressed & kBtnRB) && page < LastPage()) {
    g_page_turn_to = page + 1;
    handed |= kBtnLB;
  } else if (!cancelling && (pressed & kBtnLB) && IsExtraPage(page)) {
    g_page_turn_to = page - 1;
  }
  if (IsExtraPage(page)) {
    // Left/right would reassign the controller of whichever button row sits
    // under the cursor's index, and those rows are hidden here.
    handed &= ~(kLeftMask | kRightMask);
  }
  REX_STORE_U32(menu + kMenuPressed, handed);
  if (IsExtraPage(page)) {
    MaskedDirections masked(base);
    __imp__sub_82202CB0(ctx, base);
  } else {
    __imp__sub_82202CB0(ctx, base);
  }
  REX_STORE_U32(menu + kMenuPressed, pressed);
  ParkButtonBars(base);
  if (REX_LOAD_U8(kMenuState) != kStatePageBack) {
    g_page_turn_to = -1;
  }
}

REX_EXTERN(__imp__sub_822028C8);

REX_HOOK_RAW(sub_822028C8) {
  if (!IsExtraPage(g_build_page)) {
    __imp__sub_822028C8(ctx, base);
    return;
  }
  const u32 context = REX_LOAD_U32(kOptionsContext);
  REX_STORE_U32(kOptionsContext, 0);
  __imp__sub_822028C8(ctx, base);
  REX_STORE_U32(kOptionsContext, context);
  ParkButtonBars(base);
}

REX_EXTERN(__imp__sub_821DCC08);

REX_HOOK_RAW(sub_821DCC08) {
  const u8 before = REX_LOAD_U8(kMenuState);
  const u32 r3 = ctx.r3.u32;
  const u32 r4 = ctx.r4.u32;
  __imp__sub_821DCC08(ctx, base);
  if (before != kStatePageBack || g_page_turn_to < 0) {
    return;
  }
  const int to = g_page_turn_to;
  g_page_turn_to = -1;
  const u8 now = REX_LOAD_U8(kMenuState);
  if (now != kStateOptionRows && now != kStateOptionSlider) {
    return;
  }
  const u32 menu = REX_LOAD_U32(kMenuObject);
  const u32 root = REX_LOAD_U32(kUiRootMenu);
  if (!GuestPtr(menu) || !GuestPtr(root)) {
    return;
  }
  g_build_page = to;
  REX_STORE_U8(kMenuState, kStateButtonsBuild);
  REX_STORE_U32(menu + kMenuPageTurnTimer, kTurnTimerForward);
  REX_STORE_U32(root + kRootTurnDirection, kTurnDirectionForward);
  REXLOG_INFO("[options] page turn to page {}", to + 1);
  // Built in this same tick: a frame drawn between the pop and the build shows
  // the page being left.
  ctx.r3.u32 = r3;
  ctx.r4.u32 = r4;
  __imp__sub_821DCC08(ctx, base);
}
