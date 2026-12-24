// eternalsonata - The save slots on the companion server.
//
// Each slot travels as the zip the Saves page exports and imports, without the
// thumbnail, which the picture inside the save gives back. The client library
// compares slots by their bytes, so the zip of a save is always the same one:
// entries sorted, no times.
//
// Installing swaps the slot's files under SaveContentMutex. The game reads the
// slots anew each time its save or load menu opens.

#include "cloud_saves.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <rcomp/rcomp.h>
#include <rex/filesystem.h>
#include <rex/logging.h>

#include "installer/save_slots.h"
#include "save_system.h"

namespace eternalsonata {
namespace {

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

constexpr const char* kData = "savedata.txt";
constexpr const char* kRecord = "reprise.txt";

struct Worker {
  fs::path root;
  fs::path dir;
  std::thread thread;
  std::mutex mutex;
  std::condition_variable wake;
  bool stop = false;
  std::array<bool, kSaveSlotCount> dirty{};
  bool paired = false;
};
Worker* g_worker = nullptr;

Bytes Read(const fs::path& path) {
  std::ifstream f(path, std::ios::binary);
  return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

bool Write(const fs::path& path, const void* data, size_t size) {
  std::ofstream f(path, std::ios::binary | std::ios::trunc);
  return f.write(static_cast<const char*>(data), std::streamsize(size)) && f.flush();
}

uint32_t Get(const Bytes& b, size_t at, int n) {
  uint32_t v = 0;
  for (int i = 0; i < n; ++i)
    v |= uint32_t(b[at + size_t(i)]) << (8 * i);
  return v;
}

void Put(Bytes& b, uint32_t v, int n) {
  for (int i = 0; i < n; ++i)
    b.push_back(uint8_t(v >> (8 * i)));
}

// The same archive with its entries sorted by name and dated 1980. Empty when
// it cannot be read.
Bytes NormalizeZip(const Bytes& in) {
  constexpr size_t kEnd = 22;
  constexpr size_t kCentral = 46;
  constexpr size_t kLocal = 30;
  constexpr uint32_t kDate = 0x0021;
  struct Entry {
    std::string name;
    uint32_t method, crc, packed, size;
    size_t data;
  };
  if (in.size() < kEnd || Get(in, in.size() - kEnd, 4) != 0x06054B50)
    return {};
  const uint32_t count = Get(in, in.size() - kEnd + 10, 2);
  size_t at = Get(in, in.size() - kEnd + 16, 4);
  std::vector<Entry> entries;
  for (uint32_t i = 0; i < count; ++i) {
    if (at + kCentral > in.size() || Get(in, at, 4) != 0x02014B50)
      return {};
    const size_t name = Get(in, at + 28, 2);
    const size_t local = Get(in, at + 42, 4);
    if (at + kCentral + name > in.size() || local + kLocal > in.size())
      return {};
    Entry e;
    e.name.assign(in.begin() + std::ptrdiff_t(at + kCentral),
                  in.begin() + std::ptrdiff_t(at + kCentral + name));
    e.method = Get(in, at + 10, 2);
    e.crc = Get(in, at + 16, 4);
    e.packed = Get(in, at + 20, 4);
    e.size = Get(in, at + 24, 4);
    e.data = local + kLocal + Get(in, local + 26, 2) + Get(in, local + 28, 2);
    if (e.data + e.packed > in.size())
      return {};
    at += kCentral + name + Get(in, at + 30, 2) + Get(in, at + 32, 2);
    entries.push_back(std::move(e));
  }
  std::sort(entries.begin(), entries.end(),
            [](const Entry& a, const Entry& b) { return a.name < b.name; });
  Bytes out;
  Bytes central;
  const auto fields = [](Bytes& b, const Entry& e) {
    Put(b, 20, 2);  // version needed
    Put(b, 0, 2);   // flags
    Put(b, e.method, 2);
    Put(b, 0, 2);
    Put(b, kDate, 2);
    Put(b, e.crc, 4);
    Put(b, e.packed, 4);
    Put(b, e.size, 4);
    Put(b, uint32_t(e.name.size()), 2);
    Put(b, 0, 2);  // extra
  };
  for (const Entry& e : entries) {
    const uint32_t offset = uint32_t(out.size());
    Put(out, 0x04034B50, 4);
    fields(out, e);
    out.insert(out.end(), e.name.begin(), e.name.end());
    out.insert(out.end(), in.begin() + std::ptrdiff_t(e.data),
               in.begin() + std::ptrdiff_t(e.data + e.packed));
    Put(central, 0x02014B50, 4);
    Put(central, 20, 2);
    fields(central, e);
    Put(central, 0, 2);  // comment
    Put(central, 0, 2);  // disk
    Put(central, 0, 2);  // attributes
    Put(central, 0, 4);
    Put(central, offset, 4);
    central.insert(central.end(), e.name.begin(), e.name.end());
  }
  const uint32_t start = uint32_t(out.size());
  out.insert(out.end(), central.begin(), central.end());
  Put(out, 0x06054B50, 4);
  Put(out, 0, 4);
  Put(out, uint32_t(entries.size()), 2);
  Put(out, uint32_t(entries.size()), 2);
  Put(out, uint32_t(central.size()), 4);
  Put(out, start, 4);
  Put(out, 0, 2);
  return out;
}

int64_t WrittenAt(const fs::path& path) {
  std::error_code ec;
  const auto t = fs::last_write_time(path, ec);
  if (ec)
    return 0;
  const auto age = fs::file_time_type::clock::now() - t;
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch() - age)
      .count();
}

// False when the slot could not be read; `zip` stays empty for an empty slot.
bool PackSlot(int slot, Bytes& zip, int64_t& written_at) {
  Worker& w = *g_worker;
  const fs::path from = SaveSlotDirectory(w.root, slot);
  Bytes data;
  Bytes record;
  {
    std::lock_guard<std::mutex> content(SaveContentMutex());
    std::error_code ec;
    if (!fs::exists(from / kData, ec))
      return !ec;
    data = Read(from / kData);
    record = Read(from / kRecord);
    written_at = WrittenAt(from / kData);
  }
  if (data.empty())
    return false;
  std::error_code ec;
  const fs::path staging = w.dir / "staging";
  const fs::path archive = w.dir / "slot.zip";
  fs::remove_all(staging, ec);
  fs::create_directories(staging, ec);
  std::string error;
  if (Write(staging / kData, data.data(), data.size()) &&
      (record.empty() || Write(staging / kRecord, record.data(), record.size())) &&
      rex::filesystem::CreateZip(staging, archive, error))
    zip = NormalizeZip(Read(archive));
  fs::remove_all(staging, ec);
  fs::remove(archive, ec);
  if (zip.empty())
    REXLOG_WARN("[companion] cloud save: slot {} not packed {}", slot + 1, error);
  return !zip.empty();
}

bool UnpackSlot(const Bytes& zip, PreparedSave& save) {
  Worker& w = *g_worker;
  std::error_code ec;
  const fs::path staging = w.dir / "staging";
  const fs::path archive = w.dir / "slot.zip";
  fs::remove_all(staging, ec);
  std::string error;
  if (Write(archive, zip.data(), zip.size()) &&
      rex::filesystem::ExtractZip(archive, staging, error)) {
    // Taken as they are: an import's conversion would make another save of it.
    save.savedata = Read(staging / kData);
    const Bytes record = Read(staging / kRecord);
    save.record.assign(record.begin(), record.end());
  }
  fs::remove_all(staging, ec);
  fs::remove(archive, ec);
  return IsSaveData(save.savedata);
}

void Report(int slot) {
  Bytes zip;
  int64_t written_at = 0;
  if (!PackSlot(slot, zip, written_at))
    return;
  if (const int rc = rcomp_save_slot_set_local(slot, zip.data(), zip.size(), written_at); rc != RCOMP_OK)
    REXLOG_WARN("[companion] cloud save: slot {} not reported ({})", slot + 1, rc);
}

// The save another device made in this slot, or one restored in the app.
void Install(int slot) {
  Worker& w = *g_worker;
  size_t size = 0;
  if (rcomp_save_slot_take(slot, nullptr, 0, &size) != RCOMP_ERR_LIMIT || !size)
    return;
  Bytes zip(size);
  if (rcomp_save_slot_take(slot, zip.data(), zip.size(), &size) != 1)
    return;
  PreparedSave save;
  if (!UnpackSlot(zip, save)) {
    REXLOG_WARN("[companion] cloud save: slot {} is not a save", slot + 1);
    return;
  }
  // The save it takes the place of is on the server too; this copy is at hand.
  Bytes old;
  int64_t old_at = 0;
  if (!PackSlot(slot, old, old_at))
    return;
  if (!old.empty()) {
    std::error_code ec;
    fs::create_directories(w.dir / "replaced", ec);
    if (!Write(w.dir / "replaced" / SaveSlotExportName(slot), old.data(), old.size())) {
      REXLOG_WARN("[companion] cloud save: slot {} kept, no copy could be made of it", slot + 1);
      return;
    }
  }
  std::string error;
  {
    std::lock_guard<std::mutex> content(SaveContentMutex());
    {
      // Saved in meanwhile: that save goes up first.
      std::lock_guard<std::mutex> lock(w.mutex);
      if (w.dirty[size_t(slot)])
        return;
    }
    error = WriteSaveSlot(w.root, slot, save);
  }
  if (!error.empty()) {
    REXLOG_ERROR("[companion] cloud save: slot {} not installed: {}", slot + 1, error);
    return;
  }
  REXLOG_INFO("[companion] cloud save: slot {} installed", slot + 1);
  rcomp_save_slot_set_local(slot, zip.data(), zip.size(), 0);
}

void ReportDirty() {
  Worker& w = *g_worker;
  for (int slot = 0; slot < kSaveSlotCount; ++slot) {
    {
      std::lock_guard<std::mutex> lock(w.mutex);
      if (!w.dirty[size_t(slot)])
        continue;
      w.dirty[size_t(slot)] = false;
    }
    Report(slot);
  }
}

void Run() {
  Worker& w = *g_worker;
  std::unique_lock<std::mutex> lock(w.mutex);
  while (!w.stop) {
    // Every slot is told anew after pairing: nothing is read before it.
    const bool paired = rcomp_is_paired() == 1;
    if (paired && !w.paired)
      w.dirty.fill(true);
    w.paired = paired;
    if (paired) {
      lock.unlock();
      ReportDirty();
      for (int slot = 0; slot < kSaveSlotCount; ++slot) {
        rcomp_save_status status{};
        if (rcomp_save_slot_get_status(slot, &status) == RCOMP_OK && status.state == RCOMP_SAVE_NEWER)
          Install(slot);
      }
      lock.lock();
    }
    w.wake.wait_for(lock, std::chrono::seconds(1), [&w] { return w.stop; });
  }
}

}  // namespace

std::mutex& SaveContentMutex() {
  static std::mutex mutex;
  return mutex;
}

void StartCloudSaves(const fs::path& user_data_root, const fs::path& work_dir) {
  if (g_worker || rcomp_save_set_slots(kSaveSlotCount) != RCOMP_OK)
    return;
  g_worker = new Worker();
  g_worker->root = user_data_root;
  g_worker->dir = work_dir / "cloud";
  std::error_code ec;
  fs::create_directories(g_worker->dir, ec);
  g_worker->thread = std::thread(Run);
}

void StopCloudSaves() {
  if (!g_worker || !g_worker->thread.joinable())
    return;
  {
    std::lock_guard<std::mutex> lock(g_worker->mutex);
    g_worker->stop = true;
  }
  g_worker->wake.notify_all();
  g_worker->thread.join();
  // Leaked on purpose, as the companion's state: a late save may still notify.
  if (g_worker->paired)
    ReportDirty();
}

void NotifyCloudSaveWritten(int slot) {
  if (!g_worker || slot < 0 || slot >= kSaveSlotCount)
    return;
  std::lock_guard<std::mutex> lock(g_worker->mutex);
  g_worker->dirty[size_t(slot)] = true;
}

}  // namespace eternalsonata
