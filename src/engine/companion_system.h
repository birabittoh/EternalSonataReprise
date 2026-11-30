// eternalsonata - Companion app integration (ext/recomp-companion).
//
// Feeds a paired phone with progress and screenshots. The id catalogue and the
// rules for computing each value are in docs/companion.md. Nothing leaves the
// machine until the player pairs.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace rex {
class Runtime;
namespace ui {
class ImGuiDrawer;
}  // namespace ui
}  // namespace rex

namespace eternalsonata {

// Creates the client and subscribes to the engine events. Call once from
// OnPostSetup, after the other systems are bound. Does nothing when the
// `companion_enabled` cvar is off.
void BindCompanionSystem(rex::Runtime* runtime, rex::ui::ImGuiDrawer* drawer,
                         const std::filesystem::path& user_data_root);

// Flushes the persisted counters and stops the client.
void ShutdownCompanionSystem();

// The guest has restored its globals from a save: restored unlocks and
// milestones are adopted rather than screenshotted. Guest thread.
void NotifyCompanionSaveLoaded();

// Opens or closes the pairing dialog (the F11 bind does the same).
void ToggleCompanionDialog();

// What the in-game Options row shows. Safe from the guest thread.
struct CompanionPairing {
  bool available = false;  // the client is running
  bool paired = false;
  bool failed = false;     // the last request expired or the server was unreachable
  std::string url;         // empty until the server hands out a code
  std::string code;
};
CompanionPairing GetCompanionPairing();
// Asks the server for a code, without waiting. No-op while one is pending or
// once paired.
void BeginCompanionPairing();
void UnpairCompanion();
void OpenCompanionLink(const std::string& url);
// `text` as QR modules, row major, 1 for dark, no quiet zone. Empty on failure.
std::vector<uint8_t> CompanionQrModules(const std::string& text, int* size);

}  // namespace eternalsonata
