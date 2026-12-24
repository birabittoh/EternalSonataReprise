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

1. Press `F11` (or open the F4 settings and press "Companion app" at the bottom) and press Pair.
2. Scan the QR code with your phone, or press "Open in browser" to pair from a
   browser on the same PC. On Android there is no QR code, only a full-width
   "Open in browser" button, since the browser is on the same device. The raw
   link is never shown.
3. The dialog then shows the paired account, the server state and the last sync.

In game, the Companion App row on the last fixed Options page does the same
with the game's own Yes/No dialog: it asks the server for a code, shows the QR
above the dialog and the code in its text, and Yes opens the link in the
browser. Once paired, the row offers to unpair instead. The QR is a 192x192
A8R8G8B8 texture made and filled the way the album makes its thumbnails, drawn in
a frame of the dialog's own kind (`ShowCompanionQr` in
`eternalsonata_options.cpp`).

## Binds

| Action | Keyboard | Gamepad |
|---|---|---|
| Take a screenshot | `F12` | Back + RB |
| Pairing and status dialog | `F11` | |

The binds are SDK binds (`bind_rcomp_screenshot`, `bind_rcomp_screenshot_pad`,
`bind_rcomp_dialog`), rebindable in the settings overlay. Manual screenshots are
limited to one every 5 seconds; automatic ones have no limit.

## Settings

| Setting | Default | Meaning |
|---|---|---|
| `companion_enabled` | on | Turns the integration off completely (restart to apply). Even when on, nothing is sent until paired. |
| `companion_cloud_saves` | on | Keeps the ten save slots on the server (restart to apply). |
| `companion_server_url` | `https://es.birabittoh.duckdns.org` | Server to pair with (restart to apply). `http://` URLs work for local testing. |

None is shown in the F4 settings; set them in `settings.toml` or on the command line.

## Files

Everything is under `<user data>/companion/`:

* `companion.json`: device token, install id, last acknowledged state.
* `cloud/`, `cloud_save.json`: the cloud saves' working files and state.
* `spool/`: screenshots waiting to upload (at most 4).
* `eternalsonata_counters.json`: milestones that are latched, counted stats
  (battles won, saves made, ...), the highest progress seen for counter
  milestones, the set of areas visited and the seconds spent in each area, plus
  the equipment ever held and session rewards ever collected, so only a first
  sighting takes an automatic screenshot.

Milestones are sticky: once done they stay done even if you load an older save,
because the companion follows the player, not a save slot. Plain stats (play
time, gold, levels, chapter) follow the save that is loaded.

The server is the source of truth too. Once paired, the game fetches the
catalogue and your stored state, and merges it into the counters file by
maximum (nothing is ever lowered): on a new PC your milestones, counted stats
and area times carry on from the server instead of restarting at 0. Counted
stats are not sent until that merge has happened. History from before your
first pairing is not recoverable. If the server reports ids it does not know,
the game logs a warning (`server ignored unknown ids`).

## What is sent

* Your progress: milestone and stat values by id, the game version, the
  release of the game data (`360` or `ps3`) and the platform (`win-amd64`, `linux-amd64`, `android-arm64`, ...).
* Seconds spent in each area while playing (not in menus, pause or loading),
  split into first playthrough and Encore.
* The current area name, a label such as `Forte Village (Chapter 1:
  Raindrops)`, and your position and facing on the current area's map (the
  area id, the x and z of the party leader and which way they are turned).
  It is sampled about ten times a second and sent live only while the map is
  open in the app; otherwise it goes out with the regular sync.
* The positions of the enemies walking on the current field map (their object
  id, x and z, and facing), sampled with the same rhythm, so the map in the app
  can show them while it is open. Nothing is sent off the field.
* Flags 512 to 2047 of the loaded save (a bitset covering every chest), so the
  app can tick the chests you opened and the score piece sessions whose
  rewards you collected, plus flags 2049 to 2080, one per score piece the
  loaded save holds, so the session list can tell which pieces you can play.
  It follows whichever save is loaded.
* The items the loaded save holds: every loose stack of the inventory with its
  count (score pieces excluded) and the four equipment slots of each character
  (ten, or twelve on PS3 data), by item id. The app lists every weapon, armor
  piece and accessory with a tick once you held it, and the server remembers
  the items you ever held even after you sell them or load an older save. It is
  read on the game thread from the item and equipment APIs every second,
  nothing waits on the network, and nothing is sent before a save is loaded.
* The photo album: for each photograph in display order the fields `score`,
  `grade` (best, middle, worst) and `develop` (how far it has developed; the
  pack's album page says how the app shows them), and when you took it (the
  time the companion saw it appear; photographs already in a loaded save have
  no time). Each picture is also uploaded once, as a JPEG of the photograph
  itself, about three seconds after it is taken. Read from the photo API every
  second on the game thread; nothing waits on the network.
* Native achievement unlock state (ids 1 to 22). Achievements added by mods are
  not sent.
* Screenshots: the game image only, never the pairing dialog or other overlays,
  downscaled to at most 960 px on the long edge and about 120 KiB as JPEG. When
  the frame drew menus or text over a 3D scene, the scene goes up as the JPEG
  and the menus as a separate transparent PNG of at most 200 KiB, so the app
  can show the shot with or without them. They
  are taken when you press the bind, when a native achievement unlocks, and a
  second after goals are reached (one shot for goals close together). Goals
  reached as a battle is won wait for the counted results screen, and a new
  magic for its character's completed level-up page. Loading a save never
  triggers one.
* A device name (the host name) and a random install id.

* The ten save slots, once paired (see below).

No account credentials and no other files are sent.

## Cloud saves

Once paired, every save slot is kept on the server, each on its own, and every paired
device gets it: a save made on one device appears in the same slot of the others within
about 20 seconds, or when they start. If a slot was saved in on two devices, the save
made last wins. The other stays on the server among the older saves (ten are kept per
slot), which the app's Account page lists to download or restore. A download is the same
zip the start screen's Saves page imports.

The save a slot held before is also kept in `companion/cloud/replaced/`, one per slot.
Deleting a slot empties it on that device only, until another device saves in it.

`src/engine/cloud_saves.cpp` does this on a thread of its own. It swaps a slot's files
only while the game's content worker (`sub_8223DC58`) is idle; the game reads the slots
again each time its save or load menu opens.

## Releases

The game reports whether it runs on 360 or PS3 data. The app then shows only
what exists there: on PS3 the party has twelve characters (Crescendo and
Serenade join the ten of the 360) with their `joined_*` and `level_*` entries
and a twelve character roster goal (`party_roster_ps3`), and their magic; on 360 the extra two
and that goal are hidden and the roster goal (`party_roster`) counts ten.

## Mods

Mods cannot report companion progress, by design: the companion's pack is the
authoritative catalogue of the game, the game never sends definitions and the
exe does not export the client's API.

## Implementation

`src/engine/companion_system.cpp` owns the client. The id to API mapping is the
one in the Companion repository's `docs/mapping.md`; the per second poll, the
ten per second position sample and the event handlers run on the guest frame tick, and the battle outcome edge
detector runs every frame. Screenshots use `RequestPresentCapture` in
`native_renderer_frame.cpp`: a request arms the next frame, and its end reads
back the guest image the present blit samples (before the host overlays),
picked up a few frames later by `TakePresentCaptureLayers`.

On that frame the UI is split from the world. The first draw after the scene
marker into the window sized layer that is not itself world (screen
composite, scene sprite, self composite and screen image draws are) copies
that layer out as the game image. Every later draw into the same target is
drawn a second time into a transparent image of the same size, with its own
depth, through a pipeline variant that keeps the guest's colour blend and
accumulates coverage in alpha (ONE, INV_SRC_ALPHA, or nothing for additive
draws). The result is premultiplied, so `TakePresentCaptureLayers` turns it
into straight alpha for the PNG; additive glow over nothing gets its
brightest channel as coverage, which is close but not exact, and multiply
blends are approximate. A frame with no marker (a full screen menu) or no UI
draw after it uploads only the presented image, with no layer.

Screenshot variants: only `full` (the guest image without host overlays) is
produced; the UI layer makes a `no_ui` variant unnecessary here. The game answers the app's `party` request (members, levels, total EXP, HP) from
a snapshot refreshed once per second.
