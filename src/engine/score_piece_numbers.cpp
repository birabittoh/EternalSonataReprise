// eternalsonata - Piece numbers on the Score Pieces list (score_piece_numbers.h).
//
// The list keeps at most four rows alive in the slots at menu +692:
// sub_8220CBF8 makes one as it scrolls in, sub_8220A508 frees it. Each slot
// gets a text of its own, made in the menu's screen the way the menu makes
// its own texts, and hung under the row's node, so scrolls and slides carry
// it. The rows' clip only crops sprite quads, so a number is blanked while it
// does not fit inside the clip window.

#include "score_piece_numbers.h"

#include <algorithm>
#include <array>
#include <bit>
#include <string>

#include <rex/hook.h>
#include <rex/memory/utils.h>
#include <rex/system/kernel_state.h>

REX_EXTERN(sub_821EFCF0);
REX_EXTERN(sub_821D3E48);
REX_EXTERN(sub_821D3890);
REX_EXTERN(sub_821D4598);
REX_EXTERN(sub_821D4270);
REX_EXTERN(sub_821783E0);
REX_EXTERN(sub_82178438);
REX_EXTERN(sub_8217BF28);
REX_EXTERN(sub_821F6580);

namespace score_piece_numbers {
namespace {

constexpr std::uint32_t kNone = 0xFFFFFFFFu;
constexpr std::uint32_t kUiRootAddr = 0x824400E4u;
constexpr std::uint32_t kMenuAddr = 0x82440130u;  // the menu sub_8220DEC8 runs
constexpr std::uint32_t kObjects = 0x824CF500u;
constexpr std::uint32_t kTextManager = 0x82555690u;

// Row slots: four list rows, then the piece view's, which is left alone.
constexpr std::uint32_t kMenuSlots = 0x2B4u;
constexpr int kListSlots = 4;
// A slot: its node at +0, the row's screen object at +16, which keeps the
// sprite's width at +140, its x scale at +76 and the clip flag at +148.
constexpr std::uint32_t kSlotObject = 16u;
constexpr std::uint32_t kObjectWidth = 140u;
constexpr std::uint32_t kObjectScaleX = 76u;
constexpr std::uint32_t kObjectClipOn = 148u;
// The rows' clip, top and bottom (sub_8220CBF8).
constexpr float kClipTop = 335.0f;
constexpr float kClipBottom = 665.0f;
// The list panel's width, for a row whose width does not read sensibly.
constexpr float kRowWidth = 1150.0f;

// The text: box and size, its place from the row's top right corner, and its
// slot in the row node's child list, above the row sprite's 20.
constexpr std::uint32_t kTextW = 120;
constexpr std::uint32_t kTextH = 44;
constexpr std::uint32_t kTextSize = 36;
constexpr float kMarginX = 16.0f;
constexpr float kMarginY = 8.0f;
constexpr std::uint32_t kTextPriority = 24;

// Draw order follows each object's own priority (sub_82178950), not the child
// list. A screen at depth d draws images at 10d+bias+15 and texts at +16, so
// a stock text sits under the rows' fixed 20 and the Mark's 22. +24 tops the
// whole screen yet stays under the next depth's images at +25.
constexpr std::uint32_t kRootDepth = 2833u;
constexpr std::uint32_t kRootBias = 2834u;
constexpr int kDrawAboveScreen = 24;
constexpr int kDrawAboveRows = 24;

struct Number {
  std::uint32_t text = kNone;
  std::uint32_t slot = 0;  // the slot it hangs under, 0 for none
  std::uint32_t node = kNone;
  std::string label;
  bool shown = false;
};

std::uint32_t g_menu = 0;
bool g_made = false;
std::array<Number, kListSlots> g_numbers{};
std::uint32_t g_scratch = 0;  // 16 bytes of vector, then the string

std::uint32_t Scratch() {
  if (!g_scratch) {
    if (auto* mem = rex::system::kernel_memory())
      g_scratch = mem->SystemHeapAlloc(64, 0x20);
  }
  return g_scratch;
}

std::uint32_t Window(PPCContext& ctx, std::uint8_t* base, std::uint32_t handle) {
  PPCContext call = ctx;
  call.r3.u64 = REX_LOAD_U32(kUiRootAddr);
  call.r4.u64 = handle;
  sub_821F6580(call, base);
  return call.r3.u32;
}

std::uint32_t GuestString(std::uint8_t* base, const std::string& text) {
  const std::uint32_t at = Scratch() + 16;
  const std::size_t length = std::min<std::size_t>(text.size(), 15);
  for (std::size_t i = 0; i < length; ++i)
    REX_STORE_U8(at + static_cast<std::uint32_t>(i), static_cast<std::uint8_t>(text[i]));
  REX_STORE_U8(at + static_cast<std::uint32_t>(length), 0);
  return at;
}

// The call sub_8220A588 makes for its empty list text, with our box and size.
std::uint32_t MakeText(PPCContext& ctx, std::uint8_t* base) {
  PPCContext call = ctx;
  call.r1.u64 = ctx.r1.u32 - 0x100u;
  const std::uint32_t sp = call.r1.u32;
  REX_STORE_U32(sp, ctx.r1.u32);
  for (std::uint32_t at = sp + 0x50; at < sp + 0x70; at += 4)
    REX_STORE_U32(at, 0);
  REX_STORE_U32(sp + 0x54, kTextSize);
  REX_STORE_U32(sp + 0x5C, kNone);
  REX_STORE_U8(sp + 0x67, 5);
  REX_STORE_U8(sp + 0x6F, 0);
  call.r3.u64 = REX_LOAD_U32(kUiRootAddr);
  call.r4.u64 = GuestString(base, "");
  call.r5.u64 = 0;
  call.r6.u64 = 0;
  call.r7.u64 = kTextW;
  call.r8.u64 = kTextH;
  call.r9.u64 = 0;
  call.r10.u64 = 0;
  sub_821EFCF0(call, base);
  const std::uint32_t handle = call.r3.u32;
  if (handle == kNone)
    return kNone;
  if (const std::uint32_t window = Window(ctx, base, handle)) {
    call = ctx;
    call.r3.u64 = kTextManager;
    call.r4.u64 = window;
    call.r5.u64 = 1;
    sub_821D3E48(call, base);
    const std::uint32_t root = REX_LOAD_U32(kUiRootAddr);
    const int depth = REX_LOAD_U8(root + kRootDepth);
    const int bias = static_cast<std::int8_t>(REX_LOAD_U8(root + kRootBias));
    call = ctx;
    call.r3.u64 = kTextManager;
    call.r4.u64 = window;
    call.r5.s64 = std::max(kDrawAboveRows, 10 * depth + bias + kDrawAboveScreen);
    sub_821D4270(call, base);
  }
  return handle;
}

void SetText(PPCContext& ctx, std::uint8_t* base, std::uint32_t handle, const std::string& text) {
  const std::uint32_t window = Window(ctx, base, handle);
  if (!window)
    return;
  PPCContext call = ctx;
  call.r3.u64 = kTextManager;
  call.r4.u64 = window;
  call.r5.u64 = GuestString(base, text);
  call.r6.s64 = -1;
  sub_821D3890(call, base);
}

float TextWidth(PPCContext& ctx, std::uint8_t* base, std::uint32_t handle) {
  const std::uint32_t window = Window(ctx, base, handle);
  if (!window)
    return 0.0f;
  PPCContext call = ctx;
  call.r3.u64 = kTextManager;
  call.r4.u64 = window;
  call.r5.u64 = 1;
  call.r6.u64 = 1;
  sub_821D4598(call, base);
  return static_cast<float>(call.r3.s32);
}

float NodeY(PPCContext& ctx, std::uint8_t* base, std::uint32_t node) {
  PPCContext call = ctx;
  call.r3.u64 = Scratch();
  call.r4.u64 = kObjects;
  call.r5.u64 = node;
  sub_8217BF28(call, base);
  return std::bit_cast<float>(REX_LOAD_U32(Scratch() + 4));
}

float LoadFloat(std::uint8_t* base, std::uint32_t address) {
  return std::bit_cast<float>(REX_LOAD_U32(address));
}

void Show(PPCContext& ctx, std::uint8_t* base, Number& number, bool shown) {
  if (number.shown == shown)
    return;
  SetText(ctx, base, number.text, shown ? number.label : "");
  number.shown = shown;
}

void Update(PPCContext& ctx, std::uint8_t* base, Number& number) {
  const std::uint32_t object = number.slot + kSlotObject;
  bool shown = true;
  if (REX_LOAD_U8(object + kObjectClipOn)) {
    const float top = NodeY(ctx, base, number.node) + kMarginY;
    shown = top >= kClipTop && top + static_cast<float>(kTextH) <= kClipBottom;
  }
  Show(ctx, base, number, shown);
}

void Attach(PPCContext& ctx, std::uint8_t* base, Number& number, std::uint32_t slot,
            std::uint32_t piece) {
  const std::uint32_t object = slot + kSlotObject;
  number.label = std::to_string(piece);
  SetText(ctx, base, number.text, number.label);
  number.shown = true;
  float row = LoadFloat(base, object + kObjectWidth) * LoadFloat(base, object + kObjectScaleX);
  if (!(row >= 200.0f && row <= kRowWidth))
    row = kRowWidth;
  const float x = row - kMarginX - TextWidth(ctx, base, number.text);
  REX_STORE_U32(Scratch(), std::bit_cast<std::uint32_t>(x));
  REX_STORE_U32(Scratch() + 4, std::bit_cast<std::uint32_t>(kMarginY));
  number.node = REX_LOAD_U32(slot);
  PPCContext call = ctx;
  call.r3.u64 = kObjects;
  call.r4.u64 = number.node;
  call.r5.u64 = number.text;
  call.r6.u64 = kTextPriority;
  call.r7.u64 = Scratch();
  sub_821783E0(call, base);
  number.slot = slot;
  Update(ctx, base, number);
}

// Detached before the row's node goes, and blanked, as it falls back to the
// top level at its offset.
void Detach(PPCContext& ctx, std::uint8_t* base, Number& number) {
  PPCContext call = ctx;
  call.r3.u64 = kObjects;
  call.r4.u64 = number.node;
  call.r5.u64 = number.text;
  sub_82178438(call, base);
  number.shown = true;
  Show(ctx, base, number, false);
  number.slot = 0;
  number.node = kNone;
}

}  // namespace

void MenuBuilding(std::uint32_t menu) {
  g_menu = menu;
  g_made = false;
  g_numbers = {};
}

void Tick(PPCContext& ctx, std::uint8_t* base) {
  if (!g_menu || REX_LOAD_U32(kMenuAddr) != g_menu)
    return;
  for (Number& number : g_numbers) {
    if (number.slot)
      Update(ctx, base, number);
  }
}

}  // namespace score_piece_numbers

using namespace score_piece_numbers;

REX_EXTERN(__imp__sub_8220CBF8);
REX_EXTERN(__imp__sub_8220A508);

// sub_8220CBF8(menu, piece - 1, piece view) makes a row in the first free
// slot. The texts are all made with the first row, while the menu's screen is
// the one being built.
REX_HOOK_RAW(sub_8220CBF8) {
  const std::uint32_t menu = ctx.r3.u32;
  const std::uint32_t piece = ctx.r4.u32 + 1;
  const bool view = ctx.r5.u32 != 0;
  std::array<std::uint32_t, kListSlots> before{};
  for (int i = 0; i < kListSlots; ++i)
    before[i] = REX_LOAD_U32(menu + kMenuSlots + 4u * i);
  __imp__sub_8220CBF8(ctx, base);
  if (view || menu != g_menu || !Scratch())
    return;
  if (!g_made) {
    g_made = true;
    for (Number& number : g_numbers)
      number.text = MakeText(ctx, base);
  }
  for (int i = 0; i < kListSlots; ++i) {
    const std::uint32_t slot = REX_LOAD_U32(menu + kMenuSlots + 4u * i);
    if (before[i] || !slot || REX_LOAD_U32(slot) == kNone || g_numbers[i].text == kNone)
      continue;
    if (g_numbers[i].slot)
      Detach(ctx, base, g_numbers[i]);
    Attach(ctx, base, g_numbers[i], slot, piece);
    break;
  }
}

// sub_8220A508(slot, 1) frees a row slot and its node.
REX_HOOK_RAW(sub_8220A508) {
  const std::uint32_t slot = ctx.r3.u32;
  for (Number& number : g_numbers) {
    if (slot && number.slot == slot)
      Detach(ctx, base, number);
  }
  __imp__sub_8220A508(ctx, base);
}
