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
    if p == ["player"]:
        return player()
    if p == ["actors"]:
        return {"actors": [player()] + list(state["actors"].values()), "radius": float(get("radius", 4096))}
    if p == ["spawn"]:
        fid = resolve(str(get("form")))
        if not fid:
            raise form_not_found(get("form"))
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
            return {"perks": [form(x) for x in state["perks"]]}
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
            inv.setdefault(fid, [0, False])[0] += int(get("count", 1))
            return {"item": form(fid), "added": int(get("count", 1))}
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
            inv.setdefault(fid, [1, False])[1] = rest == ["equip"]
            return {rest[0] + "ped": form(fid)}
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
