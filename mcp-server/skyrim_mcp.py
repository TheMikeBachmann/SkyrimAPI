#!/usr/bin/env python3
"""MCP server for SkyrimAPI: lets a Claude session watch and change the game.

    python3 mcp-server/skyrim_mcp.py          # normally started by Claude Code, see docs/mcp.md

How it fits together
--------------------
Claude Code (the MCP *client*) starts this program and talks to it over
stdin/stdout. Every message is one line of JSON-RPC 2.0. The conversation is:

    client -> {"method": "initialize", ...}      server -> its name, version, capabilities
    client -> {"method": "tools/list"}           server -> the tools below, with JSON schemas
    client -> {"method": "tools/call", ...}      server -> the tool's result as text
    client -> {"method": "prompts/list"} / {"method": "prompts/get"}  (ready-made prompts)

Stdout is the protocol channel, so this program must never print() anything
else there: logging goes to stderr.

An MCP server can't make Claude act by itself; Claude decides when to call a
tool. To get "game information sampled at regular intervals", this server
samples the game in a background thread all the time, and turns changes into
a list of events. Claude then calls `observe` (what changed since I last
looked?) or `wait_for_event` (block until something notable happens) from a
loop: see docs/mcp.md.

Only the Python standard library is used, so nothing needs installing.

Environment variables:
    SKYRIM_API_HOST   default 127.0.0.1
    SKYRIM_API_PORT   default 8790
    SKYRIM_MCP_INTERVAL   seconds between samples, default 5
    SKYRIM_MCP_RADIUS     how far around the player to list actors (game units), default 4096
    SKYRIM_MCP_ALLOW_CONSOLE=1   also offer a raw console-command tool (can break saves)
"""
from __future__ import annotations

import base64
import json
import math
import os
import socket
import struct
import sys
import threading
import time
import traceback
from collections import deque
from datetime import datetime
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "client"))
from skyrim_api import Skyrim, SkyrimAPIError  # noqa: E402  (the project's own HTTP client)

SERVER_NAME = "skyrim"
SERVER_VERSION = "0.1.0"
# Protocol revisions this server understands, newest first. The client asks for
# one in "initialize"; we answer with the same one if we know it.
PROTOCOL_VERSIONS = ["2025-06-18", "2025-03-26", "2024-11-05"]

HOST = os.environ.get("SKYRIM_API_HOST", "127.0.0.1")
PORT = int(os.environ.get("SKYRIM_API_PORT", "8790"))
INTERVAL = max(1.0, float(os.environ.get("SKYRIM_MCP_INTERVAL", "5")))
RADIUS = float(os.environ.get("SKYRIM_MCP_RADIUS", "4096"))
ALLOW_CONSOLE = os.environ.get("SKYRIM_MCP_ALLOW_CONSOLE") == "1"
PLAYER = "0x00000014"

api = Skyrim(HOST, PORT, timeout=20)


def log(*parts):
    print(f"[skyrim-mcp {datetime.now():%H:%M:%S}]", *parts, file=sys.stderr, flush=True)


# =============================================================================
# 1. The world model: a background sampler plus a live event stream
# =============================================================================

class World:
    """Latest game snapshot plus a numbered list of things that happened."""

    def __init__(self):
        self.cond = threading.Condition()
        self.snapshot: dict | None = None
        self.events: deque[dict] = deque(maxlen=400)
        self.seq = 0
        self.observed = 0          # last event number `observe` returned
        self.connected = None      # None until the first sample
        self.ws_connected = False

    # -- recording -------------------------------------------------------------
    def add(self, kind: str, text: str, important: bool = False, **data):
        with self.cond:
            last = self.events[-1] if self.events else None
            # Repeated hits from the same attacker on the same target fold into one event.
            if (kind == "hit" and last and last["kind"] == "hit" and last["key"] == data.get("key")
                    and time.time() - last["_t"] < 5):
                last["count"] += 1
                last["text"] = f"{data['base_text']} (x{last['count']})"
                last["_t"] = time.time()
                last["important"] = last["important"] or important
                self.cond.notify_all()
                return
            self.seq += 1
            ev = {"n": self.seq, "time": datetime.now().strftime("%H:%M:%S"), "kind": kind,
                  "text": text, "important": important, "_t": time.time(), "count": 1}
            ev.update(data)
            self.events.append(ev)
            self.cond.notify_all()

    def events_after(self, n: int, important_only=False) -> list[dict]:
        out = []
        for ev in self.events:
            if ev["n"] > n and (ev["important"] or not important_only):
                out.append({k: v for k, v in ev.items() if not k.startswith("_") and k not in ("key", "base_text")
                            and not (k == "count" and v == 1)})
        return out

    # -- sampling (runs in its own thread) ------------------------------------
    def run_sampler(self):
        while True:
            try:
                self.sample()
            except Exception:  # never let the sampler die
                log("sampler error:", traceback.format_exc())
            time.sleep(INTERVAL)

    def sample(self):
        try:
            status = api.status()
        except Exception as e:
            if self.connected is not False:
                self.add("connection", f"Can't reach the game at {HOST}:{PORT} ({type(e).__name__}); is Skyrim running?", True)
            self.connected = False
            with self.cond:
                self.snapshot = {"connected": False, "sampledAt": datetime.now().strftime("%H:%M:%S")}
            return
        if self.connected is not True:
            self.add("connection", "Connected to the game.", True)
        self.connected = True

        snap = {"connected": True, "sampledAt": datetime.now().strftime("%H:%M:%S"),
                "inWorld": status.get("inWorld"), "paused": status.get("paused"),
                "updating": status.get("updating", True)}
        prev = self.snapshot or {}
        # Alt-tabbed (or frozen): the game can't answer anything else, so keep the
        # last known state and say why it isn't changing.
        if not snap["updating"]:
            if prev.get("updating", True):
                self.add("game", "The game stopped updating (probably alt-tabbed); state is frozen until it is "
                         "back in focus. Actions will fail until then.", True)
            with self.cond:
                self.snapshot = {**prev, **snap}
            return
        if prev.get("connected") and prev.get("updating") is False:
            self.add("game", "The game is updating again.", True)
        if not status.get("inWorld"):
            if prev.get("inWorld"):
                self.add("game", "The game left the world (main menu or loading).", True)
            with self.cond:
                self.snapshot = snap
            return
        if prev.get("connected") and not prev.get("inWorld"):
            self.add("game", "A game is loaded and running.", True)

        p = api.player()
        actors = api.actors(RADIUS)
        try:
            t = api.request("GET", "/world/time")
        except SkyrimAPIError:
            t = {}
        a = p.get("actor") or {}
        snap["time"] = {"hour": round(t.get("hour", 0), 2), "daysPassed": round(t.get("daysPassed", 0), 2)} if t else None
        snap["player"] = {
            "name": p.get("name"), "level": a.get("level"), "race": (a.get("race") or {}).get("name"),
            "health": round(a.get("health", 0)), "magicka": round(a.get("magicka", 0)), "stamina": round(a.get("stamina", 0)),
            "dead": a.get("dead"), "location": (p.get("location") or {}).get("name"),
            "cell": (p.get("cell") or {}).get("name"), "position": [round(v) for v in p.get("position", [])],
        }
        origin = p.get("position") or [0, 0, 0]
        nearby = []
        for x in actors:
            if x.get("refId") == PLAYER:
                continue
            xa = x.get("actor") or {}
            nearby.append({"refId": x.get("refId"), "name": x.get("name") or (x.get("base") or {}).get("name"),
                           "level": xa.get("level"), "health": round(xa.get("health", 0)),
                           "dead": xa.get("dead"), "hostile": xa.get("hostileToPlayer"),
                           "distance": round(math.dist(origin, x.get("position") or origin))})
        nearby.sort(key=lambda x: x["distance"])
        snap["nearby"] = nearby[:25]
        snap["nearbyCount"] = len(nearby)
        self.diff(prev, snap)
        with self.cond:
            self.snapshot = snap

    def diff(self, prev: dict, snap: dict):
        old, new = prev.get("player"), snap["player"]
        if not old:
            return
        if new["dead"] and not old["dead"]:
            self.add("player", "The player died.", True)
        if new["level"] and old["level"] and new["level"] > old["level"]:
            self.add("player", f"The player reached level {new['level']}.", True)
        lost = old["health"] - new["health"]
        if lost >= 15:
            self.add("player", f"The player lost {lost} health (now {new['health']}).", lost >= 40 or new["health"] < 50)
        if new["location"] != old["location"] and new["location"]:
            self.add("location", f"The player entered {new['location']}.", True)
        elif new["cell"] != old["cell"] and new["cell"]:
            self.add("location", f"The player moved to {new['cell']}.")
        before = {x["refId"] for x in prev.get("nearby", []) if x["hostile"] and not x["dead"]}
        for x in snap["nearby"]:
            if x["hostile"] and not x["dead"] and x["refId"] not in before:
                self.add("hostile", f"Hostile {x['name']} (level {x['level']}) is {x['distance']} units away.", True,
                         refId=x["refId"])

    # -- live events over WebSocket (its own thread) ---------------------------
    def run_events(self):
        while True:
            try:
                for msg in ws_messages(HOST, PORT, "/api/v1/events", self):
                    self.on_event(msg)
            except Exception as e:
                if self.ws_connected:
                    log("event stream closed:", e)
                self.ws_connected = False
            time.sleep(5)

    def on_event(self, raw: str):
        try:
            m = json.loads(raw)
        except ValueError:
            return
        if m.get("type") != "event":
            return
        kind, d = m.get("event"), m.get("data") or {}
        name = lambda key, ref: d.get(key) or d.get(ref) or "someone"
        if kind == "death":
            killer = " (killed by the player)" if d.get("killer") == PLAYER else ""
            self.add("death", f"{name('name', 'actor')} died{killer}.", True, refId=d.get("actor"))
        elif kind == "hit" and PLAYER in (d.get("target"), d.get("attacker")):
            text = f"{name('attackerName', 'attacker')} hit {name('targetName', 'target')}"
            self.add("hit", text, d.get("target") == PLAYER, key=f"{d.get('attacker')}>{d.get('target')}", base_text=text)
        elif kind in ("equip", "unequip") and d.get("actor") == PLAYER:
            item = (d.get("item") or {}).get("name") or "an item"
            self.add(kind, f"The player {kind}ped {item}.")
        elif kind == "inventory" and PLAYER in (d.get("to"), d.get("from")):
            item = (d.get("item") or {}).get("name") or "an item"
            n = d.get("count", 0)
            self.add("inventory", f"The player {'got' if n > 0 else 'lost'} {abs(n)} x {item}.")
        elif kind == "quest":
            self.add("quest", f"Quest {d.get('name') or d.get('editorId') or d.get('quest')} reached stage {d.get('stage')}.", True)
        elif kind == "stat":
            self.add("stat", f"Stat '{d.get('stat')}' is now {d.get('value')}.", True)
        elif kind == "activate" and d.get("actor") == PLAYER:
            self.add("activate", f"The player used {d.get('name') or (d.get('base') or {}).get('name') or 'something'}.")
        elif kind == "furniture" and d.get("enter"):
            self.add("furniture", f"Someone started using {d.get('name') or 'furniture'}.")
        elif kind == "gameLoaded":
            self.add("game", "A save was loaded.", True)


def ws_messages(host: str, port: int, path: str, world: World):
    """A minimal WebSocket client (RFC 6455): yields text messages."""
    sock = socket.create_connection((host, port), timeout=10)
    key = base64.b64encode(os.urandom(16)).decode()
    sock.sendall((f"GET {path} HTTP/1.1\r\nHost: {host}:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                  f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
    head = b""
    while b"\r\n\r\n" not in head:  # read the reply headers one byte at a time so no frame data is lost
        b = sock.recv(1)
        if not b:
            raise ConnectionError("closed during handshake")
        head += b
    if b" 101 " not in head.split(b"\r\n", 1)[0]:
        raise ConnectionError(head.split(b"\r\n", 1)[0].decode(errors="replace"))
    world.ws_connected = True
    log("event stream connected")
    sock.settimeout(30)

    def recv_exact(n):
        buf = b""
        while len(buf) < n:
            chunk = sock.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("closed")
            buf += chunk
        return buf

    def send(opcode, payload: bytes):
        # Frames from a client must be masked.
        mask = os.urandom(4)
        header = bytes([0x80 | opcode])
        n = len(payload)
        header += bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack("!H", n)
        sock.sendall(header + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))

    parts = b""
    while True:
        try:
            b1, b2 = recv_exact(2)
        except socket.timeout:
            send(1, b"ping")  # the plugin answers "pong"; keeps idle connections alive
            continue
        n = b2 & 0x7F
        if n == 126:
            n = struct.unpack("!H", recv_exact(2))[0]
        elif n == 127:
            n = struct.unpack("!Q", recv_exact(8))[0]
        mask = recv_exact(4) if b2 & 0x80 else None
        data = recv_exact(n)
        if mask:
            data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
        opcode = b1 & 0x0F
        if opcode == 8:
            raise ConnectionError("server closed the event stream")
        if opcode == 9:
            send(10, data)
            continue
        if opcode in (0, 1):
            parts += data
            if b1 & 0x80:
                text, parts = parts.decode(errors="replace"), b""
                if text != "pong":
                    yield text


world = World()


# =============================================================================
# 2. Tools: what Claude can call
# =============================================================================
# Each tool has a name, a description (this is what Claude reads to decide when
# and how to use it, so it matters a lot) and a JSON Schema for its arguments.

TOOLS: dict[str, dict] = {}


def tool(name, description, properties=None, required=(), read_only=False, destructive=False, enabled=True):
    def register(fn):
        if enabled:
            TOOLS[name] = {
                "fn": fn,
                "spec": {
                    "name": name,
                    "description": description,
                    "inputSchema": {"type": "object", "properties": properties or {}, "required": list(required)},
                    # Hints for the client UI; Claude Code uses them when asking for permission.
                    "annotations": {"readOnlyHint": read_only, "destructiveHint": destructive},
                },
            }
        return fn
    return register


def seg(v):
    return Skyrim._seg(v)


TARGET = {"type": "string", "description": 'Who it applies to: "player" (default) or a refId from observe / list_nearby.'}
PROPERTIES = {"type": "object", "description": (
    "Optional custom properties for weapons/armor: {name, temper ('fine'..'legendary'), "
    "enchantment: {effects: [{effect: <effect formId from enchanting_options>, magnitude, duration}]}, "
    "charge, poison: {poison: <formId>, count}}. Out-of-range numbers are clamped and reported under 'adjusted'.")}


def snapshot_now():
    with world.cond:
        snap = world.snapshot
    if snap is None:  # first call before the sampler finished
        world.sample()
        snap = world.snapshot
    return snap


@tool("observe",
      "What is happening in the game right now, and what changed since you last called observe. Returns the "
      "latest sample (player health/level/location, game time, nearby actors with distance and hostility) "
      "and the list of new events (damage taken, hostiles appearing, deaths, quest stages, items gained...). "
      "Call this first, and at the start of every turn of a loop.",
      {"include_seen": {"type": "boolean", "description": "Also repeat the last 20 events you already saw."}},
      read_only=True)
def t_observe(args):
    snap = snapshot_now()
    since = max(0, world.observed - 20) if args.get("include_seen") else world.observed
    events = world.events_after(since)
    world.observed = world.seq
    return {"state": snap, "newEvents": events, "eventStreamConnected": world.ws_connected,
            "sampleIntervalSeconds": INTERVAL}


@tool("wait_for_event",
      "Block until something notable happens in the game (player hurt, hostile nearby, death, quest stage, "
      "location change, connection change) or until the timeout, then return like observe. Use this to react "
      "to the game without polling repeatedly.",
      {"timeout_seconds": {"type": "number", "description": "5 to 55, default 30."},
       "any_event": {"type": "boolean", "description": "Wake on any event, not only notable ones."}},
      read_only=True)
def t_wait(args):
    timeout = min(55.0, max(5.0, float(args.get("timeout_seconds", 30))))
    important_only = not args.get("any_event")
    end = time.time() + timeout
    with world.cond:
        while not world.events_after(world.observed, important_only) and time.time() < end:
            world.cond.wait(end - time.time())
    result = t_observe({})
    result["timedOut"] = not any(e["important"] or not important_only for e in result["newEvents"])
    return result


@tool("get_actor", "Full details of one actor (default the player): stats, position, cell, race.",
      {"target": TARGET}, read_only=True)
def t_actor(args):
    return api.request("GET", f"/actors/{seg(args.get('target', 'player'))}")


@tool("list_nearby", "All loaded actors within a radius of the player, with level, health, hostility and refId.",
      {"radius": {"type": "number", "description": "Game units; 4096 by default (roughly 60 m)."}}, read_only=True)
def t_nearby(args):
    return api.actors(args.get("radius", RADIUS))


def compact_item(i):
    keys = ("formId", "name", "category", "group", "damage", "armor", "value", "enchantment",
            "canTemper", "canEnchant", "canPoison", "enchantKind")
    return {k: i[k] for k in keys if k in i}


@tool("find_items",
      "Search the catalog of normal player items (the only items the game will accept). Filter by words in "
      "the name and/or category: Weapons, Ammo, Heavy armor, Light armor, Clothing, Jewelry, Potions, "
      "Poisons, Food, Ingredients, Scrolls, Books, Soul gems, Misc, Keys.",
      {"name": {"type": "string", "description": "Words that must all appear, e.g. 'glass sword' or 'health'."},
       "category": {"type": "string"},
       "limit": {"type": "integer", "description": "Default 25."}}, read_only=True)
def t_find_items(args):
    q = {"category": args.get("category") or None}
    items = api.request("GET", "/catalog", **q)["items"]
    words = (args.get("name") or "").lower().split()
    hits = [i for i in items if all(w in (i["name"] + " " + i["group"]).lower() for w in words)]
    hits.sort(key=lambda i: (i["name"].lower() != (args.get("name") or "").lower(), len(i["name"])))
    limit = int(args.get("limit", 25))
    return {"items": [compact_item(i) for i in hits[:limit]], "total": len(hits)}


def resolve_item(item: str) -> dict:
    """A formId, or a name looked up in the catalog (exact name first)."""
    if item.lower().startswith("0x") or "|" in item:
        return {"formId": item}
    items = api.request("GET", "/catalog", name=item)["items"]
    if not items:
        raise ToolError(f"No catalog item is named like '{item}'. Use find_items to search.")
    exact = [i for i in items if i["name"].lower() == item.lower()]
    plain = [i for i in (exact or items) if "enchantment" not in i]
    return (plain or exact or sorted(items, key=lambda i: len(i["name"])))[0]


@tool("give_item",
      "Add an item to the player's (or an actor's) inventory. 'item' can be a formId or an item name from "
      "the catalog (e.g. 'Steel Sword'); the plain, unenchanted version is preferred.",
      {"item": {"type": "string"}, "count": {"type": "integer", "description": "Default 1."},
       "target": TARGET, "properties": PROPERTIES}, ["item"])
def t_give(args):
    it = resolve_item(args["item"])
    body = {"item": it["formId"], "count": int(args.get("count", 1))}
    if args.get("properties"):
        body["properties"] = args["properties"]
    r = api.request("POST", f"/actors/{seg(args.get('target', 'player'))}/inventory", body)
    return {"chosen": compact_item(it) if "name" in it else it, "result": r}


@tool("equip_item",
      "Equip an item (adds it first if missing). With properties, a new custom copy is made and equipped.",
      {"item": {"type": "string"}, "target": TARGET, "hand": {"type": "string", "enum": ["left", "right"]},
       "properties": PROPERTIES}, ["item"])
def t_equip(args):
    it = resolve_item(args["item"])
    body = {"item": it["formId"]}
    for k in ("hand", "properties"):
        if args.get(k):
            body[k] = args[k]
    return {"chosen": compact_item(it) if "name" in it else it,
            "result": api.request("POST", f"/actors/{seg(args.get('target', 'player'))}/equip", body)}


@tool("remove_item", "Remove an item from an inventory. Omit count to remove all of it.",
      {"item": {"type": "string", "description": "formId (see get_inventory)."}, "count": {"type": "integer"},
       "target": TARGET}, ["item"], destructive=True)
def t_remove(args):
    q = {"count": args.get("count")}
    return api.request("DELETE", f"/actors/{seg(args.get('target', 'player'))}/inventory/{seg(args['item'])}", **q)


@tool("get_inventory", "List an inventory (default the player's): name, formId, count, worn.",
      {"target": TARGET, "worn_only": {"type": "boolean"}}, read_only=True)
def t_inventory(args):
    items = api.inventory(args.get("target", "player"))
    out = [{"formId": i["formId"], "name": i.get("name"), "type": i.get("type"), "count": i["count"], "worn": i["worn"],
            **({"custom": i["instances"]} if i.get("instances") else {})}
           for i in items if i.get("worn") or not args.get("worn_only")]
    return {"items": out}


@tool("enchanting_options",
      "The enchantment effects, ready-made enchantments, poisons and temper tiers that item properties accept "
      "(nothing else is allowed). Effects list the strongest magnitude/duration the game uses and the cap.",
      {"kind": {"type": "string", "enum": ["weapon", "armor"], "description": "Only this kind's effects."}},
      read_only=True)
def t_enchanting(args):
    e = api.request("GET", "/enchanting")
    keep = ("formId", "name", "maxMagnitude", "magnitudeCap", "maxDuration", "durationCap", "description")
    kinds = [args["kind"]] if args.get("kind") else ["weapon", "armor"]
    out = {k: [{x: f[x] for x in keep if x in f} for f in e[k]["effects"]] for k in kinds}
    out["poisons"] = [{"formId": p["formId"], "name": p["name"]} for p in e["poisons"]]
    out["temper"] = [t["name"] for t in e["temper"]]
    out["charge"] = e["charge"]
    return out


@tool("find_forms",
      "Search any game record by name or editor ID: NPCs to spawn (type NPC_ or LVLN for level-scaled ones), "
      "spells (SPEL), perks (PERK), shouts (SHOU), weather (WTHR). For items prefer find_items.",
      {"name": {"type": "string"}, "type": {"type": "string", "description": "Record type, e.g. NPC_, LVLN, SPEL."},
       "limit": {"type": "integer", "description": "Default 20."}}, ["name"], read_only=True)
def t_find_forms(args):
    r = api.request("GET", "/forms", name=args["name"], type=args.get("type"), limit=int(args.get("limit", 20)))
    return r


@tool("spawn",
      "Spawn NPCs or creatures (a formId from find_forms, NPC_ or LVLN) or drop items in front of the player.",
      {"form": {"type": "string"}, "count": {"type": "integer", "description": "1-50, default 1."},
       "hostile": {"type": "boolean", "description": "Make spawned actors attack the player at once."},
       "distance": {"type": "number", "description": "Game units in front of the player, default 200."},
       "properties": PROPERTIES}, ["form"])
def t_spawn(args):
    body = {"form": args["form"], "count": int(args.get("count", 1)), "combat": bool(args.get("hostile")),
            "distance": args.get("distance", 200)}
    if args.get("properties"):
        body["properties"] = args["properties"]
    return api.request("POST", "/spawn", body)


@tool("actor_action", "Do something to a nearby actor: kill, resurrect, attack (start combat with the player) or delete.",
      {"target": {"type": "string", "description": "refId from observe / list_nearby."},
       "action": {"type": "string", "enum": ["kill", "resurrect", "attack", "delete"]}},
      ["target", "action"], destructive=True)
def t_actor_action(args):
    ref, action = seg(args["target"]), args["action"]
    if args["target"] in ("player", PLAYER) and action in ("kill", "delete"):
        raise ToolError("Refusing to kill or delete the player.")
    if action == "attack":
        return api.request("POST", f"/actors/{ref}/combat", {"target": "player"})
    if action == "delete":
        return api.request("DELETE", f"/actors/{ref}")
    return api.request("POST", f"/actors/{ref}/{action}")


@tool("set_actor_value",
      "Change an actor value such as Health, Magicka, Stamina, a skill (OneHanded, Destruction, Sneak...), "
      "CarryWeight or SpeedMult. op: set, setBase, mod (add to), restore, damage.",
      {"name": {"type": "string"}, "value": {"type": "number"},
       "op": {"type": "string", "enum": ["set", "setBase", "mod", "restore", "damage"]}, "target": TARGET},
      ["name", "value"])
def t_av(args):
    return api.set_av(args.get("target", "player"), args["name"], args["value"], args.get("op", "set"))


@tool("list_perks", "Skill-tree perks with whether the actor has them, rank, and description.",
      {"target": TARGET, "skill": {"type": "string", "description": "e.g. One-Handed, Destruction."},
       "only_owned": {"type": "boolean"}}, read_only=True)
def t_perks(args):
    r = api.request("GET", f"/actors/{seg(args.get('target', 'player'))}/perks", all="true", skill=args.get("skill"))
    perks = [p for p in r["perks"] if not p.get("internal") and (p.get("has") or not args.get("only_owned"))]
    return {"perks": [{k: p.get(k) for k in ("formId", "name", "skill", "rank", "ranks", "has", "requirementsMet", "description")}
                      for p in perks]}


@tool("change_perk", "Add or remove a perk (formId from list_perks).",
      {"perk": {"type": "string"}, "action": {"type": "string", "enum": ["add", "remove"]}, "target": TARGET},
      ["perk", "action"])
def t_change_perk(args):
    who = args.get("target", "player")
    if args["action"] == "add":
        return api.add_perk(who, args["perk"])
    return api.remove_perk(who, args["perk"])


@tool("learn_spell", "Teach a spell, power or shout (formId from find_forms with type SPEL or SHOU).",
      {"spell": {"type": "string"}, "target": TARGET}, ["spell"])
def t_spell(args):
    return api.add_spell(args.get("target", "player"), args["spell"])


@tool("set_world", "Set the time of day (hour 0-24) and/or force a weather (WTHR formId).",
      {"hour": {"type": "number"}, "weather": {"type": "string"}})
def t_world(args):
    out = {}
    if "hour" in args:
        out["time"] = api.set_time(args["hour"])
    if args.get("weather"):
        out["weather"] = api.set_weather(args["weather"])
    if not out:
        raise ToolError("Give 'hour' and/or 'weather'.")
    return out


@tool("show_message",
      "Show a message to the player in the game: a corner notification, or a message box (box=true) that "
      "pauses until dismissed. Use it to talk to the player. At most 200 characters.",
      {"text": {"type": "string"}, "box": {"type": "boolean"}}, ["text"])
def t_message(args):
    return api.notify(args["text"], bool(args.get("box")))


@tool("console_command",
      "Run a raw Skyrim console command. Powerful and unchecked: can break quests or saves. Prefer other tools.",
      {"command": {"type": "string"}, "target": {"type": "string"}}, ["command"], destructive=True,
      enabled=ALLOW_CONSOLE)
def t_console(args):
    return api.console(args["command"], args.get("target"))


class ToolError(Exception):
    pass


def call_tool(name: str, args: dict) -> dict:
    """Runs a tool. Problems become results with isError=true, so Claude sees them and can retry."""
    entry = TOOLS.get(name)
    if not entry:
        return text_result(f"Unknown tool '{name}'.", error=True)
    try:
        return text_result(entry["fn"](args or {}))
    except ToolError as e:
        return text_result(str(e), error=True)
    except SkyrimAPIError as e:
        # The API's error body (message, code, "did you mean" suggestions) is passed through as is.
        return text_result({"httpStatus": e.status, **(e.body if isinstance(e.body, dict) else {"error": e.body})}, error=True)
    except (OSError, ConnectionError) as e:
        return text_result(f"Can't reach the game at {HOST}:{PORT}: {e}. Is Skyrim running with the plugin?", error=True)


def text_result(value, error=False) -> dict:
    text = value if isinstance(value, str) else json.dumps(value, ensure_ascii=False, separators=(",", ":"))
    return {"content": [{"type": "text", "text": text}], "isError": error}


# =============================================================================
# 3. Prompts: ready-made instructions the user can pick (slash commands in Claude Code)
# =============================================================================

PROMPTS = {
    "game_master": {
        "description": "Watch the game and react to it as a game master, in a given style.",
        "arguments": [{"name": "style", "description": "e.g. 'helpful companion', 'make it harder', 'chaotic trickster'.",
                       "required": False}],
        "text": (
            "You are a game master for my Skyrim game, with the style: {style}.\n"
            "1. Call `observe` to see the game state and what changed.\n"
            "2. Decide whether anything deserves a reaction. Usually do one small, fitting thing, or nothing. "
            "Examples: a potion when health is low, a themed item after a quest stage, a short in-character "
            "`show_message`, extra enemies if the fight is too easy.\n"
            "3. Never kill or delete the player, never remove items the player cares about, and don't spam "
            "messages (at most one per turn).\n"
            "4. Finish with one line saying what you saw and what you did."
        ),
    },
}


def get_prompt(name, args):
    p = PROMPTS.get(name)
    if not p:
        raise KeyError(name)
    style = (args or {}).get("style") or "helpful companion"
    return {"description": p["description"],
            "messages": [{"role": "user", "content": {"type": "text", "text": p["text"].format(style=style)}}]}


INSTRUCTIONS = (
    "Controls a running Skyrim game through the SkyrimAPI plugin. Start with `observe`. The server samples the "
    f"game every {INTERVAL:g} s in the background, so `observe` returns fresh state plus events since your last "
    "call; `wait_for_event` blocks until something notable happens. Items must come from the catalog "
    "(`find_items`); enchantments and poisons from `enchanting_options`. The API refuses unsafe items and clamps "
    "values, and failed calls return the API's error with 'suggestions' to retry with."
)


# =============================================================================
# 4. The protocol: JSON-RPC 2.0 over stdin/stdout
# =============================================================================

out_lock = threading.Lock()


def send(msg: dict):
    with out_lock:
        sys.stdout.write(json.dumps(msg, ensure_ascii=False) + "\n")
        sys.stdout.flush()


def handle(msg: dict):
    method, mid, params = msg.get("method"), msg.get("id"), msg.get("params") or {}
    if mid is None:
        return  # a notification (e.g. notifications/initialized): never answered
    try:
        if method == "initialize":
            asked = params.get("protocolVersion")
            result = {
                "protocolVersion": asked if asked in PROTOCOL_VERSIONS else PROTOCOL_VERSIONS[0],
                "capabilities": {"tools": {"listChanged": False}, "prompts": {"listChanged": False}},
                "serverInfo": {"name": SERVER_NAME, "version": SERVER_VERSION},
                "instructions": INSTRUCTIONS,
            }
            log(f"initialized by {params.get('clientInfo', {}).get('name', '?')} (protocol {result['protocolVersion']})")
        elif method == "ping":
            result = {}
        elif method == "tools/list":
            result = {"tools": [t["spec"] for t in TOOLS.values()]}
        elif method == "tools/call":
            log("tool:", params.get("name"), json.dumps(params.get("arguments") or {})[:200])
            result = call_tool(params.get("name"), params.get("arguments") or {})
        elif method == "prompts/list":
            result = {"prompts": [{"name": n, "description": p["description"], "arguments": p["arguments"]}
                                  for n, p in PROMPTS.items()]}
        elif method == "prompts/get":
            try:
                result = get_prompt(params.get("name"), params.get("arguments"))
            except KeyError:
                send({"jsonrpc": "2.0", "id": mid, "error": {"code": -32602, "message": f"no prompt '{params.get('name')}'"}})
                return
        else:
            send({"jsonrpc": "2.0", "id": mid, "error": {"code": -32601, "message": f"method not found: {method}"}})
            return
        send({"jsonrpc": "2.0", "id": mid, "result": result})
    except Exception as e:
        log("error:", traceback.format_exc())
        send({"jsonrpc": "2.0", "id": mid, "error": {"code": -32603, "message": str(e)}})


def main():
    log(f"starting; game API at {HOST}:{PORT}, sampling every {INTERVAL:g}s"
        + ("; console tool enabled" if ALLOW_CONSOLE else ""))
    threading.Thread(target=world.run_sampler, daemon=True, name="sampler").start()
    threading.Thread(target=world.run_events, daemon=True, name="events").start()
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except ValueError:
            send({"jsonrpc": "2.0", "id": None, "error": {"code": -32700, "message": "parse error"}})
            continue
        for m in msg if isinstance(msg, list) else [msg]:
            # Each request gets a thread, so a long wait_for_event doesn't block pings or other calls.
            threading.Thread(target=handle, args=(m,), daemon=True).start()


if __name__ == "__main__":
    main()
