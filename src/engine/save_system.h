// eternalsonata - Save state: observing the game's save flow, for mods.
//
// The public C ABI mods call is eternalsonata_save_api.h; this header is the
// small internal surface the rest of the exe needs.
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>

namespace rex {
class Runtime;
}  // namespace rex

namespace eternalsonata {

// Binds the save system to the runtime. Call once the runtime is live
// (OnPostSetup). Until then every API entry point answers "unavailable" and
// no save event is published (the events need the runtime's mod registry).
void BindSaveSystem(rex::Runtime* runtime);

// The savecontentNN directory of a slot, or empty when the profile's save
// root cannot be found.
std::filesystem::path SaveContainerDirectory(int slot);

// Writes `save.location_name` into the slot's reprise.txt record when the
// current away-from-point save has a custom location label.
void SaveLocationRecord(std::map<std::string, std::string>& record);

// Guest string address for a host-reserved custom save location id (240..249)
// when `block` is the save_locations BTX table (0x822F43F8), or 0 otherwise.
uint32_t CustomSaveLocationTextFor(uint32_t block, uint32_t sid);

}  // namespace eternalsonata
