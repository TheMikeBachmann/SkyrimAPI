# SkyrimAPI

An SKSE plugin that lets another program on the network change a running game of Skyrim Special Edition, over HTTP and WebSocket. Use it to:

- add and remove perks, spells and items
- equip and unequip gear
- spawn NPCs and creatures
- change actor values
- change the time and weather
- run console commands
- read and write INI settings, game settings and the FOV

Target game version: Skyrim SE **1.7.104**, built with [CommonLibSSE-NG](https://github.com/alandtse/CommonLibSSE-NG) v20.1.0 through Address Library, so other runtimes should also load it.

## How it works

```
your program ──HTTP/WS──▶ Crow server threads ──SKSE task queue──▶ game main thread
```

The server runs on its own threads. Each request is queued onto the game's main thread through SKSE's task interface, so game objects are only touched where that is safe. The HTTP call blocks until the game has handled the request, up to `taskTimeoutMs`. Events such as deaths, hits on the player, equip changes, inventory changes and menus opening or closing are pushed to WebSocket clients.

## Install (Steam Deck / Proton or Windows)

1. Install **SKSE64 2.3.1 or newer**, which supports 1.7.104, and launch the game through `skse64_loader.exe`. On the Deck, a common approach is to replace `SkyrimSELauncher.exe` with the loader.
2. Install **Address Library for SKSE Plugins**, All-in-One v13 or newer.
3. Copy `Data/SKSE/Plugins/SkyrimAPI.dll` and `SkyrimAPI.json` into the game's `Data/SKSE/Plugins/`.
4. Start the game. The API listens on port 8790.
5. Logs go to `Documents/My Games/Skyrim Special Edition/SKSE/SkyrimAPI.log`. On the Deck that folder is inside the Proton prefix: `steamapps/compatdata/489830/pfx/drive_c/users/steamuser/Documents/...`.

### Config: `Data/SKSE/Plugins/SkyrimAPI.json`

| key | default | |
|---|---|---|
| `bindAddress` | `0.0.0.0` | Use `127.0.0.1` to allow local connections only. |
| `port` | `8790` | |
| `allowConsole` | `true` | Turns `/console` on or off. |
| `taskTimeoutMs` | `10000` | How long a request waits for the game. |

**Security:** the API has no authentication. Anyone who can reach the port can control your game, including running any console command. Keep the port on a network you trust, set `bindAddress` to `127.0.0.1` if only this machine needs it, set `allowConsole` to `false` if you don't need the console, and never forward the port to the internet.

## Test page

Open `http://<deck-ip>:8790/` in any browser on your network; it connects on its own. The page is built into the DLL. It covers:

- player stats and actor values
- form search, with buttons to add, equip, learn, add as a perk, spawn or force a weather
- inventory, with equip, unequip and remove
- perks
- nearby actors, with fight, kill, revive and delete
- time, weather, FOV and camera view
- console
- searching and editing settings
- raw requests to any endpoint
- a live log of requests and game events

**Target** sets which actor the add, equip and perk buttons act on. Clicking **Use** next to a nearby actor sets it to that actor.

The source is [web/index.html](web/index.html). Opening the file directly also works, because the API allows cross-origin requests.

To try the page without the game, run the fake server:

```bash
python3 tools/mock_server.py      # then open http://127.0.0.1:8790/
```

The fake server answers the HTTP endpoints with made-up data. It has no WebSocket events.

## API

Base URL: `http://<host>:8790/api/v1`. No authentication is required. Request and response bodies are JSON. Errors look like `{"error": "..."}` with a matching status code:

| status | meaning |
|---|---|
| 400 | Bad input. |
| 404 | Not found. |
| 409 | No save is loaded. |
| 503 | Game data is still loading. |
| 504 | The game didn't respond in time. |

When a form, reference, actor value, setting or form type doesn't match, the error also carries a `code` and fuzzy `suggestions`, best first. For example, `POST /api/v1/actors/player/inventory {"item": "IronSwrd"}` returns:

```json
{
  "error": "no form matches \"IronSwrd\"",
  "code": "form_not_found",
  "suggestions": [
    {"formId": "0x00012EB7", "type": "WEAP", "name": "Iron Sword", "plugin": "Skyrim.esm", "score": 0.89, "reason": "similar name"}
  ]
}
```

Codes: `form_not_found`, `wrong_form_type`, `actor_not_found`, `ref_not_found`, `unknown_actor_value`, `unknown_setting`, `unknown_form_type`. Names are matched with typos, word order and `CamelCase` tolerated; hex IDs are checked for one-digit typos, swapped digits and the same local ID in another plugin. `GET /api/v1/forms?name=...` also returns `suggestions` when nothing matches exactly.

To let an AI agent drive the API, give it [docs/claude-prompt.md](docs/claude-prompt.md) as its system prompt, with the URL filled in.

### Identifying forms and references

Wherever a form or reference is expected, any of these work:

| form | example |
|---|---|
| Full form ID, in load-order space | `"0x0001397E"` |
| Plugin + local ID (robust to load order) | `"Skyrim.esm\|0x01397E"` or `"Dawnguard.esm:0x00F1A6"` |
| Editor ID | `"IronSword"`. The game only keeps editor IDs for some form types; installing *powerofthree's Tweaks* makes this work for all. |
| The player | `"player"` (refs only) |

### Endpoints

| Method | Path | Body / query | Notes |
|---|---|---|---|
| GET | `/status` | | Versions, whether data is loaded, whether a save is loaded. |
| GET | `/forms` | `?name=&type=&limit=` | Search by name or editor ID. `type` is a record signature: `WEAP`, `ARMO`, `NPC_`, `PERK`, `SPEL`, `ALCH`, `WTHR`… |
| GET | `/forms/{id}` | | |
| GET | `/player` | | Position, cell, location, stats. |
| GET | `/actors` | `?radius=4096` | Loaded actors near the player. |
| GET | `/actors/{ref}` | | |
| DELETE | `/actors/{ref}` | | Disable and delete a reference. |
| POST | `/actors/{ref}/kill` | | |
| POST | `/actors/{ref}/resurrect` | `{resetInventory}` | |
| POST | `/actors/{ref}/combat` | `{target}` | `target` defaults to the player. |
| POST | `/actors/{ref}/moveto` | `{position:[x,y,z]}` or `{target}` | |
| GET | `/actors/{ref}/av/{name}` | | Actor value by name, e.g. `Health`, `OneHanded`, `SpeedMult`, `CarryWeight`. |
| POST | `/actors/{ref}/av` | `{name, value, op}` | `op`: `set`, `setBase`, `mod`, `restore` or `damage`. |
| GET | `/actors/{ref}/perks` | | |
| POST | `/actors/{ref}/perks` | `{perk, rank}` | |
| DELETE | `/actors/{ref}/perks/{perk}` | | |
| POST | `/actors/{ref}/spells` | `{spell}` | |
| DELETE | `/actors/{ref}/spells/{spell}` | | |
| GET | `/actors/{ref}/inventory` | | Includes whether each item is worn. |
| POST | `/actors/{ref}/inventory` | `{item, count}` | |
| DELETE | `/actors/{ref}/inventory/{item}` | `?count=` | Omit `count` to remove all. |
| POST | `/actors/{ref}/equip` | `{item, hand, addIfMissing, force}` | Weapons, armor, spells. `hand` is `left` or `right`. |
| POST | `/actors/{ref}/unequip` | `{item}` | |
| POST | `/actors/{ref}/unequip-all` | | |
| POST | `/spawn` | `{form, count, distance, combat, persist, at}` | NPCs, leveled lists (`LVLN`), creatures or items, placed in front of the player or `at` a reference. |
| GET/PUT | `/world/time` | `{hour}` | |
| GET/PUT | `/world/weather` | `{weather, immediate}` | |
| POST | `/console` | `{command, target}` | Returns whatever the command printed to the console. |
| GET | `/settings` | `?name=&collection=prefs\|ini\|game` | List and search settings. |
| GET/PUT | `/settings/{name}` | `{value, persist}` | INI names include the section, e.g. `fDefaultWorldFOV:Display`. `persist` writes the INI file. |
| GET/PUT | `/camera/fov` | `{world, firstPerson, persist}` | |
| POST | `/camera/view` | `{mode: "first"\|"third"}` | |
| WS | `/events` | | Events: `death`, `hit`, `equip`, `unequip`, `inventory`, `menu`, `dataLoaded`, `gameLoaded`. Sending `ping` returns `pong`. |

Graphics settings: values in `SkyrimPrefs.ini` (collection `prefs`) can be changed live, but many renderer options such as shadows, resolution and AA are only read at startup. To apply those, use `persist: true` and restart the game.

### Examples

```bash
H=http://steamdeck:8790/api/v1
curl $H/status
curl "$H/forms?type=NPC_&name=bandit&limit=5"
curl -X POST $H/actors/player/inventory -d '{"item":"Skyrim.esm|0x00000F","count":1000}'   # gold
curl -X POST $H/spawn -d '{"form":"Skyrim.esm|0x023A91","count":2,"combat":true}'
curl -X PUT $H/camera/fov -d '{"world":100,"persist":true}'
curl -X POST $H/console -d '{"command":"player.setav speedmult 200"}'
```

```python
from client.skyrim_api import Skyrim
s = Skyrim("steamdeck")
sword = s.find_forms(type="WEAP", name="iron sword")[0]
s.equip("player", sword["formId"])
for p in s.find_forms(type="PERK", name="armsman"):
    s.add_perk("player", p["formId"])
```

## Building

The submodule pins CommonLibSSE-NG to `v20.1.0`. Clone with `git clone --recursive`.

### GitHub Actions (MSVC, known good)

Every push builds on `windows-latest`. Download the `SkyrimAPI` artifact from the run. Pushing a `v*` tag also creates a release with a zip.

### Linux / Steam Deck (clang-cl + xwin cross-compile)

```bash
scripts/setup-toolchain.sh   # once: Arch distrobox "skyrim-build" with clang-cl, lld, xwin SDK, vcpkg, wine
scripts/build.sh --deploy    # builds and copies into the game's Data/SKSE/Plugins
```

The first build compiles all vcpkg dependencies and CommonLib from source, which takes a while. Later builds are incremental. CommonLib's authors note that a clean clang-cl build does not prove it is correct at runtime. If a Linux-built DLL misbehaves, compare it against the CI (MSVC) build.

On Windows: `cmake --preset msvc && cmake --build --preset msvc` from a VS 2022+ developer prompt, with `VCPKG_ROOT` set.

## Layout

```
src/Server.cpp   Crow HTTP + WebSocket server. No CommonLib headers.
src/Config.cpp   SkyrimAPI.json loading.
src/Routes.cpp   Route table and handlers; runs work on the game thread.
src/Forms.cpp    Form/reference ID resolution and JSON descriptions.
src/Suggest.cpp  Fuzzy "did you mean" suggestions for failed lookups.
src/Game.cpp     Console execution and placement helpers.
src/Events.cpp   Game event sinks forwarded over WebSocket.
src/main.cpp     SKSE entry point.
web/index.html   Test page (embedded into the DLL at build time, served at /).
tools/           mock_server.py: fake API for trying the page/clients without the game.
client/          Python client (standard library only).
docs/            claude-prompt.md: system prompt describing the API for an AI agent.
```
