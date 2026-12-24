// eternalsonata - Companion app integration.
//
// Computes the milestones and stats of the companion pack (see
// docs/companion.md) from the engine APIs and hands them to the rcomp client.
// Everything runs on the guest frame tick or in a mod registry event handler;
// the client's own worker thread only ever sees the values already copied into
// it, never guest memory.

#include "companion_system.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cmath>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <type_traits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/mod_registry.h>
#include <rex/system/mod_state.h>
#include <rcomp/rcomp.h>
#include <rcomp/rexglue.h>
#include <SDL3/SDL_misc.h>

#include "area_names.generated.h"
#include "cloud_saves.h"
#include "companion_seed.h"
#include "eternalsonata_achievement_api.h"
#include "eternalsonata_battle_api.h"
#include "eternalsonata_cutscene_api.h"
#include "eternalsonata_equipment_api.h"
#include "eternalsonata_flag_api.h"
#include "eternalsonata_item_api.h"
#include "eternalsonata_music_api.h"
#include "eternalsonata_overworld_api.h"
#include "eternalsonata_party_api.h"
#include "eternalsonata_photo_api.h"
#include "eternalsonata_piano_music_api.h"
#include "eternalsonata_save_api.h"
#include "native_renderer.h"
#include "room_presence.h"
#include "target.h"
#include "ui_text.h"

#ifndef ETERNALSONATA_VERSION
#define ETERNALSONATA_VERSION ""
#endif

REXCVAR_DEFINE_BOOL(companion_enabled, true, "Companion",
                    "Mirror progress and screenshots to a paired phone (nothing is sent until paired)");
REXCVAR_DEFINE_STRING(companion_server_url, "https://es.birabittoh.duckdns.org", "Companion",
                      "Companion server URL");
REXCVAR_DEFINE_BOOL(companion_cloud_saves, true, "Companion",
                    "Keep the save slots on the companion server, shared by the paired devices");

// The engine's own entry points, declared from the API headers' function types
// so the signatures cannot drift.
#define ES_API(name) extern "C" std::remove_pointer_t<name##Fn> name
ES_API(EternalSonataGetScenarioCounter);
ES_API(EternalSonataGetEncoreCount);
ES_API(EternalSonataGetSaveLocation);
ES_API(EternalSonataGetSaveSlotEncoreState);
ES_API(EternalSonataIsCharacterInParty);
ES_API(EternalSonataGetCharacterStats);
ES_API(EternalSonataGetPartyLevel);
ES_API(EternalSonataGetScorePieceCount);
ES_API(EternalSonataIsScorePieceUnlocked);
ES_API(EternalSonataGetPianoMusicCount);
ES_API(EternalSonataGetPianoMusic);
ES_API(EternalSonataGetMusicTracks);
ES_API(EternalSonataGetPhotoCount);
ES_API(EternalSonataGetPhotos);
ES_API(EternalSonataGetPhotoImage);
ES_API(EternalSonataGetOwnedItemCount);
ES_API(EternalSonataGetGold);
ES_API(EternalSonataGetAchievements);
ES_API(EternalSonataIsAchievementUnlocked);
ES_API(EternalSonataGetBattleState);
ES_API(EternalSonataIsCutsceneActive);
ES_API(EternalSonataIsPartyAvailable);
ES_API(EternalSonataGetPlayTime);
ES_API(EternalSonataGetFieldPosition);
ES_API(EternalSonataGetFieldFacing);
ES_API(EternalSonataGetFlag);
ES_API(EternalSonataCopyFlags);
ES_API(EternalSonataAreFlagsAvailable);
ES_API(EternalSonataIsItemSystemAvailable);
ES_API(EternalSonataGetOwnedItems);
ES_API(EternalSonataIsEquipmentSystemAvailable);
ES_API(EternalSonataGetEquippedItem);
ES_API(EternalSonataGetEquipmentName);
ES_API(EternalSonataGetMagicInfo);
ES_API(EternalSonataGetMagicName);
ES_API(EternalSonataHasLearnedMagic);
ES_API(EternalSonataGetBattlePartyUnit);
ES_API(EternalSonataHoldWrapUpScreens);

ES_API(EternalSonataGetFieldEnemies);
ES_API(EternalSonataGetFieldNpcs);

namespace eternalsonata {
namespace {

using Clock = std::chrono::steady_clock;

rcomp::rexglue::Strings LocalizedStrings();

constexpr const char* kCharIds[] = {"allegretto", "polka",   "beat",     "frederic", "viola",
                                    "salsa",      "jazz",    "falsetto", "claves",   "march",
                                    "crescendo",  "serenade"};
constexpr int kNativeCharCount = 10;
constexpr int kCharMax = 12;
// Crescendo and Serenade exist only on PS3 data; the 360 never reports them.
int CharCount() { return IsPs3Target() ? 12 : kNativeCharCount; }
constexpr const char* kChapterTitles[] = {"Raindrops", "Revolution", "Fantaisie-Impromptu",
                                          "Grande Valse Brillante", "Nocturne", "Tristesse",
                                          "Heroic", "Heaven's Mirror"};
// Flag ids the piano pieces are keyed by, never their index.
constexpr struct {
  int flag;
  const char* id;
} kPiano[] = {{80, "piano_raindrops"},
              {81, "piano_revolution"},
              {82, "piano_fantaisie_impromptu"},
              {83, "piano_grande_valse_brillante"},
              {84, "piano_nocturne"},
              {85, "piano_tristesse"},
              {86, "piano_heroic"}};
constexpr struct {
  int tab;
  const char* id;
  int total;
} kMusicTabs[] = {{0, "music_event", 22}, {1, "music_field", 31}, {2, "music_battle", 9}};

constexpr int kFsmDefeat = ETERNALSONATA_BATTLE_FSM_DEFEAT;
constexpr int kFsmEscaped = ETERNALSONATA_BATTLE_FSM_ESCAPED;
constexpr int kFsmEnding = ETERNALSONATA_BATTLE_FSM_ENDING;
// The results and level-up screens, up to the HP write-back.
constexpr int kFsmWrapUpLast = 22;

// A save restore settles over a moment (achievements included), so anything
// that turns up inside this window is adopted without a screenshot.
constexpr auto kLoadWindow = std::chrono::seconds(4);

// Stats the integration counts itself; seeded from the server on a new install.
const std::vector<std::string> kCounted = {
    "areas_visited", "cutscenes_watched", "saves_made",       "battles_started", "battles_won",
    "battles_lost",  "battles_fled",      "enemies_defeated", "party_knockouts", "criticals",
    "parries",       "harmony_chains",    "counterattacks",   "items_used",      "photos_taken",
    "photos_developed"};

int64_t NowUnix() { return static_cast<int64_t>(std::time(nullptr)); }

// Persisted state -------------------------------------------------------------

using companion::Json;
using companion::JsonParser;

std::string Escape(const std::string& in) {
  std::string out;
  for (char c : in) {
    if (c == '"' || c == '\\') out += '\\';
    out += c == '\n' ? ' ' : c;
  }
  return out;
}

struct State {
  std::mutex mu;
  rex::Runtime* runtime = nullptr;
  std::unique_ptr<rcomp::rexglue::Companion> companion;
  int strings_language = -1;
  std::filesystem::path counters_path;

  // Persisted. latched: milestone id -> first seen (unix). counters: counted
  // stats. maxes: the highest progress ever seen for a counter milestone.
  std::map<std::string, int64_t> latched;
  std::map<std::string, int64_t> counters;
  std::map<std::string, int64_t> maxes;
  std::map<std::string, int64_t> area_time;  // "<first|encore>/<slug>" -> seconds
  std::map<std::string, int64_t> photo_times;  // album key -> unix capture time, 0 unknown
  // Equipment ids ever held and session reward flags ever set -> first seen (unix).
  std::map<std::string, int64_t> gear_seen;
  std::map<std::string, int64_t> rewards_seen;
  std::set<std::string> areas;
  bool dirty = false;
  Clock::time_point last_save{};

  // Session only.
  std::map<int, int> levels;
  std::string area;
  std::string last_label;
  std::string last_location_area;
  std::string last_location_id;
  std::string area_id;  // lowercase cfdata id of the current field area
  float last_location_x = 0;
  float last_location_z = 0;
  float last_location_yaw = 0;
  bool last_location_has_yaw = false;
  bool last_location_placed = false;

  struct ActorSnap {
    int32_t id;
    bool npc;
    float x, z, yaw;
    bool has_yaw;
  };
  std::vector<ActorSnap> last_actors;
  bool actors_sent = false;
  bool battle_active = false;
  bool outcome_seen = false;
  bool was_available = false;
  bool game_clear_check = true;
  Clock::time_point load_until{};
  Clock::time_point next_poll{};
  Clock::time_point next_location{};
  int last_chapter = -1;
  int last_encore = 0;
  int playing = -1;
  int64_t last_play_time = -1;
  Clock::time_point play_time_moved{};
  bool album_adopted = false;
  std::map<std::string, Clock::time_point> photo_seen;
  std::string party_json = "{\"members\":[]}";

  // Area time: the slug of the current area and the fraction of a second owed.
  std::string area_slug;
  double area_acc = 0;
  Clock::time_point last_tick{};
  int cur_encore = 0;

  // Server seeding. Counted stats are held back until the server state has
  // been merged, so a fresh install cannot overwrite the server with zeros.
  bool seed_pending = true;
  bool fetch_requested = false;
  Clock::time_point next_fetch{};
  int last_ignored[3] = {0, 0, 0};

  // Goals ("<kind>:<id>") reached since the last auto shot; one shot is taken for the batch.
  std::vector<std::string> shot_pending;
  // Milestone ids of the server's catalogue; empty until one is held, which allows every goal.
  std::set<std::string> catalogue_milestones;
  bool catalogue_read = false;
  Clock::time_point shot_since{};
  Clock::time_point shot_latest{};
  Clock::time_point shot_next_try{};
  // A won battle's results and level-up screens: goals wait for their screen.
  bool wrap_up = false;
  bool results_shot = false;
  int levelup_slot = -1;
  // Castable magic per character, read once from the game's table.
  std::vector<int> magic_of[kCharMax + 1];
  bool magic_read = false;
};

State* g = nullptr;
std::atomic<bool> g_poll_now{false};
std::atomic<bool> g_save_loaded{false};
// Fetch results from the client's worker thread: -1 none yet, 0 failed, 1 ok.
std::atomic<int> g_fetch_state{-1};
std::atomic<int> g_fetch_catalogue{-1};

bool InLoadWindow() { return Clock::now() < g->load_until; }

void Save(bool force) {
  if (g->counters_path.empty() || (!g->dirty && !force)) return;
  const auto now = Clock::now();
  if (!force && now - g->last_save < std::chrono::seconds(10)) return;
  g->last_save = now;
  g->dirty = false;
  std::ostringstream o;
  auto dump = [&o](const char* name, const std::map<std::string, int64_t>& m) {
    o << '"' << name << "\":{";
    bool first = true;
    for (const auto& [k, v] : m) {
      o << (first ? "" : ",") << '"' << Escape(k) << "\":" << v;
      first = false;
    }
    o << '}';
  };
  o << "{\"version\":1,";
  dump("latched", g->latched);
  o << ',';
  dump("counters", g->counters);
  o << ',';
  dump("maxes", g->maxes);
  o << ',';
  dump("area_time", g->area_time);
  o << ',';
  dump("photo_times", g->photo_times);
  o << ',';
  dump("gear_seen", g->gear_seen);
  o << ',';
  dump("rewards_seen", g->rewards_seen);
  o << ",\"areas\":[";
  bool first = true;
  for (const auto& a : g->areas) {
    o << (first ? "" : ",") << '"' << Escape(a) << '"';
    first = false;
  }
  o << "]}\n";
  std::error_code ec;
  std::filesystem::create_directories(g->counters_path.parent_path(), ec);
  const auto tmp = std::filesystem::path(g->counters_path).concat(".tmp");
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) return;
    f << o.str();
  }
  std::filesystem::rename(tmp, g->counters_path, ec);
}

// Milestones the catalogue dropped; the server warns on unknown ids.
void DropRetired() {
  for (const char* id : {"photo_first", "photo_developed", "photo_album_full"}) {
    g->latched.erase(id);
    g->maxes.erase(id);
  }
}

void Load() {
  std::ifstream f(g->counters_path, std::ios::binary);
  if (!f) return;
  std::stringstream buf;
  buf << f.rdbuf();
  const std::string text = buf.str();
  Json root;
  JsonParser p{text};
  if (!p.Value(root) || root.kind != Json::kObj) return;
  auto read = [&root](const char* name, std::map<std::string, int64_t>& out) {
    auto it = root.obj.find(name);
    if (it == root.obj.end() || it->second.kind != Json::kObj) return;
    for (const auto& [k, v] : it->second.obj)
      if (v.kind == Json::kNum) out[k] = v.num;
  };
  read("latched", g->latched);
  read("counters", g->counters);
  read("maxes", g->maxes);
  read("area_time", g->area_time);
  read("photo_times", g->photo_times);
  read("gear_seen", g->gear_seen);
  read("rewards_seen", g->rewards_seen);
  DropRetired();
  auto it = root.obj.find("areas");
  if (it != root.obj.end() && it->second.kind == Json::kArr)
    for (const auto& a : it->second.arr)
      if (a.kind == Json::kStr) g->areas.insert(a.str);
}

// Reporting ----------------------------------------------------------------------

// Shots are only for goals reached while actually playing: saves loading and the
// title screen replay old progress and must stay silent. `key` is "<kind>:<id>",
// the form the server links events by. g->mu held.
void NoteGoal(const std::string& key) {
  if (g->playing != 1 || InLoadWindow()) return;
  // The server drops milestones its pack does not list, so their shot would belong to nothing.
  if (!g->catalogue_milestones.empty() && key.rfind("milestone:", 0) == 0 &&
      !g->catalogue_milestones.count(key.substr(10)))
    return;
  for (const auto& p : g->shot_pending)
    if (p == key) return;
  if (g->shot_pending.empty()) g->shot_since = Clock::now();
  g->shot_pending.push_back(key);
  g->shot_latest = Clock::now();
}

std::string GoalTitle(const std::string& key) {
  const size_t colon = key.find(':');
  const std::string kind = key.substr(0, colon);
  const std::string id = colon == std::string::npos ? key : key.substr(colon + 1);
  if (kind == "equipment") {
    const char* name = EternalSonataGetEquipmentName(std::atoi(id.c_str()));
    return name && name[0] ? name : "New equipment";
  }
  if (kind == "reward") return "Session reward";
  if (id == "encore_1") return "Encore begins";
  if (id == "game_clear") return "The Curtain Falls";
  if (id == "piano_all") return "All piano pieces unlocked";
  if (id.rfind("magic_", 0) == 0) return EternalSonataGetMagicName(std::atoi(id.c_str() + 6));
  std::string s = id;
  for (char& c : s)
    if (c == '_') c = ' ';
  return s;
}

// Every goal of the batch, so the server attaches the one shot to each of their events.
std::string GoalTrigger() {
  constexpr size_t kMax = 255;
  std::string out;
  for (const auto& key : g->shot_pending) {
    if (!out.empty() && out.size() + 1 + key.size() > kMax) break;
    if (!out.empty()) out += '|';
    out += key;
  }
  return out;
}

// Waits a second after the latest goal, so the screen shows it, and coalesces goals into one shot.
// During a won battle's wrap-up the batch waits for its screen instead (`now_ok`), however long the
// player takes. A stale batch is dropped. g->mu held.
void FlushGoalShot(bool now_ok = false) {
  if (g->shot_pending.empty()) return;
  const auto now = Clock::now();
  if (g->playing != 1 || InLoadWindow() || (!g->wrap_up && now - g->shot_since > std::chrono::seconds(45))) {
    REXLOG_INFO("[companion] dropped {} pending goals (playing {}, loading {})", g->shot_pending.size(), g->playing,
                InLoadWindow());
    g->shot_pending.clear();
    return;
  }
  if (g->wrap_up ? !now_ok : now - g->shot_latest < std::chrono::seconds(1)) return;
  if (now < g->shot_next_try) return;
  std::string caption = GoalTitle(g->shot_pending[0]);
  const size_t n = g->shot_pending.size();
  if (n == 2) caption += " and " + GoalTitle(g->shot_pending[1]);
  else if (n > 2) caption += ", " + GoalTitle(g->shot_pending[1]) + " and " + std::to_string(n - 2) + " more";
  const std::string trigger = GoalTrigger();
  const int rc = rcomp_request_screenshot(RCOMP_SHOT_AUTO, trigger.c_str(), caption.c_str());
  REXLOG_INFO("[companion] shot {} \"{}\"{}: {}", trigger, caption, g->wrap_up ? " (battle wrap-up)" : "", rc);
  if (rc == RCOMP_OK) {
    // The capture lands a few frames later; a fast A press must not move the screen on first.
    if (g->wrap_up) EternalSonataHoldWrapUpScreens(300);
    g->shot_pending.clear();
  } else if (rc == RCOMP_ERR_RATE || rc == RCOMP_ERR_LIMIT) {
    g->shot_next_try = now + std::chrono::seconds(2);
  } else {
    g->shot_pending.clear();  // unpaired or invalid: nothing to wait for
  }
}

// Sticky: once done it is never sent as false again. Returns true on the first
// time. g->mu held.
bool Latch(const std::string& id, int progress = 0) {
  auto [it, added] = g->latched.emplace(id, NowUnix());
  if (added) {
    g->dirty = true;
    NoteGoal("milestone:" + id);
  }
  rcomp_set_milestone(id.c_str(), 1, progress);
  return added;
}

// A counter milestone: progress is the highest value ever seen. Only completing it is shot. g->mu held.
bool Counter(const std::string& id, int64_t value, int64_t total) {
  int64_t& best = g->maxes[id];
  if (value > best) {
    best = value;
    g->dirty = true;
  }
  const bool done = best >= total || g->latched.count(id);
  if (done) return Latch(id, static_cast<int>(std::min(best, total)));
  rcomp_set_milestone(id.c_str(), 0, static_cast<int>(best));
  return false;
}

// One goal per castable magic, "magic_<id>", done once its character has learned it. Only
// characters who have joined count: the others sit at their starting level. g->mu held.
void LatchMagic(int c) {
  if (!g->magic_read) {
    EternalSonataMagic m{};
    for (int id = ETERNALSONATA_MAGIC_ID_MIN; id <= ETERNALSONATA_MAGIC_ID_MAX; ++id) {
      if (EternalSonataGetMagicInfo(id, &m) < 0) break;
      if (m.character >= 1 && m.character <= kCharMax && m.echo_cost > 0 &&
          (m.kind == ETERNALSONATA_MAGIC_KIND_LIGHT || m.kind == ETERNALSONATA_MAGIC_KIND_DARK))
        g->magic_of[m.character].push_back(id);
    }
    g->magic_read = std::any_of(std::begin(g->magic_of), std::end(g->magic_of), [](const auto& v) { return !v.empty(); });
  }
  if (c < 1 || c > CharCount() || !g->latched.count(std::string("joined_") + kCharIds[c - 1])) return;
  for (int id : g->magic_of[c])
    if (EternalSonataHasLearnedMagic(c, id) == 1 && Latch("magic_" + std::to_string(id)))
      REXLOG_INFO("[companion] character {} learned magic {}", c, id);
}

// Bumps a counted stat. g->mu held.
void Count(const std::string& id, int64_t delta = 1) {
  int64_t& v = g->counters[id];
  v += delta;
  g->dirty = true;
  if (!g->seed_pending) rcomp_set_stat_i64(id.c_str(), v);
}

void PublishCounters() {
  const int64_t won = g->counters["battles_won"];
  Counter("battles_won_100", std::min<int64_t>(won, 100), 100);
  if (g->seed_pending) return;
  // The server's own count is a floor: the local id set starts empty on a new PC.
  rcomp_set_stat_i64("areas_visited",
                     std::max<int64_t>(static_cast<int64_t>(g->areas.size()), g->counters["areas_visited"]));
  for (const auto& id : kCounted)
    if (id != "areas_visited") rcomp_set_stat_i64(id.c_str(), g->counters[id]);
}

// Hands every persisted value to the client. g->mu held.
void ReplayPersisted() {
  for (const auto& [id, at] : g->latched) rcomp_set_milestone(id.c_str(), 1, 0);
  if (!g->seed_pending) {
    for (const auto& [id, v] : g->counters)
      if (id != "areas_visited") rcomp_set_stat_i64(id.c_str(), v);
    for (const auto& [key, v] : g->area_time)
      rcomp_set_stat_breakdown("area_time", key.c_str(), static_cast<double>(v));
  }
  PublishCounters();
}

// Area key for the time breakdown: through the English table by cfdata id, else
// by slugifying the name; only slugs the pack labels are ever sent.
const std::set<std::string>& KnownAreaSlugs() {
  static const std::set<std::string> known = [] {
    std::set<std::string> out;
    for (const auto* table : {&AreaNameTable(), &Ps3AreaNameTable()})
      for (const auto& [id, name] : *table)
        if (name[0]) out.insert(companion::AreaSlug(name));
    return out;
  }();
  return known;
}

std::string SlugForArea(std::string id, const std::string& name) {
  for (char& c : id) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  const char* known = nullptr;
  for (const auto* table : {&AreaNameTable(), &Ps3AreaNameTable()}) {
    auto it = table->find(id);
    if (it != table->end() && it->second[0]) {
      known = it->second;
      break;
    }
  }
  const std::string slug = companion::AreaSlug(known ? known : name);
  return KnownAreaSlugs().count(slug) ? slug : std::string();
}

// Every frame: whole seconds of gameplay go to the current area. g->mu held.
void AccumulateAreaTime() {
  const auto now = Clock::now();
  const double dt = g->last_tick == Clock::time_point{}
                        ? 0.0
                        : std::min(std::chrono::duration<double>(now - g->last_tick).count(), 1.0);
  g->last_tick = now;
  if (g->playing != 1 || g->area_slug.empty()) return;
  g->area_acc += dt;
  if (g->area_acc < 1.0) return;
  const int64_t whole = static_cast<int64_t>(g->area_acc);
  g->area_acc -= static_cast<double>(whole);
  const std::string key = std::string(g->cur_encore > 0 ? "encore/" : "first/") + g->area_slug;
  g->area_time[key] += whole;
  g->dirty = true;
  if (!g->seed_pending) rcomp_add_stat_breakdown("area_time", key.c_str(), static_cast<double>(whole));
}

std::string ChapterTitle(int chapter) {
  if (chapter <= 0) return "Prologue";
  const int idx = std::min(chapter, 8) - 1;
  std::string t = chapter == 8 ? "Final Chapter" : "Chapter " + std::to_string(chapter);
  return t + ": " + kChapterTitles[idx];
}

// g->mu held.
void UpdateLabel(bool playing, int chapter, int encore) {
  if (!playing) {
    if (!g->last_label.empty()) {
      g->last_label.clear();
      rcomp_set_session_label("");
    }
    return;
  }
  std::string inner = ChapterTitle(chapter);
  if (encore > 0) inner += ", Encore " + std::to_string(encore);
  std::string label = (g->area.empty() ? std::string() : g->area + " ") + "(" + inner + ")";
  if (g->battle_active) label = "Battle, " + label;
  if (label != g->last_label) {
    g->last_label = label;
    rcomp_set_session_label(label.c_str());
  }
}

// Position and facing on the area map (cfdata id, world x/z, yaw). Sampled about
// ten times a second; a small move or turn threshold keeps idle jitter out of
// the client, which streams the newest sample only while the app shows the map. Off the
// field (battle, menus, transitions) the last location stays; a new area with
// no position yet goes out label only. g->mu held.
constexpr std::chrono::milliseconds kLocationInterval{100};

// Matches RC_MAX_ACTORS in the client and MAX_ACTORS in the server.
constexpr int kMaxActors = 96;

// An empty list means "none here", as opposed to never reporting them. g->mu held.
void ClearActors() {
  rcomp_set_actors(nullptr, 0);
  g->last_actors.clear();
  g->actors_sent = true;
}

// Field enemies and NPCs on the current map, sent only when one appeared, vanished or
// moved past the player's thresholds. g->mu held.
void UpdateActors(bool field) {
  constexpr float kMoveThreshold = 0.05f;
  constexpr float kTurnThreshold = 3.0f * 3.14159265f / 180.0f;
  constexpr float kTwoPi = 6.2831853f;
  std::vector<State::ActorSnap> cur;
  if (field) {
    EternalSonataFieldActor buf[kMaxActors];
    for (const bool npc : {false, true}) {
      const int room = kMaxActors - static_cast<int>(cur.size());
      const int n = npc ? EternalSonataGetFieldNpcs(buf, room) : EternalSonataGetFieldEnemies(buf, room);
      for (int i = 0; i < std::min(n, room); ++i) {
        if (!std::isfinite(buf[i].x) || !std::isfinite(buf[i].z)) continue;
        const bool has_yaw = std::isfinite(buf[i].yaw);
        cur.push_back({buf[i].object_id, npc, buf[i].x, buf[i].z, has_yaw ? buf[i].yaw : 0.0f, has_yaw});
      }
    }
  }
  bool changed = !g->actors_sent || cur.size() != g->last_actors.size();
  for (size_t i = 0; !changed && i < cur.size(); ++i) {
    const auto* old = &g->last_actors[0];
    for (const auto& o : g->last_actors) {
      if (o.id == cur[i].id) {
        old = &o;
        break;
      }
    }
    const float dx = cur[i].x - old->x;
    const float dz = cur[i].z - old->z;
    changed = old->id != cur[i].id || dx * dx + dz * dz >= kMoveThreshold * kMoveThreshold ||
              cur[i].has_yaw != old->has_yaw ||
              (cur[i].has_yaw && std::fabs(std::remainder(cur[i].yaw - old->yaw, kTwoPi)) > kTurnThreshold);
  }
  if (!changed) return;
  std::vector<std::string> ids;
  ids.reserve(cur.size());
  for (const auto& a : cur) ids.push_back(std::to_string(a.id));
  rcomp_actor out[kMaxActors];
  for (size_t i = 0; i < cur.size(); ++i)
    out[i] = {ids[i].c_str(), cur[i].x, cur[i].z, cur[i].yaw, cur[i].has_yaw ? 1 : 0,
              cur[i].npc ? "npc" : "enemy", nullptr};
  rcomp_set_actors(out, static_cast<int>(cur.size()));
  g->last_actors = std::move(cur);
  g->actors_sent = true;
}

// Flags 512..2047 of the bank (bytes 64..255) cover every chest flag. The
// client dedups, and a loaded save swaps the bank silently, so this runs on
// every poll rather than only on flag events. g->mu held.
//
// Past the bank, 2048 + n says the loaded save holds score piece n: the
// app's session list needs what is held now, not the latched milestones.
// First sighting of an equipment piece or a session reward. A set still empty adopts what the
// save already holds without a shot. g->mu held.
void SeeOnce(std::map<std::string, int64_t>& seen, bool adopt, const char* kind, const std::string& id) {
  if (!seen.emplace(id, NowUnix()).second) return;
  g->dirty = true;
  if (!adopt) NoteGoal(std::string(kind) + ":" + id);
}

void UpdateFlags() {
  constexpr int kFirstByte = 64;
  constexpr int kBankBytes = 192;
  constexpr int kHeldFirst = 2048;
  constexpr int kBytes = kBankBytes + (32 + 1 + 7) / 8;
  // Every score piece session reward flag, on 360 and PS3 alike; no chest uses this range.
  constexpr int kRewardFirst = 1733;
  constexpr int kRewardLast = 1809;
  // The bank is readable but blank on the title screen; reporting it would make the loaded
  // save's flags look newly set. Menu changes go out once play resumes.
  if (g->playing != 1 || EternalSonataAreFlagsAvailable() != 1) return;
  uint8_t bits[kBytes] = {};
  if (EternalSonataCopyFlags(bits, kFirstByte, kBankBytes) != ETERNALSONATA_FLAG_OK) return;
  const bool adopt = g->rewards_seen.empty();
  for (int f = kRewardFirst; f <= kRewardLast; ++f) {
    const int bit = f - kFirstByte * 8;
    if (bits[bit >> 3] & (1u << (bit & 7))) SeeOnce(g->rewards_seen, adopt, "reward", std::to_string(f));
  }
  for (int n = 1; n <= 32; ++n) {
    const int r = EternalSonataIsScorePieceUnlocked(n);
    if (r < 0) return;
    const int bit = kHeldFirst + n - kFirstByte * 8;
    if (r == 1) bits[bit >> 3] |= static_cast<uint8_t>(1u << (bit & 7));
  }
  rcomp_set_flags(kFirstByte * 8, bits, kBytes);
}

// What the loaded save holds: loose stacks plus what each character wears
// (worn gear leaves the inventory). Score pieces are not equipment and the
// 1..10 ids are real weapons, so no IsRealItem filter. A save load swaps both
// tables silently, hence every poll; the client dedups and never blocks.
// Nothing is sent before a save is loaded, so a title screen cannot blank the
// server's copy. g->mu held.
void UpdateInventory() {
  constexpr int kMaxItems = 512;
  constexpr int kSlots = 4;
  // The title screen holds a stub inventory; it would become the baseline that makes the
  // loaded save's gear look new.
  if (g->playing != 1 || EternalSonataAreFlagsAvailable() != 1 || EternalSonataIsItemSystemAvailable() != 1 ||
      EternalSonataIsEquipmentSystemAvailable() != 1)
    return;
  static EternalSonataItem owned[kMaxItems];
  const int n = EternalSonataGetOwnedItems(owned, kMaxItems);
  if (n < 0) return;
  const bool adopt = g->gear_seen.empty();
  std::map<int, int64_t> loose;
  for (int i = 0; i < std::min(n, kMaxItems); ++i) {
    if (owned[i].count <= 0 || owned[i].is_score_piece) continue;
    loose[owned[i].id] += owned[i].count;
    if (owned[i].category >= ETERNALSONATA_ITEM_CATEGORY_WEAPON && owned[i].category <= ETERNALSONATA_ITEM_CATEGORY_ACCESSORY)
      SeeOnce(g->gear_seen, adopt, "equipment", std::to_string(owned[i].id));
  }
  std::vector<std::string> names;
  names.reserve(loose.size());
  std::vector<rcomp_item> items;
  items.reserve(loose.size());
  for (const auto& [id, count] : loose) names.push_back(std::to_string(id));
  size_t k = 0;
  for (const auto& [id, count] : loose) items.push_back({names[k++].c_str(), count});

  std::string slot_ids[kCharMax][kSlots];
  const char* slot_ptrs[kCharMax][kSlots];
  rcomp_holder holders[kCharMax];
  const int chars = CharCount();
  for (int c = 1; c <= chars; ++c) {
    for (int s = 0; s < kSlots; ++s) {
      const int id = EternalSonataGetEquippedItem(c, s);
      if (id < 0) return;
      slot_ids[c - 1][s] = std::to_string(id);
      if (id > 0) SeeOnce(g->gear_seen, adopt, "equipment", slot_ids[c - 1][s]);
      slot_ptrs[c - 1][s] = slot_ids[c - 1][s].c_str();
    }
    holders[c - 1] = {kCharIds[c - 1], slot_ptrs[c - 1], kSlots};
  }
  rcomp_set_inventory(items.data(), static_cast<int>(items.size()), holders, chars);
}

// The in-game album, in display order. A photo is keyed by record slot and capture
// clock, so a reused slot gets a new key. Capture time is the host time the key was
// first seen while playing; keys adopted from a save or at startup stay 0. At most
// one picture is read per poll. g->mu held.
void UpdateAlbum(const EternalSonataPhoto* photos, int n) {
  constexpr int kW = ETERNALSONATA_PHOTO_IMAGE_WIDTH;
  constexpr int kH = ETERNALSONATA_PHOTO_IMAGE_HEIGHT;
  const auto now = Clock::now();
  const bool adopt = !g->album_adopted || g->playing != 1 || InLoadWindow();
  std::vector<std::string> keys(n);
  std::vector<rcomp_album_entry> entries(n);
  // The pack's album page names these and turns develop into the white veil.
  std::vector<std::array<rcomp_album_field, 3>> fields(n);
  for (int i = 0; i < n; ++i) {
    const auto& p = photos[i];
    keys[i] = "p" + std::to_string(p.record) + "_" + std::to_string(p.taken_time);
    if (!g->photo_times.count(keys[i])) {
      g->photo_times[keys[i]] = adopt ? 0 : NowUnix();
      g->dirty = true;
    }
    if (!g->photo_seen.count(keys[i])) g->photo_seen[keys[i]] = now;
    // The album draws the picture at alpha 1 - haze over white paper, so the raw
    // haze is already the veil's opacity.
    const double develop =
        p.is_blank ? 1.0 : std::clamp(static_cast<double>(p.development), 0.0, 1.0);
    fields[i] = {{{"score", std::clamp(static_cast<double>(p.score), 0.0, 1.0)}, {"grade", static_cast<double>(p.rank)}, {"develop", develop}}};
    entries[i] = {keys[i].c_str(), g->photo_times[keys[i]], fields[i].data(), static_cast<int>(fields[i].size())};
  }
  g->album_adopted = true;
  rcomp_set_album(entries.data(), n);

  static std::vector<uint8_t> buf(static_cast<size_t>(kW) * kH * 4);
  for (int i = 0; i < n; ++i) {
    if (photos[i].is_blank || now - g->photo_seen[keys[i]] < std::chrono::seconds(3)) continue;
    if (rcomp_album_wants_image(keys[i].c_str()) != 1) continue;
    if (EternalSonataGetPhotoImage(photos[i].record, buf.data(), kW * 4) !=
        ETERNALSONATA_PHOTO_OK)
      continue;
    // Pure black means the GPU copy has not landed yet; try again next poll.
    const uint32_t* px = reinterpret_cast<const uint32_t*>(buf.data());
    bool lit = false;
    for (size_t k = 0; k < static_cast<size_t>(kW) * kH && !lit; ++k) lit = (px[k] & 0x00FFFFFFu) != 0;
    if (!lit) continue;
    // RCOMP_ERR_LIMIT just means the queue is full; the next poll retries.
    rcomp_submit_album_image_rgba(keys[i].c_str(), buf.data(), kW, kH, kW * 4);
    break;
  }
}

// Returns whether the player is on the field. g->mu held.
bool UpdatePlayerLocation() {
  constexpr float kMoveThreshold = 0.05f;
  constexpr float kTurnThreshold = 3.0f * 3.14159265f / 180.0f;
  constexpr float kTwoPi = 6.2831853f;
  EternalSonataFieldPosition pos{};
  const bool field = EternalSonataGetFieldPosition(&pos) >= 0 && !g->area_id.empty();
  // Mysterious Unison reuses a layout across floors, so the node code is part
  // of the map id; without it the pin cannot tell the rooms apart.
  const uint32_t node = field ? GetRoomPresence().UnisonNode() : 0;
  const std::string map_id = node ? g->area_id + "_" + std::to_string(node) : g->area_id;
  const bool area_changed = g->area != g->last_location_area || map_id != g->last_location_id;
  if (field) {
    EternalSonataFieldFacing facing{};
    const bool has_yaw = EternalSonataGetFieldFacing(&facing) >= 0 && std::isfinite(facing.yaw);
    const float dx = pos.x - g->last_location_x;
    const float dz = pos.z - g->last_location_z;
    const bool placed = g->last_location_placed && map_id == g->last_location_id;
    float turn = 0;
    if (has_yaw && g->last_location_has_yaw) {
      turn = std::fabs(std::remainder(facing.yaw - g->last_location_yaw, kTwoPi));
    }
    const bool heading_changed = has_yaw != g->last_location_has_yaw || turn > kTurnThreshold;
    if (placed && dx * dx + dz * dz < kMoveThreshold * kMoveThreshold && !heading_changed &&
        g->area == g->last_location_area)
      return true;
    if (map_id != g->last_location_id) ClearActors();  // never show the old map's enemies on the new one
    g->last_location_placed = true;
    g->last_location_x = pos.x;
    g->last_location_z = pos.z;
    g->last_location_yaw = has_yaw ? facing.yaw : 0.0f;
    g->last_location_has_yaw = has_yaw;
    g->last_location_area = g->area;
    g->last_location_id = map_id;
    if (has_yaw) {
      rcomp_set_location_heading(map_id.c_str(), pos.x, pos.z, facing.yaw, g->area.c_str());
    } else {
      rcomp_set_location(map_id.c_str(), pos.x, pos.z, g->area.c_str());
    }
  } else if (area_changed) {
    ClearActors();
    g->last_location_placed = false;
    g->last_location_has_yaw = false;
    g->last_location_area = g->area;
    g->last_location_id = map_id;
    rcomp_set_location("", 0, 0, g->area.c_str());
  }
  return field;
}

void UpdateLocation() { UpdateActors(UpdatePlayerLocation()); }

// Only in gameplay: a battle, a cutscene, or the field with the play clock
// running (it stops in menus and on the title screen). g->mu held.
void UpdatePlaying(int play_time) {
  const auto now = Clock::now();
  if (play_time != g->last_play_time) {
    if (g->last_play_time >= 0) g->play_time_moved = now;
    g->last_play_time = play_time;
  }
  EternalSonataFieldPosition pos{};
  const bool field = EternalSonataGetFieldPosition(&pos) >= 0 &&
                     now - g->play_time_moved < std::chrono::seconds(5);
  const bool cutscene = EternalSonataIsCutsceneActive() == 1;
  const int playing = (g->battle_active || cutscene || field) ? 1 : 0;
  if (playing != g->playing) {
    g->playing = playing;
    rcomp_set_playing(playing);
  }
}

// What the `party` request answers from; refreshed here so the worker thread
// never reads guest memory. g->mu held.
void UpdatePartySnapshot(bool party_ok) {
  if (!party_ok) return;
  // The stats API reads the save side HP, which a battle only writes back at its end.
  std::map<int, std::pair<int32_t, int32_t>> in_battle;
  EternalSonataBattleState bs{};
  if (EternalSonataGetBattleState(&bs) >= 0 && bs.active == 1) {
    for (int slot = 0; slot < bs.party_count; ++slot) {
      EternalSonataBattleUnit unit{};
      if (EternalSonataGetBattlePartyUnit(slot, &unit) >= 0) in_battle[unit.character] = {unit.hp, unit.hp_max};
    }
  }
  std::ostringstream o;
  o << "{\"members\":[";
  bool first = true;
  for (int c = 1; c <= CharCount(); ++c) {
    EternalSonataCharacterStats st{};
    if (EternalSonataIsCharacterInParty(c) != 1 || EternalSonataGetCharacterStats(c, &st) < 0) continue;
    if (const auto it = in_battle.find(c); it != in_battle.end()) {
      st.hp = it->second.first;
      st.hp_max = it->second.second;
    }
    o <<(first ? "" : ",") << "{\"id\":\"" << kCharIds[c - 1] << "\",\"level\":" << st.level
      << ",\"exp\":" << st.exp << ",\"hp\":" << st.hp << ",\"hp_max\":" << st.hp_max << '}';
    first = false;
  }
  o << "]}";
  g->party_json = o.str();
}

// The milestone ids of the catalogue the client holds (cached on disk, refreshed from the
// server). g->mu held.
void ReadCatalogueMilestones() {
  size_t need = 0;
  rcomp_get_catalogue_json(nullptr, 0, &need);
  if (need == 0) return;
  std::string json(need, '\0');
  if (rcomp_get_catalogue_json(json.data(), json.size(), &need) != RCOMP_OK) return;
  json.resize(std::strlen(json.c_str()));
  Json root;
  JsonParser p{json};
  if (!p.Value(root) || root.kind != Json::kObj) return;
  auto it = root.obj.find("milestones");
  if (it == root.obj.end() || it->second.kind != Json::kArr) return;
  std::set<std::string> ids;
  for (const auto& m : it->second.arr) {
    if (m.kind != Json::kObj) continue;
    auto id = m.obj.find("id");
    if (id != m.obj.end() && id->second.kind == Json::kStr) ids.insert(id->second.str);
  }
  g->catalogue_milestones = std::move(ids);
}

// Pulls the catalogue and the server state once paired and merges the state
// into the local counters. g->mu held, once per second.
void SyncWithServer() {
  if (!g->catalogue_read) {
    g->catalogue_read = true;
    ReadCatalogueMilestones();
  }
  if (!rcomp_is_paired()) {
    g->seed_pending = true;
    g->fetch_requested = false;
    g_fetch_state = -1;
    g_fetch_catalogue = -1;
    return;
  }
  const auto now = Clock::now();
  if (g->seed_pending && !g->fetch_requested && now >= g->next_fetch) {
    g_fetch_state = -1;
    g_fetch_catalogue = -1;
    g->next_fetch = now + std::chrono::seconds(10);
    g->fetch_requested = rcomp_fetch_catalogue() == RCOMP_OK && rcomp_fetch_server_state() == RCOMP_OK;
  }
  if (g_fetch_catalogue.exchange(-1) == 1) {
    char version[64] = {};
    rcomp_get_catalogue_version(version, sizeof(version));
    ReadCatalogueMilestones();
    REXLOG_INFO("[companion] catalogue version {}, {} milestones", version, g->catalogue_milestones.size());
  }
  const int state = g_fetch_state.exchange(-1);
  if (state == 0) g->fetch_requested = false;  // retried after next_fetch
  if (state != 1) return;
  size_t need = 0;
  rcomp_get_server_state_json(nullptr, 0, &need);
  std::string json(need, '\0');
  if (need == 0 || rcomp_get_server_state_json(json.data(), json.size(), &need) != RCOMP_OK) {
    g->fetch_requested = false;
    return;
  }
  json.resize(std::strlen(json.c_str()));
  const auto r = companion::SeedFromServerState(json, kCounted, g->latched, g->counters, g->maxes,
                                                g->area_time);
  if (!r.ok) {
    g->fetch_requested = false;
    return;
  }
  g->seed_pending = false;
  g->dirty = true;
  DropRetired();
  ReplayPersisted();
  REXLOG_INFO("[companion] server state merged: {} milestones, {} stats raised", r.milestones, r.stats);
}

// A non-zero count means the game sent an id the pack does not know. g->mu held.
void CheckIgnored() {
  int now[3] = {0, 0, 0};
  if (rcomp_get_ignored(&now[0], &now[1], &now[2]) != RCOMP_OK) return;
  if (std::memcmp(now, g->last_ignored, sizeof(now)) == 0) return;
  std::memcpy(g->last_ignored, now, sizeof(now));
  if (now[0] || now[1] || now[2])
    REXLOG_WARN("[companion] server ignored unknown ids: {} milestones, {} stats, {} achievements", now[0],
                now[1], now[2]);
}

// The once per second reads (all plain guest memory reads). g->mu held.
void Poll() {
  SyncWithServer();
  CheckIgnored();
  const int scenario = EternalSonataGetScenarioCounter();
  const bool party_ok = EternalSonataIsPartyAvailable() > 0;
  const bool available = scenario >= 0 || party_ok;
  if (available && !g->was_available) g->load_until = Clock::now() + kLoadWindow;
  g->was_available = available;
  if (!available) {
    UpdateLabel(false, 0, 0);
    if (g->playing != 0) {
      g->playing = 0;
      rcomp_set_playing(0);
    }
    return;
  }

  const int chapter = scenario >= 0 ? scenario / 1000 : -1;
  const int encore = EternalSonataGetEncoreCount();
  g->cur_encore = std::max(encore, 0);
  if (scenario >= 0) {
    rcomp_set_stat_i64("scenario", scenario);
    rcomp_set_stat_i64("chapter", chapter);
    for (int k = 1; k <= 8; ++k) {
      const std::string id = "chapter_" + std::to_string(k);
      if (chapter >= k) Latch(id);
      else if (g->latched.count(id)) Latch(id);
      else rcomp_set_milestone(id.c_str(), 0, 0);
    }
  }
  if (encore >= 0) {
    rcomp_set_stat_i64("encore_count", encore);
    for (const int n : {1, 3}) {
      const std::string id = "encore_" + std::to_string(n);
      if (encore >= n) {
        Latch(id);
      } else if (g->latched.count(id)) {
        Latch(id);
      } else {
        rcomp_set_milestone(id.c_str(), 0, 0);
      }
    }
  }

  // game_clear: cheap sources every poll, the slot scan on start and after a save.
  bool clear = false;
  if (EternalSonataIsAchievementUnlocked(8) == 1) clear = true;
  if (encore >= 1) clear = true;
  if (EternalSonataGetSaveLocation() == ETERNALSONATA_SAVE_LOCATION_GAME_CLEAR) clear = true;
  if (!clear && g->game_clear_check) {
    for (int slot = 0; slot < 10 && !clear; ++slot)
      if (EternalSonataGetSaveSlotEncoreState(slot) > 0) clear = true;
  }
  g->game_clear_check = false;
  if (!g->latched.count("game_clear") && !clear) {
    rcomp_set_milestone("game_clear", 0, 0);
  } else {
    Latch("game_clear");
  }

  // Party.
  if (party_ok) {
    int joined = 0;
    for (int c = 1; c <= CharCount(); ++c) {
      const std::string joined_id = std::string("joined_") + kCharIds[c - 1];
      const bool in_party = EternalSonataIsCharacterInParty(c) == 1;
      if (in_party) Latch(joined_id);
      else if (!g->latched.count(joined_id)) rcomp_set_milestone(joined_id.c_str(), 0, 0);
      if (g->latched.count(joined_id)) ++joined;
      EternalSonataCharacterStats st{};
      if (in_party && EternalSonataGetCharacterStats(c, &st) >= 0) {
        g->levels[c] = st.level;
      }
    }
    for (const auto& [c, level] : g->levels)
      rcomp_set_stat_i64((std::string("level_") + kCharIds[c - 1]).c_str(), level);
    // Mid wrap-up, new magic is latched by the level-up page that shows it.
    if (!g->wrap_up)
      for (int c = 1; c <= CharCount(); ++c) LatchMagic(c);
    // One roster goal per release, since the total differs.
    Counter(IsPs3Target() ? "party_roster_ps3" : "party_roster", joined, CharCount());
  }

  // Score pieces.
  const int pieces = EternalSonataGetScorePieceCount();
  if (pieces >= 0) {
    rcomp_set_stat_i64("score_pieces_found", pieces);
    Counter("score_pieces", pieces, 32);
    for (int n = 1; n <= 32; ++n) {
      char id[24];
      std::snprintf(id, sizeof(id), "score_piece_%02d", n);
      if (EternalSonataIsScorePieceUnlocked(n) == 1) Latch(id);
      else if (!g->latched.count(id)) rcomp_set_milestone(id, 0, 0);
    }
  }

  // PS3 costumes: the give sets one flag each, the inventory never counts them.
  if (IsPs3Target()) {
    static constexpr struct { const char* id; int flag; } kCostumes[] = {
        {"costume_allegretto_2", 1973}, {"costume_polka_2", 1974},
        {"costume_polka_3", 1975},      {"costume_beat_2", 1976}};
    int found = 0;
    for (const auto& c : kCostumes) {
      if (EternalSonataGetFlag(c.flag) == 1) {
        Latch(c.id);
        ++found;
      } else if (!g->latched.count(c.id)) {
        rcomp_set_milestone(c.id, 0, 0);
      }
    }
    rcomp_set_stat_i64("costumes_found", found);
  }

  // Piano.
  const int piano_count = EternalSonataGetPianoMusicCount();
  if (piano_count >= 0) {
    std::set<int> have;
    for (int i = 0; i < piano_count; ++i) {
      EternalSonataPianoMusic p{};
      if (EternalSonataGetPianoMusic(i, &p) >= 0 && p.unlocked_saved == 1) have.insert(p.flag_id);
    }
    int latched = 0;
    int saved = 0;
    for (const auto& piece : kPiano) {
      const bool has = have.count(piece.flag) > 0;
      if (has) {
        Latch(piece.id);
        ++saved;
      } else if (!g->latched.count(piece.id)) {
        rcomp_set_milestone(piece.id, 0, 0);
      }
      if (g->latched.count(piece.id)) ++latched;
    }
    rcomp_set_stat_i64("piano_unlocked", saved);
    Counter("piano_all", latched, 7);
  }

  // Music.
  int music_total = 0;
  bool music_ok = false;
  for (const auto& tab : kMusicTabs) {
    EternalSonataMusicTrack buf[66];
    const int n = EternalSonataGetMusicTracks(buf, 66, tab.tab);
    if (n < 0) continue;
    music_ok = true;
    int unlocked = 0;
    for (int i = 0; i < std::min(n, 66); ++i) unlocked += buf[i].unlocked ? 1 : 0;
    music_total += unlocked;
    Counter(tab.id, unlocked, tab.total);
  }
  if (music_ok) rcomp_set_stat_i64("music_unlocked", music_total);

  // Photos.
  const int photos = EternalSonataGetPhotoCount();
  if (photos >= 0) {
    rcomp_set_stat_i64("photos_in_album", photos);
    EternalSonataPhoto album[ETERNALSONATA_PHOTO_CAPACITY];
    const int n = EternalSonataGetPhotos(album, ETERNALSONATA_PHOTO_CAPACITY);
    bool best = false;
    for (int i = 0; i < std::min(n, ETERNALSONATA_PHOTO_CAPACITY); ++i)
      best |= album[i].rank == ETERNALSONATA_PHOTO_RANK_BEST;
    if (best) Latch("photo_best");
    else if (!g->latched.count("photo_best")) rcomp_set_milestone("photo_best", 0, 0);
    if (n >= 0) UpdateAlbum(album, std::min(n, ETERNALSONATA_PHOTO_CAPACITY));
  }

  // Plain stats.
  const int items = EternalSonataGetOwnedItemCount();
  if (items >= 0) rcomp_set_stat_i64("items_distinct", items);
  const int gold = EternalSonataGetGold();
  if (gold >= 0) rcomp_set_stat_i64("gold", gold);
  const int play_time = EternalSonataGetPlayTime();
  if (play_time >= 0) rcomp_set_stat_i64("play_time", play_time);
  EternalSonataAchievement list[32];
  const int n = EternalSonataGetAchievements(list, 32);
  if (n >= 0) {
    int64_t score = 0;
    for (int i = 0; i < std::min(n, 32); ++i)
      if (list[i].unlocked && !list[i].is_custom) score += list[i].gamerscore;
    rcomp_set_stat_i64("gamerscore", score);
  }

  PublishCounters();
  UpdateLabel(true, chapter < 0 ? 0 : chapter, encore < 0 ? 0 : encore);
  UpdatePartySnapshot(party_ok);
  UpdatePlaying(play_time);
  UpdateLocation();
  UpdateFlags();
  UpdateInventory();
  Save(false);
}

// Every frame: the battle edge detector. g->mu held.
void BattleEdges() {
  EternalSonataBattleState st{};
  const bool ok = EternalSonataGetBattleState(&st) >= 0;
  const bool active = ok && st.active == 1;
  if (active && !g->battle_active) {
    g->outcome_seen = false;
    Count("battles_started");
    Latch("first_battle");
    g_poll_now = true;
  }
  if (active && !g->outcome_seen &&
      (st.fsm_state == kFsmDefeat || st.fsm_state == kFsmEscaped || st.fsm_state == kFsmEnding)) {
    g->outcome_seen = true;
    if (st.fsm_state == kFsmEnding) {
      Count("battles_won");
      Latch("first_victory");
    } else {
      Count(st.fsm_state == kFsmDefeat ? "battles_lost" : "battles_fled");
    }
    g_poll_now = true;
  }
  if (active != g->battle_active) g_poll_now = true;
  g->battle_active = active;

  // A won battle's wrap-up: its goals are shot on the settled results, a character's new magic on
  // their completed level-up page.
  const bool wrap_up = active && st.fsm_state >= kFsmEnding && st.fsm_state <= kFsmWrapUpLast;
  if (wrap_up && !g->wrap_up) {
    g->results_shot = false;
    g->levelup_slot = -1;
  }
  if (!wrap_up && g->wrap_up && !g->shot_pending.empty()) g->shot_since = g->shot_latest = Clock::now();
  g->wrap_up = wrap_up;
  if (!wrap_up) return;
  if (st.results_settled && !g->results_shot) {
    g->results_shot = true;
    REXLOG_INFO("[companion] battle results settled, {} goals pending", g->shot_pending.size());
    FlushGoalShot(true);
  }
  if (st.levelup_slot >= 0 && st.levelup_slot != g->levelup_slot) {
    g->levelup_slot = st.levelup_slot;
    EternalSonataBattleUnit unit{};
    const bool ok = EternalSonataGetBattlePartyUnit(st.levelup_slot, &unit) >= 0;
    if (ok) LatchMagic(unit.character);
    REXLOG_INFO("[companion] level-up page of slot {} (character {}), {} goals pending", st.levelup_slot,
                ok ? unit.character : -1, g->shot_pending.size());
    FlushGoalShot(true);
  }
}

void Tick() {
  if (!g) return;
  if (g_save_loaded.exchange(false)) {
    std::lock_guard<std::mutex> lock(g->mu);
    g->load_until = Clock::now() + kLoadWindow;
    g->game_clear_check = true;
    g_poll_now = true;
  }
  if (InLoadWindow() && g->companion) g->companion->ResetAchievementBaseline();
  {
    std::lock_guard<std::mutex> lock(g->mu);
    BattleEdges();
    AccumulateAreaTime();
    FlushGoalShot();
    const auto now = Clock::now();
    if (g_poll_now.exchange(false) || now >= g->next_poll) {
      g->next_poll = now + std::chrono::seconds(1);
      g->next_location = now + kLocationInterval;
      Poll();
    } else if (now >= g->next_location) {
      g->next_location = now + kLocationInterval;
      UpdateLocation();
    }
  }
  if (g->companion) {
    // The interface language can change while the game runs.
    if (const int language = IntroLanguage(); language != g->strings_language) {
      g->strings_language = language;
      g->companion->SetStrings(LocalizedStrings());
    }
    g->companion->OnFrame();
  }
}

// Events -------------------------------------------------------------------------

template <typename T>
const T* As(const rex::system::ModRegistry::EventPayload& p) {
  return p.bytes.size() >= sizeof(T) ? reinterpret_cast<const T*>(p.bytes.data()) : nullptr;
}

void Subscribe(rex::system::ModRegistry* reg) {
  using P = rex::system::ModRegistry::EventPayload;
  auto on = [reg](const char* name, std::function<void(const P&)> fn) {
    reg->Subscribe(name, [fn = std::move(fn)](const P& p) {
      if (!g) return;
      std::lock_guard<std::mutex> lock(g->mu);
      fn(p);
    });
  };
  auto refresh = [](const P&) { g_poll_now = true; };
  on(ETERNALSONATA_FLAG_EVENT_SCENARIO_CHANGED, refresh);
  on(ETERNALSONATA_FLAG_EVENT_CHANGED, [](const P& p) {
    if (p.u64 >= 512 && p.u64 < 2048) g_poll_now = true;
  });
  on(ETERNALSONATA_FLAG_EVENT_BULK_CHANGED, refresh);
  on(ETERNALSONATA_FLAG_EVENT_ENCORE_COUNT_CHANGED, refresh);
  on(ETERNALSONATA_PIANO_MUSIC_EVENT_UNLOCKED, refresh);
  on(ETERNALSONATA_MUSIC_EVENT_UNLOCKED, refresh);
  on(ETERNALSONATA_ITEM_EVENT_GAINED, refresh);
  on(ETERNALSONATA_SAVE_EVENT_COMPLETED, [](const P& p) {
    NotifyCloudSaveWritten(static_cast<int>(p.u64));
    Count("saves_made");
    g->game_clear_check = true;
    g_poll_now = true;
  });
  on(ETERNALSONATA_CUTSCENE_EVENT_ENDED, [](const P&) { Count("cutscenes_watched"); });
  on(ETERNALSONATA_PHOTO_EVENT_ADDED, [](const P&) {
    Count("photos_taken");
    g_poll_now = true;
  });
  on(ETERNALSONATA_PHOTO_EVENT_DEVELOPED, [](const P&) {
    Count("photos_developed");
    g_poll_now = true;
  });
  on(ETERNALSONATA_OVERWORLD_EVENT_AREA_ENTERED, [](const P& p) {
    const auto* e = As<EternalSonataOverworldEvent>(p);
    if (!e) return;
    const char* name = e->area_name;
    std::string map_id(e->area_id, strnlen(e->area_id, sizeof(e->area_id)));
    for (char& c : map_id) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (!map_id.empty()) g->area_id = map_id;  // the pin follows the area the player is in
    if (!name[0]) return;  // support and event areas keep the previous label
    g->area.assign(name, strnlen(name, sizeof(e->area_name)));
    const std::string area_id(e->area_id, strnlen(e->area_id, sizeof(e->area_id)));
    g->area_slug = SlugForArea(area_id, g->area);
    if (g->areas.insert(area_id).second) g->dirty = true;
    g_poll_now = true;
  });
  on(ETERNALSONATA_BATTLE_EVENT_DOWN, [](const P& p) {
    const auto* e = As<EternalSonataBattleDown>(p);
    if (!e) return;
    if (e->target_kind == ETERNALSONATA_BATTLE_ACTOR_ENEMY) Count("enemies_defeated");
    else if (e->target_kind == ETERNALSONATA_BATTLE_ACTOR_PARTY) Count("party_knockouts");
  });
  on(ETERNALSONATA_BATTLE_EVENT_CRITICAL, [](const P& p) {
    const auto* e = As<EternalSonataBattleEffect>(p);
    if (e && e->source_kind == ETERNALSONATA_BATTLE_ACTOR_PARTY) {
      Count("criticals");
      Latch("first_critical");
    }
  });
  on(ETERNALSONATA_BATTLE_EVENT_PARRY, [](const P& p) {
    const auto* e = As<EternalSonataBattleEffect>(p);
    if (e && e->target_kind == ETERNALSONATA_BATTLE_ACTOR_PARTY) {
      Count("parries");
      Latch("first_parry");
    }
  });
  on(ETERNALSONATA_BATTLE_EVENT_HARMONY_CHAIN, [](const P& p) {
    const auto* e = As<EternalSonataBattleAction>(p);
    if (e && e->actor_kind == ETERNALSONATA_BATTLE_ACTOR_PARTY) {
      Count("harmony_chains");
      Latch("first_harmony_chain");
    }
  });
  on(ETERNALSONATA_BATTLE_EVENT_COUNTERATTACK, [](const P& p) {
    const auto* e = As<EternalSonataBattleAction>(p);
    if (e && e->actor_kind == ETERNALSONATA_BATTLE_ACTOR_PARTY) {
      Count("counterattacks");
      Latch("first_counterattack");
    }
  });
  on(ETERNALSONATA_BATTLE_EVENT_ITEM, [](const P& p) {
    const auto* e = As<EternalSonataBattleAction>(p);
    if (e && e->actor_kind == ETERNALSONATA_BATTLE_ACTOR_PARTY) Count("items_used");
  });
}

// Capture: the guest image the present blit samples, one GPU readback per request,
// split into the game image and a UI layer when the frame drew UI over a world.
// The dialog's text from the [settings] table, in the interface language.
rcomp::rexglue::Strings LocalizedStrings() {
  auto t = [](const char* key) { return std::string(Tr("settings", key)); };
  rcomp::rexglue::Strings s;
  s.title = t("companion_app");
  s.not_running = t("companion_not_running");
  s.paired_as = t("companion_paired_as");
  s.unknown_user = t("companion_unknown_user");
  s.server_online = t("companion_server_online");
  s.server_offline = t("companion_server_offline");
  s.last_sync = t("companion_last_sync");
  s.last_sync_never = t("companion_last_sync_never");
  s.shots_left = t("companion_shots_left");
  s.shots_pending = t("companion_shots_pending");
  s.last_error = t("companion_last_error");
  s.unpair = t("companion_unpair");
  s.contacting = t("companion_contacting");
  s.cancel = t("companion_cancel");
  s.expired = t("companion_expired");
  s.unreachable = t("companion_unreachable");
  s.intro = t("companion_intro");
  s.pair = t("companion_pair");
  s.scan_hint = t("companion_scan_hint");
  s.expires_in = t("companion_expires_in");
  s.open_hint = t("companion_open_hint");
  s.open_link = t("companion_open_link");
  s.unlocked = t("companion_unlocked");
  s.bind_screenshot = t("companion_bind_screenshot");
  s.bind_screenshot_pad = t("companion_bind_screenshot_pad");
  s.bind_dialog = t("companion_bind_dialog");
  return s;
}

bool CaptureNative(rex::Runtime* runtime, rcomp::rexglue::CapturedFrame& out,
                   std::vector<uint8_t>& pixels, std::vector<uint8_t>& ui) {
  // Only the full image is offered; the pack advertises just that.
  if (out.variant != "full") return false;
  // An emulated Xenos backend has a graphics system and a presenter of its own.
  if (runtime->graphics_system()) {
    out.use_presenter = true;
    return false;
  }
  if (out.fresh) RequestPresentCapture();
  int w = 0;
  int h = 0;
  if (!TakePresentCaptureLayers(pixels, w, h, ui)) {
    out.retry = true;
    return false;
  }
  out.rgba = pixels.data();
  out.ui_rgba = ui.empty() ? nullptr : ui.data();
  out.width = w;
  out.height = h;
  out.stride = w * 4;
  return true;
}

}  // namespace

void BindCompanionSystem(rex::Runtime* runtime, rex::ui::ImGuiDrawer* drawer,
                         const std::filesystem::path& user_data_root) {
  if (g || !runtime || !REXCVAR_GET(companion_enabled)) return;
  g = new State();
  g->runtime = runtime;
  const auto dir = user_data_root / "companion";
  g->counters_path = dir / "eternalsonata_counters.json";
  Load();

  rcomp::rexglue::Options o;
  o.strings = LocalizedStrings();
  g->strings_language = IntroLanguage();
  o.server_url = REXCVAR_GET(companion_server_url);
  o.game_id = "eternalsonata";
  o.game_version = ETERNALSONATA_VERSION[0] ? ETERNALSONATA_VERSION : "dev";
  o.platform = rex::system::ModState::HostPlatformId();
  o.data_dir = dir.string();
  // The pack is authoritative: no runtime definitions, and mod achievements are
  // never mirrored (the exe does not export rcomp_* to mods either).
  o.define_achievements = false;
  o.achievement_id_max = ETERNALSONATA_CUSTOM_ACHIEVEMENT_ID_MIN - 1;
  o.log = [](int level, const char* msg) {
    if (level >= RCOMP_LOG_ERROR) REXLOG_WARN("[companion] {}", msg);
    else REXLOG_DEBUG("[companion] {}", msg);
  };
  auto pixels = std::make_shared<std::vector<uint8_t>>();
  auto ui = std::make_shared<std::vector<uint8_t>>();
  o.capture = [runtime, pixels, ui](rcomp::rexglue::CapturedFrame& out) {
    return CaptureNative(runtime, out, *pixels, *ui);
  };
  g->companion = std::make_unique<rcomp::rexglue::Companion>(std::move(o));
  g->companion->OnCreateDialogs(drawer);
  g->companion->OnModuleLaunched(runtime);

  // Replay the persisted values so a restart does not blank them.
  {
    std::lock_guard<std::mutex> lock(g->mu);
    ReplayPersisted();
  }
  if (REXCVAR_GET(companion_cloud_saves)) StartCloudSaves(user_data_root, dir);
  rcomp_set_variant(IsPs3Target() ? "ps3" : "360");
  rcomp_set_fetch_callback(
      [](void*, int what, int ok) { (what == 0 ? g_fetch_catalogue : g_fetch_state) = ok ? 1 : 0; },
      nullptr);
  rcomp_set_request_handler(
      "party",
      [](void*, const char* id, const char*, const char*) {
        std::string json;
        {
          std::lock_guard<std::mutex> lock(g->mu);
          json = g->party_json;
        }
        rcomp_respond(id, 1, json.c_str());
      },
      nullptr);
  if (auto* reg = runtime->mod_registry()) {
    Subscribe(reg);
    reg->RegisterTick([] { Tick(); });
  }
  REXLOG_INFO("[companion] bound, server {}", REXCVAR_GET(companion_server_url));
}

void ShutdownCompanionSystem() {
  if (!g) return;
  State* s = g;
  {
    std::lock_guard<std::mutex> lock(s->mu);
    Save(true);
  }
  StopCloudSaves();
  s->companion.reset();
  // Leaked on purpose: late guest-thread events may still look at g.
}

void NotifyCompanionSaveLoaded() { g_save_loaded = true; }

void ToggleCompanionDialog() {
  if (g && g->companion) g->companion->ToggleDialog();
}

CompanionPairing GetCompanionPairing() {
  CompanionPairing out;
  rcomp_pair_info pi{};
  if (!g || !g->companion || rcomp_pair_get(&pi) != RCOMP_OK) return out;
  out.available = true;
  out.paired = pi.state == RCOMP_PAIR_PAIRED;
  out.failed = pi.state == RCOMP_PAIR_EXPIRED || pi.state == RCOMP_PAIR_ERROR;
  if (pi.state == RCOMP_PAIR_PENDING && pi.code[0] && pi.url[0]) {
    out.url = pi.url;
    out.code = pi.code;
  }
  return out;
}

void BeginCompanionPairing() {
  if (g && g->companion) rcomp_pair_begin();
}

void UnpairCompanion() {
  if (g && g->companion) rcomp_unpair();
}

void OpenCompanionLink(const std::string& url) {
  if (!url.empty()) SDL_OpenURL(url.c_str());
}

std::vector<uint8_t> CompanionQrModules(const std::string& text, int* size) {
  constexpr int kMaxSide = 177;
  std::vector<uint8_t> modules(kMaxSide * kMaxSide);
  int side = 0;
  if (rcomp_qr_encode(text.c_str(), modules.data(), kMaxSide, &side) != RCOMP_OK || side <= 0) {
    return {};
  }
  modules.resize(static_cast<size_t>(side) * side);
  *size = side;
  return modules;
}

}  // namespace eternalsonata
