// eternalsonata - Pure helpers of the companion integration: the small JSON
// reader for the counters file and the server state, the area slug rule, and
// the merge of the server state into the local counters. No engine or client
// dependencies, so a standalone harness can include it.
#pragma once

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace eternalsonata {
namespace companion {

struct Json {
  enum Kind { kNone, kNum, kStr, kObj, kArr, kBool } kind = kNone;
  int64_t num = 0;
  std::string str;
  std::map<std::string, Json> obj;
  std::vector<Json> arr;
};

// A forgiving parser for the files this module reads (its own counters file and
// the server's JSON); numbers may be fractional, floats round to the nearest.
struct JsonParser {
  const std::string& s;
  size_t i = 0;
  void Ws() {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
  }
  bool Str(std::string& out) {
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    out.clear();
    while (i < s.size() && s[i] != '"') {
      if (s[i] == '\\' && i + 1 < s.size()) {
        ++i;
        out += s[i] == 'n' ? '\n' : s[i];
      } else {
        out += s[i];
      }
      ++i;
    }
    if (i >= s.size()) return false;
    ++i;
    return true;
  }
  bool Lit(const char* word, Json& v, Json::Kind kind, int64_t num) {
    const std::string w(word);
    if (s.compare(i, w.size(), w) != 0) return false;
    i += w.size();
    v.kind = kind;
    v.num = num;
    return true;
  }
  bool Value(Json& v, int depth = 0) {
    Ws();
    if (i >= s.size() || depth > 8) return false;
    if (s[i] == '"') {
      v.kind = Json::kStr;
      return Str(v.str);
    }
    if (s[i] == '{') {
      v.kind = Json::kObj;
      ++i;
      Ws();
      if (i < s.size() && s[i] == '}') return ++i, true;
      for (;;) {
        Ws();
        std::string k;
        if (!Str(k)) return false;
        Ws();
        if (i >= s.size() || s[i++] != ':') return false;
        if (!Value(v.obj[k], depth + 1)) return false;
        Ws();
        if (i < s.size() && s[i] == ',') {
          ++i;
          continue;
        }
        if (i < s.size() && s[i] == '}') return ++i, true;
        return false;
      }
    }
    if (s[i] == '[') {
      v.kind = Json::kArr;
      ++i;
      Ws();
      if (i < s.size() && s[i] == ']') return ++i, true;
      for (;;) {
        v.arr.emplace_back();
        if (!Value(v.arr.back(), depth + 1)) return false;
        Ws();
        if (i < s.size() && s[i] == ',') {
          ++i;
          continue;
        }
        if (i < s.size() && s[i] == ']') return ++i, true;
        return false;
      }
    }
    if (s[i] == 't') return Lit("true", v, Json::kBool, 1);
    if (s[i] == 'f') return Lit("false", v, Json::kBool, 0);
    if (s[i] == 'n') return Lit("null", v, Json::kNone, 0);
    char* end = nullptr;
    const double d = std::strtod(s.c_str() + i, &end);
    if (end == s.c_str() + i) return false;
    v.kind = Json::kNum;
    v.num = static_cast<int64_t>(std::llround(d));
    i = static_cast<size_t>(end - s.c_str());
    return true;
  }
};

// Area key shared with the pack (tools/gen_pack.py area_slug): the place name
// before the first colon, lowercased, apostrophes dropped, other runs of
// non-alphanumerics as one underscore.
inline std::string AreaSlug(const std::string& name) {
  std::string out;
  bool gap = false;
  for (size_t k = 0; k < name.size() && name[k] != ':'; ++k) {
    const unsigned char c = static_cast<unsigned char>(name[k]);
    if (c == '\'') continue;
    if (std::isalnum(c) && c < 128) {
      if (gap && !out.empty()) out += '_';
      gap = false;
      out += static_cast<char>(std::tolower(c));
    } else {
      gap = true;
    }
  }
  return out;
}

struct SeedResult {
  bool ok = false;
  int milestones = 0;  // newly latched or raised
  int stats = 0;       // counters or area keys raised
};

// Merges the `{ok, state}` document of rcomp_get_server_state_json into the
// local counters by maximum, so nothing the server or the file already has is
// ever lowered. Plain stats (play time, gold, levels) are not seeded: they
// follow the loaded save.
inline SeedResult SeedFromServerState(const std::string& json,
                                      const std::vector<std::string>& counted,
                                      std::map<std::string, int64_t>& latched,
                                      std::map<std::string, int64_t>& counters,
                                      std::map<std::string, int64_t>& maxes,
                                      std::map<std::string, int64_t>& area_time) {
  SeedResult r;
  Json root;
  JsonParser p{json};
  if (!p.Value(root) || root.kind != Json::kObj) return r;
  auto st = root.obj.find("state");
  if (st == root.obj.end() || st->second.kind != Json::kObj) return r;
  r.ok = true;
  auto raise = [](std::map<std::string, int64_t>& m, const std::string& k, int64_t v) {
    auto [it, added] = m.emplace(k, v);
    if (added) return true;
    if (v <= it->second) return false;
    it->second = v;
    return true;
  };

  auto ms = st->second.obj.find("milestones");
  if (ms != st->second.obj.end() && ms->second.kind == Json::kObj) {
    for (const auto& [id, e] : ms->second.obj) {
      if (e.kind != Json::kObj) continue;
      auto done = e.obj.find("done");
      auto progress = e.obj.find("progress");
      auto at = e.obj.find("at");
      bool changed = false;
      if (done != e.obj.end() && done->second.num != 0 && !latched.count(id)) {
        latched[id] = at != e.obj.end() && at->second.kind == Json::kNum ? at->second.num : 0;
        changed = true;
      }
      if (progress != e.obj.end() && progress->second.num > 0)
        changed |= raise(maxes, id, progress->second.num);
      if (changed) ++r.milestones;
    }
  }

  auto stats = st->second.obj.find("stats");
  if (stats != st->second.obj.end() && stats->second.kind == Json::kObj) {
    for (const auto& id : counted) {
      auto it = stats->second.obj.find(id);
      if (it != stats->second.obj.end() && it->second.kind == Json::kNum && it->second.num > 0)
        r.stats += raise(counters, id, it->second.num) ? 1 : 0;
    }
    auto at = stats->second.obj.find("area_time");
    if (at != stats->second.obj.end() && at->second.kind == Json::kObj)
      for (const auto& [k, v] : at->second.obj)
        if (v.kind == Json::kNum && v.num > 0) r.stats += raise(area_time, k, v.num) ? 1 : 0;
  }
  return r;
}

}  // namespace companion
}  // namespace eternalsonata
