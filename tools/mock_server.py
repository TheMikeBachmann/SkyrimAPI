#!/usr/bin/env python3
"""Fake SkyrimAPI server for trying the web page / clients without the game.

    python3 tools/mock_server.py            # http://127.0.0.1:8790/

Implements the HTTP endpoints with made-up state (no WebSocket events).
"""
from __future__ import annotations

import argparse
import difflib
import json
import re
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, unquote, urlparse

ROOT = Path(__file__).resolve().parent.parent

FORMS = {
    "0x00012EB7": {"type": "WEAP", "name": "Iron Sword", "editorId": "IronSword"},
    "0x0001397E": {"type": "WEAP", "name": "Iron Dagger", "editorId": "IronDagger"},
    "0x00012E49": {"type": "ARMO", "name": "Iron Helmet", "editorId": "ArmorIronHelmet"},
    "0x00012E46": {"type": "ARMO", "name": "Iron Armor", "editorId": "ArmorIronCuirass"},
    "0x0000000F": {"type": "MISC", "name": "Gold", "editorId": "Gold001"},
    "0x0003EADE": {"type": "ALCH", "name": "Potion of Minor Healing", "editorId": "RestoreHealth01"},
    "0x000BABE4": {"type": "PERK", "name": "Armsman", "editorId": "Armsman00"},
    "0x000BABED": {"type": "PERK", "name": "Barbarian", "editorId": "Barbarian00"},
    "0x00012FCD": {"type": "SPEL", "name": "Flames", "editorId": "Flames"},
    "0x00023A91": {"type": "LVLN", "name": "Bandit", "editorId": "LCharBanditMelee1HNordM"},
    "0x00039CFC": {"type": "NPC_", "name": "Wolf", "editorId": "EncWolf"},
    "0x0010A241": {"type": "WTHR", "name": "", "editorId": "SkyrimClear"},
}
for fid, f in FORMS.items():
    f.update(formId=fid, plugin="Skyrim.esm")


def _cat(fid, category, group, value, weight, **extra):
    gear = category in ("Weapons", "Heavy armor", "Light armor")
    e = {"formId": fid, "name": FORMS[fid]["name"], "category": category, "group": group, "value": value, "weight": weight,
         "canTemper": gear, "canEnchant": category != "Potions" and category != "Misc", "canPoison": category == "Weapons"}
    if e["canEnchant"]:
        e["enchantKind"] = "weapon" if category == "Weapons" else "armor"
    e.update(extra)
    return e


CATALOG = [
    _cat("0x0001397E", "Weapons", "Daggers", 10, 2.0, damage=4),
    _cat("0x00012EB7", "Weapons", "Swords", 25, 9.0, damage=7),
    _cat("0x00012E46", "Heavy armor", "Body", 125, 30.0, armor=25),
    _cat("0x00012E49", "Heavy armor", "Head", 60, 5.0, armor=15),
    _cat("0x0003EADE", "Potions", "Restore Health", 17, 0.5),
    _cat("0x0000000F", "Misc", "Gold", 1, 0.0),
]

state = {
    "inventory": {"0x00012EB7": [1, True], "0x0000000F": [250, False], "0x0003EADE": [3, False]},
    "perks": {"0x000BABE4"},
    "actors": {},
    "next_ref": 0xFF000800,
    "hour": 12.0,
    "fov": [85.0, 80.0],
    "av": {"Health": 100.0, "Magicka": 100.0, "Stamina": 100.0},
    "settings": {
        "fDefaultWorldFOV:Display": ["ini", 85.0], "bShowCompass:Interface": ["prefs", True],
        "iShadowMapResolution:Display": ["prefs", 2048], "fJumpHeightMin": ["game", 76.0],
    },
}


def form(fid):
    return dict(FORMS[fid]) if fid in FORMS else None


def resolve(text):
    if text in FORMS:
        return text
    if "|" in text or ":" in text:
        local = int(re.split(r"[|:]", text, 1)[1], 16)
        cand = f"0x{local:08X}"
        return cand if cand in FORMS else None
    for fid, f in FORMS.items():
        if f["editorId"].lower() == text.lower():
            return fid
    return None


TEMPER = {"fine": 1.1, "superior": 1.2, "exquisite": 1.3, "flawless": 1.4, "epic": 1.5, "legendary": 1.6}


def check_properties(props, f):
    """Rough version of the plugin's checks: which properties don't fit item f."""
    if not props:
        return {}
    problems = []
    if not isinstance(props, dict):
        raise Error(400, "'properties' must be an object")
    for key in props:
        if key not in ("name", "temper", "enchantment", "charge", "poison"):
            raise Error(400, f"unknown property '{key}' (supported: name, temper, enchantment, charge, poison)")
    gear = f["type"] in ("WEAP", "ARMO")
    if "temper" in props and not gear:
        problems.append(f"temper: only weapons and armor can be tempered, not {f['type']}")
    if "enchantment" in props and not gear:
        problems.append(f"enchantment: only weapons and armor can be enchanted, not {f['type']}")
    if "charge" in props and f["type"] != "WEAP":
        problems.append("charge: only weapons have enchantment charge")
    if "poison" in props and f["type"] != "WEAP":
        problems.append("poison: only weapons can be poisoned")
    if problems:
        e = Error(400, "properties don't fit this item: " + "; ".join(problems))
        e.extra = {"code": "invalid_properties", "problems": problems}
        raise e
    applied = dict(props)
    if isinstance(props.get("temper"), str):
        applied["temper"] = TEMPER.get(props["temper"].lower(), 1.0)
    return applied


def player():
    return {"refId": "0x00000014", "name": "Prisoner", "base": {"formId": "0x00000007", "type": "NPC_", "name": "Prisoner"},
            "position": [-12000.0, 5000.0, 1200.0], "angleZ": 0.0, "disabled": False,
            "cell": {"formId": "0x0000003C", "type": "WRLD", "name": "Tamriel"},
            "location": {"formId": "0x00018A56", "type": "LCTN", "name": "Whiterun Hold"},
            "actor": {"level": 12, "dead": False, "hostileToPlayer": False, "health": state["av"]["Health"],
                      "magicka": state["av"]["Magicka"], "stamina": state["av"]["Stamina"],
                      "race": {"formId": "0x00013746", "type": "RACE", "name": "Nord"}}}


class Error(Exception):
    def __init__(self, status, msg, code=None, suggestions=None):
        super().__init__(msg)
        self.status = status
        self.extra = {} if code is None else {"code": code, "suggestions": suggestions or []}


def _norm(text):
    # "IronSword" / "iron_sword" / "Iron Sword" -> "ironsword", like the plugin.
    return re.sub(r"[^a-z0-9]", "", str(text).lower())


def _score(query, cand):
    q, c = _norm(query), _norm(cand)
    if not q or not c:
        return 0.0
    if q == c:
        return 1.0
    best = difflib.SequenceMatcher(None, q, c).ratio()
    if len(q) >= 3 and q in c:
        best = max(best, 0.7 + 0.25 * len(q) / len(c))
    return best


def form_not_found(query):
    """Mimics the plugin's 404: error + code + fuzzy suggestions."""
    scored = []
    for f in FORMS.values():
        s = max(_score(query, f["name"]), _score(query, f["editorId"]))
        if s >= 0.55:
            scored.append(dict(f, score=round(s, 2), reason="similar name"))
    scored.sort(key=lambda f: -f["score"])
    return Error(404, f"no form matches {json.dumps(query)}", "form_not_found", scored[:5])


def route(method, path, q, body):
    p = [unquote(x) for x in path.strip("/").split("/")][2:]  # drop api/v1
    get = lambda k, d=None: body.get(k, q.get(k, d))

    if p == ["status"]:
        return {"api": "SkyrimAPI (mock)", "pluginVersion": "0.1.0", "gameVersion": "1.7.104.0", "dataLoaded": True, "inWorld": True, "paused": False}
    if p == ["forms"]:
        name, typ = (get("name") or "").lower(), get("type")
        res = [f for f in FORMS.values() if (not typ or f["type"] == typ) and (not name or name in f["name"].lower() or name in f["editorId"].lower())]
        return {"results": res, "count": len(res)}
    if p == ["enchanting"]:
        def eff(fid, name, kind, mag, dur, desc):
            e = {"formId": fid, "name": name, "kind": kind, "hasMagnitude": mag > 0, "hasDuration": dur > 0, "description": desc}
            if mag > 0:
                e.update(maxMagnitude=mag, magnitudeCap=max(10, mag * 5))
            if dur > 0:
                e.update(maxDuration=dur, durationCap=max(10, dur * 3))
            return e
        return {
            "weapon": {"effects": [eff("0x0004605A", "Fire Damage", "weapon", 30.0, 0, "Burns the target for <mag> points. Targets on fire take extra damage."),
                                   eff("0x0004605C", "Frost Damage", "weapon", 30.0, 0, "Target takes <mag> frost damage to Health and Stamina."),
                                   eff("0x000ACBB5", "Paralyze", "weapon", 0.0, 2, "Chance to paralyze the target for <dur> seconds.")],
                       "enchantments": [{"formId": "0x00049BB7", "type": "ENCH", "name": "Fire Damage", "plugin": "Skyrim.esm"}]},
            "armor": {"effects": [eff("0x0007A0F3", "Fortify Health", "armor", 50.0, 0, "Health is increased by <mag> points."),
                                  eff("0x0007A0F4", "Fortify Magicka", "armor", 50.0, 0, "Magicka is increased by <mag> points.")],
                      "enchantments": [{"formId": "0x0007A0FC", "type": "ENCH", "name": "Fortify Health", "plugin": "Skyrim.esm"}]},
            "poisons": [{"formId": "0x0003A5A4", "type": "ALCH", "name": "Weak Poison", "plugin": "Skyrim.esm"}],
            "temper": [{"name": n, "value": v} for n, v in [("none", 1.0)] + list(TEMPER.items())],
            "maxEffects": 4, "charge": {"default": 3000, "min": 100, "max": 10000}, "maxPoisonHits": 100,
        }
    if p == ["catalog"]:
        return {"items": CATALOG, "count": len(CATALOG)}
    if p == ["player"]:
        return player()
    if p == ["actors"]:
        return {"actors": [player()] + list(state["actors"].values()), "radius": float(get("radius", 4096))}
    if p == ["spawn"]:
        fid = resolve(str(get("form")))
        if not fid:
            raise form_not_found(get("form"))
        if FORMS[fid]["type"] not in ("NPC_", "LVLN"):
            applied = check_properties(get("properties"), FORMS[fid])
            return {"spawned": [dict(refId=f"0x{0xFF000900 + i:08X}", name=FORMS[fid]["name"], base=form(fid), properties=applied or None)
                                for i in range(min(int(get("count", 1)), 50))]}
        out = []
        for _ in range(int(get("count", 1))):
            ref = f"0x{state['next_ref']:08X}"
            state["next_ref"] += 1
            a = {"refId": ref, "name": FORMS[fid]["name"], "base": form(fid), "position": [0, 0, 0], "angleZ": 0, "disabled": False,
                 "actor": {"level": 5, "dead": False, "hostileToPlayer": bool(get("combat")), "health": 60.0, "magicka": 0, "stamina": 50}}
            state["actors"][ref] = a
            out.append(a)
        return {"spawned": out}
    if p[:1] == ["actors"] and len(p) >= 2:
        ref = p[1]
        rest = p[2:]
        if method == "DELETE" and not rest:
            state["actors"].pop(ref, None)
            return {"deleted": ref}
        if rest == ["kill"]:
            state["actors"][ref]["actor"].update(dead=True, health=0)
            return state["actors"][ref]
        if rest == ["resurrect"]:
            state["actors"][ref]["actor"].update(dead=False, health=60)
            return state["actors"][ref]
        if rest == ["combat"]:
            return {"started": True}
        if rest == ["av"]:
            state["av"][get("name")] = float(get("value"))
            return {"name": get("name"), "current": float(get("value")), "base": float(get("value"))}
        if rest == ["perks"] and method == "GET":
            skills = {"0x000BABE4": "One-Handed", "0x000BABED": "Two-Handed"}

            def perk(fid):
                return dict(form(fid), skill=skills.get(fid), rank=1, ranks=5, internal=False,
                            has=fid in state["perks"], requirementsMet=True, description="(mock) perk description")
            ids = [f for f, v in FORMS.items() if v["type"] == "PERK"] if get("all") in ("true", "1") else state["perks"]
            return {"perks": [perk(x) for x in ids]}
        if rest == ["perks"]:
            fid = resolve(str(get("perk")))
            state["perks"].add(fid)
            return {"perk": form(fid), "hasPerk": True}
        if rest[:1] == ["perks"]:
            state["perks"].discard(resolve(rest[1]))
            return {"perk": form(resolve(rest[1])), "hasPerk": False}
        if rest[:1] == ["spells"]:
            return {"spell": form(resolve(str(get("spell")))), "hasSpell": True}
        inv = state["inventory"]
        if rest == ["inventory"] and method == "GET":
            return {"items": [dict(form(k), count=c, worn=w) for k, (c, w) in inv.items()]}
        if rest == ["inventory"]:
            fid = resolve(str(get("item")))
            if not fid:
                raise form_not_found(get("item"))
            count = int(get("count", 1))
            props = get("properties")
            if not props:
                inv.setdefault(fid, [0, False])[0] += count
                return {"item": form(fid), "added": count}
            applied = check_properties(props, FORMS[fid])
            inv.setdefault(fid, [0, False])[0] += count
            return {"item": form(fid), "added": count, "items": [{"item": form(fid), "properties": applied} for _ in range(count)]}
        if rest[:1] == ["inventory"]:
            fid = resolve(rest[1])
            have = inv.get(fid, [0])[0]
            n = min(int(get("count", have)), have)
            if fid in inv:
                inv[fid][0] -= n
                if inv[fid][0] <= 0:
                    del inv[fid]
            return {"item": form(fid), "removed": n}
        if rest in (["equip"], ["unequip"]):
            fid = resolve(str(get("item")))
            if not fid:
                raise form_not_found(get("item"))
            applied = check_properties(get("properties"), FORMS[fid])
            inv.setdefault(fid, [1, False])[1] = rest == ["equip"]
            out = {rest[0] + "ped": form(fid)}
            if applied:
                out["properties"] = applied
            return out
        if rest == ["unequip-all"]:
            for v in inv.values():
                v[1] = False
            return {"unequipped": []}
        if not rest:
            return player() if ref in ("player", "0x00000014") else state["actors"][ref]
    if p == ["world", "time"]:
        if method == "PUT":
            state["hour"] = float(get("hour"))
        return {"hour": state["hour"], "daysPassed": 3.5}
    if p == ["world", "weather"]:
        return {"current": form(resolve(str(get("weather", "0x0010A241"))))}
    if p == ["camera", "fov"]:
        if method == "PUT":
            state["fov"] = [float(get("world", state["fov"][0])), float(get("firstPerson", state["fov"][1]))]
        return {"world": state["fov"][0], "firstPerson": state["fov"][1]}
    if p == ["camera", "view"]:
        return {"mode": get("mode")}
    if p == ["notify"]:
        text = get("text")
        if not isinstance(text, str) or not text:
            raise Error(400, "'text' must be a non-empty string")
        if len(text) > 200:
            raise Error(400, f"'text' is {len(text)} characters; at most 200 fit on screen")
        print(f"(mock) on screen: {text}", flush=True)
        return {"shown": "box" if get("box") else "notification", "text": text}
    if p == ["console"]:
        return {"command": get("command"), "output": f"(mock) ran: {get('command')}\n"}
    if p == ["settings"]:
        name = (get("name") or "").lower()
        return {"settings": [{"name": k, "collection": c, "value": v} for k, (c, v) in state["settings"].items()
                             if name in k.lower() and (not get("collection") or c == get("collection"))]}
    if p[:1] == ["settings"] and len(p) == 2:
        if p[1] not in state["settings"]:
            names = sorted(state["settings"], key=lambda k: -_score(p[1], k.split(":")[0]))
            raise Error(404, f"no setting named '{p[1]}'", "unknown_setting",
                        [{"name": k, "collection": state["settings"][k][0], "score": round(_score(p[1], k.split(":")[0]), 2)}
                         for k in names[:5] if _score(p[1], k.split(":")[0]) >= 0.55])
        if method == "PUT":
            state["settings"][p[1]][1] = get("value")
        c, v = state["settings"][p[1]]
        return {"name": p[1], "collection": c, "value": v}
    raise Error(404, "no such endpoint")


class Handler(BaseHTTPRequestHandler):
    def _send(self, status, payload, ctype="application/json"):
        data = payload if isinstance(payload, bytes) else json.dumps(payload).encode()
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_OPTIONS(self):
        self.send_response(204)
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, PUT, PATCH, DELETE, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type")
        self.end_headers()

    def _handle(self):
        url = urlparse(self.path)
        if url.path == "/":
            return self._send(200, (ROOT / "web" / "index.html").read_bytes(), "text/html; charset=utf-8")
        q = {k: v[0] for k, v in parse_qs(url.query).items()}
        length = int(self.headers.get("Content-Length") or 0)
        try:
            body = json.loads(self.rfile.read(length) or b"{}")
            self._send(200, route(self.command, url.path, q, body if isinstance(body, dict) else {}))
        except Error as e:
            self._send(e.status, {"error": str(e), **e.extra})
        except Exception as e:  # noqa: BLE001
            self._send(400, {"error": f"{type(e).__name__}: {e}"})

    do_GET = do_POST = do_PUT = do_DELETE = do_PATCH = _handle


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8790)
    a = ap.parse_args()
    print(f"mock SkyrimAPI on http://{a.host}:{a.port}/")
    ThreadingHTTPServer((a.host, a.port), Handler).serve_forever()
