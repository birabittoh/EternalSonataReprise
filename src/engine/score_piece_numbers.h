// eternalsonata - Piece numbers on the Score Pieces list.
//
// Each listed piece shows its number (item id - 349) in its top right corner,
// so pieces that look alike can be told apart.
#pragma once

#include <cstdint>

#include "generated/eternalsonata_init.h"

namespace score_piece_numbers {

// From the sub_8220A588 hook, before the menu is built.
void MenuBuilding(std::uint32_t menu);
// From the sub_8220DEC8 hook, after the menu's tick.
void Tick(PPCContext& ctx, std::uint8_t* base);

}  // namespace score_piece_numbers
