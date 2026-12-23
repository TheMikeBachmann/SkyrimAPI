# Controlling the game from Claude with MCP

This explains what MCP is, how the Skyrim MCP server in [mcp-server/](../mcp-server/) works, and how to use it so a Claude session watches the game and reacts to it.

## What MCP is

**MCP (Model Context Protocol)** is a standard way to give an AI assistant new tools. There are three parts:

- **Host**: the app you chat in, here Claude Code (in the terminal or in VS Code).
- **Client**: the part of the host that talks to one server. Claude Code makes one per server.
- **Server**: a small program that offers tools. Ours is `mcp-server/skyrim_mcp.py`. It turns tool calls into requests to the SkyrimAPI plugin running inside the game.

```
 you ──chat──▶ Claude Code ──MCP (stdin/stdout)──▶ skyrim_mcp.py ──HTTP + WebSocket──▶ SkyrimAPI plugin in Skyrim
```

A server can offer three kinds of things:

| Kind | What it is | Ours |
|---|---|---|
| **Tools** | Functions Claude can call. Each has a name, a description and a JSON Schema for its arguments. | `observe`, `wait_for_event`, `give_item`, `spawn`, `show_message`, … |
| **Prompts** | Ready-made instructions you pick by name. In Claude Code they appear as slash commands. | `game_master` → `/mcp__skyrim__game_master` |
| **Resources** | Read-only data the host can attach to the chat, like files. | none |

### How the conversation works

With the **stdio** transport, Claude Code starts the server as a child process. Each message is one line of JSON, following JSON-RPC 2.0:

1. `initialize`: the client says which protocol version it speaks. The server answers with its name, what it offers (tools, prompts) and some `instructions` for Claude.
2. `tools/list`: the server returns every tool with its description and argument schema. **Claude decides what to call based only on these descriptions**, so they are written carefully.
3. `tools/call`: Claude calls a tool by name with arguments, and the server returns text. If something goes wrong, the result has `isError: true`, so Claude reads the error and can try again instead of the chat breaking.

To see the real messages, run:

```bash
python3 mcp-server/try_it.py                            # handshake, list tools, call observe
python3 mcp-server/try_it.py give_item '{"item": "Iron Dagger"}'
```

Because stdout is the message channel, the server writes its logs to stderr.

## Sampling the game at regular intervals

An MCP server can't make Claude act. Claude only does something when you send it a message, and it only calls tools during that turn. So "sampling at intervals" has two halves.

**1. The server samples all the time.** Once started, a background thread asks the game for its status, the player, nearby actors and the time every `SKYRIM_MCP_INTERVAL` seconds (5 by default). It compares each sample with the last one. A second thread listens to the plugin's live event stream (WebSocket). Changes become numbered events:

- the player lost health, died or reached a new level;
- the player entered a new location;
- a hostile actor appeared nearby;
- someone died;
- the player was hit or hit someone (repeated hits are merged into one event);
- a quest reached a new stage, or a tracked stat changed;
- the player got or lost an item, used an object, or equipped something;
- the connection to the game dropped or came back.

Events are marked *notable* when they're worth reacting to: damage, deaths, hostiles, quests and location changes.

**2. Claude checks in.** There are two tools for this:

- `observe` returns the latest sample plus every event since Claude last called it, so nothing between checks is missed.
- `wait_for_event` blocks for up to 55 seconds until something notable happens. This lets Claude react within a turn without asking every few seconds.

Something then has to keep Claude coming back. In Claude Code, use **`/loop`**:

```
/loop 2m /mcp__skyrim__game_master make the fights harder
```

Every 2 minutes this runs the `game_master` prompt. That prompt tells Claude to call `observe`, decide whether to react, do at most one small thing, and report in one line. Leave out the interval (`/loop /mcp__skyrim__game_master`) and Claude chooses its own pace.

| Approach | How | Good for | Cost |
|---|---|---|---|
| `/loop` with an interval | `/loop 2m <prompt>` | steady check-ins | one turn per interval, even when nothing happened |
| `/loop` self-paced | `/loop <prompt>` | quiet periods with bursts of action | Claude spaces out the turns |
| `wait_for_event` within a turn | ask Claude to "watch for 5 minutes and react" | quick reactions in fights | the conversation grows with every wait |

Each turn uses tokens. A 1–2 minute interval is a good start; very short intervals add up quickly.

## Setup

The project has an **[.mcp.json](../.mcp.json)** file at its root. Claude Code reads it when a session starts in this folder:

```json
{ "mcpServers": { "skyrim": { "type": "stdio", "command": "python3", "args": ["mcp-server/skyrim_mcp.py"], "env": { "SKYRIM_API_PORT": "8790" } } } }
```

1. Start Skyrim with the plugin and load a save. The server works without the game too, and reports that it can't reach it.
2. Open a new Claude Code session in `~/projects/skyrim-api`, either in VS Code with that folder open or by running `claude` there.
3. Claude Code asks whether to trust the project's MCP server `skyrim`. Approve it. This is a safety step: a project file can start any program.
4. Check that it's running: type `/mcp`. `skyrim` should be listed as connected, with its tools.
5. Try it: "use the skyrim tools to tell me what's going on in my game". Claude will ask for permission the first time it calls each tool. You can allow a tool for the rest of the session.

To use it from any folder, register it for your user instead: `claude mcp add --scope user skyrim -- python3 /home/deck/projects/skyrim-api/mcp-server/skyrim_mcp.py`.

### Settings

Settings are environment variables in the `env` block of `.mcp.json`:

| Variable | Default | Meaning |
|---|---|---|
| `SKYRIM_API_HOST` / `SKYRIM_API_PORT` | `127.0.0.1` / `8790` | Where the game plugin listens. Use the game PC's address to control a game on another machine. |
| `SKYRIM_MCP_INTERVAL` | `5` | Seconds between samples. |
| `SKYRIM_MCP_RADIUS` | `4096` | How far around the player to look for actors (game units; 4096 is about 60 m). |
| `SKYRIM_MCP_ALLOW_CONSOLE` | off | `1` adds a raw `console_command` tool. It's unchecked and can break quests or saves, so it's off by default. |

## Tools

| Tool | Does |
|---|---|
| `observe` | Current state plus new events since the last call. |
| `wait_for_event` | Waits until something notable happens (or a timeout), then works like `observe`. |
| `get_actor`, `list_nearby` | Details on one actor; every actor near the player. |
| `find_items` | Searches the catalog of normal player items. |
| `give_item`, `equip_item`, `remove_item`, `get_inventory` | Inventory changes. Items can be given by name, and custom `properties` (name, quality, enchantment, poison) are supported. |
| `enchanting_options` | The effects, poisons and quality tiers that item properties accept. |
| `find_forms`, `spawn` | Finds NPCs, creatures, spells and perks; spawns them or drops items. |
| `actor_action` | Kill, resurrect, delete or make an actor attack. It refuses to kill or delete the player. |
| `set_actor_value` | Health, skills, carry weight, speed, … |
| `list_perks`, `change_perk`, `learn_spell` | Perks and spells. |
| `set_world` | Time of day and weather. |
| `show_message` | An on-screen message to the player, so Claude can talk to you in the game. |

Safety comes from the plugin, not the MCP server: it refuses unsafe items and effects and clamps numbers (see the README). The MCP server adds a few things of its own: the console tool is off by default, it won't kill or delete the player, and the `game_master` prompt asks Claude for restraint.

## Debugging

- **`/mcp` shows the server as failed**: run `python3 mcp-server/skyrim_mcp.py` yourself in the project folder. It should log "starting" to the terminal and wait. Press Ctrl+D to stop it.
- **Tools report "can't reach the game"**: the game isn't running, the plugin isn't loaded, or the host/port is wrong. Open `http://127.0.0.1:8790/` in a browser to check.
- **See what Claude sent**: Claude Code shows each tool call and its result in the chat. The server also logs each call to stderr.
- **Without the game**: run `python3 tools/mock_server.py --port 8799` and set `SKYRIM_API_PORT` to `8799`.
