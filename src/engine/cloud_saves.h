// eternalsonata - The save slots on the companion server (rcomp_save_slot_*).
#pragma once

#include <filesystem>
#include <mutex>

namespace eternalsonata {

// After rcomp_init. Works on a thread of its own: the game never waits for it.
void StartCloudSaves(const std::filesystem::path& user_data_root,
                     const std::filesystem::path& work_dir);
// Before rcomp_shutdown: hands over a save written just before the exit.
void StopCloudSaves();
// The game wrote this slot.
void NotifyCloudSaveWritten(int slot);

// Held while the game's content worker or a cloud install touches the slots.
std::mutex& SaveContentMutex();

}  // namespace eternalsonata
