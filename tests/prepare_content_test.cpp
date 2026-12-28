// Test the real transaction filesystem and CLI with a fake installer boundary.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "prepare_content.h"
#include "install_pipeline.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cctype>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
namespace fs = std::filesystem;
namespace {
bool fail_install = false, unknown_source = false, dirty_output = false;
std::function<void()> during_install;
fs::path changed_destination;
int installs = 0, identifies = 0;
// Empty: every call identifies another release, so each run copies again.
std::string source_id;
fs::path Path(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }
std::string Text(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), {}};
}
void Write(const fs::path& p, const std::string& s) {
  fs::create_directories(p.parent_path());
  std::ofstream(p, std::ios::binary) << s;
}
int Command(std::vector<std::string> args, std::string* printed = nullptr) {
  std::vector<char*> argv;
  for (auto& arg : args) argv.push_back(arg.data());
  std::ostringstream out, err;
  const int result = eternalsonata::PrepareContentCommand(int(argv.size()), argv.data(), out, err);
  if (result == 1) std::cerr << err.str();
  if (printed) *printed = out.str();
  return result;
}
}
namespace eternalsonata {
bool SameFileName(std::string_view a, std::string_view b) {
  return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
      [](unsigned char x, unsigned char y) { return std::tolower(x) == std::tolower(y); });
}
SourceInfo IdentifySource(const std::string&) {
  SourceInfo info;
  if (!unknown_source) info.id = source_id.empty() ? "360-pal-" + std::to_string(++identifies) : source_id;
  return info;
}
bool IsGameDirectory(const fs::path& p) { return fs::is_regular_file(p / "index.vmtoc"); }
bool NeedsConversion(const fs::path&) { return dirty_output; }
bool NeedsPatching(const fs::path&) { return false; }
bool IsOutdated(const fs::path&) { return false; }
fs::path ExtractedSource(const std::string& s) { return fs::is_directory(Path(s)) ? Path(s) : fs::path(); }
const char* PhaseName(Phase) { return "Preparing"; }
std::string Install(const std::string& picked, const fs::path& dest, const InstallHooks& hooks,
                    fs::path& ready) {
  ++installs;
  if (during_install) during_install();
  assert(hooks.progress);
  hooks.phase(Phase::kExtract, PhaseState::kActive);
  hooks.progress("Extracting\nfiles", 0.5f, {});
  if (fs::is_directory(Path(picked))) {
    assert(fs::equivalent(Path(picked), dest));
    Write(dest / "original.txt", "patched");
  }
  Write(dest / "index.vmtoc", "ready");
  if (!changed_destination.empty())
    fs::remove(changed_destination / ".eternalsonata-content");
  ready = dest;
  return fail_install ? "injected installer failure" : "";
}
}
int main() {
  const auto base = fs::temp_directory_path() /
      ("reprise-prepare-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  assert(fs::create_directory(base));
  const auto source = base / "my dump", dest = base / "install" / "managed";
  Write(source / "original.txt", "original");
  std::ostringstream out;
  assert(eternalsonata::PrepareContent(source, dest, out).empty());
  assert(Text(source / "original.txt") == "original");
  assert(Text(dest / "original.txt") == "patched");
  assert(Text(dest / "index.vmtoc") == "ready");
  assert(out.str().find("progress 1.000 Ready to play") != std::string::npos);
  assert(out.str().find("Extracting\nfiles") == std::string::npos);
  {
    std::istringstream lines(out.str());
    std::string line;
    double last = 0;
    while (std::getline(lines, line)) {
      if (!line.starts_with("progress ")) continue;
      const double value = std::stod(line.substr(9));
      assert(value >= last && value >= 0 && value <= 1);
      last = value;
    }
    assert(last == 1);
  }
  assert(!fs::exists(dest.string() + ".preparing"));

  Write(dest / "old.txt", "old");
  assert(eternalsonata::PrepareContent(source, dest, out).empty());
  assert(!fs::exists(dest / "old.txt"));

  Write(dest / "keep.txt", "previous version");
  fail_install = true;
  assert(!eternalsonata::PrepareContent(source, dest, out).empty());
  assert(Text(dest / "keep.txt") == "previous version");
  assert(Text(source / "original.txt") == "original");
  assert(!fs::exists(dest.string() + ".preparing"));
  fail_install = false;
  dirty_output = true;
  assert(!eternalsonata::PrepareContent(source, dest, out).empty());
  assert(Text(dest / "keep.txt") == "previous version");
  dirty_output = false;

  unknown_source = true;
  assert(!eternalsonata::PrepareContent(source, dest, out).empty());
  unknown_source = false;
  // An external change to ownership during a long install is respected.
  changed_destination = dest;
  assert(!eternalsonata::PrepareContent(source, dest, out).empty());
  assert(Text(dest / "keep.txt") == "previous version");
  Write(dest / ".recomplauncher-content", "EternalSonataReprise content v1\n");
  changed_destination.clear();
  const auto personal = base / "personal";
  Write(personal / "keep.txt", "mine");
  assert(!eternalsonata::PrepareContent(source, personal, out).empty());
  assert(Text(personal / "keep.txt") == "mine");
  std::error_code link_error;
  fs::create_directory_symlink(personal, source / "linked", link_error);
  if (!link_error) {
    assert(!eternalsonata::PrepareContent(source, dest, out).empty());
    assert(Text(personal / "keep.txt") == "mine");
    fs::remove(source / "linked");
  }

  const auto transaction = fs::path(dest.string() + ".preparing");
  Write(transaction, "do not delete");
  assert(!eternalsonata::PrepareContent(source, dest, out).empty());
  assert(Text(transaction) == "do not delete");
  fs::remove(transaction);
  Write(transaction / "old" / "recovery", "keep");
  assert(!eternalsonata::PrepareContent(source, dest, out).empty());
  assert(Text(transaction / "old" / "recovery") == "keep");
  fs::remove_all(transaction);

  // A killed setup's marked transaction is cleaned up, restoring the copy it moved aside.
  const std::string owner = "EternalSonataReprise content v1\n";
  Write(transaction / ".recomplauncher-content", owner);
  Write(transaction / "new" / "partial", "partial");
  assert(eternalsonata::PrepareContent(source, dest, out).empty());
  assert(!fs::exists(transaction));
  Write(dest / "keep.txt", "previous version");
  Write(transaction / ".recomplauncher-content", owner);
  fs::rename(dest, transaction / "old");
  fail_install = true;
  assert(!eternalsonata::PrepareContent(source, dest, out).empty());
  fail_install = false;
  assert(Text(dest / "keep.txt") == "previous version");
  assert(!fs::exists(transaction));
  // A live setup's transaction is never touched.
  during_install = [&] {
    std::ostringstream inner;
    assert(!eternalsonata::PrepareContent(source, dest, inner).empty());
    assert(fs::exists(transaction / ".eternalsonata-content"));
  };
  assert(eternalsonata::PrepareContent(source, dest, out).empty());
  during_install = nullptr;
  assert(!eternalsonata::PrepareContent(source, source, out).empty());
  assert(!eternalsonata::PrepareContent(source, source / "child", out).empty());
  if (fs::exists(base / "MY DUMP"))
    assert(!eternalsonata::PrepareContent(source, base / "MY DUMP" / "child", out).empty());
  assert(!eternalsonata::PrepareContent(source, base, out).empty());
  assert(!eternalsonata::PrepareContent(base / "missing", dest, out).empty());

  // Run again after a release: the same copy, or none at all, copies nothing.
  const std::string marker = ".eternalsonata-content";
  source_id = "360-usa";
  assert(eternalsonata::PrepareContent(source, dest, out).empty());
  assert(Text(dest / marker) == owner + "release 360-usa\n");
  Write(dest / "kept.txt", "kept");
  int before = installs;
  std::ostringstream again;
  assert(eternalsonata::PrepareContent(source, dest, again).empty());
  assert(eternalsonata::PrepareContent({}, dest, again).empty());
  assert(installs == before && Text(dest / "kept.txt") == "kept");
  assert(again.str().find("progress 1.000 Already set up") != std::string::npos);
  // Another release copies again.
  source_id = "360-jp";
  assert(eternalsonata::PrepareContent(source, dest, out).empty());
  assert(installs == before + 1 && !fs::exists(dest / "kept.txt"));
  // Content from earlier builds is still owned and played; with the copy, it is
  // prepared again once, since the release it came from is not recorded.
  fs::remove(dest / marker);
  Write(dest / ".recomplauncher-content", owner);
  before = installs;
  {
    // The launcher's rerun after the update: it waits for the new marker.
    const auto d = dest.u8string();
    assert(Command({"game", "--prepare-content",
                    "--destination=" + std::string(d.begin(), d.end())}) == 0);
  }
  assert(installs == before && Text(dest / marker) == owner);
  assert(Text(dest / ".recomplauncher-content") == owner);
  assert(!fs::exists(dest / (marker + ".tmp")));
  assert(eternalsonata::PrepareContent({}, dest, out).empty());
  assert(installs == before);
  assert(eternalsonata::PrepareContent(source, dest, out).empty());
  assert(installs == before + 1 && Text(dest / marker) == owner + "release 360-jp\n");
  // Nothing prepared, or incomplete: the copy is needed.
  assert(!eternalsonata::PrepareContent({}, base / "absent", out).empty());
  dirty_output = true;
  assert(!eternalsonata::PrepareContent({}, dest, out).empty());
  dirty_output = false;
  // A setup killed while it had moved the content aside is undone without the copy.
  Write(transaction / marker, owner);
  fs::rename(dest, transaction / "old");
  before = installs;
  assert(eternalsonata::PrepareContent({}, dest, out).empty());
  assert(installs == before && fs::exists(dest / "index.vmtoc") && !fs::exists(transaction));
  {
    const auto d = dest.u8string(), s = source.u8string();
    const std::string destination(d.begin(), d.end()), from(s.begin(), s.end());
    assert(Command({"game", "--prepare-content", "--destination=" + destination}) == 0);
    assert(Command({"game", "--prepare-content", "--source=" + from,
                    "--destination", destination}) == 0);
    assert(installs == before);
    assert(Command({"game", "--prepare-content", "--source=", "--destination", destination}) == 2);
    assert(Command({"game", "--prepare-content", "--source=" + from}) == 2);
  }
  source_id.clear();

  const auto image = base / "disc.iso";
  Write(image, "fake disc");
  assert(eternalsonata::PrepareContent(image, dest, out).empty());
  assert(Text(image) == "fake disc");
  assert(Command({"game", "--fullscreen=true"}) == -1);
  assert(Command({"game", "--prepare-content"}) == 2);
  assert(Command({"game", "--prepare-content", "--source", "--destination"}) == 2);
  assert(Command({"game", "--prepare-content", "--source", "a", "--source", "b"}) == 2);
  assert(Command({"game", "--prepare-content", "--unexpected"}) == 2);

  const fs::path unicode = base / fs::path(u8"δοκιμή 日本語");
  Write(unicode / "original.txt", "original");
  const auto u = unicode.u8string(), d = dest.u8string();
  assert(Command({"game", "--prepare-content", "--source", std::string(u.begin(), u.end()),
                  "--destination", std::string(d.begin(), d.end())}) == 0);
  assert(Text(unicode / "original.txt") == "original");

  // RecompLauncher's two games: each console's copy in a folder of its own.
  {
    const auto games = base / "install" / "games";
    const auto g = games.u8string(), s = source.u8string();
    const std::string to = "--destination=" + std::string(g.begin(), g.end());
    const std::string from(s.begin(), s.end());
    const std::string done = ".eternalsonata-games", header = "EternalSonataReprise games v1\n";
    std::string printed;
    // Nothing set up yet: the copy is needed.
    assert(Command({"game", "--prepare-content", "--per-console", to}) == 1);
    assert(!fs::exists(games / done));
    source_id = "360-pal";
    assert(Command({"game", "--prepare-content", "--per-console", "--source-360=" + from, to}) == 0);
    assert(Text(games / "360" / "index.vmtoc") == "ready" && !fs::exists(games / "ps3"));
    assert(Text(games / done) == header + "360\n");
    Write(games / "360" / "kept.txt", "kept");
    // The other console's copy is refused for this game, and nothing changes.
    int before = installs;
    assert(Command({"game", "--prepare-content", "--per-console", "--source-ps3=" + from, to},
                   &printed) == 1);
    assert(printed.find("wrong-input ps3 ") != std::string::npos);
    assert(installs == before && !fs::exists(games / "ps3"));
    source_id = "ps3-usa";
    assert(Command({"game", "--prepare-content", "--per-console", "--source-360=" + from, to},
                   &printed) == 1);
    assert(printed.find("wrong-input x360 ") != std::string::npos);
    unknown_source = true;
    assert(Command({"game", "--prepare-content", "--per-console", "--source-ps3=" + from, to},
                   &printed) == 1);
    assert(printed.find("wrong-input ps3 ") != std::string::npos);
    unknown_source = false;
    assert(installs == before);
    // Setting up the PS3 copy leaves the Xbox 360 one as it is.
    assert(Command({"game", "--prepare-content", "--per-console", "--source-ps3=" + from, to}) == 0);
    assert(installs == before + 1 && Text(games / "ps3" / "index.vmtoc") == "ready");
    assert(Text(games / "360" / "kept.txt") == "kept");
    assert(Text(games / done) == header + "360\nps3\n");
    // The rerun after an update, without a copy: nothing is copied, and the
    // marker is written again.
    Write(games / done, "stale");
    before = installs;
    assert(Command({"game", "--prepare-content", "--per-console", to}, &printed) == 0);
    assert(installs == before && Text(games / done) == header + "360\nps3\n");
    assert(printed.find("progress 1.000 Already set up") != std::string::npos);
    assert(!fs::exists(games / (done + ".tmp")));
    // The same copy again copies nothing either.
    assert(Command({"game", "--prepare-content", "--per-console", "--source-ps3=" + from, to}) == 0);
    assert(installs == before);
    // Content an update can no longer play needs the copy again.
    dirty_output = true;
    assert(Command({"game", "--prepare-content", "--per-console", to}) == 1);
    dirty_output = false;
    // A killed setup of one console is undone without the copy.
    fs::rename(games / "ps3", games / "ps3.moved");
    Write(games / "ps3.preparing" / ".eternalsonata-content", owner);
    fs::rename(games / "ps3.moved", games / "ps3.preparing" / "old");
    assert(Command({"game", "--prepare-content", "--per-console", to}) == 0);
    assert(fs::exists(games / "ps3" / "index.vmtoc") && !fs::exists(games / "ps3.preparing"));
    // Content prepared straight into the destination is not either console's.
    const auto flat = dest.u8string();
    assert(Command({"game", "--prepare-content", "--per-console",
                    "--destination=" + std::string(flat.begin(), flat.end())}) == 1);
    assert(Command({"game", "--prepare-content", "--per-console", "--source=" + from, to}) == 2);
    assert(Command({"game", "--prepare-content", "--source-360=" + from, "--source-ps3=" + from,
                    to}) == 2);
    assert(Command({"game", "--prepare-content", "--source-360=", to}) == 2);
    source_id.clear();
  }
  // Only remove the unique directory created by this invocation.
  fs::remove_all(base);
  std::cout << "Content preparation transaction checks passed (" << installs << " installer calls).\n";
}
