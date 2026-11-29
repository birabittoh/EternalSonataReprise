# Companion app

The game can mirror your progress and screenshots to a web companion on your
phone: chapters, party levels, collectibles, battle counters, achievements, the
current area and screenshots taken at the right moments. It is built on the
generic `recomp-companion` client in `ext/recomp-companion`; the catalogue (the
list of ids shown in the app) lives in the separate EternalSonataReprise-Companion
repository, and this game sends exactly those ids.

Nothing is sent until you pair. Pairing links the game to your account on the
companion server; unpairing (or deleting `companion/companion.json`) removes the
link.

## Pairing

1. Press `F11` (or open the F4 settings, General tab, and press "Companion
   pairing") and press Pair.
2. Scan the QR code with your phone, or open the link shown. On Android the
   dialog has an "Open link" button, since the browser is on the same device.
3. The dialog then shows the paired account, the server state and the last sync.

## Binds

| Action | Keyboard | Gamepad |
|---|---|---|
| Take a screenshot | `F12` | Back + RB |
| Pairing and status dialog | `F11` | |

The binds are SDK binds (`bind_rcomp_screenshot`, `bind_rcomp_screenshot_pad`,
`bind_rcomp_dialog`), rebindable in the settings overlay. Manual screenshots are
limited to one every 5 seconds, automatic ones to one every 30 seconds.

## Settings

| Setting | Default | Meaning |
|---|---|---|
| `companion_enabled` | on | Turns the integration off completely (restart to apply). Even when on, nothing is sent until paired. |
| `companion_server_url` | `https://es.birabittoh.duckdns.org` | Server to pair with (restart to apply). `http://` URLs work for local testing. |

Both are in the F4 settings, General tab, and saved in `settings.toml`.

## Files

Everything is under `<user data>/companion/`:

* `companion.json`: device token, install id, last acknowledged state.
* `spool/`: screenshots waiting to upload (at most 4).
* `eternalsonata_counters.json`: milestones that are latched, counted stats
  (battles won, saves made, ...), the highest progress seen for counter
  milestones and the set of areas visited.

Milestones are sticky: once done they stay done even if you load an older save,
because the companion follows the player, not a save slot. Counted stats start
at 0 when you first pair; history from before is not recoverable. Plain stats
(play time, gold, levels, chapter) follow the save that is loaded.

## What is sent

* Your progress: milestone and stat values by id, the game version and the
  platform (`win-amd64`, `linux-amd64`, `android-arm64`, ...).
* The current area name and a label such as `Forte Village (Chapter 1:
  Raindrops)`.
* Native achievement unlock state (ids 1 to 22). Achievements added by mods are
  not sent.
* Screenshots: the game image only, never the pairing dialog or other overlays,
  downscaled to at most 960 px on the long edge and about 120 KiB as JPEG. They
  are taken when you press the bind, when a native achievement unlocks, and
  for three milestones: finishing the game, starting an Encore and collecting all
  piano pieces. Loading a save never triggers one.
* A device name (the host name) and a random install id.

No save files, no account credentials and no other files are sent.

## Mods

The exe exports the client's C API (`rcomp_*`), so a mod can add its own
milestones and stats without linking anything. Copy `rcomp.h` and
`rcomp_mod_api.h` from `ext/recomp-companion/client/include/rcomp/` into the
mod and resolve the entry points at run time:

```cpp
#include <rcomp/rcomp_mod_api.h>

rcomp_mod_api api;
if (rcomp_mod_resolve(&api) == 0) {  // nonzero: missing symbol or ABI mismatch
  api.set_stat_i64("my_mod_kills", kills);
}
```

Only ids the pack lists show up in the app, so a mod pairs with its own entry in
the companion pack. The optional members of `rcomp_mod_api` (request handlers,
screenshot variants, `set_playing`) are NULL when the game's client is older.

## Implementation

`src/engine/companion_system.cpp` owns the client. The id to API mapping is the
one in the Companion repository's `docs/mapping.md`; the per second poll and
the event handlers run on the guest frame tick, and the battle outcome edge
detector runs every frame. Screenshots use `RequestPresentCapture` in
`native_renderer_frame.cpp`: one GPU readback of the guest image the present
blit samples (before the host overlays), picked up a few frames later.

Screenshot variants: only `full` (the guest image without host overlays) is
produced. The game answers the app's `party` request (members, levels, HP) from
a snapshot refreshed once per second.
