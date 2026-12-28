<img width="829" height="375" alt="logo" src="res/logo.png" />

Static recompilation of **Eternal Sonata**.

**You can play with both the Xbox 360 and PS3 versions of the game, no matter the region (PAL, USA or JAP). However, building the actual executable yourself requires the Xbox 360 PAL version of the game.**

**You must own the game.** This project does **not** ship any copyrighted code, data, or assets. You provide your own copy of the game.

# Get the game on [Goopie](https://goopie.xyz/#/library/eternalsonata)!

Join the community on [Discord](https://discord.gg/DJe2pXMH7S).

<a href="https://recomplauncher.com/game/eternalsonatareprise"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

## Keybinds:
* **Ins**: Overlay menu
* **F1**: Mod Manager
* **F2**: Shader debugger
* **F3**: FPS overlay
* **F4**: Settings overlay
* **F5**: Input overlay
* **Ctrl**: Fast-Forward

* **WASD**: Walk
* **Left/Right Click**: Interact/Attack/Guard
* **Middle Click**: Object
* **Spacebar**: Special Ability
* **Shift**: Run, Alternative Special Ability (PS3)
* **Alt**: Switch Camera

## Using a pre-built release

Get the latest stable build from the [Releases](../../releases/latest) page.

Nightly builds are available from [CI artifacts](https://nightly.link/birabittoh/EternalSonataReprise/workflows/ci/main?preview).

**You can play with both the Xbox 360 and PS3 versions of the game, no matter the region (PAL, USA or JAP). However, building the actual executable yourself requires the Xbox 360 PAL version of the game.**

## Making it portable

By default saves, options and caches live in your platform user folder. To keep
them next to the executable instead, create an empty `portable.txt` beside it.

The root cvars in `eternalsonata.toml` (or `--name=value` on the command line)
override each location. Any root left empty falls back to its default.

```toml
game_data_root   = "assets"    # one folder per installed version (default: assets)
user_data_root   = "user"      # saves and profiles (default: Documents/eternalsonata)
cache_root       = "cache"     # shader cache (default: <user_data_root>/cache)
mods_data_root   = "mods"      # mod folders (default: mods)
mods_dump_root   = "dumps"     # dumped textures and shaders (default: dumps)
update_data_root = "update"    # extracted title update files (default: update)
```

## RecompLauncher

Desktop releases include a `recomplauncher.json` manifest for direct play,
launcher settings, content preparation and save backups. Select your own Xbox
360 or PS3 disc image or extracted folder in RecompLauncher, which lists the
two versions as one game in two editions; it prepares a
separate copy without changing your dump. See [the integration guide](docs/recomplauncher.md)
for supported formats, verification and the headless command.

## Android

On first launch, press **Select File** and pick an Xbox 360 or PS3 disc image
(`.iso`) of any region. The game extracts it, and converts PS3 files, into the
app's private storage, which file managers cannot browse.

Game files you already extracted on a PC can be used: copy a version
folder from the PC's `assets` folder (such as `ps3-pal`) into
`/sdcard/Android/data/com.birabittoh.eternalsonata/files/assets/`,
then restart the app.

## Troubleshooting

### Black screen before the window title appears

On some Windows systems, SDL's DirectInput device scan can block while Windows
queries an unresponsive HID device. The window stays black and unresponsive
for a while, then starts normally after the HID request times out.

To bypass the DirectInput scan for one launch, start the game from PowerShell:

```powershell
$env:SDL_JOYSTICK_DIRECTINPUT = "0"
.\eternalsonata.exe
```

This setting disables support for controllers that require DirectInput.

### Android: the game crashes or will not start

Many Adreno phones ship a Vulkan driver too old for the renderer, and Android
offers no way to update it. The game can load a custom driver instead, such as
Mesa's Turnip drivers, packaged as the same `.zip` files other Android
emulators use.

1. Download a Turnip driver package to the phone.
2. In game, press back and choose **GPU driver...**.
3. Tap **Install...**, pick the `.zip`, then **OK**.
4. Let the game close, then start it again.

If the game never gets far enough to open the menu, start it again after the
crash: when the previous start did not finish, the same dialog appears before
the renderer loads, so you can install a driver or switch back to the system
one. See [docs/custom-gpu-drivers.md](docs/custom-gpu-drivers.md) for details.

## Building from scratch

### 0. Install dependencies

#### Linux (Arch/CachyOS)
```bash
paru -S clang20 cmake ninja vulkan-headers wayland libxcb
```

#### Linux (Debian/Ubuntu)
```bash
sudo apt install clang cmake ninja-build libvulkan-dev libwayland-dev libxcb1-dev
```

#### Windows
```powershell
scoop install llvm cmake ninja extract-xiso
```

### 1. Clone

```bash
git clone --recursive https://github.com/birabittoh/EternalSonataReprise
cd EternalSonataReprise
```

If you already cloned without `--recursive`, fetch the submodules with:

```bash
git submodule update --init --recursive
```

### 2. Download the ReXGlue SDK

```bash
python scripts/download-sdk.py --pinned # Fetches the Release version
```

### 3. Provide your game

Extract your legally dumped ISO directly into `assets/`:

```bash
extract-xiso -d assets "Eternal Sonata.iso"
```

`assets/default.xex` must exist before running codegen. The game keeps it as a
copy of the installed Xbox 360 PAL version's executable, and moves a flat `assets/`
tree into a version folder (`assets/360-pal/`) the first time it runs.

### 4. Build

For an optimized release build:

```bash
python scripts/build.py --release
```

Without `--release` the script builds RelWithDebInfo.

For Android, set `ANDROID_NDK_HOME` and add `--android`, then package the APK
with Gradle:

```bash
python scripts/build.py --android --release
python scripts/gen-android-icon.py
cd android && gradle assembleRelease
```

## Contribution Policy

AI-assisted contributions will be judged exactly like human-written ones.
Basically, if I like the code you submitted, and I feel like the PR is in
line with the project's goals, I will gladly accept it, no matter how that
code was produced.

Things that make me not like your code are:

* emdashes;
* comments with useless narrative ("this used to do this, now it does this");
* Claude/Codex/Jules/whatever as a co-author in commit messages.

## Credits

- [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk)
- [Eternal Sonata Studio](https://github.com/mimofixe/eternal-sonata-studio)

## License

The host-side source in `src/`, build scripts, and CI config are available
under the MIT License.
