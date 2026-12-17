"""Minimal Python client for the SkyrimAPI SKSE plugin.

    from skyrim_api import Skyrim
    s = Skyrim("192.168.1.50")
    s.add_item("player", "0x0001397E", 1)   # Iron Dagger
    s.add_perk("player", "0x000BABE4")       # Armsman (rank 1)

Only depends on the standard library. Events need `pip install websockets`.
"""
from __future__ import annotations

import json
import urllib.error
import urllib.parse
import urllib.request
from typing import Any


class SkyrimAPIError(RuntimeError):
    def __init__(self, status: int, body: Any):
        super().__init__(f"HTTP {status}: {body}")
        self.status = status
        self.body = body


class Skyrim:
    def __init__(self, host: str = "127.0.0.1", port: int = 8790, timeout: float = 15.0):
        self.base = f"http://{host}:{port}/api/v1"
        self.ws_url = f"ws://{host}:{port}/api/v1/events"
        self.timeout = timeout

    # -- transport ---------------------------------------------------------
    def request(self, method: str, path: str, body: dict | None = None, **query: Any) -> Any:
        url = self.base + path
        q = {k: v for k, v in query.items() if v is not None}
        if q:
            url += "?" + urllib.parse.urlencode(q)
        data = json.dumps(body).encode() if body is not None else None
        req = urllib.request.Request(url, data=data, method=method)
        if data is not None:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as resp:
                raw = resp.read()
                return json.loads(raw) if raw else None
        except urllib.error.HTTPError as e:
            raw = e.read()
            try:
                payload = json.loads(raw)
            except ValueError:
                payload = raw.decode(errors="replace")
            raise SkyrimAPIError(e.code, payload) from None

    @staticmethod
    def _seg(value: Any) -> str:
        return urllib.parse.quote(str(value), safe="")

    # -- meta / lookup -------------------------------------------------------
    def status(self):
        return self.request("GET", "/status")

    def find_forms(self, name: str | None = None, type: str | None = None, limit: int = 50):
        return self.request("GET", "/forms", name=name, type=type, limit=limit)["results"]

    def form(self, form_id: str):
        return self.request("GET", f"/forms/{self._seg(form_id)}")

    # -- player & actors -----------------------------------------------------
    def player(self):
        return self.request("GET", "/player")

    def actors(self, radius: float = 4096):
        return self.request("GET", "/actors", radius=radius)["actors"]

    def actor(self, ref: str = "player"):
        return self.request("GET", f"/actors/{self._seg(ref)}")

    def kill(self, ref: str):
        return self.request("POST", f"/actors/{self._seg(ref)}/kill")

    def resurrect(self, ref: str):
        return self.request("POST", f"/actors/{self._seg(ref)}/resurrect")

    def delete_ref(self, ref: str):
        return self.request("DELETE", f"/actors/{self._seg(ref)}")

    def start_combat(self, ref: str, target: str = "player"):
        return self.request("POST", f"/actors/{self._seg(ref)}/combat", {"target": target})

    def move_to(self, ref: str, position: list[float] | None = None, target: str | None = None):
        body = {"position": position} if position else {"target": target}
        return self.request("POST", f"/actors/{self._seg(ref)}/moveto", body)

    def get_av(self, ref: str, name: str):
        return self.request("GET", f"/actors/{self._seg(ref)}/av/{self._seg(name)}")

    def set_av(self, ref: str, name: str, value: float, op: str = "set"):
        return self.request("POST", f"/actors/{self._seg(ref)}/av", {"name": name, "value": value, "op": op})

    # -- perks / spells --------------------------------------------------------
    def perks(self, ref: str = "player"):
        return self.request("GET", f"/actors/{self._seg(ref)}/perks")["perks"]

    def add_perk(self, ref: str, perk: str, rank: int = 0):
        return self.request("POST", f"/actors/{self._seg(ref)}/perks", {"perk": perk, "rank": rank})

    def remove_perk(self, ref: str, perk: str):
        return self.request("DELETE", f"/actors/{self._seg(ref)}/perks/{self._seg(perk)}")

    def add_spell(self, ref: str, spell: str):
        return self.request("POST", f"/actors/{self._seg(ref)}/spells", {"spell": spell})

    def remove_spell(self, ref: str, spell: str):
        return self.request("DELETE", f"/actors/{self._seg(ref)}/spells/{self._seg(spell)}")

    # -- items -------------------------------------------------------------------
    def inventory(self, ref: str = "player"):
        return self.request("GET", f"/actors/{self._seg(ref)}/inventory")["items"]

    def add_item(self, ref: str, item: str, count: int = 1):
        return self.request("POST", f"/actors/{self._seg(ref)}/inventory", {"item": item, "count": count})

    def remove_item(self, ref: str, item: str, count: int | None = None):
        return self.request("DELETE", f"/actors/{self._seg(ref)}/inventory/{self._seg(item)}", count=count)

    def equip(self, ref: str, item: str, hand: str | None = None, add_if_missing: bool = True):
        body = {"item": item, "addIfMissing": add_if_missing}
        if hand:
            body["hand"] = hand
        return self.request("POST", f"/actors/{self._seg(ref)}/equip", body)

    def unequip(self, ref: str, item: str):
        return self.request("POST", f"/actors/{self._seg(ref)}/unequip", {"item": item})

    def unequip_all(self, ref: str = "player"):
        return self.request("POST", f"/actors/{self._seg(ref)}/unequip-all")

    # -- world ---------------------------------------------------------------
    def spawn(self, form: str, count: int = 1, distance: float = 200, combat: bool = False,
              persist: bool = False, at: str | None = None):
        body = {"form": form, "count": count, "distance": distance, "combat": combat, "persist": persist}
        if at:
            body["at"] = at
        return self.request("POST", "/spawn", body)["spawned"]

    def set_time(self, hour: float):
        return self.request("PUT", "/world/time", {"hour": hour})

    def set_weather(self, weather: str, immediate: bool = True):
        return self.request("PUT", "/world/weather", {"weather": weather, "immediate": immediate})

    def notify(self, text: str, box: bool = False, sound: str | None = None):
        body: dict[str, Any] = {"text": text, "box": box}
        if sound:
            body["sound"] = sound
        return self.request("POST", "/notify", body)

    def console(self, command: str, target: str | None = None):
        body = {"command": command}
        if target:
            body["target"] = target
        return self.request("POST", "/console", body)

    # -- settings / camera -------------------------------------------------------
    def settings(self, name: str | None = None, collection: str | None = None):
        return self.request("GET", "/settings", name=name, collection=collection)["settings"]

    def get_setting(self, name: str):
        return self.request("GET", f"/settings/{self._seg(name)}")

    def set_setting(self, name: str, value: Any, persist: bool = False):
        return self.request("PUT", f"/settings/{self._seg(name)}", {"value": value, "persist": persist})

    def fov(self):
        return self.request("GET", "/camera/fov")

    def set_fov(self, world: float | None = None, first_person: float | None = None, persist: bool = False):
        body: dict[str, Any] = {"persist": persist}
        if world is not None:
            body["world"] = world
        if first_person is not None:
            body["firstPerson"] = first_person
        return self.request("PUT", "/camera/fov", body)

    def set_view(self, mode: str):
        return self.request("POST", "/camera/view", {"mode": mode})

    # -- events ----------------------------------------------------------------
    async def events(self):
        """Async generator of event dicts. Requires `pip install websockets`."""
        import websockets  # type: ignore

        async with websockets.connect(self.ws_url) as ws:
            async for msg in ws:
                yield json.loads(msg)


if __name__ == "__main__":
    import argparse
    import pprint

    p = argparse.ArgumentParser(description="Call the SkyrimAPI plugin")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=8790)
    p.add_argument("method", help="GET/POST/PUT/DELETE")
    p.add_argument("path", help="path below /api/v1, e.g. /player")
    p.add_argument("body", nargs="?", help="JSON body")
    a = p.parse_args()
    s = Skyrim(a.host, a.port)
    pprint.pprint(s.request(a.method.upper(), a.path, json.loads(a.body) if a.body else None))
