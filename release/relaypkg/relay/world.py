"""RDR-Online persistent characters + world state (sqlite, stdlib only). See PROTOCOL.md section 3.

Identity is accounts-free: the client makes a random secret `key` once and keeps it locally; the server stores
only sha256(key). Whoever holds the key is that character. Names are display text, not identity.

Trust model (host-authoritative game, server-authoritative economy):
  * a client can never set its own xp / money / inventory;
  * xp and money only come from EVENTS reported by the host of the room the player is in, and the server
    prices them from its own reward table, with caps (per event, per hour, repeated-victim decay);
  * spending (BUY) is checked against the server's price list and balance;
  * a client may save only cosmetic / resume data for itself (position, loadout choice).
"""
import hashlib, json, sqlite3, time

REWARDS = {            # event type -> (xp, money); the server prices events, the host only names them
    "pvp_kill": (50, 5), "npc_kill": (10, 2), "boss_kill": (150, 40), "match_win": (100, 25),
    "match_played": (20, 0), "revive": (15, 0), "bounty": (0, 0), "quest": (0, 0)}
XP_PER_HOUR = 3000     # per character
MONEY_PER_HOUR = 600
SAME_VICTIM_FULL = 5   # pvp kills of one victim per 10 min that still pay; after that they pay nothing
MAX_INV_ITEMS, MAX_ITEM_COUNT, MAX_LEVEL = 32, 999, 60
MAX_WORLD_KEYS, MAX_KEY_LEN, MAX_VALUE_BYTES = 256, 48, 512
DEFAULT_SHOP = [       # ids are opaque to the server; the client maps them to in-game items
    {"id": "ammo_revolver", "name": "Revolver rounds x24", "price": 10, "level": 1},
    {"id": "ammo_rifle", "name": "Rifle rounds x12", "price": 15, "level": 2},
    {"id": "health_tonic", "name": "Health tonic", "price": 25, "level": 1},
    {"id": "dynamite", "name": "Dynamite x3", "price": 60, "level": 4},
    {"id": "wpn_scattergun", "name": "Scattergun", "price": 250, "level": 5},
    {"id": "wpn_repeater", "name": "Repeater", "price": 400, "level": 8},
    {"id": "skin_alt_1", "name": "Alternate outfit", "price": 500, "level": 10}]
DEFAULT_QUESTS = [     # goal.type is an event type; count events of that type (optionally with a matching "tag")
    {"id": "first_blood", "title": "First Blood", "text": "Win a shootout against another player.",
     "goal": {"type": "pvp_kill", "count": 1}, "xp": 100, "money": 20, "level": 1, "repeat": False},
    {"id": "varmints", "title": "Varmint Control", "text": "Put down 10 outlaws.",
     "goal": {"type": "npc_kill", "count": 10}, "xp": 150, "money": 40, "level": 1, "repeat": True},
    {"id": "top_gun", "title": "Top Gun", "text": "Win 3 matches.",
     "goal": {"type": "match_win", "count": 3}, "xp": 400, "money": 100, "level": 3, "repeat": True}]


def level_for(xp):
    """Level n needs 100*n*(n-1)/2 xp in total: 0, 100, 300, 600, 1000 ..."""
    lvl = 1
    while lvl < MAX_LEVEL and xp >= 100 * lvl * (lvl + 1) // 2:
        lvl += 1
    return lvl


def clean_name(s, n=24):
    s = "".join(ch for ch in str(s) if 32 <= ord(ch) < 127 and ch not in '"\\<>')[:n].strip()
    return s


def key_hash(key):
    return hashlib.sha256(("rdr-online:" + key).encode()).hexdigest()


class WorldError(Exception):
    def __init__(self, code, msg):
        super().__init__(msg)
        self.code, self.msg = code, msg


class World:
    def __init__(self, path, shop=None, quests=None):
        self.db = sqlite3.connect(path, check_same_thread=False)
        self.db.execute("PRAGMA journal_mode=WAL")
        self.db.executescript("""
        CREATE TABLE IF NOT EXISTS chars(pid INTEGER PRIMARY KEY, keyhash TEXT UNIQUE, name TEXT, created REAL,
            seen REAL, xp INTEGER DEFAULT 0, money INTEGER DEFAULT 0, kills INTEGER DEFAULT 0, deaths INTEGER DEFAULT 0,
            playtime INTEGER DEFAULT 0, inv TEXT DEFAULT '{}', save TEXT DEFAULT '{}', banned INTEGER DEFAULT 0);
        CREATE TABLE IF NOT EXISTS ledger(id INTEGER PRIMARY KEY, t REAL, pid INTEGER, what TEXT, dxp INTEGER,
            dmoney INTEGER, src TEXT);
        CREATE INDEX IF NOT EXISTS l_pid_t ON ledger(pid, t);
        CREATE TABLE IF NOT EXISTS quests(pid INTEGER, quest TEXT, progress INTEGER DEFAULT 0, done INTEGER DEFAULT 0,
            times INTEGER DEFAULT 0, PRIMARY KEY(pid, quest));
        CREATE TABLE IF NOT EXISTS worlds(name TEXT PRIMARY KEY, owner INTEGER, ver INTEGER DEFAULT 0, created REAL);
        CREATE TABLE IF NOT EXISTS wstate(world TEXT, k TEXT, v TEXT, ver INTEGER, PRIMARY KEY(world, k));
        """)
        self.db.commit()
        self.shop = shop or DEFAULT_SHOP
        self.quests = {q["id"]: q for q in (quests or DEFAULT_QUESTS)}
        self.victims = {}   # (killer pid, victim pid) -> [timestamps]

    # ---------- characters
    def auth(self, key, name, now=None):
        """Log in, creating the character on first use. Returns (profile, is_new)."""
        now = now or time.time()
        if not isinstance(key, str) or not (16 <= len(key) <= 128) or not key.isascii():
            raise WorldError("key", "key must be 16-128 ASCII characters")
        name = clean_name(name) or "Cowboy"
        h = key_hash(key)
        row = self.db.execute("SELECT pid, banned FROM chars WHERE keyhash=?", (h,)).fetchone()
        new = row is None
        if new:
            pid = self.db.execute("INSERT INTO chars(keyhash,name,created,seen) VALUES(?,?,?,?)", (h, name, now, now)).lastrowid
        else:
            pid = row[0]
            if row[1]:
                raise WorldError("banned", "this character is banned")
            self.db.execute("UPDATE chars SET name=?, seen=? WHERE pid=?", (name, now, pid))
        self.db.commit()
        return self.profile(pid, private=True), new

    def profile(self, pid, private=False):
        r = self.db.execute("SELECT pid,name,xp,money,kills,deaths,playtime,inv,save,created,seen FROM chars WHERE pid=?",
                            (pid,)).fetchone()
        if r is None:
            raise WorldError("nochar", "no such character")
        d = {"pid": r[0], "name": r[1], "xp": r[2], "level": level_for(r[2]), "kills": r[4], "deaths": r[5],
             "next": 100 * level_for(r[2]) * (level_for(r[2]) + 1) // 2}
        if private:
            d.update(money=r[3], playtime=r[6], inv=json.loads(r[7]), save=json.loads(r[8]))
        return d

    def find(self, name):
        r = self.db.execute("SELECT pid FROM chars WHERE name=? COLLATE NOCASE ORDER BY xp DESC LIMIT 1", (name,)).fetchone()
        return r[0] if r else None

    def board(self, by="xp", n=10):
        col = {"xp": "xp", "kills": "kills", "money": "money"}.get(by, "xp")
        rows = self.db.execute("SELECT pid,name,xp,kills,deaths FROM chars WHERE banned=0 ORDER BY %s DESC, pid LIMIT ?" % col,
                               (max(1, min(int(n), 50)),)).fetchall()
        return [{"rank": i + 1, "pid": r[0], "name": r[1], "xp": r[2], "level": level_for(r[2]), "kills": r[3],
                 "deaths": r[4]} for i, r in enumerate(rows)]

    def save(self, pid, save):
        """Client-owned resume data: where it was and what it had picked. Never trusted for anything of value."""
        if not isinstance(save, dict):
            raise WorldError("save", "save must be an object")
        s = json.dumps(save, separators=(",", ":"))
        if len(s) > 600:
            raise WorldError("save", "save too large (600 bytes max)")
        self.db.execute("UPDATE chars SET save=? WHERE pid=?", (s, pid))
        self.db.commit()

    # ---------- rewards
    def _budget(self, pid, now):
        r = self.db.execute("SELECT COALESCE(SUM(MAX(dxp,0)),0), COALESCE(SUM(MAX(dmoney,0)),0) FROM ledger "
                            "WHERE pid=? AND t>? AND src!='admin'", (pid, now - 3600)).fetchone()
        return max(0, XP_PER_HOUR - r[0]), max(0, MONEY_PER_HOUR - r[1])

    def grant(self, pid, what, dxp, dmoney, src="", now=None, capped=True):
        now = now or time.time()
        if capped:
            bx, bm = self._budget(pid, now)
            dxp, dmoney = min(dxp, bx), min(dmoney, bm)
        if dxp or dmoney:
            self.db.execute("UPDATE chars SET xp=MAX(0,xp+?), money=MAX(0,money+?) WHERE pid=?", (dxp, dmoney, pid))
        self.db.execute("INSERT INTO ledger(t,pid,what,dxp,dmoney,src) VALUES(?,?,?,?,?,?)", (now, pid, what, dxp, dmoney, src))
        return dxp, dmoney

    def apply_events(self, events, pids, src="", now=None):
        """events: [{"t": type, "who": slot, "target": slot, "tag": str}], pids: slot -> pid for the room's logged-in
        players. Returns {pid: {"dxp","dmoney","done":[quest ids]}}. Unknown types and unknown slots are skipped."""
        now = now or time.time()
        out = {}
        for ev in events[:32]:
            if not isinstance(ev, dict):
                continue
            typ, who = str(ev.get("t", "")), ev.get("who")
            pid = pids.get(who) if isinstance(who, int) else None
            if typ not in REWARDS or typ in ("bounty", "quest") or pid is None:
                continue
            xp, money = REWARDS[typ]
            if typ == "pvp_kill":
                vpid = pids.get(ev.get("target")) if isinstance(ev.get("target"), int) else None
                if vpid is None or vpid == pid:
                    continue                      # the victim must be another logged-in player in the room
                recent = [t for t in self.victims.get((pid, vpid), []) if now - t < 600]
                recent.append(now)
                self.victims[(pid, vpid)] = recent
                if len(recent) > SAME_VICTIM_FULL:
                    xp = money = 0                # farming one friend stops paying
                self.db.execute("UPDATE chars SET kills=kills+1 WHERE pid=?", (pid,))
                self.db.execute("UPDATE chars SET deaths=deaths+1 WHERE pid=?", (vpid,))
            o = out.setdefault(pid, {"dxp": 0, "dmoney": 0, "done": []})
            dx, dm = self.grant(pid, typ, xp, money, src, now)
            o["dxp"] += dx
            o["dmoney"] += dm
            for qid in self._quest_progress(pid, typ, str(ev.get("tag", "")), now, src):
                q = self.quests[qid]
                dx, dm = self.grant(pid, "quest:" + qid, q["xp"], q["money"], src, now)
                o["dxp"] += dx
                o["dmoney"] += dm
                o["done"].append(qid)
        if len(self.victims) > 5000:
            self.victims.clear()
        self.db.commit()
        return out

    # ---------- quests
    def quest_list(self, pid):
        lvl = self.profile(pid)["level"]
        st = {r[0]: r for r in self.db.execute("SELECT quest,progress,done,times FROM quests WHERE pid=?", (pid,))}
        out = []
        for q in self.quests.values():
            s = st.get(q["id"])
            out.append({"id": q["id"], "title": q["title"], "text": q["text"], "goal": q["goal"], "xp": q["xp"],
                        "money": q["money"], "level": q["level"], "locked": lvl < q["level"],
                        "active": bool(s) and not s[2], "progress": s[1] if s else 0, "times": s[3] if s else 0})
        return out

    def quest_accept(self, pid, qid):
        q = self.quests.get(qid)
        if q is None:
            raise WorldError("noquest", "no such quest")
        if self.profile(pid)["level"] < q["level"]:
            raise WorldError("level", "level %d needed" % q["level"])
        r = self.db.execute("SELECT done,times FROM quests WHERE pid=? AND quest=?", (pid, qid)).fetchone()
        if r and not r[0]:
            return
        if r and r[0] and not q.get("repeat"):
            raise WorldError("done", "already completed")
        self.db.execute("INSERT INTO quests(pid,quest,progress,done,times) VALUES(?,?,0,0,0) "
                        "ON CONFLICT(pid,quest) DO UPDATE SET progress=0, done=0", (pid, qid))
        self.db.commit()

    def _quest_progress(self, pid, typ, tag, now, src):
        done = []
        for qid, prog in self.db.execute("SELECT quest,progress FROM quests WHERE pid=? AND done=0", (pid,)).fetchall():
            q = self.quests.get(qid)
            if not q or q["goal"]["type"] != typ or (q["goal"].get("tag") and q["goal"]["tag"] != tag):
                continue
            prog += 1
            if prog >= q["goal"]["count"]:
                self.db.execute("UPDATE quests SET progress=?, done=1, times=times+1 WHERE pid=? AND quest=?", (prog, pid, qid))
                done.append(qid)
            else:
                self.db.execute("UPDATE quests SET progress=? WHERE pid=? AND quest=?", (prog, pid, qid))
        return done

    # ---------- shop
    def buy(self, pid, item, qty=1):
        it = next((s for s in self.shop if s["id"] == item), None)
        if it is None:
            raise WorldError("noitem", "no such item")
        qty = int(qty)
        if not 1 <= qty <= 20:
            raise WorldError("qty", "quantity 1-20")
        p = self.profile(pid, private=True)
        if p["level"] < it.get("level", 1):
            raise WorldError("level", "level %d needed" % it["level"])
        cost = it["price"] * qty
        if p["money"] < cost:
            raise WorldError("money", "not enough money")
        inv = p["inv"]
        if item not in inv and len(inv) >= MAX_INV_ITEMS:
            raise WorldError("full", "inventory full")
        inv[item] = min(MAX_ITEM_COUNT, int(inv.get(item, 0)) + qty)
        self.db.execute("UPDATE chars SET money=money-?, inv=? WHERE pid=?", (cost, json.dumps(inv, separators=(",", ":")), pid))
        self.db.execute("INSERT INTO ledger(t,pid,what,dxp,dmoney,src) VALUES(?,?,?,?,?,?)",
                        (time.time(), pid, "buy:%s x%d" % (item, qty), 0, -cost, ""))
        self.db.commit()
        return {"money": p["money"] - cost, "inv": inv}

    def use(self, pid, item, qty=1):
        """Consume items (ammo, tonics): the owner reports use; it can only ever lower its own stock."""
        qty = int(qty)
        p = self.profile(pid, private=True)
        inv = p["inv"]
        have = int(inv.get(item, 0))
        if qty < 1 or have < qty:
            raise WorldError("noitem", "you do not have that")
        if have == qty:
            del inv[item]
        else:
            inv[item] = have - qty
        self.db.execute("UPDATE chars SET inv=? WHERE pid=?", (json.dumps(inv, separators=(",", ":")), pid))
        self.db.commit()
        return {"inv": inv}

    # ---------- world state (one key/value store per world; a world belongs to the character that made it)
    def world_open(self, name, pid, max_worlds=64):
        name = clean_name(name, 32).lower()
        if not name:
            raise WorldError("world", "world name required")
        r = self.db.execute("SELECT owner, ver FROM worlds WHERE name=?", (name,)).fetchone()
        if r is None:
            if self.db.execute("SELECT COUNT(*) FROM worlds").fetchone()[0] >= max_worlds:
                raise WorldError("full", "no room for more worlds")
            if self.db.execute("SELECT COUNT(*) FROM worlds WHERE owner=?", (pid,)).fetchone()[0] >= 3:
                raise WorldError("full", "3 worlds per character")
            self.db.execute("INSERT INTO worlds(name,owner,ver,created) VALUES(?,?,0,?)", (name, pid, time.time()))
            self.db.commit()
            r = (pid, 0)
        return {"world": name, "owner": r[0], "ver": r[1], "mine": r[0] == pid}

    def world_get(self, name, since=0, limit_bytes=900):
        name = clean_name(name, 32).lower()
        r = self.db.execute("SELECT owner, ver FROM worlds WHERE name=?", (name,)).fetchone()
        if r is None:
            raise WorldError("noworld", "no such world")
        kv, size, more, last = {}, 0, False, int(since)
        for k, v, ver in self.db.execute("SELECT k,v,ver FROM wstate WHERE world=? AND ver>? ORDER BY ver, k", (name, int(since))):
            size += len(k) + len(v) + 6
            if size > limit_bytes and kv:
                more = True
                break
            kv[k] = json.loads(v)
            last = ver
        return {"world": name, "owner": r[0], "ver": r[1] if not more else last, "kv": kv, "more": more}

    def world_set(self, name, pid, sets, dels=()):
        name = clean_name(name, 32).lower()
        r = self.db.execute("SELECT owner, ver FROM worlds WHERE name=?", (name,)).fetchone()
        if r is None:
            raise WorldError("noworld", "no such world")
        if r[0] != pid:
            raise WorldError("owner", "only the world's owner can change it")
        if not isinstance(sets, dict) or len(sets) > 16 or len(dels) > 16:
            raise WorldError("set", "up to 16 keys per call")
        ver = r[1] + 1
        n = self.db.execute("SELECT COUNT(*) FROM wstate WHERE world=? AND v!='null'", (name,)).fetchone()[0]
        for k, v in sets.items():
            k = str(k)
            s = json.dumps(v, separators=(",", ":"))
            if not 0 < len(k) <= MAX_KEY_LEN or len(s) > MAX_VALUE_BYTES:
                raise WorldError("set", "key up to %d chars, value up to %d bytes" % (MAX_KEY_LEN, MAX_VALUE_BYTES))
            if not self.db.execute("SELECT 1 FROM wstate WHERE world=? AND k=? AND v!='null'", (name, k)).fetchone():
                n += 1
                if n > MAX_WORLD_KEYS:
                    raise WorldError("full", "world holds %d keys" % MAX_WORLD_KEYS)
            self.db.execute("INSERT INTO wstate(world,k,v,ver) VALUES(?,?,?,?) ON CONFLICT(world,k) DO UPDATE SET v=excluded.v, ver=excluded.ver",
                            (name, k, s, ver))
        for k in dels:   # a delete stays as a null tombstone so "since" readers see it
            self.db.execute("UPDATE wstate SET v='null', ver=? WHERE world=? AND k=?", (ver, name, str(k)))
        self.db.execute("UPDATE worlds SET ver=? WHERE name=?", (ver, name))
        self.db.commit()
        return ver

    def world_reset(self, name):
        """Admin wipe of one world's state (keeps the world row, owner and ver bump so clients re-sync)."""
        name = clean_name(name, 32).lower()
        r = self.db.execute("SELECT ver FROM worlds WHERE name=?", (name,)).fetchone()
        if r is None:
            raise WorldError("noworld", "no such world")
        n = self.db.execute("SELECT COUNT(*) FROM wstate WHERE world=? AND v!='null'", (name,)).fetchone()[0]
        ver = r[0] + 1
        self.db.execute("UPDATE wstate SET v='null', ver=? WHERE world=?", (ver, name))
        self.db.execute("UPDATE worlds SET ver=? WHERE name=?", (ver, name))
        self.db.commit()
        return n

    def worlds(self):
        return [{"world": r[0], "owner": r[1], "ver": r[2],
                 "keys": self.db.execute("SELECT COUNT(*) FROM wstate WHERE world=? AND v!='null'", (r[0],)).fetchone()[0]}
                for r in self.db.execute("SELECT name,owner,ver FROM worlds ORDER BY name").fetchall()]

    def totals(self):
        return {"characters": self.db.execute("SELECT COUNT(*) FROM chars").fetchone()[0],
                "worlds": self.db.execute("SELECT COUNT(*) FROM worlds").fetchone()[0]}
