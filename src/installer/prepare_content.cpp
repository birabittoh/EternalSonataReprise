#include "prepare_content.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <locale>
#include <ostream>
#include <stdexcept>
#include <string_view>

#include "install_pipeline.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace eternalsonata {
namespace {
namespace fs = std::filesystem;
constexpr const char* kOwner = ".eternalsonata-content";
// Written by earlier builds; still accepted, never written.
constexpr const char* kLegacyOwner = ".recomplauncher-content";
constexpr const char* kOwnerText = "EternalSonataReprise content v1\n";
// Follows kOwnerText in the marker: the release the content came from.
constexpr const char* kReleaseKey = "release ";
constexpr const char* kLock = ".lock";

fs::path FromUtf8(std::string_view value) {
  return fs::path(std::u8string(value.begin(), value.end()));
}

std::string Utf8(const fs::path& path) {
  const auto text = path.u8string();
  return std::string(text.begin(), text.end());
}

bool Contains(const fs::path& parent, const fs::path& child) {
  // Ask the filesystem too: Windows and typical macOS volumes are case
  // insensitive, and different spellings can name the same directory.
  for (fs::path at = child; !at.empty(); at = at.parent_path()) {
    std::error_code ec;
    if (parent == at || fs::equivalent(parent, at, ec)) return true;
    if (at == at.parent_path()) break;
  }
  return false;
}

std::string OwnerText(const fs::path& dir) {
  std::error_code ec;
  std::ifstream in(dir / (fs::exists(dir / kOwner, ec) ? kOwner : kLegacyOwner),
                   std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), {});
}

bool Owned(const fs::path& dir) { return OwnerText(dir).starts_with(kOwnerText); }

// The release recorded in the marker; empty for content from earlier builds.
std::string PreparedRelease(const fs::path& dir) {
  std::string text = OwnerText(dir);
  if (!text.starts_with(kOwnerText)) return {};
  text.erase(0, std::string_view(kOwnerText).size());
  if (!text.starts_with(kReleaseKey)) return {};
  text.erase(0, std::string_view(kReleaseKey).size());
  return text.substr(0, text.find('\n'));
}

// Complete content this tool prepared, which the game plays as it is.
bool Prepared(const fs::path& dir) {
  std::error_code ec;
  return !fs::is_symlink(fs::symlink_status(dir, ec)) && fs::is_directory(dir, ec) &&
         Owned(dir) && IsGameDirectory(dir) && !NeedsConversion(dir) && !NeedsPatching(dir) &&
         !IsOutdated(dir);
}

// Held by the setup that owns a transaction. The OS drops it when that process
// dies, which is how a later setup tells an abandoned transaction from a live one.
class TransactionLock {
 public:
  TransactionLock() = default;
  TransactionLock(const TransactionLock&) = delete;
  TransactionLock& operator=(const TransactionLock&) = delete;
  ~TransactionLock() { Release(); }

  bool Acquire(const fs::path& path) {
    Release();
#ifdef _WIN32
    handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    return handle_ != INVALID_HANDLE_VALUE;
#else
    fd_ = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ >= 0 && flock(fd_, LOCK_EX | LOCK_NB) == 0) return true;
    Release();
    return false;
#endif
  }

  // Before removing the transaction: Windows cannot delete an open file.
  void Release() {
#ifdef _WIN32
    if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    handle_ = INVALID_HANDLE_VALUE;
#else
    if (fd_ >= 0) close(fd_);
    fd_ = -1;
#endif
  }

 private:
#ifdef _WIN32
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
  int fd_ = -1;
#endif
};

// Cleans up a transaction a killed setup left behind, putting the previous copy
// back if it was moved aside. Unmarked or live transactions are kept.
bool RecoverTransaction(const fs::path& transaction, const fs::path& destination) {
  std::error_code ec;
  if (fs::is_symlink(fs::symlink_status(transaction, ec)) ||
      !fs::is_directory(transaction, ec) || !Owned(transaction))
    return false;
  TransactionLock lock;
  if (!lock.Acquire(transaction / kLock)) return false;
  const fs::path old = transaction / "old";
  if (fs::exists(old, ec) && !fs::exists(destination, ec)) {
    fs::rename(old, destination, ec);
    if (ec) return false;
  }
  lock.Release();
  fs::remove_all(transaction, ec);
  return !ec;
}

void CopySource(const fs::path& source, const fs::path& dest) {
  fs::create_directories(dest);
  for (const auto& entry : fs::recursive_directory_iterator(source)) {
    const auto status = entry.symlink_status();
    if (fs::is_symlink(status) || (!fs::is_directory(status) && !fs::is_regular_file(status)))
      throw std::runtime_error("Game folders must contain regular files and directories only.");
    const fs::path target = dest / entry.path().lexically_relative(source);
    if (fs::is_directory(status))
      fs::create_directories(target);
    else
      fs::copy_file(entry.path(), target);
  }
}

std::string OneLine(std::string text) {
  std::replace(text.begin(), text.end(), '\n', ' ');
  std::replace(text.begin(), text.end(), '\r', ' ');
  return text;
}

class Progress {
 public:
  explicit Progress(std::ostream& out) : out_(out) { out_.imbue(std::locale::classic()); }
  void Report(double fraction, const std::string& text) {
    value_ = std::max(value_, std::clamp(fraction, 0.0, 1.0));
    out_ << "progress " << std::fixed << std::setprecision(3) << value_ << ' '
         << OneLine(text) << std::endl;
  }
 private:
  std::ostream& out_;
  double value_ = 0;
};
}  // namespace

std::string PrepareContent(const fs::path& source_path, const fs::path& destination_path,
                           std::ostream& out) {
  fs::path transaction;
  fs::path destination;
  bool moved_old = false;
  bool published = false;
  bool transaction_created = false;
  TransactionLock lock;
  try {
    destination = fs::weakly_canonical(fs::absolute(destination_path));
    if (destination == destination.root_path() || destination.filename().empty())
      return "The source and destination must be separate folders.";
    Progress progress(out);
    // A setup that was cancelled or killed first, restoring what it moved aside.
    {
      fs::path leftover = destination;
      leftover += ".preparing";
      std::error_code ec;
      if (fs::exists(fs::symlink_status(leftover, ec)) && RecoverTransaction(leftover, destination))
        progress.Report(0, "Cleaned up an interrupted setup");
    }
    // Run again after every new release, without the player's copy once the
    // launcher has seen it set up: content prepared earlier is kept as it is.
    const bool prepared =
        !fs::is_symlink(fs::symlink_status(destination_path)) && Prepared(destination);
    if (source_path.empty()) {
      if (!prepared)
        return "Your copy of the game is needed to set it up again.";
      // Content from earlier builds has only the old marker: write the one the
      // launcher waits for, without a release, so a run with a copy still
      // prepares it again once.
      if (!fs::exists(destination / kOwner)) {
        const fs::path temporary = destination / (std::string(kOwner) + ".tmp");
        {
          std::ofstream marker(temporary, std::ios::binary | std::ios::trunc);
          marker << kOwnerText;
          marker.close();
          if (!marker) throw std::runtime_error("Could not record the prepared content.");
        }
        fs::rename(temporary, destination / kOwner);
      }
      progress.Report(1, "Already set up");
      return {};
    }
    const fs::path source = fs::canonical(source_path);
    if (destination == destination.root_path() || destination.filename().empty() ||
        Contains(source, destination) || Contains(destination, source))
      return "The source and destination must be separate folders.";
    // Never replace a hand-managed install or follow its directory symlink.
    if (fs::is_symlink(fs::symlink_status(destination_path)))
      return "The destination must not be a symbolic link.";
    if (fs::exists(destination) && (!fs::is_directory(destination) || !Owned(destination)))
      return "The destination already exists and was not prepared by RecompLauncher.";

    progress.Report(0, "Identifying your copy");
    const SourceInfo info = IdentifySource(Utf8(source));
    if (!info.error.empty())
      return info.error;
    if (info.id.empty())
      return "This copy could not be identified as a supported Eternal Sonata release.";
    if (IsOutdated(source))
      return "This folder was converted by an older version. Select the original dump again.";
    // The same release prepared before: nothing to copy again.
    if (prepared && PreparedRelease(destination) == info.id) {
      progress.Report(1, "Already set up");
      return {};
    }

    fs::create_directories(destination.parent_path());
    transaction = destination;
    transaction += ".preparing";
    // Atomic reservation: a live setup or an unmarked folder is never removed.
    if (!fs::create_directory(transaction)) {
      transaction.clear();
      return "A previous setup is still present. Keep it for recovery or move it aside and retry.";
    }
    const fs::path staged = transaction / "new";
    transaction_created = true;
    if (!lock.Acquire(transaction / kLock))
      throw std::runtime_error("Could not lock the setup folder.");
    {
      std::ofstream marker(transaction / kOwner, std::ios::binary);
      marker << kOwnerText;
      marker.close();
      if (!marker) throw std::runtime_error("Could not record the setup folder.");
    }
    const fs::path extracted = ExtractedSource(Utf8(source));
    const uint64_t copy_bytes = [&] {
      uint64_t size = 0;
      if (!extracted.empty())
        for (const auto& entry : fs::recursive_directory_iterator(extracted))
          if (entry.is_regular_file()) size += entry.file_size();
      return size;
    }();
    const auto space = fs::space(transaction);
    if (space.available < info.required_bytes + copy_bytes)
      throw std::runtime_error("There is not enough free space to prepare this copy safely.");
    if (!extracted.empty()) {
      progress.Report(0.02, "Copying game files");
      CopySource(extracted, staged);
    }
    int phase = 0;
    InstallHooks hooks;
    hooks.phase = [&](Phase current, PhaseState state) {
      phase = static_cast<int>(current);
      progress.Report(0.1 + 0.8 * (phase + (state == PhaseState::kDone ||
                                           state == PhaseState::kSkipped ? 1 : 0)) / 3.0,
                      PhaseName(current));
    };
    hooks.progress = [&](const std::string& title, float fraction, const std::string&) {
      progress.Report(0.1 + 0.8 * (phase + (std::isfinite(fraction) ?
                         std::clamp(double(fraction), 0.0, 1.0) : 0.0)) / 3.0, title);
    };
    fs::path ready;
    const std::string error = Install(extracted.empty() ? Utf8(source) : Utf8(staged),
                                      staged, hooks, ready);
    if (!error.empty()) throw std::runtime_error(error);
    if (!IsGameDirectory(ready) || NeedsConversion(ready) || NeedsPatching(ready) || IsOutdated(ready))
      throw std::runtime_error("The prepared game files are incomplete.");
    {
      std::ofstream marker(staged / kOwner, std::ios::binary);
      marker << kOwnerText << kReleaseKey << info.id << '\n';
      marker.close();
      if (!marker) throw std::runtime_error("Could not record the prepared content.");
    }
    progress.Report(0.95, "Activating game files");
    if (fs::exists(destination)) {
      if (fs::is_symlink(fs::symlink_status(destination)) || !Owned(destination))
        throw std::runtime_error("The destination changed during setup. Its files were kept.");
      fs::rename(destination, transaction / "old");
      moved_old = true;
    }
    fs::rename(staged, destination);
    published = true;
    // Only the transaction created by this invocation is cleaned up.
    std::error_code ec;
    lock.Release();
    fs::remove_all(transaction, ec);
    if (ec) out << "Prepared content is ready; previous files remain in the .preparing folder.\n";
    progress.Report(1, "Ready to play");
    return {};
  } catch (const std::exception& error) {
    std::error_code ec;
    lock.Release();
    if (moved_old && !published) {
      fs::rename(transaction / "old", destination, ec);
      // Preserve the previous version if rollback itself fails.
      if (ec) return std::string(error.what()) + " Previous content is in " + Utf8(transaction);
    }
    if (transaction_created && !published) fs::remove_all(transaction, ec);
    return error.what();
  }
}

namespace {
// RecompLauncher lists the Xbox 360 and PS3 copies as two games of one
// release. Each is prepared into a folder of its own under the destination.
struct Console {
  const char* flag;
  const char* input;
  const char* folder;
  const char* release_prefix;
  const char* refusal;
};
constexpr Console kConsoles[] = {
    {"--source-360", "x360", "360", "360-",
     "This is a PS3 copy of the game. Set it up in the PS3 version instead."},
    {"--source-ps3", "ps3", "ps3", "ps3-",
     "This is an Xbox 360 copy of the game. Set it up in the Xbox 360 version instead."},
};
// Written again after every successful run with --per-console, so the
// launcher sees the run finish.
constexpr const char* kConsolesMarker = ".eternalsonata-games";
constexpr const char* kConsolesText = "EternalSonataReprise games v1\n";

std::string WriteConsolesMarker(const fs::path& destination) {
  std::string text = kConsolesText;
  std::error_code ec;
  for (const Console& console : kConsoles)
    if (fs::is_directory(destination / console.folder, ec)) text += std::string(console.folder) + '\n';
  const fs::path marker = destination / kConsolesMarker;
  fs::path temporary = marker;
  temporary += ".tmp";
  {
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    file << text;
    file.close();
    if (!file) return "Could not record the prepared content.";
  }
  fs::rename(temporary, marker, ec);
  if (ec) {
    fs::remove(marker, ec);
    fs::rename(temporary, marker, ec);
  }
  return ec ? "Could not record the prepared content." : "";
}

// With a copy: only its own console's copy, into that console's folder.
// Without one: every console folder present must still be complete.
int PreparePerConsole(const Console* console, const fs::path& source,
                      const fs::path& destination, std::ostream& out, std::ostream& err) {
  std::string error;
  if (console) {
    SourceInfo info;
    try {
      info = IdentifySource(Utf8(source));
    } catch (const std::exception& e) {
      info.error = e.what();
    }
    std::string wrong = info.error;
    if (wrong.empty() && info.id.empty())
      wrong = "This copy could not be identified as a supported Eternal Sonata release.";
    else if (wrong.empty() && !info.id.starts_with(console->release_prefix))
      wrong = console->refusal;
    if (!wrong.empty()) {
      out << "wrong-input " << console->input << ' ' << OneLine(wrong) << std::endl;
      err << OneLine(wrong) << std::endl;
      return 1;
    }
    error = PrepareContent(source, destination / console->folder, out);
  } else {
    bool any = false;
    for (const Console& each : kConsoles) {
      const fs::path folder = destination / each.folder;
      fs::path transaction = folder;
      transaction += ".preparing";
      std::error_code ec;
      if (!fs::exists(fs::symlink_status(folder, ec)) &&
          !fs::exists(fs::symlink_status(transaction, ec)))
        continue;
      any = true;
      error = PrepareContent({}, folder, out);
      if (!error.empty()) break;
    }
    if (!any) error = "Your copy of the game is needed to set it up again.";
  }
  if (error.empty()) error = WriteConsolesMarker(destination);
  if (!error.empty()) { err << OneLine(error) << std::endl; return 1; }
  return 0;
}
}  // namespace

int PrepareContentCommand(int argc, char** argv, std::ostream& out, std::ostream& err) {
  bool requested = false;
  for (int i = 1; i < argc; ++i) requested |= std::string_view(argv[i]) == "--prepare-content";
  if (!requested) return -1;
  fs::path source, destination;
  // --source-360 or --source-ps3, which RecompLauncher passes for one game.
  const Console* console = nullptr;
  bool per_console = false;
  bool invalid = false;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--prepare-content") continue;
    if (arg == "--per-console") { per_console = true; continue; }
    // Also --source=<path>, which a launcher can leave out as one argument.
    const size_t equals = arg.find('=');
    const std::string_view name = arg.substr(0, equals);
    const Console* named = nullptr;
    for (const Console& each : kConsoles)
      if (name == each.flag) named = &each;
    if ((name == "--source" || name == "--destination" || named) &&
        (equals != std::string_view::npos || i + 1 < argc)) {
      fs::path& value = name == "--destination" ? destination : source;
      const std::string_view text =
          equals != std::string_view::npos ? arg.substr(equals + 1) : std::string_view(argv[++i]);
      if (!value.empty() || text.empty() || text.starts_with("--")) { invalid = true; break; }
      value = FromUtf8(text);
      if (named) console = named;
    } else { invalid = true; break; }
  }
  if (console) per_console = true;
  // --source goes straight into the destination; the console sources only
  // with --per-console.
  if (per_console && !source.empty() && !console) invalid = true;
  // Without --source, only content prepared earlier is checked.
  if (invalid || destination.empty()) {
    err << "Usage: --prepare-content [--source <disc-or-folder>] --destination <managed-folder>\n"
           "       --prepare-content --per-console [--source-360 <copy> | --source-ps3 <copy>]"
           " --destination <managed-folder>\n";
    return 2;
  }
  if (per_console) return PreparePerConsole(console, source, destination, out, err);
  const std::string error = PrepareContent(source, destination, out);
  if (!error.empty()) { err << OneLine(error) << std::endl; return 1; }
  return 0;
}
}  // namespace eternalsonata
