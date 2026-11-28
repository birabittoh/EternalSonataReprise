// eternalsonata - Mysterious Unison dungeon state.
//
// The dungeon is one room graph shared by every unsNN.e script: 284 nodes,
// each coded floor * 1000 + n and placed in one of the 23 rooms. Rooms are
// reused across floors, so a room has no floor of its own; the scripts keep
// the current node in the script globals below and look it up on every load
// and exit. Code 1 is the Entrance (uns22), code 2 the Relay Station (uns23),
// floor 13 the Final Floor.
#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace eternalsonata::unison {

// Script symbol 500 is 0x8243CB69; the scripts reach these as offsets from it.
constexpr uint32_t kNode = 0x8243CC01u;          // +0x98, u32 node code
constexpr uint32_t kFloor = 0x8243CC05u;         // +0x9C, u32 node / 1000
constexpr uint32_t kDeepestFloor = 0x8243CC09u;  // +0xA0, u32
constexpr uint32_t kEntered = 0x8243CC0Du;       // +0xA4, u8
// Symbols 530..532: gradient colours and the flag that applies them.
constexpr uint32_t kGradientTop = 0x8243C298u;
constexpr uint32_t kGradientBottom = 0x8243C29Cu;
constexpr uint32_t kActive = 0x8243C2A0u;  // u8

constexpr uint32_t kFinalFloor = 13;

// First node of each room in the graph, by room number (uns01 is room 1).
constexpr std::array<uint32_t, 24> kRoomEntryNode = {
    0,    1007, 1010, 1003, 1004, 4002, 2011, 1002, 2016, 1006, 1009, 2006,
    1008, 3012, 2017, 1011, 5017, 1005, 1001, 4016, 3007, 1012, 1,    2,
};

// Top gradient colour by floor, as the scripts pick it (ARGB; black bottom).
constexpr std::array<uint32_t, 10> kPalette = {
    0xFFE6E6E6u, 0xFFDCDC64u, 0xFFB4DC64u, 0xFF78E678u, 0xFF5AF0C8u,
    0xFF8282E6u, 0xFFC86EE6u, 0xFFDC64DCu, 0xFFE678AAu, 0xFFF06E6Eu,
};
constexpr std::array<uint8_t, 14> kFloorPalette = {0, 4, 0, 2, 3, 5, 0, 1, 8, 7, 6, 0, 9, 0};
constexpr uint32_t kBottomColour = 0xFF000000u;

// Room number of a lowercase "unsNN" id, or 0.
inline int Room(const std::string& area_id) {
  if (area_id.size() != 5 || area_id.compare(0, 3, "uns") != 0)
    return 0;
  const int room = (area_id[3] - '0') * 10 + (area_id[4] - '0');
  return room >= 1 && room <= 23 ? room : 0;
}

// The banner the game shows for a node.
inline std::string NodeName(uint32_t node) {
  if (node == 1)
    return "Mysterious Unison: Entrance";
  if (node == 2)
    return "Mysterious Unison: Relay Station";
  const uint32_t floor = node / 1000;
  if (floor == kFinalFloor)
    return "Mysterious Unison: Final Floor";
  return "Mysterious Unison: Basement Level " + std::to_string(floor);
}

}  // namespace eternalsonata::unison
