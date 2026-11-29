#include "overworld_system.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include <rex/runtime.h>
#include <rex/hook.h>
#include <rex/memory/utils.h>
#include <rex/system/kernel_state.h>
#include <rex/system/mod_plugin.h>
#include <rex/system/mod_registry.h>

#include "area_names.generated.h"
#include "cutscene_system.h"
#include "enemy_system.h"
#include "eternalsonata_hooks_internal.h"
#include "eternalsonata_overworld_api.h"
#include "field_player_model_override.h"
#include "force_load_area.h"
#include "guest_main_thread.h"
#include "room_presence.h"
#include "target.h"
#include "generated/eternalsonata_init.h"

namespace eternalsonata {
namespace {

rex::Runtime* g_runtime = nullptr;
constexpr uint32_t kMapManager = 0x8244B4B0u;
constexpr uint32_t kFieldLeaderOffset = 1520u;
constexpr uint32_t kFieldCameraOffset = 1524u;
constexpr uint32_t kActiveCameraOffset = 2552u;
constexpr uint32_t kSceneManager = 0x824CF500u;
constexpr uint32_t kPositionOffset = 32u;
uint32_t g_position_scratch = 0;
std::mutex g_position_mutex;
EternalSonataFieldPosition g_live_position{};
uint32_t g_live_object = 0;
bool g_live_valid = false;
EternalSonataFieldFacing g_live_facing{};
EternalSonataFieldCamera g_live_camera{};
bool g_live_camera_valid = false;
// Two independent requesters drive the same active camera slot: the field
// API, and the cutscene API whose request only counts while an event runs.
std::atomic<bool> g_camera_control_requested{false};
std::atomic<bool> g_cutscene_camera_control{false};
std::atomic<bool> g_collision_disabled{false};
// Kept across active camera changes on purpose: a cutscene swaps camera
// objects on every shot, and a mod that took the camera wants it to stay put.
EternalSonataFieldCamera g_camera_target{};
bool g_camera_target_valid = false;
uint32_t g_controlled_camera_object = 0;
uint32_t g_controlled_camera_scene = 0;
uint32_t g_controlled_render_camera = 0;
uint32_t g_previous_camera_mode = 0;

// sub_82178A88 sets the scene transform used by field movement and rendering.
REX_IMPORT(__imp__sub_82178A88, g_set_scene_position,
           void(u32, u32, u32, u32, u32, u32));
REX_IMPORT(__imp__sub_8217BF28, g_get_scene_position,
           u32(u32, u32, u32));
REX_IMPORT(__imp__sub_82178BB0, g_set_scene_rotation,
           void(u32, u32, u32, u32, u32, u32));
REX_IMPORT(__imp__sub_8217BFA8, g_get_scene_rotation,
           u32(u32, u32, u32));
REX_IMPORT(__imp__sub_8217BED0, g_get_render_camera,
           u32(u32, u32));
// The node's forward axis, pulled out of its world matrix. sub_82190438, the
// battle side's reaction-cone test, measures facing with this rather than with
// the euler triple sub_8217BFA8 reports.
REX_IMPORT(__imp__sub_8217C368, g_get_scene_forward, u32(u32, u32, u32));

uint32_t PositionScratch() {
  auto* kernel = rex::system::kernel_state();
  if (!kernel || !kernel->memory()) {
    return 0;
  }
  if (!g_position_scratch) {
    g_position_scratch = kernel->memory()->SystemHeapAlloc(16, 0x20);
  }
  return g_position_scratch;
}

uint32_t FieldLeader() {
  auto* kernel = rex::system::kernel_state();
  if (!kernel || !kernel->memory()) {
    return 0;
  }
  auto* memory = kernel->memory();
  const auto* ptr = memory->TranslateVirtual<const uint8_t*>(
      kMapManager + kFieldLeaderOffset);
  return ptr ? rex::memory::load_and_swap<uint32_t>(ptr) : 0;
}

// Field play, or a cutscene: the presence latch that tracks field loads can
// drop through a cutscene while the map, its leader and camera stay live.
bool FieldOrCutsceneActive() {
  return g_runtime && !GetRoomPresence().IsBattleActive() &&
         (GetRoomPresence().IsFieldActive() || IsCutsceneActive());
}

bool CameraControlRequested() {
  if (g_cutscene_camera_control.load() && !IsCutsceneActive()) {
    g_cutscene_camera_control.store(false);
  }
  return g_camera_control_requested.load() || g_cutscene_camera_control.load();
}

uint8_t* FieldLeaderHost(uint32_t* object_out = nullptr) {
  if (!FieldOrCutsceneActive()) {
    return nullptr;
  }
  const uint32_t object = FieldLeader();
  if (!object || object == 0xFFFFFFFFu) {
    return nullptr;
  }
  auto* host = rex::system::kernel_state()->memory()->TranslateVirtual<uint8_t*>(object);
  if (!host || rex::memory::load_and_swap<uint16_t>(host + 8) != 1) {
    return nullptr;
  }
  if (object_out) {
    *object_out = object;
  }
  return host;
}

uint8_t* FieldCameraHost(uint32_t* object_out = nullptr) {
  if (!FieldOrCutsceneActive()) {
    return nullptr;
  }
  auto* kernel = rex::system::kernel_state();
  if (!kernel || !kernel->memory()) {
    return nullptr;
  }
  auto* memory = kernel->memory();
  const auto* active = memory->TranslateVirtual<const uint8_t*>(
      kMapManager + kActiveCameraOffset);
  uint32_t object = active ? rex::memory::load_and_swap<uint32_t>(active) : 0;
  if (!object || object == 0xFFFFFFFFu) {
    const auto* field = memory->TranslateVirtual<const uint8_t*>(
        kMapManager + kFieldCameraOffset);
    object = field ? rex::memory::load_and_swap<uint32_t>(field) : 0;
  }
  if (!object || object == 0xFFFFFFFFu) {
    return nullptr;
  }
  auto* host = memory->TranslateVirtual<uint8_t*>(object);
  // A cutscene points the active slot at its own camera node, which is not
  // a type 4 field camera but drives the view through the same scene handle.
  if (!host || (host[20] != 4 && !IsCutsceneActive())) {
    return nullptr;
  }
  if (object_out) {
    *object_out = object;
  }
  return host;
}

EternalSonataFieldPosition ReadVector(const uint8_t* host) {
  return {rex::memory::load_and_swap<float>(host),
          rex::memory::load_and_swap<float>(host + 4),
          rex::memory::load_and_swap<float>(host + 8)};
}

void WriteVector(uint8_t* host, EternalSonataFieldPosition vector) {
  rex::memory::store_and_swap<float>(host, vector.x);
  rex::memory::store_and_swap<float>(host + 4, vector.y);
  rex::memory::store_and_swap<float>(host + 8, vector.z);
}

void RestoreCameraMode() {
  if (!g_controlled_render_camera) {
    return;
  }
  const uint32_t render_camera = g_get_render_camera(
      kSceneManager, g_controlled_camera_scene);
  if (render_camera == g_controlled_render_camera) {
    auto* mode = rex::system::kernel_state()->memory()->TranslateVirtual<uint8_t*>(
        render_camera + 992);
    rex::memory::store_and_swap<uint32_t>(mode, g_previous_camera_mode);
  }
  g_controlled_camera_object = 0;
  g_controlled_camera_scene = 0;
  g_controlled_render_camera = 0;
}

void UpdateCameraControl() {
  uint32_t object = 0;
  auto* host = FieldCameraHost(&object);
  if (!host || !CameraControlRequested()) {
    RestoreCameraMode();
    std::lock_guard<std::mutex> lock(g_position_mutex);
    g_camera_target_valid = false;
    if (!FieldOrCutsceneActive()) {
      g_camera_control_requested.store(false);
    }
    return;
  }
  const uint32_t scene = rex::memory::load_and_swap<uint32_t>(host + 4);
  if (!scene || scene == 0xFFFFFFFFu) {
    RestoreCameraMode();
    return;
  }
  if (g_controlled_camera_object != object ||
      g_controlled_camera_scene != scene) {
    RestoreCameraMode();
    const uint32_t render_camera = g_get_render_camera(kSceneManager, scene);
    if (!render_camera) {
      return;
    }
    g_controlled_camera_object = object;
    g_controlled_camera_scene = scene;
    g_controlled_render_camera = render_camera;
    auto* mode = rex::system::kernel_state()->memory()->TranslateVirtual<uint8_t*>(
        render_camera + 992);
    g_previous_camera_mode = rex::memory::load_and_swap<uint32_t>(mode);
  }
  auto* mode = rex::system::kernel_state()->memory()->TranslateVirtual<uint8_t*>(
      g_controlled_render_camera + 992);
  // Follow mode replaces the requested position when the view is built.
  rex::memory::store_and_swap<uint32_t>(mode, 0);
}

void RefreshFieldCamera() {
  UpdateCameraControl();
  auto* host = FieldCameraHost();
  const uint32_t scratch = host ? PositionScratch() : 0;
  const uint32_t scene = host ? rex::memory::load_and_swap<uint32_t>(host + 4) : 0;
  if (!scratch || !scene || scene == 0xFFFFFFFFu) {
    std::lock_guard<std::mutex> lock(g_position_mutex);
    g_live_camera_valid = false;
    return;
  }
  auto* vec = rex::system::kernel_state()->memory()->TranslateVirtual<uint8_t*>(scratch);
  g_get_scene_position(scratch, kSceneManager, scene);
  EternalSonataFieldCamera camera{};
  camera.position = ReadVector(vec);
  g_get_scene_rotation(scratch, kSceneManager, scene);
  camera.rotation = ReadVector(vec);
  std::lock_guard<std::mutex> lock(g_position_mutex);
  g_live_camera = camera;
  g_live_camera_valid = true;
  if (CameraControlRequested() && !g_camera_target_valid) {
    g_camera_target = camera;
    g_camera_target_valid = true;
  }
}

// Field objects (docs/script-vm-notes.md §9): a list at dword_82440590,
// sorted by id, of 368 byte records from sub_820FD578, which caps them at 255.
constexpr uint32_t kObjectList = 0x82440590u;
constexpr uint32_t kMaxObjects = 255u;
constexpr uint32_t kObjectScene = 4u;     // scene node handle
constexpr uint32_t kObjectId = 8u;        // u16 script id
constexpr uint32_t kObjectFlags = 12u;    // low nibble: kind passed to native 1062
constexpr uint32_t kObjectModel = 16u;    // NOBJ / NMDL the object was built from
constexpr uint32_t kObjectState = 296u;
constexpr uint32_t kKindCharacter = 2u;   // lib.e export 20049
constexpr uint32_t kKindEnemy = 4u;       // lib.e export 20050
constexpr uint32_t kFlagShown = 0x1000u;  // native 1028 sets and clears it
constexpr uint32_t kStateHidden = 0x200000u;
// The map object; a new one means a new area and new model addresses.
constexpr uint32_t kMapObject = 0x8244BAA8u;
constexpr int kMaxFieldEnemies = 64;

EternalSonataFieldActor g_live_enemies[kMaxFieldEnemies]{};
int g_live_enemy_count = 0;

constexpr int kMaxFieldNpcs = 64;
EternalSonataFieldActor g_live_npcs[kMaxFieldNpcs]{};
int g_live_npc_count = 0;

struct EnemyTypeCacheEntry {
  uint32_t model;
  int32_t type;
};
EnemyTypeCacheEntry g_enemy_type_cache[kMaxFieldEnemies]{};
int g_enemy_type_cache_size = 0;
uint32_t g_enemy_type_cache_map = 0;

uint32_t LoadGuestU32(uint32_t address) {
  const auto* ptr = rex::system::kernel_state()->memory()->TranslateVirtual<const uint8_t*>(
      address);
  return ptr ? rex::memory::load_and_swap<uint32_t>(ptr) : 0;
}

uint16_t LoadGuestU16(uint32_t address) {
  const auto* ptr = rex::system::kernel_state()->memory()->TranslateVirtual<const uint8_t*>(
      address);
  return ptr ? rex::memory::load_and_swap<uint16_t>(ptr) : 0;
}

// The 16 byte name of the model an object was built from, as sub_820EA880
// accepts it: an NMDL, or an NOBJ holding one behind optional NPAD padding.
bool ModelName(uint32_t model, char (&name)[16]) {
  for (int step = 0; step < 4 && model; ++step) {
    const uint32_t tag = LoadGuestU32(model);
    if (tag == 0x4E4F424Au) {         // NOBJ
      model += 8;
    } else if (tag == 0x4E504144u) {  // NPAD
      const uint32_t size = LoadGuestU32(model + 4);
      if (!size) {
        return false;
      }
      model += size;
    } else if (tag == 0x4E4D444Cu) {  // NMDL
      const auto* text = rex::system::kernel_state()->memory()->TranslateVirtual<const char*>(
          model + 16);
      if (!text) {
        return false;
      }
      std::memcpy(name, text, sizeof(name));
      return name[0] != 0;
    } else {
      return false;
    }
  }
  return false;
}

// A field enemy wears the model of the battle enemy it stands for, so the
// first enemy record slot with that model names its type.
int32_t EnemyTypeOfModel(uint32_t model) {
  char name[16];
  if (!ModelName(model, name)) {
    return -1;
  }
  uint32_t count = 0;
  const uint32_t table = EnemyRecordTable(&count);
  auto* memory = rex::system::kernel_state()->memory();
  for (uint32_t record = 0; record < count && record < 512; ++record) {
    const uint32_t base = table + 80u * record;
    for (uint32_t slot = 0; slot < 6; ++slot) {
      const uint32_t text = LoadGuestU32(base + 4 + 4 * slot);
      const int32_t type = static_cast<int16_t>(LoadGuestU16(base + 28 + 2 * slot));
      const auto* other = text ? memory->TranslateVirtual<const char*>(text) : nullptr;
      if (type > 0 && other && std::strncmp(other, name, sizeof(name)) == 0) {
        return type;
      }
    }
  }
  return -1;
}

int32_t CachedEnemyType(uint32_t model) {
  const uint32_t map = LoadGuestU32(kMapObject);
  if (map != g_enemy_type_cache_map) {
    g_enemy_type_cache_map = map;
    g_enemy_type_cache_size = 0;
  }
  for (int i = 0; i < g_enemy_type_cache_size; ++i) {
    if (g_enemy_type_cache[i].model == model) {
      return g_enemy_type_cache[i].type;
    }
  }
  const int32_t type = EnemyTypeOfModel(model);
  if (g_enemy_type_cache_size < kMaxFieldEnemies) {
    g_enemy_type_cache[g_enemy_type_cache_size++] = {model, type};
  }
  return type;
}

// Character slot -> cached model handle (see field_player_model_override.cpp).
// A kind 2 object built from one of these models is a party member.
constexpr uint32_t kPartyModelSlots[10] = {
    0x82420AFCu, 0x82420B00u, 0x82420B04u, 0x82420B08u, 0x82420B0Cu,
    0x82420B10u, 0x82420B14u, 0x82420B18u, 0x82420B20u, 0x82420B1Cu,
};

bool IsPartyModel(uint32_t model) {
  if (!model) {
    return false;
  }
  char name[16];
  const bool named = ModelName(model, name);
  for (const uint32_t slot : kPartyModelSlots) {
    const uint32_t party = LoadGuestU32(slot);
    if (!party) {
      continue;
    }
    char party_name[16];
    if (party == model ||
        (named && ModelName(party, party_name) &&
         std::strncmp(name, party_name, sizeof(name)) == 0)) {
      return true;
    }
  }
  return false;
}

// Field enemies and NPCs the field draws this frame. sub_820EDC38 draws an
// object when its shown flag is set and its hidden state bit is clear; a
// defeated enemy is deleted from the list by lib.e export 20072 through native
// 1063. Kind 1 is the leader, so characters here exclude it; party members
// that a script places as kind 2 are told apart by their model.
void RefreshFieldActors(bool field) {
  EternalSonataFieldActor enemies[kMaxFieldEnemies];
  EternalSonataFieldActor npcs[kMaxFieldNpcs];
  int enemy_count = 0;
  int npc_count = 0;
  const uint32_t scratch = field ? PositionScratch() : 0;
  if (scratch) {
    const auto* vec = rex::system::kernel_state()->memory()->TranslateVirtual<const uint8_t*>(
        scratch);
    const uint32_t leader = FieldLeader();
    uint32_t node = LoadGuestU32(kObjectList);
    for (uint32_t i = 0; node && i < kMaxObjects; ++i, node = LoadGuestU32(node)) {
      const uint32_t flags = LoadGuestU32(node + kObjectFlags);
      const uint32_t scene = LoadGuestU32(node + kObjectScene);
      const uint32_t kind = flags & 0xFu;
      const bool enemy = kind == kKindEnemy && enemy_count < kMaxFieldEnemies;
      const bool npc = kind == kKindCharacter && npc_count < kMaxFieldNpcs && node != leader;
      if ((!enemy && !npc) || !(flags & kFlagShown) ||
          (LoadGuestU32(node + kObjectState) & kStateHidden) || !scene ||
          scene == 0xFFFFFFFFu) {
        continue;
      }
      const uint32_t model = LoadGuestU32(node + kObjectModel);
      if (npc && IsPartyModel(model)) {
        continue;
      }
      EternalSonataFieldActor& actor = enemy ? enemies[enemy_count] : npcs[npc_count];
      g_get_scene_position(scratch, kSceneManager, scene);
      const auto position = ReadVector(vec);
      g_get_scene_forward(scratch, kSceneManager, scene);
      const auto forward = ReadVector(vec);
      actor.x = position.x;
      actor.y = position.y;
      actor.z = position.z;
      actor.yaw = std::atan2(forward.x, forward.z);
      actor.object_id = LoadGuestU16(node + kObjectId);
      actor.enemy_type = enemy ? CachedEnemyType(model) : -1;
      ++(enemy ? enemy_count : npc_count);
    }
  }
  std::lock_guard<std::mutex> lock(g_position_mutex);
  std::copy(enemies, enemies + enemy_count, g_live_enemies);
  g_live_enemy_count = enemy_count;
  std::copy(npcs, npcs + npc_count, g_live_npcs);
  g_live_npc_count = npc_count;
}

void RefreshFieldPosition() {
  uint32_t object = 0;
  auto* host = FieldLeaderHost(&object);
  const uint32_t scratch = host ? PositionScratch() : 0;
  const uint32_t scene = host ? rex::memory::load_and_swap<uint32_t>(host + 4) : 0;
  if (!scratch || !scene || scene == 0xFFFFFFFFu) {
    std::lock_guard<std::mutex> lock(g_position_mutex);
    g_live_valid = false;
  } else {
    g_get_scene_position(scratch, kSceneManager, scene);
    const auto* vec = rex::system::kernel_state()->memory()->TranslateVirtual<const uint8_t*>(
        scratch);
    EternalSonataFieldPosition position{};
    position.x = rex::memory::load_and_swap<float>(vec);
    position.y = rex::memory::load_and_swap<float>(vec + 4);
    position.z = rex::memory::load_and_swap<float>(vec + 8);
    EternalSonataFieldFacing facing{};
    g_get_scene_rotation(scratch, kSceneManager, scene);
    facing.rotation = ReadVector(vec);
    g_get_scene_forward(scratch, kSceneManager, scene);
    facing.forward = ReadVector(vec);
    facing.yaw = std::atan2(facing.forward.x, facing.forward.z);
    std::lock_guard<std::mutex> lock(g_position_mutex);
    g_live_position = position;
    g_live_facing = facing;
    g_live_object = object;
    g_live_valid = true;
  }
  RefreshFieldActors(scratch && scene && scene != 0xFFFFFFFFu);
  RefreshFieldCamera();
  PostToGuestMainThread([] { RefreshFieldPosition(); });
}

void ApplyFieldPosition(EternalSonataFieldPosition position, std::string area_id) {
  if (GetRoomPresence().CurrentArea().id != area_id) {
    return;
  }
  uint32_t object = 0;
  auto* host = FieldLeaderHost(&object);
  if (!host) {
    return;
  }
  const uint32_t scene = rex::memory::load_and_swap<uint32_t>(host + 4);
  if (!scene || scene == 0xFFFFFFFFu) {
    return;
  }
  const uint32_t scratch = PositionScratch();
  if (!scratch) {
    return;
  }
  auto* vec = rex::system::kernel_state()->memory()->TranslateVirtual<uint8_t*>(scratch);
  rex::memory::store_and_swap<float>(vec, position.x);
  rex::memory::store_and_swap<float>(vec + 4, position.y);
  rex::memory::store_and_swap<float>(vec + 8, position.z);
  g_set_scene_position(kSceneManager, scene, scratch, 0, 0,
                       0xFFFFFFFFu);
  std::lock_guard<std::mutex> lock(g_position_mutex);
  g_live_position = position;
  g_live_object = object;
  g_live_valid = true;
}

void ApplyFieldFacing(EternalSonataFieldPosition rotation, std::string area_id) {
  if (GetRoomPresence().CurrentArea().id != area_id) {
    return;
  }
  uint32_t object = 0;
  auto* host = FieldLeaderHost(&object);
  if (!host) {
    return;
  }
  const uint32_t scene = rex::memory::load_and_swap<uint32_t>(host + 4);
  const uint32_t scratch = PositionScratch();
  if (!scratch || !scene || scene == 0xFFFFFFFFu) {
    return;
  }
  auto* vec = rex::system::kernel_state()->memory()->TranslateVirtual<uint8_t*>(scratch);
  WriteVector(vec, rotation);
  g_set_scene_rotation(kSceneManager, scene, scratch, 0, 0, 0xFFFFFFFFu);
  std::lock_guard<std::mutex> lock(g_position_mutex);
  g_live_facing.rotation = rotation;
}

void ApplyFieldCamera(EternalSonataFieldCamera camera, std::string area_id) {
  if (!CameraControlRequested() ||
      GetRoomPresence().CurrentArea().id != area_id) {
    return;
  }
  UpdateCameraControl();
  auto* host = FieldCameraHost();
  if (!host) {
    return;
  }
  const uint32_t scene = rex::memory::load_and_swap<uint32_t>(host + 4);
  const uint32_t scratch = PositionScratch();
  if (!scratch || !scene || scene == 0xFFFFFFFFu) {
    return;
  }
  auto* vec = rex::system::kernel_state()->memory()->TranslateVirtual<uint8_t*>(scratch);
  WriteVector(vec, camera.position);
  g_set_scene_position(kSceneManager, scene, scratch, 0, 0, 0xFFFFFFFFu);
  WriteVector(vec, camera.rotation);
  g_set_scene_rotation(kSceneManager, scene, scratch, 0, 0, 0xFFFFFFFFu);
  std::lock_guard<std::mutex> lock(g_position_mutex);
  g_live_camera = camera;
  g_live_camera_valid = true;
  g_camera_target = camera;
  g_camera_target_valid = true;
}

bool PrepareCameraUpdate(uint32_t object) {
  if (!CameraControlRequested()) {
    return false;
  }
  uint32_t active_object = 0;
  auto* host = FieldCameraHost(&active_object);
  if (!host || active_object != object) {
    return false;
  }
  EternalSonataFieldCamera target{};
  {
    std::lock_guard<std::mutex> lock(g_position_mutex);
    if (!g_camera_target_valid) {
      return false;
    }
    target = g_camera_target;
  }
  const uint32_t scene = rex::memory::load_and_swap<uint32_t>(host + 4);
  const uint32_t scratch = PositionScratch();
  if (!scratch || !scene || scene == 0xFFFFFFFFu) {
    return false;
  }
  auto* vec = rex::system::kernel_state()->memory()->TranslateVirtual<uint8_t*>(scratch);
  WriteVector(vec, target.position);
  g_set_scene_position(kSceneManager, scene, scratch, 0, 0, 0xFFFFFFFFu);
  WriteVector(vec, target.rotation);
  g_set_scene_rotation(kSceneManager, scene, scratch, 0, 0, 0xFFFFFFFFu);
  return true;
}

void CopyText(char* destination, size_t capacity, const std::string& source) {
  if (!capacity) {
    return;
  }
  const size_t count = std::min(capacity - 1, source.size());
  std::memcpy(destination, source.data(), count);
  destination[count] = 0;
}

EternalSonataOverworldEvent MakeEvent(int action) {
  EternalSonataOverworldEvent event{};
  event.action = action;
  const auto area = GetRoomPresence().CurrentArea();
  CopyText(event.area_id, sizeof(event.area_id), area.id);
  CopyText(event.area_name, sizeof(event.area_name), area.name);
  return event;
}

void Publish(const char* name, const EternalSonataOverworldEvent& event,
             uint64_t value) {
  if (!g_runtime || !g_runtime->mod_registry()) {
    return;
  }
  rex::system::ModRegistry::EventPayload payload;
  payload.u64 = value;
  payload.f64 = static_cast<double>(value);
  payload.bytes = std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(&event), sizeof(event));
  g_runtime->mod_registry()->Publish(name, payload);
}

}  // namespace

void BindOverworldSystem(rex::Runtime* runtime) {
  g_runtime = runtime;
  PostToGuestMainThread([] { RefreshFieldPosition(); });
}

void NotifyOverworldAreaEntered(const char* area_id) {
  EternalSonataOverworldEvent event = MakeEvent(
      ETERNALSONATA_OVERWORLD_ACTION_ENTER_AREA);
  const auto area = GetRoomPresence().DescribeArea(area_id ? area_id : "");
  CopyText(event.area_id, sizeof(event.area_id), area.id);
  CopyText(event.area_name, sizeof(event.area_name), area.name);
  Publish(ETERNALSONATA_OVERWORLD_EVENT_AREA_ENTERED, event, 0);
}

void NotifyOverworldFieldAction(uint32_t object, int32_t animation) {
  if (animation < 16 || animation > 35 ||
      !GetRoomPresence().IsFieldLeader(object)) {
    return;
  }
  EternalSonataOverworldEvent event = MakeEvent(
      ETERNALSONATA_OVERWORLD_ACTION_FIELD_ANIMATION);
  event.character = FieldPlayerModelOverride::PartyLeaderCharacter();
  event.animation_id = animation;
  auto* memory = rex::system::kernel_state()->memory();
  const auto* host = memory->TranslateVirtual<const uint8_t*>(object);
  if (host) {
    event.field_object_id = rex::memory::load_and_swap<uint32_t>(host + 4);
    event.position_x = rex::memory::load_and_swap<float>(host + 32);
    event.position_y = rex::memory::load_and_swap<float>(host + 36);
    event.position_z = rex::memory::load_and_swap<float>(host + 40);
  }
  Publish(ETERNALSONATA_OVERWORLD_EVENT_ACTION, event,
          static_cast<uint64_t>(animation));
}

// A conversation line is just a SetText on the text manager window the field
// script owns, so `window` is published to tell concurrent windows apart. That
// box is reused, so object prompts arrive here too.
void NotifyOverworldDialogue(uint32_t window, const char* text) {
  if (!text || !GetRoomPresence().IsFieldActive() ||
      GetRoomPresence().IsBattleActive()) {
    return;
  }
  EternalSonataOverworldEvent event = MakeEvent(
      ETERNALSONATA_OVERWORLD_ACTION_START_DIALOGUE);
  event.character = FieldPlayerModelOverride::PartyLeaderCharacter();
  CopyText(event.dialogue, sizeof(event.dialogue), text);
  Publish(ETERNALSONATA_OVERWORLD_EVENT_DIALOGUE_STARTED, event, window);
}

void NotifyOverworldBattleStarted(uint32_t encounter, uint32_t music,
                                  uint32_t rule, uint32_t target) {
  EternalSonataOverworldEvent event = MakeEvent(
      ETERNALSONATA_OVERWORLD_ACTION_START_BATTLE);
  event.character = FieldPlayerModelOverride::PartyLeaderCharacter();
  event.encounter_id = static_cast<int32_t>(encounter);
  event.battle_music_id = static_cast<int32_t>(music);
  event.battle_rule_id = static_cast<int32_t>(rule);
  event.battle_target_id = static_cast<int32_t>(target);
  Publish(ETERNALSONATA_OVERWORLD_EVENT_BATTLE_STARTED, event, encounter);
}

int ReadActiveCamera(EternalSonataFieldCamera* out) {
  if (!out) {
    return ETERNALSONATA_OVERWORLD_ERR_INVALID_ARGUMENT;
  }
  if (GetRoomPresence().IsBattleActive()) {
    return ETERNALSONATA_OVERWORLD_ERR_IN_BATTLE;
  }
  if (!FieldCameraHost()) {
    return ETERNALSONATA_OVERWORLD_ERR_UNAVAILABLE;
  }
  // The sample may be one frame behind a shot change; that beats a spurious
  // failure the caller would read as control having ended.
  std::lock_guard<std::mutex> lock(g_position_mutex);
  if (!g_live_camera_valid) {
    return ETERNALSONATA_OVERWORLD_ERR_UNAVAILABLE;
  }
  *out = g_live_camera;
  return ETERNALSONATA_OVERWORLD_OK;
}

int RequestActiveCameraControl(std::atomic<bool>& requester, int enabled) {
  if (enabled != 0 && enabled != 1) {
    return ETERNALSONATA_OVERWORLD_ERR_INVALID_ARGUMENT;
  }
  if (enabled && GetRoomPresence().IsBattleActive()) {
    return ETERNALSONATA_OVERWORLD_ERR_IN_BATTLE;
  }
  if (enabled && !FieldCameraHost()) {
    return ETERNALSONATA_OVERWORLD_ERR_UNAVAILABLE;
  }
  requester.store(enabled != 0);
  PostToGuestMainThread([] { UpdateCameraControl(); });
  return ETERNALSONATA_OVERWORLD_QUEUED;
}

int QueueActiveCamera(const EternalSonataFieldCamera* camera) {
  if (!camera || !std::isfinite(camera->position.x) ||
      !std::isfinite(camera->position.y) || !std::isfinite(camera->position.z) ||
      !std::isfinite(camera->rotation.x) || !std::isfinite(camera->rotation.y) ||
      !std::isfinite(camera->rotation.z)) {
    return ETERNALSONATA_OVERWORLD_ERR_INVALID_ARGUMENT;
  }
  if (GetRoomPresence().IsBattleActive()) {
    return ETERNALSONATA_OVERWORLD_ERR_IN_BATTLE;
  }
  if (!CameraControlRequested() || !FieldCameraHost()) {
    return ETERNALSONATA_OVERWORLD_ERR_UNAVAILABLE;
  }
  const auto copy = *camera;
  const auto area_id = GetRoomPresence().CurrentArea().id;
  PostToGuestMainThread([copy, area_id] { ApplyFieldCamera(copy, area_id); });
  return ETERNALSONATA_OVERWORLD_QUEUED;
}

int RequestCutsceneCameraControl(int enabled) {
  if (enabled && !IsCutsceneActive()) {
    return ETERNALSONATA_OVERWORLD_ERR_UNAVAILABLE;
  }
  return RequestActiveCameraControl(g_cutscene_camera_control, enabled);
}

bool IsCutsceneCameraControlled() {
  return g_cutscene_camera_control.load() && IsCutsceneActive();
}

}  // namespace eternalsonata

// Public C ABI (see eternalsonata_overworld_api.h). AreaNameTable() is an
// unordered_map; sort once for a stable, readable enumeration order. The
// target is latched before the runtime starts, so caching it is safe.
namespace {

const std::vector<std::pair<std::string, std::string>>& SortedAreas() {
  static const std::vector<std::pair<std::string, std::string>> sorted = [] {
    std::vector<std::pair<std::string, std::string>> v;
    for (const auto& [id, name] : eternalsonata::AreaNameTable()) {
      v.emplace_back(id, name);
    }
    if (eternalsonata::IsPs3Target()) {
      for (const auto& [id, name] : eternalsonata::Ps3AreaNameTable()) {
        v.emplace_back(id, name);
      }
    }
    std::sort(v.begin(), v.end());
    return v;
  }();
  return sorted;
}

}  // namespace

using namespace eternalsonata;

REX_EXTERN(__imp__sub_820EF020);

REX_HOOK_RAW(sub_820EF020) {
  const uint32_t object = ctx.r3.u32;
  if (!PrepareCameraUpdate(object)) {
    __imp__sub_820EF020(ctx, base);
    return;
  }
  const uint32_t flags = REX_LOAD_U32(object + 12);
  const uint32_t timer = REX_LOAD_U32(object + 300);
  const uint32_t state = REX_LOAD_U32(object + 304);
  REX_STORE_U32(object + 12, flags & ~0x200000u);
  REX_STORE_U32(object + 300, 0);
  REX_STORE_U32(object + 304, 0);
  __imp__sub_820EF020(ctx, base);
  REX_STORE_U32(object + 304, state);
  REX_STORE_U32(object + 300, timer);
  REX_STORE_U32(object + 12, flags);
}

REX_EXTERN(__imp__sub_820EDC38);

// sub_820EDC38 is the field's draw step: it recomputes world transforms and
// renders. A cutscene camera is moved by scripts and camera motions during
// the update step, none of which pass through sub_820EF020, so the target is
// written again here, after all of them and before the view is built.
REX_HOOK_RAW(sub_820EDC38) {
  uint32_t object = 0;
  if (FieldCameraHost(&object)) {
    PrepareCameraUpdate(object);
  }
  __imp__sub_820EDC38(ctx, base);
}

REX_EXTERN(__imp__sub_820E91D0);

// sub_820E91D0 is script native 1039: object.pos += vector. Map scripts use
// it for scripted pushes such as the ice slopes in bel01, as a task that loops
// "native1039(leader, &vec); sleep 1" with a constant vector, so the push is
// per frame while the player's own walk step is per 300/fps tick. At 60 fps
// the slope pushes twice as hard and walking against it crawls. Scale the
// vector to 30 fps when the call is followed by a one-frame sleep (bytes
// 86 01 01 7e: pop8, acc=1, sleep), which is what marks a per-frame loop.
// dword_824405FC is the VM context being run; ctx+0x20 is its ip, already
// past this call's operand. In unlocked mode the byte encodes an integer
// step (300 / byte; step 1 is byte 255), corrected to the measured delta.
constexpr uint32_t kRunningScriptVm = 0x824405FCu;
constexpr uint32_t kStockFieldFps = 30u;

REX_HOOK_RAW(sub_820E91D0) {
  const uint32_t args = ctx.r3.u32;
  const uint32_t fps = REX_LOAD_U8(0x82465F90);
  const uint32_t vm = REX_LOAD_U32(kRunningScriptVm);
  const uint32_t ip = vm ? REX_LOAD_U32(vm + 0x20) : 0;
  const uint32_t scratch = PositionScratch();
  if (fps == kStockFieldFps || fps == 0 || !ip || !scratch ||
      REX_LOAD_U32(ip) != 0x8601017Eu) {
    __imp__sub_820E91D0(ctx, base);
    return;
  }
  const uint32_t vec = REX_LOAD_U32(args + 4);
  const float scale = static_cast<float>(
      kStockFieldFps * (300 / fps) / 300.0 * eternalsonata_hooks::FrameDeltaScale());
  for (uint32_t off = 0; off < 12; off += 4) {
    const float v = std::bit_cast<float>(REX_LOAD_U32(vec + off)) * scale;
    REX_STORE_U32(scratch + off, std::bit_cast<uint32_t>(v));
  }
  REX_STORE_U32(args + 4, scratch);
  __imp__sub_820E91D0(ctx, base);
  REX_STORE_U32(args + 4, vec);
}

REX_EXTERN(__imp__sub_8217DE48);

// sub_8217DE48 resolves a requested position against a scene object's collider:
// r5 is the request, r6 receives the result, and a non-zero return says it had
// to be clipped or clamped. Handing the request straight back is the whole of
// "no collisions", and it keeps the walk mesh query untouched, which the game
// also uses to place and light characters.
REX_HOOK_RAW(sub_8217DE48) {
  if (!g_collision_disabled.load(std::memory_order_relaxed) ||
      GetRoomPresence().IsBattleActive()) {
    __imp__sub_8217DE48(ctx, base);
    return;
  }
  const uint32_t requested = ctx.r5.u32;
  const uint32_t resolved = ctx.r6.u32;
  for (uint32_t offset = 0; offset < 12; offset += 4) {
    REX_STORE_U32(resolved + offset, REX_LOAD_U32(requested + offset));
  }
  ctx.r3.u64 = 0;
}

extern "C" REX_MOD_PLUGIN_EXPORT uint32_t EternalSonataOverworldAbiVersion(void) {
  return ETERNALSONATA_OVERWORLD_ABI_VERSION;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetFieldPosition(
    EternalSonataFieldPosition* out) {
  if (!out) {
    return ETERNALSONATA_OVERWORLD_ERR_INVALID_ARGUMENT;
  }
  if (GetRoomPresence().IsBattleActive()) {
    return ETERNALSONATA_OVERWORLD_ERR_IN_BATTLE;
  }
  uint32_t object = 0;
  auto* host = FieldLeaderHost(&object);
  if (!host) {
    return ETERNALSONATA_OVERWORLD_ERR_UNAVAILABLE;
  }
  std::lock_guard<std::mutex> lock(g_position_mutex);
  if (!g_live_valid || g_live_object != object) {
    return ETERNALSONATA_OVERWORLD_ERR_UNAVAILABLE;
  }
  *out = g_live_position;
  return ETERNALSONATA_OVERWORLD_OK;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetFieldPosition(
    const EternalSonataFieldPosition* position) {
  if (!position || !std::isfinite(position->x) || !std::isfinite(position->y) ||
      !std::isfinite(position->z)) {
    return ETERNALSONATA_OVERWORLD_ERR_INVALID_ARGUMENT;
  }
  if (GetRoomPresence().IsBattleActive()) {
    return ETERNALSONATA_OVERWORLD_ERR_IN_BATTLE;
  }
  if (!FieldLeaderHost()) {
    return ETERNALSONATA_OVERWORLD_ERR_UNAVAILABLE;
  }
  const auto copy = *position;
  const auto area_id = GetRoomPresence().CurrentArea().id;
  PostToGuestMainThread([copy, area_id] { ApplyFieldPosition(copy, area_id); });
  return ETERNALSONATA_OVERWORLD_QUEUED;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetFieldFacing(
    EternalSonataFieldFacing* out) {
  if (!out) {
    return ETERNALSONATA_OVERWORLD_ERR_INVALID_ARGUMENT;
  }
  if (GetRoomPresence().IsBattleActive()) {
    return ETERNALSONATA_OVERWORLD_ERR_IN_BATTLE;
  }
  uint32_t object = 0;
  auto* host = FieldLeaderHost(&object);
  if (!host) {
    return ETERNALSONATA_OVERWORLD_ERR_UNAVAILABLE;
  }
  std::lock_guard<std::mutex> lock(g_position_mutex);
  if (!g_live_valid || g_live_object != object) {
    return ETERNALSONATA_OVERWORLD_ERR_UNAVAILABLE;
  }
  *out = g_live_facing;
  return ETERNALSONATA_OVERWORLD_OK;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetFieldEnemies(
    EternalSonataFieldActor* out, int max) {
  if (max < 0 || (max > 0 && !out)) {
    return ETERNALSONATA_OVERWORLD_ERR_INVALID_ARGUMENT;
  }
  if (GetRoomPresence().IsBattleActive()) {
    return ETERNALSONATA_OVERWORLD_ERR_IN_BATTLE;
  }
  uint32_t object = 0;
  if (!FieldLeaderHost(&object)) {
    return ETERNALSONATA_OVERWORLD_ERR_UNAVAILABLE;
  }
  std::lock_guard<std::mutex> lock(g_position_mutex);
  if (!g_live_valid || g_live_object != object) {
    return ETERNALSONATA_OVERWORLD_ERR_UNAVAILABLE;
  }
  const int count = std::min(max, g_live_enemy_count);
  std::copy(g_live_enemies, g_live_enemies + count, out);
  return count;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetFieldNpcs(
    EternalSonataFieldActor* out, int max) {
  if (max < 0 || (max > 0 && !out)) {
    return ETERNALSONATA_OVERWORLD_ERR_INVALID_ARGUMENT;
  }
  if (GetRoomPresence().IsBattleActive()) {
    return ETERNALSONATA_OVERWORLD_ERR_IN_BATTLE;
  }
  uint32_t object = 0;
  if (!FieldLeaderHost(&object)) {
    return ETERNALSONATA_OVERWORLD_ERR_UNAVAILABLE;
  }
  std::lock_guard<std::mutex> lock(g_position_mutex);
  if (!g_live_valid || g_live_object != object) {
    return ETERNALSONATA_OVERWORLD_ERR_UNAVAILABLE;
  }
  const int count = std::min(max, g_live_npc_count);
  std::copy(g_live_npcs, g_live_npcs + count, out);
  return count;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetFieldFacing(
    const EternalSonataFieldPosition* rotation) {
  if (!rotation || !std::isfinite(rotation->x) || !std::isfinite(rotation->y) ||
      !std::isfinite(rotation->z)) {
    return ETERNALSONATA_OVERWORLD_ERR_INVALID_ARGUMENT;
  }
  if (GetRoomPresence().IsBattleActive()) {
    return ETERNALSONATA_OVERWORLD_ERR_IN_BATTLE;
  }
  if (!FieldLeaderHost()) {
    return ETERNALSONATA_OVERWORLD_ERR_UNAVAILABLE;
  }
  const auto copy = *rotation;
  const auto area_id = GetRoomPresence().CurrentArea().id;
  PostToGuestMainThread([copy, area_id] { ApplyFieldFacing(copy, area_id); });
  return ETERNALSONATA_OVERWORLD_QUEUED;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetFieldCollisionEnabled(int enabled) {
  if (enabled != 0 && enabled != 1) {
    return ETERNALSONATA_OVERWORLD_ERR_INVALID_ARGUMENT;
  }
  if (GetRoomPresence().IsBattleActive()) {
    return ETERNALSONATA_OVERWORLD_ERR_IN_BATTLE;
  }
  g_collision_disabled.store(enabled == 0);
  return ETERNALSONATA_OVERWORLD_OK;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataIsFieldCollisionEnabled(void) {
  return g_collision_disabled.load() ? 0 : 1;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetFieldCamera(
    EternalSonataFieldCamera* out) {
  return ReadActiveCamera(out);
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetFieldCameraControl(int enabled) {
  return RequestActiveCameraControl(g_camera_control_requested, enabled);
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetFieldCamera(
    const EternalSonataFieldCamera* camera) {
  return QueueActiveCamera(camera);
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataIsAreaLoadingAvailable(void) {
  return !GetRoomPresence().IsBattleActive() ? 1 : 0;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataForceLoadArea(const char* area_id) {
  if (!area_id || area_id[0] == '\0') {
    return ETERNALSONATA_OVERWORLD_ERR_INVALID_ARGUMENT;
  }
  if (GetRoomPresence().IsBattleActive()) {
    return ETERNALSONATA_OVERWORLD_ERR_IN_BATTLE;
  }
  GetForceLoadArea().Request(area_id);
  return ETERNALSONATA_OVERWORLD_QUEUED;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetAreaCount(void) {
  return static_cast<int>(SortedAreas().size());
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetAreaInfo(int index, char* id_out, int id_len,
                                                             char* name_out, int name_len) {
  const auto& areas = SortedAreas();
  if (index < 0 || index >= static_cast<int>(areas.size())) {
    return ETERNALSONATA_OVERWORLD_ERR_INVALID_ARGUMENT;
  }
  if (id_out && id_len > 0) {
    const std::string& id = areas[index].first;
    const size_t n = std::min(static_cast<size_t>(id_len - 1), id.size());
    std::memcpy(id_out, id.data(), n);
    id_out[n] = '\0';
  }
  if (name_out && name_len > 0) {
    const std::string& name = areas[index].second;
    const size_t n = std::min(static_cast<size_t>(name_len - 1), name.size());
    std::memcpy(name_out, name.data(), n);
    name_out[n] = '\0';
  }
  return ETERNALSONATA_OVERWORLD_OK;
}
