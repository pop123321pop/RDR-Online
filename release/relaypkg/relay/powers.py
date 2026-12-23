"""Admin / mod powers: validation of host/admin commands that the relay fans out to every client in a room.
The relay never interprets game semantics; it checks permission, rate and shape, then pushes FX to all."""
import re

BOOL_KEYS = ("infinite_ammo", "god", "no_reload", "one_hit", "infinite_dynamite", "no_wanted", "freeze_npcs")
KINDS = ("horse", "weapon", "item", "npc", "bot", "prop")
ID_RE = re.compile(r"^[A-Za-z0-9_.\- ]{1,40}$")


class PowerError(Exception):
    pass


def _slot(v, allow_all=True):
    if v in ("all", None) and allow_all:
        return "all"
    try:
        v = int(v)
    except (TypeError, ValueError):
        raise PowerError("slot must be a number" + (" or 'all'" if allow_all else ""))
    if not 0 <= v < 8:
        raise PowerError("slot 0-7")
    return v


def _pos(v):
    if v in ("me", "front", "target", None):
        return v or "me"
    if isinstance(v, list) and len(v) == 3:
        try:
            p = [round(float(x), 2) for x in v]
        except (TypeError, ValueError):
            raise PowerError("bad position")
        if any(abs(x) > 100000 for x in p):
            raise PowerError("position out of range")
        return p
    raise PowerError("at: 'me', 'front' or [x,y,z]")


def validate(cmd, args, cfg):
    """-> normalized (cmd, args) or raises PowerError. Unknown keys are dropped."""
    if not isinstance(args, dict):
        raise PowerError("args must be an object")
    if cmd == "spawn":
        kind = str(args.get("kind", ""))
        if kind not in cfg["power_kinds"]:
            raise PowerError("kind must be one of %s" % ",".join(cfg["power_kinds"]))
        ident = str(args.get("id", ""))
        if not ID_RE.match(ident):
            raise PowerError("bad id")
        try:
            n = int(args.get("count", 1))
        except (TypeError, ValueError):
            raise PowerError("bad count")
        n = max(1, min(int(cfg["power_max_spawn"]), n))
        out = {"kind": kind, "id": ident, "count": n, "at": _pos(args.get("at"))}
        if "for" in args:
            out["for"] = _slot(args["for"])       # whose position "me" refers to (default: the sender)
        if args.get("persist"):
            out["persist"] = True        # relay stores it in the room's world (key "ent.N") when the sender owns it
        if args.get("hostile") is not None:
            out["hostile"] = bool(args["hostile"])
        return cmd, out
    if cmd == "set":
        key = str(args.get("key", ""))
        v = args.get("value")
        if key in BOOL_KEYS:
            return cmd, {"key": key, "value": bool(v)}
        try:
            if key == "slowmo":      # 1.0 = normal speed
                return cmd, {"key": key, "value": max(0.1, min(1.0, round(float(v), 2)))}
            if key == "time":        # hour of day
                return cmd, {"key": key, "value": round(float(v) % 24, 2)}
            if key == "gravity":
                return cmd, {"key": key, "value": max(0.1, min(3.0, round(float(v), 2)))}
        except (TypeError, ValueError):
            raise PowerError("value must be a number")
        if key == "weather":
            w = str(v)
            if w not in cfg["power_weather"]:
                raise PowerError("weather must be one of %s" % ",".join(cfg["power_weather"]))
            return cmd, {"key": key, "value": w}
        raise PowerError("unknown setting")
    if cmd in ("give",):
        ident = str(args.get("item", ""))
        if not ID_RE.match(ident):
            raise PowerError("bad item")
        return cmd, {"slot": _slot(args.get("slot")), "item": ident,
                     "count": max(1, min(999, int(args.get("count", 1) or 1)))}
    if cmd == "swap":
        skin = str(args.get("skin", ""))
        if not ID_RE.match(skin):
            raise PowerError("bad skin")
        return cmd, {"slot": _slot(args.get("slot")), "skin": skin}
    if cmd in ("heal", "revive"):
        return cmd, {"slot": _slot(args.get("slot"))}
    if cmd == "teleport":
        out = {"slot": _slot(args.get("slot"))}
        if "to_slot" in args:
            out["to_slot"] = _slot(args["to_slot"], False)
        else:
            out["to"] = _pos(args.get("to"))
        return cmd, out
    if cmd == "kill_npcs":
        return cmd, {}
    if cmd == "despawn":     # remove things this panel/admin spawned
        return cmd, {"kind": str(args.get("kind", "all"))[:16]}
    if cmd == "cheat":       # a Modding Studio cheat by name
        name = str(args.get("name", ""))
        if not re.match(r"^[a-z0-9_]{1,32}$", name):
            raise PowerError("bad cheat name")
        return cmd, {"name": name, "on": bool(args.get("on", True))}
    raise PowerError("unknown command")


STICKY = ("set",)      # replayed to late joiners
