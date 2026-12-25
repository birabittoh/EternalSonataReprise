# RecompLauncher integration

The desktop release includes a format-1 manifest next to the executable.
RecompLauncher uses it instead of its built-in compatibility profile. This
includes direct startup, settings, a headless preparation step, known-disc
checksums, save locations and folder actions. Android uses its existing flow.

## One game in two editions

The manifest's `games` list shows the release as one game, **Eternal Sonata**,
in two editions: Xbox 360 (`x360`) and PS3 (`ps3`, which names `x360` in
`edition_of`). RecompLauncher 0.95 Beta 2 and later ask in Easy Setup which
edition the player owns; older launchers show the two as separate games. Each
edition asks only for its own copy (the `x360` or `ps3` input), is prepared
into a folder of its own and plays it with its own `--game_version`. Saves and
settings are shared, as they are without the launcher.

## Preparing a copy

Select an Xbox 360 disc image, a PS3 disc image, or an extracted game folder.
Europe, North America and Japan use the same identification and installation
pipeline as the game's own start screen. PS3 archives are unpacked and converted;
Xbox 360 regional data is patched when needed. The pipeline identifies the
executable against the supported releases before installing. A random folder
or disc is rejected, and so is the other console's copy: the setup prints
`wrong-input x360` or `wrong-input ps3` with the reason, and the launcher asks
for that copy again.

Encrypted PS3 images from Redump are decrypted with built in disc keys. Any
other encrypted image needs its matching `.dkey` or `.key` beside it, since
headless setup never opens a key picker. A folder converted by an older version must be replaced from the
original dump rather than silently accepted.

The launcher invokes, for the edition being set up:

```text
eternalsonata.exe --prepare-content --per-console --source-360=<disc-or-folder> --destination=<install>/assets/recomplauncher
eternalsonata.exe --prepare-content --per-console --source-ps3=<disc-or-folder> --destination=<install>/assets/recomplauncher
```

`--source-360` prepares into `<destination>/360` and `--source-ps3` into
`<destination>/ps3`, each exactly as `--source` prepares into the destination
itself, so setting one version up leaves the other as it is. Every successful
run writes `<destination>/.eternalsonata-games` again, the file the launcher
waits for. `--source=<disc-or-folder>` without `--per-console` still prepares
straight into the destination.

The launcher runs it again after every new release, with or without the
player's copy (`keeps_copy`). When the destination already holds complete
content from the same release, or no source is given and it holds complete
content, it prints `progress 1 Already set up` and exits with 0 without
copying anything. Without a source, `--per-console` checks every version
folder present. Only a different release, or content that is incomplete or
from an older conversion, is prepared again; without a source that exits with
1 so the launcher asks for the copy. Content set up before the two editions, straight
in `assets/recomplauncher`, is not either version's: the launcher asks for the
copy once more.

On Linux/macOS the executable is `eternalsonata`. This runs before SDL or the
graphics runtime initializes. It writes flushed `progress <0..1> <message>`
lines to stdout, diagnostics to stderr, and exits with 0 on success, 1 on an
installation failure, or 2 on invalid arguments. Normal game arguments still
use the SDK's original entry point.

Setup needs room for the complete new copy while the previous copy remains
available. Extracted sources are copied first, so conversion and patching
never change the player's files. Installation runs in a sibling `.preparing`
directory, then replaces only a destination carrying this tool's ownership
marker. Other existing folders are refused. Failed installs preserve the old
copy and remove only the transaction created by that invocation.

Setup holds a lock on its `.preparing` directory, which the OS releases if the
launcher cancels it or it times out. The next setup then removes that directory,
first moving its `old` copy back to the destination when the destination is
absent. A `.preparing` directory still locked by a running setup, or one without
the ownership marker, is refused and left alone. A failed rollback prints the
location of the previous files. Do not run setup while the game is using the
prepared directory.

Play passes `--show_start_screen=false --user_data_root=<install>/recompdata
--auto_update_enabled=false`, then the game's own
`--game_version=<install>/assets/recomplauncher/360` (or `/ps3`).
Command line cvars outrank `settings.toml` and are never saved, so this selects
the prepared version for that session without replacing the standalone library
selection.
Fullscreen and button prompts follow the game's existing settings and input
handling. Explicit in-game requests to revisit the start screen or resolve
blocking mods still work.

## Settings and saves

The launcher edits the existing friendly `settings.toml`, preserving unrelated
settings. Controls cover fullscreen, draw scale, frame rate, V-Sync, MSAA, FXAA,
texture filtering and intro logos. Windows release manifests also expose the
Direct3D 12/Vulkan backend choice. No unsupported Xenia graphics options are
advertised for the native renderer.

Under RecompLauncher, `--user_data_root` puts settings, saves and caches in
the launcher's data folder for the game (`{data}`, `<install>/recompdata`),
which it backs up and keeps through updates. Without it the game keeps using
Documents/eternalsonata on Windows and the SDK's data-home directory on
Linux/macOS (`XDG_DATA_HOME/eternalsonata`, default
`~/.local/share/eternalsonata`), or `<install>/user` with `portable.txt`.
`scripts/recomplauncher.py` adds the platform-specific parts when packaging.
RecompLauncher's save filter excludes caches. The manifest passes
`--auto_update_enabled=false`, so the game never checks for, downloads or
applies its own updates: the launcher installs every release.
macOS bundles carry the manifest in `Contents/MacOS`, alongside the executable.
Releases also ship a `-macos-<arch>.zip` with the `.app` and the manifest at
its top, which is what RecompLauncher installs; the `.dmg` is unchanged.

## Disc verification

The `x360` and `ps3` inputs' `dumps` record full-image size and CRC32 values from Redump metadata,
retrieved through the [Xbox 360 DAT](https://github.com/libretro/libretro-database/blob/master/metadat/redump/Microsoft%20-%20Xbox%20360.dat)
and [PS3 DAT](https://github.com/libretro/libretro-database/blob/master/metadat/redump/Sony%20-%20PlayStation%203.dat)
on 2026-11-05. The PS3 entries refer to encrypted Redump images; a decrypted
image or extracted folder can still install but does not receive a matching
whole-disc badge. The installer independently identifies supported releases
using the executable SHA-256 values in `src/installer/release_id.cpp`.

| Disc | Bytes | CRC32 |
| --- | ---: | --- |
| Xbox 360 Europe | 7835492352 | 2cec7d69 |
| Xbox 360 North America | 7835492352 | 59e012cd |
| Xbox 360 Japan | 7835492352 | 6f0ebc6f |
| PS3 Europe | 11110907904 | aa3753a7 |
| PS3 North America | 11108483072 | 3ade94a2 |
| PS3 Japan | 10885267456 | fe205b52 |

## Development checks

The filesystem transaction tests run without the SDK or copyrighted game data:

```sh
cmake -S tests -B out/launcher-tests
cmake --build out/launcher-tests --config Release
ctest --test-dir out/launcher-tests -C Release --output-on-failure
```

They cover source preservation, replacement, installer failure, unfinished
phases, unowned destinations, interrupted transactions, overlapping paths,
invalid arguments, UTF-8 paths, and the two versions' folders with their
refusal of the other console's copy. Real disc extraction, PS3 conversion and
normal game startup additionally require the player's own copy and a game build.
