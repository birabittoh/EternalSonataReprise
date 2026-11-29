// eternalsonata - Companion app integration (ext/recomp-companion).
//
// Feeds a paired phone with progress and screenshots. The id catalogue and the
// rules for computing each value are in docs/companion.md. Nothing leaves the
// machine until the player pairs.
#pragma once

#include <filesystem>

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

}  // namespace eternalsonata
