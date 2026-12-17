#!/usr/bin/env python3
"""Hammers the item endpoints of a running game to check nothing breaks.

    python3 tools/item_smoke_test.py [--host http://127.0.0.1:8790] [--save-reload] [--seed N]

Adds items from every catalog category to the player, enchants copies with
every effect /enchanting offers (some with out-of-range values, which must be
clamped), equips and drops customized items, and checks that items outside the
catalog are refused. With --save-reload it then saves to a separate save named
"SkyrimAPITest", loads it and checks the enchanted items survived.

This changes the loaded character. Don't save afterwards: load your own save
again (the test save is separate and can be deleted).
"""
from __future__ import annotations

import argparse
import json
import random
import sys
import time
import urllib.error
import urllib.request

failures: list[str] = []


def call(base, method, path, body=None, expect_ok=True):
    req = urllib.request.Request(base + path, method=method,
                                 data=json.dumps(body).encode() if body is not None else None,
                                 headers={"Content-Type": "application/json"} if body is not None else {})
    try:
        with urllib.request.urlopen(req, timeout=60) as r:
            return r.status, json.loads(r.read() or b"null")
    except urllib.error.HTTPError as e:
        data = json.loads(e.read() or b"null")
        if expect_ok:
            failures.append(f"{method} {path} {json.dumps(body)[:300]} -> {e.code} {data.get('error') if isinstance(data, dict) else data}")
        return e.code, data
    except (urllib.error.URLError, ConnectionError, TimeoutError) as e:
        print(f"\nThe game stopped answering during {method} {path}: {e}")
        print("It probably crashed. Check Documents/My Games/Skyrim Special Edition/SKSE/ for a crash-*.log and SkyrimAPI.log.")
        print("Last request body:", json.dumps(body))
        sys.exit(2)


def wait_in_world(base, timeout=180):
    end = time.time() + timeout
    while time.time() < end:
        try:
            _, s = call(base, "GET", "/status", expect_ok=False)
            if isinstance(s, dict) and s.get("inWorld"):
                return True
        except SystemExit:
            pass
        time.sleep(2)
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="http://127.0.0.1:8790")
    ap.add_argument("--save-reload", action="store_true")
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()
    base = args.host.rstrip("/") + "/api/v1"
    rnd = random.Random(args.seed)

    _, status = call(base, "GET", "/status")
    if not status.get("inWorld"):
        sys.exit("Load a save (or start a game) first: the API reports the game is not in the world.")
    _, cat = call(base, "GET", "/catalog")
    _, ench = call(base, "GET", "/enchanting")
    items = cat["items"]
    print(f"catalog: {len(items)} items; effects: {len(ench['weapon']['effects'])} weapon, {len(ench['armor']['effects'])} armor; "
          f"{len(ench['poisons'])} poisons")

    # 1. Plain items from every category and group.
    by_group: dict[tuple, list] = {}
    for it in items:
        by_group.setdefault((it["category"], it["group"]), []).append(it)
    n = 0
    for (category, group), group_items in sorted(by_group.items()):
        for it in rnd.sample(group_items, min(2, len(group_items))):
            call(base, "POST", "/actors/player/inventory", {"item": it["formId"], "count": 1})
            n += 1
    print(f"plain adds: {n} items from {len(by_group)} groups")

    weapons = [i for i in items if i["canEnchant"] and i.get("enchantKind") == "weapon"]
    armors = [i for i in items if i["canEnchant"] and i.get("enchantKind") == "armor"]
    poisons = ench["poisons"]
    tiers = [t["name"] for t in ench["temper"]]

    def effect_spec(e, wild):
        x = {"effect": e["formId"]}
        if e["hasMagnitude"]:
            x["magnitude"] = e["magnitudeCap"] * 3 if wild else rnd.uniform(1, e["magnitudeCap"])
        if e["hasDuration"]:
            x["duration"] = -5 if wild else rnd.randint(1, e["durationCap"])
        return x

    # 2. Every effect on a random matching item, sometimes paired, sometimes wild values.
    made = 0
    for kind, pool in (("weapon", weapons), ("armor", armors)):
        effects = ench[kind]["effects"]
        for idx, e in enumerate(effects):
            it = rnd.choice(pool)
            wild = idx % 5 == 0
            specs = [effect_spec(e, wild)]
            if idx % 3 == 0 and len(effects) > 1:
                other = rnd.choice([x for x in effects if x["formId"] != e["formId"]])
                specs.append(effect_spec(other, False))
            props = {"enchantment": {"effects": specs}, "name": f"Test {kind} {idx}"}
            if it["canTemper"]:
                props["temper"] = rnd.choice(tiers)
            if kind == "weapon":
                props["charge"] = 50 if wild else rnd.randint(100, 10000)
                if it["canPoison"] and poisons and idx % 2 == 0:
                    props["poison"] = {"poison": rnd.choice(poisons)["formId"], "count": 500 if wild else rnd.randint(1, 20)}
            code, r = call(base, "POST", "/actors/player/inventory", {"item": it["formId"], "count": 1, "properties": props})
            if code == 200:
                made += 1
                p = r["items"][0]["properties"]
                if "enchantment" not in p:
                    failures.append(f"{it['name']} + {e['name']}: no enchantment applied: {json.dumps(p)[:300]}")
                if wild and not p.get("adjusted") and (e["hasMagnitude"] or e["hasDuration"]):
                    failures.append(f"{e['name']}: out-of-range values were not reported as adjusted")
    print(f"enchanted copies: {made}")

    # 3. Ready-made enchantments.
    for kind, pool in (("weapon", weapons), ("armor", armors)):
        for en in rnd.sample(ench[kind]["enchantments"], min(10, len(ench[kind]["enchantments"]))):
            call(base, "POST", "/actors/player/inventory", {"item": rnd.choice(pool)["formId"], "properties": {"enchantment": en["formId"]}})
    print("ready-made enchantments: ok")

    # 4. Equip and drop customized copies.
    w, a = rnd.choice([x for x in weapons if x["group"] not in ("Bows", "Crossbows")]), rnd.choice([x for x in armors if x["category"] != "Jewelry"])
    we, ae = ench["weapon"]["effects"][0], ench["armor"]["effects"][0]
    call(base, "POST", "/actors/player/equip", {"item": w["formId"], "properties": {"name": "Equipped test", "enchantment": {"effects": [{"effect": we["formId"]}]}}})
    call(base, "POST", "/actors/player/equip", {"item": a["formId"], "properties": {"temper": "legendary", "enchantment": {"effects": [{"effect": ae["formId"]}]}}})
    call(base, "POST", "/spawn", {"form": w["formId"], "count": 3, "properties": {"name": "Dropped test", "enchantment": {"effects": [{"effect": we["formId"]}]}}})
    print("equip + drop: ok")

    # 5. Things that must be refused, not crash.
    code, r = call(base, "POST", "/actors/player/inventory", {"item": w["formId"], "properties": {"enchantment": {"effects": [{"effect": ae["formId"]}]}}}, expect_ok=False)
    if code != 400:
        failures.append(f"armor effect on a weapon was not refused: {code}")
    code, r = call(base, "POST", "/actors/player/inventory", {"item": a["formId"], "properties": {"poison": poisons[0]["formId"]}}, expect_ok=False)
    if code != 400:
        failures.append(f"poison on armor was not refused: {code}")
    catalog_ids = {i["formId"] for i in items}
    refused = 0
    for t in ("WEAP", "ARMO", "MISC"):
        _, found = call(base, "GET", f"/forms?type={t}&limit=1000")
        others = [f for f in found["results"] if f["formId"] not in catalog_ids and not f.get("name")]
        for f in others[:5]:
            code, r = call(base, "POST", "/actors/player/inventory", {"item": f["formId"]}, expect_ok=False)
            if code == 400 and r.get("code") == "unsafe_item":
                refused += 1
            elif code != 200:
                failures.append(f"unnamed {t} {f['formId']}: unexpected {code} {r}")
            else:
                failures.append(f"unnamed {t} {f['formId']} was added")
    print(f"unsafe items refused: {refused}")

    _, inv = call(base, "GET", "/actors/player/inventory")
    instances = sum(len(i.get("instances", [])) for i in inv["items"])
    print(f"inventory: {len(inv['items'])} entries, {instances} customized stacks")

    # 6. Save to a separate file and load it back.
    if args.save_reload:
        call(base, "POST", "/console", {"command": "save SkyrimAPITest"})
        time.sleep(5)
        call(base, "POST", "/console", {"command": "load SkyrimAPITest"})
        time.sleep(5)
        if not wait_in_world(base):
            sys.exit("The test save did not finish loading within 3 minutes (crash?). Check the SKSE folder for a crash log.")
        time.sleep(3)
        _, inv2 = call(base, "GET", "/actors/player/inventory")
        after = sum(len(i.get("instances", [])) for i in inv2["items"])
        print(f"after reload: {after} customized stacks (before: {instances})")
        if after < instances * 0.9:
            failures.append(f"customized items lost on reload: {instances} -> {after}")

    print()
    if failures:
        print(f"{len(failures)} problem(s):")
        for f in failures[:50]:
            print(" -", f)
        sys.exit(1)
    print("All good: the game is still running and every check passed.")


if __name__ == "__main__":
    main()
