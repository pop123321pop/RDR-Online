#!/usr/bin/env python3
"""RDR-Online relay + lobby server.

RDRR (legacy, byte-for-byte compatible): b'RDRR' + room(u32 LE) + payload -> forwarded unchanged to
the other peers of that room seen within peer_timeout seconds.
RDRL (lobby): b'RDRL' + ver(u8) + type(u8) + seq(u16 LE) + UTF-8 JSON body. See PROTOCOL.md.
Admin: JSON-lines TCP on 127.0.0.1:admin_port (used by panel and relayctl).
Usage: relay.py [port] [--config relay.json]
"""
import asyncio, hashlib, hmac, ipaddress, random, socket, json, logging, os, secrets, signal, struct, sys, time, zlib, urllib.request
from collections import deque

VERSION = "1.9.0"
PROTO = 1
PROTO_MINOR = 2        # 1.8.0: server browser (ROOMINFO, BOTS, HEARTBEAT, RELAYS, LAN discovery); 1.9.0: 8-slot rooms ("slots"); additive
T_HELLO, T_WELCOME, T_LIST, T_ROOMS, T_CREATE, T_JOIN, T_JOINED, T_LEAVE, T_PING, T_PONG, T_CHAT, T_CHATMSG, T_REPORT, T_PROFILE, T_BOARD, T_RULES, T_RULESMSG, T_DIRECTORY, T_ERROR = (
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 127)
# 1.5.0: roster push + persistent characters / world state (world.py, PROTOCOL.md section 3)
(T_ROSTER, T_AUTH, T_CHAR, T_EVENT, T_GRANT, T_SHOP, T_BUY, T_SAVE, T_WGET, T_WSET, T_WDELTA, T_QUESTS, T_QACCEPT,
 T_USE, T_WOPEN, T_CBOARD) = range(19, 35)
T_POWER, T_FX, T_PERM, T_FXSTATE, T_POWERS = 40, 41, 42, 43, 44    # 1.6.0: admin / mod powers
T_ROOMINFO, T_HEARTBEAT, T_BOTS, T_RELAYS = 45, 46, 47, 48        # 1.8.0: server browser + master list
# server->client only: a relay never answers these (stops two relays, or a spoofer, ping-ponging ERRORs)
S2C_ONLY = frozenset((2, 4, 7, 10, 12, 17, 23, 29, 41, 43, 127))
LAN_Q, LAN_R = b"RDRLANQ1", b"RDRLANR1"                           # LAN discovery (separate UDP port)
RESERVED_NAMES = ("server", "admin", "system", "relay")
NO_REMOTE_CONFIG = ("bind", "port", "admin_port", "alert_url", "stats_db", "world_db", "master_key", "lan_discovery", "lan_port")   # never settable from the panel
DEFAULTS = {"chaos_loss_pct": 0.0, "chaos_delay_ms": 0, "chaos_jitter_ms": 0, "bind": "0.0.0.0", "port": 27050, "admin_port": 27059, "max_rooms": 64, "max_players": 8, "default_max_players": 4,
            "peer_timeout": 20, "max_datagram": 2048, "rate_pps": 400, "rate_bps": 600000,
            "kick_ban_seconds": 60, "allowlist": [], "banlist": [], "room_passwords": {},
            "log_level": "INFO", "motd": "Welcome to RDR-Online", "public_host": "relay.example.com",
            "chat_enabled": True, "chat_log": True, "chat_filter": False, "chat_filter_words": ["fuck", "shit", "bitch"],
            "chat_max_len": 200, "max_spectators": 8, "chat_burst": 5, "chat_per_sec": 1.0, "muted": [], "region": "home", "peers": [], "peer_poll": 15, "relay_name": "", "max_per_ip": 16, "abuse_limit": 3000, "abuse_ban_seconds": 300,
            "legacy_rooms": "hello", "max_rooms_per_ip": 4, "empty_room_seconds": 120, "join_fail_limit": 10,
            "max_reply": 1150, "powers_enabled": True, "admins": [], "power_burst": 10, "power_per_sec": 3.0, "power_max_spawn": 10,
            "power_kinds": ["horse", "weapon", "item", "npc", "bot"], "power_weather": ["clear", "cloudy", "rain", "storm", "fog", "snow"], "audit_max_bytes": 1000000, "world_enabled": True, "world_db": "world.sqlite3", "max_worlds": 64,
            "alert_notify": True, "alert_rooms_pct": 0.9, "alert_url": "http://127.0.0.1:8092/api/notify", "stats_db": "stats.sqlite3",
            "rule_presets": {"Classic": {"mode": "deathmatch", "friendly_fire": False, "score_limit": 20, "time_limit": 600},
                             "Hardcore": {"mode": "deathmatch", "friendly_fire": True, "score_limit": 15, "time_limit": 480, "health": 50}},
            "branding": {"title": "RDR-Online Relay", "accent": "#d4a24c"},
            # 1.8.0 server browser / master list / LAN discovery (see FEDERATION.md)
            "master": "", "master_key": "", "heartbeat_every": 30,
            "master_enabled": False, "master_ttl": 90, "master_max": 256, "master_max_per_ip": 3, "master_poll": 15,
            "lan_discovery": False, "lan_port": 27051}
log = logging.getLogger("rdr-relay")


def load_config(path):
    cfg = dict(DEFAULTS)
    if path and os.path.exists(path):
        with open(path) as f:
            cfg.update(json.load(f))
    clamp_players(cfg)
    return cfg


MAX_SLOTS = 8          # engine hard limit (PLAYERS-RE.md): player slots are 0-7
LEGACY_SLOTS = 4       # a client that does not send "slots" only understands slots 0-3


def clamp_players(cfg):
    """max_players = server cap per room (2-8); default_max_players = room size when CREATE has no "max" and for
    legacy (unnamed RDRR) rooms (2..max_players)."""
    cfg["max_players"] = max(2, min(MAX_SLOTS, int(cfg["max_players"])))
    cfg["default_max_players"] = max(2, min(cfg["max_players"], int(cfg.get("default_max_players", LEGACY_SLOTS))))


def client_slots(body):
    """How many player slots the client understands: JOIN/CREATE "slots" (4-8). Absent or junk = 4 (pre-1.9 clients)."""
    try:
        return max(LEGACY_SLOTS, min(MAX_SLOTS, int(body.get("slots", LEGACY_SLOTS))))
    except (TypeError, ValueError):
        return LEGACY_SLOTS


def lobby_packet(t, seq, body):
    return b"RDRL" + struct.pack("<BBH", PROTO, t, seq) + json.dumps(body, separators=(",", ":")).encode()


class Peer:
    __slots__ = ("addr", "last", "name", "host", "pkts", "bytes", "rtt", "joined", "ctok", "ct", "slot", "pid", "adm", "ptok", "pt", "spec", "cap")

    def __init__(self, addr, now):
        self.addr, self.last, self.name, self.host = addr, now, "", False
        self.pkts = self.bytes = 0
        self.rtt = None
        self.joined = now
        self.ctok, self.ct = 5.0, now
        self.slot, self.pid = 0, None
        self.adm = False
        self.spec = False
        self.cap = LEGACY_SLOTS     # player slots this client understands (JOIN "slots", 1.9.0)
        self.ptok, self.pt = 10.0, now


class Room:
    def __init__(self, rid, name="", password="", max_players=4, named=False):
        self.id, self.name, self.password, self.max, self.named = rid, name, password, max_players, named
        self.peers = {}
        self.created = time.time()
        self.code = "".join(secrets.choice("ABCDEFGHJKMNPQRSTUVWXYZ23456789") for _ in range(6))
        self.public, self.meta, self.rules, self.last_report = True, {}, {}, 0
        self.fwd = 0
        self.chat = []   # recent chat log (ring of 200)
        self.world, self.owner_ip, self.empty_since = "", "", time.time()
        self.names = set()          # every player name that was ever in the room (match reports may only name these)
        self.etok, self.et = 8.0, time.time()   # EVENT token bucket
        self.fx = {}                # sticky power settings (slowmo, weather ...) replayed to late joiners
        self.fxn = 0
        self.bots = []              # host-declared bots (BOTS, 1.8.0): [{"name","slot","level","skill"}]

    def free_slot(self, limit=MAX_SLOTS):
        """Lowest free player slot below min(room max, limit), or None. limit = what the joining client understands."""
        used = {p.slot for p in self.peers.values()}
        return next((i for i in range(min(self.max, limit)) if i not in used), None)


class Relay(asyncio.DatagramProtocol):
    def __init__(self, cfg, cfg_path=None):
        self.cfg, self.cfg_path = cfg, cfg_path
        self.rooms = {}          # id -> Room
        self.buckets = {}        # ip -> [tokens_pkts, tokens_bytes, t]
        self.peer_cache = {}     # "host:port" -> {"t","rooms","rtt"} (federation)
        self.tokens = {}         # addr -> [token, pid or None] (lobby cookie; insertion order = age)
        self.join_fails = {}     # ip -> [count, window_start] (wrong password / bad invite code)
        self.nudged = {}         # addr -> last time we told a non-member to rejoin
        self.temp_bans = {}      # ip -> until
        self.stats = {"rx": 0, "tx": 0, "rx_bytes": 0, "tx_bytes": 0, "dropped": 0, "rate_limited": 0,
                      "lobby": 0, "rooms_created": 0, "rooms_reaped": 0, "started": time.time()}
        self.transport = None
        self.abuse = {}          # ip -> [count, window_start]
        self.history = deque(maxlen=720)
        self.auditlog = deque(maxlen=300)
        self.alert_t = {}
        self.registry = {}       # master list: (ip, port) -> registered relay (HEARTBEAT, 1.8.0)
        self.hb_state = {}       # our own heartbeat to cfg["master"]
        self._load = (0, 0, 0)   # (t, load%, players) cached for PING
        base = os.path.dirname(os.path.abspath(cfg_path)) if cfg_path else "."
        self.base = base
        from stats import Stats
        db = self.cfg["stats_db"]
        self.stats_db = Stats(db if os.path.isabs(db) else os.path.join(base, db))
        self.world = None
        if self.cfg["world_enabled"]:
            from world import World
            wdb = self.cfg["world_db"]
            self.world = World(wdb if os.path.isabs(wdb) else os.path.join(base, wdb))

    # ---------- audit / alerts
    def audit(self, what, **kw):
        e = {"t": round(time.time()), "what": what, **kw}
        self.auditlog.append(e)
        try:
            ap = os.path.join(self.base, "audit.log")
            if os.path.exists(ap) and os.path.getsize(ap) > self.cfg["audit_max_bytes"]:
                os.replace(ap, ap + ".1")
            with open(ap, "a") as f:
                f.write(json.dumps(e) + "\n")
        except OSError:
            pass
        log.info("audit %s", e)

    def alert(self, key, title, msg):
        now = time.time()
        if not self.cfg["alert_notify"] or now - self.alert_t.get(key, 0) < 600:
            return
        self.alert_t[key] = now
        body = json.dumps({"source": "rdr-relay", "title": title, "message": msg, "severity": "info",
                           "tier": "digest"}).encode()

        def post():
            try:
                req = urllib.request.Request(self.cfg["alert_url"], body, {"Content-Type": "application/json"})
                urllib.request.urlopen(req, timeout=3).read()
            except Exception as e:
                log.debug("alert post failed: %s", e)
        asyncio.get_running_loop().run_in_executor(None, post)

    # ---------- helpers
    def connection_made(self, transport):
        self.transport = transport

    def forward(self, data, addr):
        """Game-traffic forward; applies optional chaos (loss/delay/jitter) for client testing."""
        c = self.cfg
        if c["chaos_loss_pct"] <= 0 and c["chaos_delay_ms"] <= 0 and c["chaos_jitter_ms"] <= 0:
            return self.send(data, addr)
        if random.random() * 100 < c["chaos_loss_pct"]:
            self.stats["chaos_dropped"] = self.stats.get("chaos_dropped", 0) + 1
            return
        d = (c["chaos_delay_ms"] + random.uniform(0, c["chaos_jitter_ms"])) / 1000
        if d > 0:
            asyncio.get_running_loop().call_later(d, self.send, data, addr)
        else:
            self.send(data, addr)

    def send(self, data, addr):
        self.transport.sendto(data, addr)
        self.stats["tx"] += 1
        self.stats["tx_bytes"] += len(data)

    def banned(self, ip):
        if ip in self.cfg["banlist"]:
            return True
        if self.cfg["allowlist"] and ip not in self.cfg["allowlist"]:
            return True
        until = self.temp_bans.get(ip)
        if until:
            if until > time.time():
                return True
            del self.temp_bans[ip]
        return False

    def rate_ok(self, ip, n, now):
        mult = max(1, min(self.ip_peers(ip), self.cfg["max_per_ip"]))  # several clients behind one NAT/PC share the IP
        pps, bps = self.cfg["rate_pps"] * mult, self.cfg["rate_bps"] * mult
        b = self.buckets.get(ip)
        if b is None:
            b = self.buckets[ip] = [pps, bps, now]
        dt = now - b[2]
        b[0] = min(pps, b[0] + dt * pps)
        b[1] = min(bps, b[1] + dt * bps)
        b[2] = now
        if b[0] < 1 or b[1] < n:
            return False
        b[0] -= 1
        b[1] -= n
        return True

    def note_abuse(self, ip, now):
        a = self.abuse.get(ip)
        if a is None or now - a[1] > 10:
            a = self.abuse[ip] = [0, now]
        a[0] += 1
        if a[0] >= self.cfg["abuse_limit"]:
            self.temp_bans[ip] = now + self.cfg["abuse_ban_seconds"]
            del self.abuse[ip]
            for r in list(self.rooms.values()):
                for ad in [ad for ad in r.peers if ad[0] == ip]:
                    self.remove_peer(r, ad, "flood-banned")
            self.audit("auto-ban", ip=ip, reason="packet flood")
            self.alert("flood:" + ip, "RDR relay: flood auto-banned", "%s sent a packet flood; banned for %ds" % (ip, self.cfg["abuse_ban_seconds"]))

    def ip_peers(self, ip):
        return sum(1 for r in self.rooms.values() for a in r.peers if a[0] == ip)

    def expire(self, room, now):
        to = self.cfg["peer_timeout"]
        for a in [a for a, p in room.peers.items() if now - p.last > to]:
            self.remove_peer(room, a, "timed out")

    def remove_peer(self, room, addr, why="left"):
        p = room.peers.pop(addr, None)
        if p is None:
            return
        log.info("room %08x: %s:%d %s", room.id, addr[0], addr[1], why)
        players = [q for q in room.peers.values() if not q.spec]
        if p.host and players:
            min(players, key=lambda q: q.slot).host = True
        if not room.peers:
            room.empty_since = time.time()
            if not room.named:
                self.rooms.pop(room.id, None)
        elif room.named:
            self.push_roster(room)

    def roster(self, room, viewer=None):
        # compact on purpose: shipped clients read lobby packets into a 512-byte buffer. A pre-1.9 (4-slot) viewer
        # only gets the slots it can use (+ itself): it ignores slots > 3 anyway, and 8 rows would not fit 512 bytes
        lim = viewer.cap if viewer is not None else MAX_SLOTS
        return [dict({"slot": q.slot, "name": q.name, "host": q.host}, **({"spec": True} if q.spec else {}), **({"pid": q.pid} if q.pid is not None else {}), **({"adm": True} if self.is_admin(room, q) else {}))
                for q in sorted(room.peers.values(), key=lambda q: q.slot) if lim >= MAX_SLOTS or q.slot < lim or q is viewer]

    def push_roster(self, room):
        pkts = {}
        for a, q in list(room.peers.items()):
            key = MAX_SLOTS if q.cap >= MAX_SLOTS else (q.cap, a)   # one shared packet for full-cap clients
            if key not in pkts:
                pkts[key] = lobby_packet(T_ROSTER, 0, {"players": self.roster(room, None if key == MAX_SLOTS else q)})
            self.send(pkts[key], a)

    def sweep(self, now):
        """Housekeeping every few seconds: time out silent peers, drop named rooms that stayed empty, trim tables."""
        for r in list(self.rooms.values()):
            self.expire(r, now)
            if not r.peers and (not r.named or now - r.empty_since > self.cfg["empty_room_seconds"]):
                if self.rooms.pop(r.id, None) is not None and r.named:
                    self.stats["rooms_reaped"] += 1
        for d, age in ((self.join_fails, 120), (self.abuse, 60)):
            for k in [k for k, v in d.items() if now - v[1] > age]:
                del d[k]
        for k in [k for k, t in self.nudged.items() if now - t > 30]:
            del self.nudged[k]
        self.sweep_registry(now)

    def join_failed(self, ip, now):
        """Wrong passwords and bad invite codes are counted per address: guessing gets the address a short ban."""
        f = self.join_fails.get(ip)
        if f is None or now - f[1] > 60:
            f = self.join_fails[ip] = [0, now]
        f[0] += 1
        if f[0] >= self.cfg["join_fail_limit"]:
            self.temp_bans[ip] = now + self.cfg["abuse_ban_seconds"]
            del self.join_fails[ip]
            self.audit("auto-ban", ip=ip, reason="password/code guessing")

    def get_room(self, rid):
        r = self.rooms.get(rid)
        if r is None:
            # ids with the top bit set are named rooms: those only come from RDRL CREATE, never from a stray packet
            if rid & 0x80000000 or len(self.rooms) >= self.cfg["max_rooms"]:
                return None
            pw = self.cfg["room_passwords"].get("%08x" % rid, "")
            r = self.rooms[rid] = Room(rid, password=pw, max_players=self.cfg["default_max_players"])
        return r

    # ---------- datagrams
    def datagram_received(self, data, addr):
        now = time.time()
        st = self.stats
        st["rx"] += 1
        st["rx_bytes"] += len(data)
        ip = addr[0]
        if len(data) > self.cfg["max_datagram"] or self.banned(ip):
            st["dropped"] += 1
            return
        if not self.rate_ok(ip, len(data), now):
            st["dropped"] += 1
            st["rate_limited"] += 1
            self.note_abuse(ip, now)
            return
        magic = data[:4]
        if magic == b"RDRR":
            self.on_rdrr(data, addr, now)
        elif magic == b"RDRL":
            st["lobby"] += 1
            try:
                self.on_rdrl(data, addr, now)
            except Exception as e:  # malformed lobby packets never crash the relay
                log.debug("bad lobby packet from %s: %s", addr, e)
                st["dropped"] += 1
        else:
            st["dropped"] += 1

    def on_rdrr(self, data, addr, now):
        if len(data) < 9:
            self.stats["dropped"] += 1
            return
        rid = struct.unpack("<I", data[4:8])[0]
        room = self.rooms.get(rid)
        if room is not None and addr in room.peers:   # hot path: a member's game packet
            p = room.peers[addr]
            p.last = now
            p.pkts += 1
            p.bytes += len(data)
            if p.spec:      # spectators only listen
                self.stats["dropped"] += 1
                return
            for a in room.peers:
                if a != addr:
                    self.forward(data, a)
                    room.fwd += 1
            return
        # Not a member. Game traffic is only relayed for addresses that proved they can receive at that address
        # (the HELLO token round trip): otherwise one spoofed packet would aim a room's whole traffic at a victim.
        mode = self.cfg["legacy_rooms"]
        if (room is not None and room.named) or rid & 0x80000000 or mode == "off" or (mode != "open" and addr not in self.tokens):
            self.stats["dropped"] += 1
            # a client that outlived a relay restart (or timed out) is told once in a while to HELLO + JOIN again
            if addr in self.tokens or rid & 0x80000000:
                if now - self.nudged.get(addr, 0) > 2 and len(self.nudged) < 4096:
                    self.nudged[addr] = now
                    self.send(lobby_packet(T_ERROR, 0, {"code": "token", "msg": "not in that room: HELLO and JOIN again"}), addr)
            return
        if room is None and any(r.named and addr in r.peers for r in self.rooms.values()):
            self.stats["dropped"] += 1      # a late packet for the pre-JOIN legacy id: the client is in its named room now
            return
        room = self.get_room(rid)
        if room is None:
            self.stats["dropped"] += 1
            return
        self.expire(room, now)
        p = room.peers.get(addr)
        if p is None:
            # legacy (unnamed) room: first packet joins
            if room.password or len(room.peers) >= room.max or self.ip_peers(addr[0]) >= self.cfg["max_per_ip"]:
                self.stats["dropped"] += 1
                if not room.peers and not room.named:
                    self.rooms.pop(rid, None)
                return
            slot = room.free_slot(LEGACY_SLOTS)
            if slot is None:
                self.stats["dropped"] += 1
                return
            p = room.peers[addr] = Peer(addr, now)
            p.slot = slot
            p.host = len(room.peers) == 1
            log.info("room %08x: %s:%d joined (%d)", rid, addr[0], addr[1], len(room.peers))
        p.last = now
        p.pkts += 1
        p.bytes += len(data)
        for a in room.peers:
            if a != addr:
                self.forward(data, a)
                room.fwd += 1

    def on_rdrl(self, data, addr, now):
        ver, t, seq = struct.unpack("<BBH", data[4:8])
        body = json.loads(data[8:].decode() or "{}") if len(data) > 8 else {}
        if not isinstance(body, dict):
            body = {}

        def reply(rt, b):
            pkt = lobby_packet(rt, seq, b)
            if len(pkt) > self.cfg["max_reply"] + 400:   # builders keep replies small; this is the backstop
                pkt = lobby_packet(T_ERROR, seq, {"code": "big", "msg": "reply too large"})
            self.send(pkt, addr)
        if t in S2C_ONLY:      # replies/pushes never get a reply (no relay-to-relay ERROR ping-pong)
            self.stats["dropped"] += 1
            return
        if ver != PROTO and t != T_HELLO:
            return reply(T_ERROR, {"code": "version", "msg": "server speaks protocol %d" % PROTO})
        if t == T_HELLO:
            ent = self.tokens.pop(addr, None) or [secrets.token_hex(8), None]
            self.tokens[addr] = ent      # re-inserted = newest
            tok = ent[0]
            if len(self.tokens) > 8192:
                self.tokens.pop(next(iter(self.tokens)))
            # small reply (anti-amplification): no MOTD until the token is echoed
            return reply(T_WELCOME, {"token": tok, "proto": PROTO, "server": VERSION,
                                     "minor": PROTO_MINOR, "ok": ver == PROTO,
                                     "slots": self.cfg["max_players"]})
        if t == T_PING:  # echo-sized reply, safe without token
            rt = body.get("rtt")
            rt = round(float(rt), 1) if isinstance(rt, (int, float)) and 0 <= rt < 10000 else None   # client-reported RTT
            for r in self.rooms.values():     # a PING keeps your seat: a 60 s level load sends no game packets
                p = r.peers.get(addr)
                if p:
                    p.last = now
                    if rt is not None:
                        p.rtt = rt
                    break                     # one room per address
            ld, pl = self.load_hint(now)
            tv = body.get("t")
            return reply(T_PONG, {"t": tv if isinstance(tv, (int, float)) else None, "now": round(now * 1000),
                                  "load": ld, "pl": pl})
        ent = self.tokens.get(addr)
        if not ent or not isinstance(body.get("token"), str) or not hmac.compare_digest(body["token"], ent[0]):
            return reply(T_ERROR, {"code": "token", "msg": "send HELLO first"})
        if T_AUTH <= t <= T_CBOARD:
            return self.on_world(t, body, addr, now, reply, ent)
        if t == T_LIST:
            rows = [self.browser_row(r, body.get("slim")) for r in self.rooms.values() if r.public and r.named]
            return reply(T_ROOMS, self.page(rows, body, {"motd": self.cfg["motd"]}))
        if t == T_DIRECTORY:
            rows = [self.browser_row(r, body.get("slim")) for r in self.rooms.values() if r.public and r.named]
            if not body.get("nofed"):      # nofed: a polling relay wants only our own rooms
                rows += self.remote_rows(body.get("slim"), addr[0])
            return reply(T_ROOMS, self.page(rows, body, {"motd": self.cfg["motd"], "directory": True}))
        if t == T_ROOMINFO:
            return self.on_roominfo(body, addr, reply)
        if t == T_RELAYS:
            return reply(T_RELAYS, self.page(self.relay_rows(addr[0]), body, {}, key="relays"))
        if t == T_HEARTBEAT:
            return self.on_heartbeat(body, addr, now, reply, ent)
        if t == T_BOTS:
            return self.on_bots(body, addr, reply)
        if t == T_CREATE or t == T_JOIN:
            name = self.clean_name(body.get("room", ""), 32)
            pname = self.clean_name(body.get("player", ""), 24)
            if pname.lower() in RESERVED_NAMES:
                pname = "Cowboy"
            pw = str(body.get("password", ""))[:32]
            room = None
            if body.get("code"):
                code = str(body["code"]).upper().strip()
                room = next((r for r in self.rooms.values() if r.code == code), None)
                if room is None:
                    self.join_failed(addr[0], now)
                    return reply(T_ERROR, {"code": "noroom", "msg": "no room with that code"})
                pw = room.password   # a valid invite code bypasses the password
            elif "id" in body:
                room = self.rooms.get(int(body["id"]) & 0xFFFFFFFF)
            elif name:
                room = next((r for r in self.rooms.values() if r.name.lower() == name.lower()), None)
            if room is not None and room.named:
                # a named room whose players are all gone (host crashed or closed the game) is dead: a CREATE takes the
                # name over, a JOIN is refused. Before this a JOIN made the joiner "host" of a dead room.
                self.expire(room, now)
                if not room.peers and addr not in room.peers:
                    if t == T_CREATE:
                        self.rooms.pop(room.id, None)
                        log.info("room %08x '%s' was empty: replaced by a new CREATE", room.id, room.name)
                        room = None
                    else:
                        return reply(T_ERROR, {"code": "noroom", "msg": "that room has closed"})
            if t == T_CREATE:
                if room is not None:
                    return reply(T_ERROR, {"code": "exists", "msg": "room name taken"})
                if not name:
                    return reply(T_ERROR, {"code": "name", "msg": "room name required"})
                if len(self.rooms) >= self.cfg["max_rooms"]:
                    self.sweep(now)
                if len(self.rooms) >= self.cfg["max_rooms"]:
                    return reply(T_ERROR, {"code": "full", "msg": "server full"})
                if sum(1 for r in self.rooms.values() if r.named and r.owner_ip == addr[0]) >= self.cfg["max_rooms_per_ip"]:
                    return reply(T_ERROR, {"code": "full", "msg": "too many rooms from your address"})
                rid = zlib.crc32(name.lower().encode()) | 0x80000000
                while rid in self.rooms:
                    rid = (rid + 1) & 0xFFFFFFFF | 0x80000000
                # the host advertises the room size; it never exceeds the server cap or what the host's game understands
                try:
                    mx = int(body.get("max", self.cfg["default_max_players"]))
                except (TypeError, ValueError):
                    mx = self.cfg["default_max_players"]
                mx = max(2, min(self.cfg["max_players"], client_slots(body), mx))
                room = self.rooms[rid] = Room(rid, name, pw, mx, named=True)
                room.owner_ip = addr[0]
                room.public = bool(body.get("public", True))
                meta = body.get("meta") if isinstance(body.get("meta"), dict) else {}
                room.meta = {self.clean_name(k, 16): self.clean_name(v, 48) for k, v in list(meta.items())[:8]}
                room.meta["region"] = self.cfg["region"]
                rules = body.get("rules") if isinstance(body.get("rules"), dict) else {}
                room.rules = rules if len(json.dumps(rules)) <= 400 else {}
                self.stats["rooms_created"] += 1
                log.info("room %08x '%s' created by %s:%d", rid, name, *addr)
            else:
                if room is None:
                    return reply(T_ERROR, {"code": "noroom", "msg": "no such room"})
                if not room.public and not body.get("code") and "id" not in body:
                    return reply(T_ERROR, {"code": "noroom", "msg": "private room: use its invite code"})
                if room.password and not hmac.compare_digest(pw.encode(), room.password.encode()):
                    self.join_failed(addr[0], now)
                    return reply(T_ERROR, {"code": "password", "msg": "wrong password"})
            self.expire(room, now)
            p = room.peers.get(addr)
            if p is None:
                spec = bool(body.get("spectator")) and t == T_JOIN
                nspec = sum(1 for q in room.peers.values() if q.spec)
                if spec and nspec >= self.cfg["max_spectators"]:
                    return reply(T_ERROR, {"code": "full", "msg": "spectator seats full"})
                if not spec and len(room.peers) - nspec >= room.max:
                    return reply(T_ERROR, {"code": "full", "msg": "room full"})
                if self.ip_peers(addr[0]) >= self.cfg["max_per_ip"]:
                    return reply(T_ERROR, {"code": "full", "msg": "too many connections from your address"})
                # a logged-in character coming back from a new port (crash, router remap) takes its old seat
                old = next((q for q in room.peers.values() if ent[1] is not None and q.pid == ent[1]), None)
                if old is None and pname and not spec:
                    # no character login: the same player name from the same IP whose old connection went silent
                    # (game crashed or restarted) takes its old seat too, so it comes back as the same slot
                    old = next((q for q in room.peers.values() if q.name == pname and q.addr[0] == addr[0] and not q.spec and now - q.last > 3), None)
                cap = client_slots(body)
                slot, was_host = (old.slot, old.host) if old else (None, False)
                if slot is not None and not old.spec and slot >= cap:
                    slot = None             # came back on an older game build: it cannot use its old high slot
                if not spec and slot is None and room.free_slot(cap) is None:
                    # seats are free but only slots this (pre-1.9, 4-slot) game build cannot use
                    return reply(T_ERROR, {"code": "full", "need": MAX_SLOTS,
                                           "msg": "room full for this game version: update to join %d-player rooms" % room.max})
                if old:
                    del room.peers[old.addr]
                if spec:
                    slot = next(i for i in range(100, 100 + self.cfg["max_spectators"] + 1) if i not in {q.slot for q in room.peers.values()})
                elif slot is None:
                    slot = room.free_slot(cap)
                for r2 in list(self.rooms.values()):      # one room per address
                    if r2 is not room and addr in r2.peers:
                        self.remove_peer(r2, addr, "moved rooms")
                p = room.peers[addr] = Peer(addr, now)
                p.slot, p.pid = slot, ent[1]
                p.spec, p.cap = spec, cap
                p.host = not spec and (was_host or not any(q.host for q in room.peers.values() if q is not p))
            p.name, p.last = pname, now
            if pname:
                room.names.add(pname.lower())
            jb = {"id": room.id, "room": room.name, "host": p.host, "slot": p.slot, "max": room.max, "motd": self.cfg["motd"][:60],
                  "code": room.code, "public": room.public, "meta": room.meta, "rules": room.rules}
            if room.world:
                jb["world"] = room.world
            jb["players"] = self.roster(room, p)     # keep "players" last: 0.8 clients count names after it
            if p.cap <= LEGACY_SLOTS and len(lobby_packet(T_JOINED, seq, jb)) > 500:   # 0.8 clients drop datagrams over 512 bytes
                jb.pop("motd", None)
                if len(lobby_packet(T_JOINED, seq, jb)) > 500:
                    jb["meta"] = {}
                if len(lobby_packet(T_JOINED, seq, jb)) > 500:
                    jb["rules"] = {}
            reply(T_JOINED, jb)
            self.push_roster(room)
            if self.cfg["chat_enabled"] and self.cfg["motd"]:
                self.send(lobby_packet(T_CHATMSG, 0, {"from": "Server", "text": self.cfg["motd"], "sys": True,
                                                       "t": round(now * 1000)}), addr)
            if room.fx:
                self.send(lobby_packet(T_FXSTATE, 0, {"state": room.fx}), addr)
            return
        if T_POWER <= t <= T_POWERS:
            return self.on_power(t, body, addr, now, reply)
        if t == T_CHAT:
            return self.on_chat(body, addr, now, reply)
        if t in (T_REPORT, T_RULES):
            return self.on_host_msg(t, body, addr, now, reply)
        if t == T_PROFILE:
            return reply(T_PROFILE, self.stats_db.profile(self.clean_name(body.get("name", ""), 24)))
        if t == T_BOARD:
            return reply(T_BOARD, {"by": body.get("by", "kills"), "rows": self.stats_db.board(body.get("by", "kills"), body.get("n", 10))})
        if t == T_LEAVE:
            for r in list(self.rooms.values()):
                if addr in r.peers:
                    self.remove_peer(r, addr, "left")
                    if not r.peers and r.named:
                        self.rooms.pop(r.id, None)
            return reply(T_LEAVE, {"ok": True})
        if t == T_ROSTER:
            room = next((r for r in self.rooms.values() if addr in r.peers), None)
            if room is None:
                return reply(T_ERROR, {"code": "noroom", "msg": "join a room first"})
            return reply(T_ROSTER, {"players": self.roster(room, room.peers.get(addr))})
        return reply(T_ERROR, {"code": "type", "msg": "unknown type %d" % t})

    # ---------- host messages (match report, rules)
    def on_host_msg(self, t, body, addr, now, reply):
        room = next((r for r in self.rooms.values() if addr in r.peers), None)
        if room is None:
            return reply(T_ERROR, {"code": "noroom", "msg": "join a room first"})
        if not room.peers[addr].host:
            return reply(T_ERROR, {"code": "host", "msg": "host only"})
        if t == T_RULES:
            rules = body.get("rules")
            if not isinstance(rules, dict) or len(json.dumps(rules)) > 1000:
                return reply(T_ERROR, {"code": "rules", "msg": "rules must be a small object"})
            if "preset" in body and body["preset"] in self.cfg["rule_presets"]:
                rules = dict(self.cfg["rule_presets"][body["preset"]], **rules)
            room.rules = rules
            pkt = lobby_packet(T_RULESMSG, 0, {"rules": rules, "preset": body.get("preset")})
            for a in room.peers:
                self.send(pkt, a)
            self.audit("rules", room=room.name or "%08x" % room.id, rules=rules, preset=body.get("preset"))
            return reply(T_RULES, {"ok": True, "rules": rules})
        if now - room.last_report < 20:
            return reply(T_ERROR, {"code": "slow", "msg": "one report per 20s"})
        try:
            # only players that were really in this room count, and xp is priced here, not by the host
            players = []
            for pl in (body.get("players") if isinstance(body.get("players"), list) else [])[:8]:
                if not isinstance(pl, dict) or self.clean_name(pl.get("name", ""), 24).lower() not in room.names:
                    continue
                k = max(0, min(int(pl.get("kills", 0) or 0), 500))
                fair = k * 50 + (100 if pl.get("win") else 0)
                players.append(dict(pl, name=self.clean_name(pl["name"], 24), kills=k,
                                    xp=min(max(0, int(pl.get("xp", fair) or 0)), fair)))
            mid = self.stats_db.report(room.name or "%08x" % room.id, body.get("mode", ""), body.get("map", ""),
                                       body.get("duration", 0), players, "%s" % addr[0])
        except (ValueError, TypeError) as e:
            return reply(T_ERROR, {"code": "report", "msg": str(e)})
        room.last_report = now
        return reply(T_REPORT, {"ok": True, "match": mid})

    # ---------- persistent characters / world state (world.py)
    def on_world(self, t, body, addr, now, reply, ent):
        from world import WorldError
        w = self.world
        if w is None:
            return reply(T_ERROR, {"code": "noworld", "msg": "this relay has no character server"})
        room = next((r for r in self.rooms.values() if addr in r.peers), None)
        try:
            if t == T_AUTH:
                prof, new = w.auth(body.get("key"), body.get("name", ""), now)
                ent[1] = prof["pid"]
                if room:
                    room.peers[addr].pid = prof["pid"]
                    self.push_roster(room)
                return reply(T_AUTH, {"ok": True, "new": new, "char": prof})
            if t == T_CBOARD:
                return reply(T_CBOARD, {"by": body.get("by", "xp"), "rows": w.board(body.get("by", "xp"), min(int(body.get("n", 10)), 12))})
            if t == T_CHAR and ("pid" in body or "name" in body):
                pid = int(body["pid"]) if "pid" in body else w.find(self.clean_name(body["name"], 24))
                if pid is None:
                    raise WorldError("nochar", "no such character")
                return reply(T_CHAR, {"char": w.profile(pid)})
            if t == T_WGET:
                return reply(T_WGET, w.world_get(body.get("world") or (room.world if room else ""), body.get("since", 0),
                                                 self.cfg["max_reply"] - 200))
            pid = ent[1]
            if pid is None:
                return reply(T_ERROR, {"code": "auth", "msg": "AUTH first"})
            if t == T_CHAR:
                return reply(T_CHAR, {"char": w.profile(pid, private=True)})
            if t == T_SHOP:
                lvl = w.profile(pid)["level"]
                return reply(T_SHOP, {"items": [dict(i, locked=lvl < i.get("level", 1)) for i in w.shop[:12]]})
            if t == T_BUY:
                return reply(T_BUY, dict(w.buy(pid, str(body.get("item", "")), body.get("qty", 1)), ok=True))
            if t == T_USE:
                return reply(T_USE, dict(w.use(pid, str(body.get("item", "")), body.get("qty", 1)), ok=True))
            if t == T_SAVE:
                w.save(pid, body.get("save"))
                return reply(T_SAVE, {"ok": True})
            if t == T_QUESTS:
                return reply(T_QUESTS, {"quests": w.quest_list(pid)[:6]})
            if t == T_QACCEPT:
                w.quest_accept(pid, str(body.get("quest", "")))
                return reply(T_QACCEPT, {"ok": True})
            if t == T_WOPEN:
                info = w.world_open(body.get("world", ""), pid, self.cfg["max_worlds"])
                if room and room.peers[addr].host:
                    room.world = info["world"]
                return reply(T_WOPEN, info)
            # the rest is for the host of a room
            if room is None:
                return reply(T_ERROR, {"code": "noroom", "msg": "join a room first"})
            if not room.peers[addr].host:
                return reply(T_ERROR, {"code": "host", "msg": "host only"})
            if t == T_WSET:
                name = body.get("world") or room.world
                dels = body.get("del") if isinstance(body.get("del"), list) else []
                ver = w.world_set(name, pid, body.get("set") or {}, dels)
                pkt = lobby_packet(T_WDELTA, 0, {"world": name, "ver": ver, "set": body.get("set") or {}, "del": dels})
                if len(pkt) <= self.cfg["max_reply"] + 400:
                    for a in room.peers:
                        if a != addr:
                            self.send(pkt, a)
                return reply(T_WSET, {"ok": True, "ver": ver})
            if t == T_EVENT:
                room.etok = min(8.0, room.etok + (now - room.et) * 2.0)
                room.et = now
                if room.etok < 1:
                    return reply(T_ERROR, {"code": "slow", "msg": "too many event packets"})
                room.etok -= 1
                events = body.get("events") if isinstance(body.get("events"), list) else []
                pids = {q.slot: q.pid for q in room.peers.values() if q.pid is not None}
                res = w.apply_events(events, pids, "%08x" % room.id, now)
                by_pid = {q.pid: q for q in room.peers.values()}
                applied = {}
                for gp, g in res.items():
                    q = by_pid.get(gp)
                    if q is None:
                        continue
                    pr = w.profile(gp, private=True)
                    applied[str(q.slot)] = g
                    if g["dxp"] or g["dmoney"] or g["done"]:
                        self.send(lobby_packet(T_GRANT, 0, dict(g, xp=pr["xp"], money=pr["money"], level=pr["level"])), q.addr)
                return reply(T_EVENT, {"ok": True, "applied": applied})
        except WorldError as e:
            return reply(T_ERROR, {"code": e.code, "msg": e.msg})
        return reply(T_ERROR, {"code": "type", "msg": "unknown type %d" % t})

    # ---------- admin / mod powers
    def is_admin(self, room, p):
        return bool(p.host or p.adm or (p.pid is not None and p.pid in self.cfg["admins"]))

    def push_fx(self, room, cmd, args, by):
        room.fxn += 1
        if cmd == "set":
            room.fx[args["key"]] = args["value"]
        elif cmd == "kill_npcs" or cmd == "despawn":
            pass
        pkt = lobby_packet(T_FX, 0, {"n": room.fxn, "by": by, "cmd": cmd, "args": args})
        for a in room.peers:
            self.send(pkt, a)
        return room.fxn

    def on_power(self, t, body, addr, now, reply):
        room = next((r for r in self.rooms.values() if addr in r.peers), None)
        if room is None:
            return reply(T_ERROR, {"code": "noroom", "msg": "join a room first"})
        p = room.peers[addr]
        if not self.cfg["powers_enabled"]:
            return reply(T_ERROR, {"code": "powers", "msg": "powers disabled on this server"})
        adm = self.is_admin(room, p)
        if t == T_POWERS:   # what can I do?
            from powers import BOOL_KEYS
            return reply(T_POWERS, {"admin": adm, "cmds": ["spawn", "set", "give", "swap", "heal", "revive", "teleport",
                                    "kill_npcs", "despawn", "cheat"], "kinds": self.cfg["power_kinds"],
                                    "bools": list(BOOL_KEYS), "weather": self.cfg["power_weather"],
                                    "max_spawn": self.cfg["power_max_spawn"], "state": room.fx})
        if not adm:
            return reply(T_ERROR, {"code": "perm", "msg": "admin only"})
        if t == T_PERM:     # grant/revoke admin to another slot (host only)
            if not p.host:
                return reply(T_ERROR, {"code": "host", "msg": "host only"})
            try:
                slot = int(body.get("slot"))
            except (TypeError, ValueError):
                return reply(T_ERROR, {"code": "slot", "msg": "slot required"})
            q = next((x for x in room.peers.values() if x.slot == slot), None)
            if q is None or q.host:
                return reply(T_ERROR, {"code": "slot", "msg": "no such non-host player"})
            q.adm = bool(body.get("admin", True))
            self.audit("grant_admin", room=room.name or "%08x" % room.id, slot=slot, admin=q.adm)
            self.push_roster(room)
            return reply(T_PERM, {"ok": True, "slot": slot, "admin": q.adm})
        if t != T_POWER:
            return reply(T_ERROR, {"code": "type", "msg": "unknown type %d" % t})
        p.ptok = min(float(self.cfg["power_burst"]), p.ptok + (now - p.pt) * float(self.cfg["power_per_sec"]))
        p.pt = now
        if p.ptok < 1:
            return reply(T_ERROR, {"code": "slow", "msg": "slow down"})
        from powers import validate, PowerError
        try:
            cmd, args = validate(str(body.get("cmd", "")), body.get("args", {}), self.cfg)
        except PowerError as e:
            return reply(T_ERROR, {"code": "power", "msg": str(e)})
        p.ptok -= 1
        p.last = now
        n = self.push_fx(room, cmd, args, p.slot)
        saved = None
        if self.world and room.world and p.pid is not None:
            try:
                if cmd == "spawn" and args.get("persist"):
                    saved = "ent.%d" % n
                    self.world.world_set(room.world, p.pid, {saved: {k: v for k, v in args.items() if k != "persist"}})
                elif cmd == "despawn":      # clear every persisted entity of that kind
                    st = self.world.world_get(room.world, 0, 60000)["kv"]
                    kill = [k for k, v in st.items() if k.startswith("ent.") and v is not None
                            and args["kind"] in ("all", v.get("kind"))]
                    for i in range(0, len(kill), 16):
                        self.world.world_set(room.world, p.pid, {}, kill[i:i + 16])
            except Exception as e:   # not the world's owner etc.: the live FX still went out
                log.info("persist skipped: %s", e)
                saved = None
        self.audit("power", room=room.name or "%08x" % room.id, by=p.name or p.slot, cmd=cmd, args=args)
        reply(T_POWER, dict({"ok": True, "n": n}, **({"saved": saved} if saved else {})))

    # ---------- chat
    @staticmethod
    def clean_name(s, n):
        return "".join(ch for ch in str(s) if ch.isprintable() and ch not in '"\\')[:n].strip()

    def clean(self, text):
        text = "".join(ch for ch in text if ch.isprintable())[:int(self.cfg["chat_max_len"])].strip()
        if self.cfg["chat_filter"]:
            import re
            for w in self.cfg["chat_filter_words"]:
                text = re.sub(re.escape(w), lambda m: "*" * len(m.group()), text, flags=re.I)
        return text

    def is_muted(self, addr):
        return addr[0] in self.cfg["muted"] or "%s:%d" % addr in self.cfg["muted"]

    def chat_push(self, room, frm, text, sys_=False, skip=None):
        now = time.time()
        pkt = lobby_packet(T_CHATMSG, 0, {"from": frm, "text": text, "sys": sys_, "t": round(now * 1000)})
        for a in room.peers:
            if a != skip:
                self.send(pkt, a)
        if self.cfg["chat_log"]:
            room.chat.append({"t": round(now), "from": frm, "text": text, "sys": sys_})
            del room.chat[:-200]

    def on_chat(self, body, addr, now, reply):
        room = next((r for r in self.rooms.values() if addr in r.peers), None)
        if room is None:
            return reply(T_ERROR, {"code": "noroom", "msg": "join a room first"})
        if not self.cfg["chat_enabled"]:
            return reply(T_ERROR, {"code": "chat", "msg": "chat disabled"})
        if self.is_muted(addr):
            return reply(T_ERROR, {"code": "muted", "msg": "you are muted"})
        p = room.peers[addr]
        burst, rate = float(self.cfg["chat_burst"]), float(self.cfg["chat_per_sec"])
        p.ctok = min(burst, p.ctok + (now - p.ct) * rate)
        p.ct = now
        if p.ctok < 1:
            return reply(T_ERROR, {"code": "slow", "msg": "slow down"})
        text = self.clean(str(body.get("text", "")))
        if not text:
            return
        p.ctok -= 1
        p.last = now
        self.chat_push(room, p.name or "P%d" % (p.slot + 1), text, skip=None)   # never leak an address into chat
        reply(T_CHAT, {"ok": True})

    # ---------- server browser (1.8.0): rows, paging, ROOMINFO, BOTS, master list
    def load_hint(self, now):
        """(load 0-100, players) for PONG / LAN / heartbeat; cached for 1 s so a PING costs a dict lookup."""
        if now - self._load[0] > 1.0:
            pl = sum(1 for r in self.rooms.values() for q in r.peers.values() if not q.spec)
            mr, mp = max(1, self.cfg["max_rooms"]), max(1, self.cfg["max_players"])
            ld = min(100, round(100 * max(len(self.rooms) / mr, pl / (mr * mp))))
            self._load = (now, ld, pl)
        return self._load[1], self._load[2]

    @staticmethod
    def bot_count(r):
        if r.bots:
            return len(r.bots)
        try:
            return max(0, min(16, int(r.rules.get("bots", 0) or 0)))
        except (TypeError, ValueError):
            return 0

    def browser_row(self, r, slim=False):
        """One browser table row: everything the table needs, no addresses. slim drops the legacy duplicates."""
        d = self.room_info(r, public=True)
        if slim:
            for k in ("meta", "hex", "public"):
                d.pop(k, None)
        d.update(map=r.meta.get("map", ""), mode=r.meta.get("mode", "") or str(r.rules.get("mode", ""))[:24],
                 bots=self.bot_count(r), region=self.cfg["region"], version=VERSION, relay=self.cfg["relay_name"] or "")
        return d

    def page(self, rows, body, head, key="rooms"):
        """Filter + page rows into one datagram: total, offset, next (absent = last page). Under max_reply bytes."""
        for f in ("mode", "map", "region"):
            v = body.get(f)
            if isinstance(v, str) and v:
                rows = [r for r in rows if str(r.get(f) or (r.get("meta") or {}).get(f, "")).lower() == v.lower()]
        if body.get("hide_full"):
            rows = [r for r in rows if r.get("players", 0) < r.get("max", 0)]
        if body.get("hide_locked"):
            rows = [r for r in rows if not r.get("locked")]
        try:
            start = max(0, int(body.get("offset", body.get("from", 0)) or 0))
        except (TypeError, ValueError):
            start = 0
        try:
            limit = max(1, min(100, int(body.get("limit", 100) or 100)))
        except (TypeError, ValueError):
            limit = 100
        out, nxt = [], None
        size = len(json.dumps(head, separators=(",", ":"))) + 60
        for i, r in enumerate(rows[start:], start):
            n = len(json.dumps(r, separators=(",", ":"))) + 1
            if len(out) >= limit or (out and size + n > self.cfg["max_reply"]):
                nxt = i
                break
            out.append(r)
            size += n
        b = dict(head, **{key: out, "total": len(rows), "offset": start})
        if nxt is not None:
            b["next"] = nxt
        return b

    ROW_STR = {"name": 32, "hex": 8, "host": 24, "code": 8, "map": 32, "mode": 24, "region": 16, "version": 16, "relay": 48}

    def clean_row(self, r, via, relay="", region=""):
        """A room row learned from another relay is untrusted: whitelist fields, clamp them, never pass addresses on."""
        if not isinstance(r, dict) or r.get("via") or r.get("public") is False or not r.get("name"):
            return None
        d = {k: self.clean_name(r.get(k, ""), n) for k, n in self.ROW_STR.items()}
        try:
            d["id"] = int(r.get("id", 0)) & 0xFFFFFFFF
            d["players"], d["max"], d["bots"] = (max(0, min(64, int(r.get(k, 0) or 0))) for k in ("players", "max", "bots"))
        except (TypeError, ValueError):
            return None
        d["locked"] = bool(r.get("locked"))
        meta = r.get("meta") if isinstance(r.get("meta"), dict) else {}
        d["map"] = d["map"] or self.clean_name(meta.get("map", ""), 32)
        d["mode"] = d["mode"] or self.clean_name(meta.get("mode", ""), 24)
        d["region"] = d["region"] or self.clean_name(meta.get("region", ""), 16) or region
        d["relay"] = d["relay"] or relay or via
        d["version"] = d["version"] or "?"
        d["via"] = via
        return d

    @staticmethod
    def usable_for(via, asker):
        """A relay registered over loopback is only reachable by clients on this machine: never hand 127.x to others."""
        return not via.startswith("127.") or asker is None or asker.startswith("127.")

    def remote_rows(self, slim=False, asker=None):
        now, rows, seen = time.time(), [], set()
        fresh = 4 * max(5, self.cfg["peer_poll"])
        for peer, e in self.peer_cache.items():
            if now - e["t"] < fresh:
                rows += e["rooms"]
                seen.add(peer)
        for e in self.registry.values():
            if e["verified"] and e["via"] not in seen and now - e.get("polled", 0) < 4 * max(5, self.cfg["master_poll"]) \
                    and self.usable_for(e["via"], asker):
                rows += e["rooms"]
                seen.add(e["via"])
        if slim:
            rows = [{k: v for k, v in r.items() if k not in ("meta", "hex", "public")} for r in rows]
        return rows

    def relay_rows(self, asker=None):
        """RELAYS: the server list (Source-style): this relay, live static peers, verified registered relays."""
        now = time.time()
        ld, pl = self.load_hint(now)
        out = [{"name": self.cfg["relay_name"] or "", "region": self.cfg["region"], "via": "", "self": True,
                "rooms": sum(1 for r in self.rooms.values() if r.named and r.public), "players": pl, "load": ld,
                "version": VERSION}]
        fresh = 4 * max(5, self.cfg["peer_poll"])
        for peer, e in self.peer_cache.items():
            if now - e["t"] < fresh:
                out.append({"name": (e["rooms"][0].get("relay") if e["rooms"] else "") or peer, "region": e.get("region", ""),
                            "via": peer, "rooms": len(e["rooms"]), "players": sum(r.get("players", 0) for r in e["rooms"]),
                            "version": e.get("version", "?"), "static": True})
        for e in self.registry.values():
            if e["verified"] and self.usable_for(e["via"], asker) and all(o["via"] != e["via"] for o in out):
                out.append({k: e[k] for k in ("name", "region", "via", "players", "load", "version")})
                out[-1]["rooms"] = max(e["rooms_n"], len(e["rooms"]))
        return out

    def find_room(self, body):
        """(room, by_code) for ROOMINFO: by invite code, id or name; named rooms only."""
        if body.get("code"):
            code = str(body["code"]).upper().strip()
            return next((r for r in self.rooms.values() if r.named and r.code == code), None), True
        if "id" in body:
            try:
                r = self.rooms.get(int(body["id"]) & 0xFFFFFFFF)
            except (TypeError, ValueError):
                return None, False
            return (r if r and r.named else None), False
        name = self.clean_name(body.get("room", ""), 32).lower()
        return next((r for r in self.rooms.values() if r.named and name and r.name.lower() == name), None), False

    def on_roominfo(self, body, addr, reply):
        room, by_code = self.find_room(body)
        if room is None or not (room.public or by_code):    # a private room is only described to holders of its code
            if body.get("code"):
                self.join_failed(addr[0], time.time())
            return reply(T_ERROR, {"code": "noroom", "msg": "no such room"})
        now = time.time()
        rl = room.rules if isinstance(room.rules, dict) else {}
        def g(*ks):
            return next((rl[k] for k in ks if k in rl), None)
        rules = {"kills": g("score_limit", "kills"), "time": g("time_limit", "time"),
                 "friendly_fire": bool(g("friendly_fire", "ff")), "bots": self.bot_count(room)}
        extra = {k: v for k, v in rl.items() if k not in ("score_limit", "kills", "time_limit", "time", "friendly_fire",
                                                            "ff", "bots") and isinstance(v, (int, float, str, bool))}
        players = []
        for q in sorted(room.peers.values(), key=lambda q: q.slot):
            if q.spec:
                continue
            lvl = 1
            if q.pid is not None and self.world:
                try:
                    lvl = self.world.profile(q.pid)["level"]
                except Exception:
                    pass
            players.append({"name": q.name or "P%d" % (q.slot + 1), "level": lvl, "slot": q.slot, "is_bot": False,
                            **({"host": True} if q.host else {})})
        bots = [{"name": b["name"], "level": b["level"], "slot": b["slot"], "is_bot": True,
                 **({"skill": b["skill"]} if b.get("skill") else {})} for b in room.bots]
        d = {"id": room.id, "hex": "%08x" % room.id, "name": room.name, "map": room.meta.get("map", ""),
             "mode": room.meta.get("mode", "") or str(rl.get("mode", ""))[:24], "rules": dict(extra, **rules),
             "players": players + bots, "humans": len(players), "specs": sum(1 for q in room.peers.values() if q.spec),
             "max": room.max, "locked": bool(room.password), "public": room.public, "region": self.cfg["region"],
             "relay_name": self.cfg["relay_name"] or "", "motd": self.cfg["motd"][:120], "uptime": round(now - room.created),
             "relay_uptime": round(now - self.stats["started"]), "version": VERSION, "proto": PROTO, "minor": PROTO_MINOR}
        if room.public or by_code:
            d["code"] = room.code
        if room.world:
            d["world"] = room.world
        lim = self.cfg["max_reply"]
        size = lambda: len(json.dumps(d, separators=(",", ":")))
        if size() > lim:
            d["rules"] = rules
        if size() > lim:
            d["motd"] = d["motd"][:40]
        while size() > lim and len(d["players"]) > len(players):    # bots go first, real players stay listed
            d["players"].pop()
            d["cut"] = True
        return reply(T_ROOMINFO, d)

    def on_bots(self, body, addr, reply):
        room = next((r for r in self.rooms.values() if addr in r.peers), None)
        if room is None:
            return reply(T_ERROR, {"code": "noroom", "msg": "join a room first"})
        if not room.peers[addr].host:
            return reply(T_ERROR, {"code": "host", "msg": "host only"})
        bl = body.get("bots") if isinstance(body.get("bots"), list) else []
        out, used = [], {q.slot for q in room.peers.values()}
        for i, b in enumerate(bl[:8]):
            if not isinstance(b, dict):
                continue
            try:
                slot = int(b.get("slot", 10 + i))
                lvl = max(1, min(60, int(b.get("level", 1) or 1)))
            except (TypeError, ValueError):
                continue
            if slot in used or not 0 <= slot < 100:
                continue
            used.add(slot)
            out.append({"name": self.clean_name(b.get("name", "") or "Bot %d" % (i + 1), 24) or "Bot", "slot": slot,
                        "level": lvl, "skill": self.clean_name(b.get("skill", ""), 8).lower()})
        room.bots = out
        return reply(T_BOTS, {"ok": True, "bots": len(out)})

    # ---------- master list (1.8.0): community relays self-register with HEARTBEAT
    @staticmethod
    def hb_sig(key, tok, name, region, port, rooms, version, ts):
        msg = "%s|%s|%s|%d|%d|%s|%d" % (tok, name, region, port, rooms, version, ts)
        return hmac.new(key.encode(), msg.encode(), hashlib.sha256).hexdigest()

    def on_heartbeat(self, body, addr, now, reply, ent):
        c = self.cfg
        if not c["master_enabled"]:
            return reply(T_ERROR, {"code": "master", "msg": "not a master server"})
        try:
            port = int(body.get("port", 0))
            rooms = max(0, min(1000, int(body.get("rooms", 0) or 0)))
            players = max(0, min(10000, int(body.get("players", 0) or 0)))
            load = max(0, min(100, int(body.get("load", 0) or 0)))
            ts = int(body.get("ts", 0) or 0)
        except (TypeError, ValueError):
            return reply(T_ERROR, {"code": "heartbeat", "msg": "bad fields"})
        if not 1 <= port <= 65535:
            return reply(T_ERROR, {"code": "heartbeat", "msg": "bad port"})
        key = (addr[0], port)      # always the SOURCE ip: a relay can only list itself, never point us at someone else
        e = self.registry.get(key)
        if body.get("bye"):
            if e:
                del self.registry[key]
            return reply(T_HEARTBEAT, {"ok": True, "bye": True})
        if e and now - e["t"] < 5:
            return reply(T_ERROR, {"code": "slow", "msg": "one heartbeat per 5 s"})
        name = self.clean_name(body.get("name", ""), 32) or "%s:%d" % key
        region = self.clean_name(body.get("region", ""), 16)
        version = self.clean_name(body.get("version", ""), 16)
        if c["master_key"]:
            sig = str(body.get("sig", ""))
            if abs(now - ts) > 120 or not hmac.compare_digest(
                    sig, self.hb_sig(c["master_key"], body.get("token", ""), name, region, port, rooms, version, ts)):
                self.join_failed(addr[0], now)
                return reply(T_ERROR, {"code": "sig", "msg": "bad or missing heartbeat signature"})
        if e is None:
            self.sweep_registry(now)
            if sum(1 for k in self.registry if k[0] == addr[0]) >= c["master_max_per_ip"]:
                return reply(T_ERROR, {"code": "full", "msg": "too many relays from your address"})
            if len(self.registry) >= c["master_max"]:
                return reply(T_ERROR, {"code": "full", "msg": "master list full"})
            e = self.registry[key] = {"via": "%s:%d" % key, "first": now, "verified": False, "rooms": [], "polled": 0,
                                      "rtt": None, "fails": 0}
            self.audit("relay_registered", via=e["via"], name=name)
        e.update(t=now, name=name, region=region, version=version or "?", rooms_n=rooms, players=players, load=load)
        return reply(T_HEARTBEAT, {"ok": True, "ttl": c["master_ttl"], "every": c["heartbeat_every"],
                                   "listed": e["verified"]})

    def sweep_registry(self, now):
        ttl = max(3, self.cfg["master_ttl"])
        for k in [k for k, e in self.registry.items() if now - e["t"] > ttl]:
            log.info("master: %s silent for %ds, dropped", self.registry[k]["via"], ttl)
            del self.registry[k]

    def master_status(self):
        now = time.time()
        return {"enabled": self.cfg["master_enabled"], "ttl": self.cfg["master_ttl"],
                "relays": [{"via": e["via"], "name": e.get("name", ""), "region": e.get("region", ""),
                            "version": e.get("version", ""), "rooms": e.get("rooms_n", 0), "players": e.get("players", 0),
                            "listed_rooms": len(e["rooms"]), "verified": e["verified"], "rtt": e["rtt"],
                            "age": round(now - e["t"]), "since": round(now - e["first"])} for e in self.registry.values()]}

    # ---------- admin
    def room_info(self, r, public=False):
        d = {"id": r.id, "hex": "%08x" % r.id, "name": r.name, "locked": bool(r.password),
             "players": sum(1 for q in r.peers.values() if not q.spec), "max": r.max, "meta": r.meta, "public": r.public,
             "host": next((p.name for p in r.peers.values() if p.host), "")}
        if public and r.public:
            d["code"] = r.code
        if not public:
            d["code"] = r.code
            now = time.time()
            d["fwd"] = r.fwd
            d["age"] = round(now - r.created)
            d["world"] = r.world
            d["peers"] = [{"addr": "%s:%d" % p.addr, "name": p.name, "host": p.host, "slot": p.slot, "cap": p.cap, "pid": p.pid, "pkts": p.pkts,
                           "bytes": p.bytes, "rtt": p.rtt, "idle": round(now - p.last, 1),
                           "pps": round(p.pkts / max(1, now - p.joined), 1),
                           "adm": bool(self.is_admin(r, p)),
                           "power_left": round(min(float(self.cfg["power_burst"]), p.ptok + (now - p.pt) * float(self.cfg["power_per_sec"])), 1)}
                          for p in r.peers.values()]
        return d

    def status(self):
        now = time.time()
        self.sweep(now)
        s = dict(self.stats)
        s["uptime"] = round(now - s.pop("started"))
        cfg = dict(self.cfg)
        if cfg.get("master_key"):
            cfg["master_key"] = "***"       # the shared secret never leaves the relay
        return {"version": VERSION, "proto": PROTO, "minor": PROTO_MINOR, "stats": s, "config": cfg,
                "peers": self.peer_status(), "master": self.master_status(), "heartbeat": self.hb_state,
                "lan": {"enabled": self.cfg["lan_discovery"], "port": self.cfg["lan_port"]},
                "talkers": self.talkers(),
                "rooms": [self.room_info(r) for r in self.rooms.values()],
                "totals": dict(self.stats_db.totals(), **(self.world.totals() if self.world else {}))}

    def talkers(self, n=5):
        """Top senders by packets, aggregated per IP across rooms (ports dropped)."""
        agg = {}
        for r in self.rooms.values():
            for p in r.peers.values():
                a = agg.setdefault(p.addr[0], {"ip": p.addr[0], "pkts": 0, "bytes": 0, "conns": 0})
                a["pkts"] += p.pkts; a["bytes"] += p.bytes; a["conns"] += 1
        return sorted(agg.values(), key=lambda a: -a["pkts"])[:n]

    def peer_status(self):
        now = time.time()
        out = []
        for p in self.cfg.get("peers") or []:
            e = self.peer_cache.get(p)
            out.append({"peer": p, "up": bool(e and now - e["t"] < 4 * max(5, self.cfg["peer_poll"])),
                        "rtt": e["rtt"] if e else None, "rooms": len(e["rooms"]) if e else 0,
                        "age": round(now - e["t"]) if e else None})
        return out

    def admin(self, cmd):
        op = cmd.get("op")
        if op == "relays":
            return {"relays": self.relay_rows(), "master": self.master_status(), "heartbeat": self.hb_state}
        if op not in ("status", "history", "audit", "board", "recent", "chatlog", "profile", "peers", "w_board", "w_char", "w_worlds", "w_state"):
            self.audit("admin", op=op, **{k: v for k, v in cmd.items() if k in ("target", "room", "text", "set", "cmd", "args", "slot")})
        if op == "history":
            return {"history": list(self.history)}
        if op == "audit":
            ev = list(self.auditlog)
            w = cmd.get("what")
            if w: ev = [e for e in ev if e.get("what") == w]
            r = cmd.get("room")
            if r: ev = [e for e in ev if e.get("room") == r]
            sn = cmd.get("since")
            if sn: ev = [e for e in ev if e.get("t", 0) >= time.time() - float(sn)]
            q = str(cmd.get("q") or "").lower()
            if q: ev = [e for e in ev if q in json.dumps(e).lower()]
            return {"audit": ev[-int(cmd.get("n", 100)):]}
        if op == "board":
            return {"rows": self.stats_db.board(cmd.get("by", "kills"), cmd.get("n", 20)), **self.stats_db.totals()}
        if op == "recent":
            return {"matches": self.stats_db.recent(int(cmd.get("n", 20)))}
        if op == "profile":
            return self.stats_db.profile(str(cmd["name"]))
        if op == "status":
            return self.status()
        if op.startswith("w_"):
            from world import WorldError
            w = self.world
            if w is None:
                return {"error": "world disabled"}
            try:
                if op == "w_board":
                    return {"rows": w.board(cmd.get("by", "xp"), cmd.get("n", 20)), **w.totals()}
                if op == "w_char":
                    pid = int(cmd["pid"]) if "pid" in cmd else w.find(str(cmd.get("name", "")))
                    if pid is None:
                        return {"error": "no such character"}
                    return {"char": w.profile(pid, private=bool(cmd.get("private")))}
                if op == "w_worlds":
                    return {"worlds": w.worlds()}
                if op == "w_state":
                    return w.world_get(str(cmd.get("world", "")), int(cmd.get("since", 0)), 60000)
                if op == "w_grant":   # admin gift / correction, outside the hourly caps
                    dx, dm = w.grant(int(cmd["pid"]), "admin", int(cmd.get("xp", 0)), int(cmd.get("money", 0)), "admin", capped=False)
                    w.db.commit()
                    return {"ok": True, "char": w.profile(int(cmd["pid"]), private=True)}
                if op == "w_reset":   # two-step: first call returns a token, second call must echo it
                    name = str(cmd.get("world", "")).strip().lower()
                    tok = getattr(self, "_reset_tokens", None)
                    if tok is None: tok = self._reset_tokens = {}
                    now = time.time()
                    for k in [k for k, v in tok.items() if v[1] < now]: tok.pop(k)
                    if not cmd.get("confirm"):
                        t = "%06x" % (int.from_bytes(os.urandom(3), "big"))
                        tok[t] = (name, now + 60)
                        return {"confirm_token": t, "expires": 60, "world": name}
                    ent = tok.pop(str(cmd["confirm"]), None)
                    if not ent or ent[0] != name:
                        return {"error": "bad or expired confirm token"}
                    n = w.world_reset(name)
                    self.audit("world_reset", world=name, keys=n)
                    return {"ok": True, "cleared": n}
                if op == "w_ban":
                    w.db.execute("UPDATE chars SET banned=? WHERE pid=?", (0 if cmd.get("unban") else 1, int(cmd["pid"])))
                    w.db.commit()
                    return {"ok": True}
            except WorldError as e:
                return {"error": e.msg}
            return {"error": "unknown op"}
        if op in ("kick", "ban"):
            target = cmd["target"]  # "ip:port" or "ip"
            ip = target.rsplit(":", 1)[0] if target.count(":") == 1 else target
            n = 0
            for r in list(self.rooms.values()):
                for a in list(r.peers):
                    if "%s:%d" % a == target or a[0] == target:
                        self.remove_peer(r, a, "kicked" if op == "kick" else "banned")
                        n += 1
            if op == "kick":
                self.temp_bans[ip] = time.time() + self.cfg["kick_ban_seconds"]
            else:
                if ip not in self.cfg["banlist"]:
                    self.cfg["banlist"].append(ip)
                self.save()
            return {"ok": True, "removed": n}
        if op == "setpw":  # set/clear a room password live
            r = self.rooms.get(int(str(cmd["room"]), 16))
            if not r:
                return {"ok": False, "err": "no such room"}
            r.password = str(cmd.get("password", ""))[:32]
            return {"ok": True, "locked": bool(r.password)}
        if op == "unban":
            ip = cmd["target"]
            self.cfg["banlist"] = [x for x in self.cfg["banlist"] if x != ip]
            self.temp_bans.pop(ip, None)
            self.save()
            return {"ok": True}
        if op in ("mute", "unmute"):
            tgt = cmd["target"]
            m = [x for x in self.cfg["muted"] if x != tgt]
            if op == "mute":
                m.append(tgt)
            self.cfg["muted"] = m
            self.save()
            return {"ok": True, "muted": m}
        if op == "say":  # broadcast as a chat line; room omitted = every room
            txt = self.clean(str(cmd["text"]))
            tgt = [self.rooms.get(int(str(cmd["room"]), 16))] if cmd.get("room") else list(self.rooms.values())
            n = 0
            for r in tgt:
                if r:
                    self.chat_push(r, cmd.get("from", "Server"), txt, sys_=True)
                    n += 1
            return {"ok": True, "rooms": n}
        if op == "chatlog":
            r = self.rooms.get(int(str(cmd["room"]), 16))
            return {"ok": r is not None, "log": r.chat[-int(cmd.get("n", 100)):] if r else []}
        if op == "peers":
            now = time.time()
            return {"peers": [{"peer": p, "rooms": len(e["rooms"]), "age": round(now - e["t"]), "rtt": e.get("rtt")}
                              for p, e in self.peer_cache.items()]}
        if op in ("fx", "grant"):    # panel / relayctl: push a power to a room, or grant admin to a slot
            r = self.rooms.get(int(str(cmd.get("room", "0")), 16))
            if r is None:
                return {"error": "no such room"}
            if op == "grant":
                q = next((x for x in r.peers.values() if x.slot == int(cmd.get("slot", -1))), None)
                if q is None:
                    return {"error": "no such slot"}
                q.adm = bool(cmd.get("admin", True))
                self.push_roster(r)
                return {"ok": True}
            from powers import validate, PowerError
            try:
                c, a = validate(str(cmd.get("cmd", "")), cmd.get("args", {}), self.cfg)
            except PowerError as e:
                return {"error": str(e)}
            return {"ok": True, "n": self.push_fx(r, c, a, "server")}
        if op == "kick_all":
            r = self.rooms.get(int(str(cmd["room"]), 16))
            if not r:
                return {"ok": False, "err": "no such room"}
            n = 0
            for a in list(r.peers):
                self.remove_peer(r, a, "kicked")
                n += 1
            self.audit("kick_all", room=cmd["room"], n=n)
            return {"ok": True, "removed": n}
        if op == "close":
            rid = int(str(cmd["room"]), 16)
            r = self.rooms.pop(rid, None)
            return {"ok": r is not None}
        if op == "config":
            upd = cmd.get("set", {})
            for k, v in upd.items():
                if k not in DEFAULTS or k in NO_REMOTE_CONFIG:
                    continue
                self.cfg[k] = type(DEFAULTS[k])(v) if not isinstance(DEFAULTS[k], (list, dict)) else v
            clamp_players(self.cfg)
            self.cfg["alert_rooms_pct"] = max(0.1, min(1.0, float(self.cfg["alert_rooms_pct"])))
            self.cfg["power_burst"] = max(1, min(100, int(self.cfg["power_burst"])))
            self.cfg["power_per_sec"] = max(0.1, min(50.0, float(self.cfg["power_per_sec"])))
            self.cfg["power_max_spawn"] = max(1, min(50, int(self.cfg["power_max_spawn"])))
            if self.cfg["legacy_rooms"] not in ("open", "hello", "off"):
                self.cfg["legacy_rooms"] = "hello"
            logging.getLogger().setLevel(self.cfg["log_level"].upper())
            self.save()
            return {"ok": True, "config": dict(self.cfg, **({"master_key": "***"} if self.cfg.get("master_key") else {}))}
        return {"error": "unknown op"}

    def save(self):
        if self.cfg_path:
            tmp = self.cfg_path + ".tmp"
            with open(tmp, "w") as f:
                json.dump(self.cfg, f, indent=2)
            os.replace(tmp, self.cfg_path)

    def summary(self):
        s = self.status()["stats"]
        return "stats: uptime=%ds rx=%d tx=%d rx_bytes=%d tx_bytes=%d dropped=%d lobby=%d rooms=%d" % (
            s["uptime"], s["rx"], s["tx"], s["rx_bytes"], s["tx_bytes"], s["dropped"], s["lobby"], len(self.rooms))


def poll_peer(peer, timeout=2.0, max_rooms=32):
    """Blocking: HELLO + DIRECTORY(nofed, paged) against a relay; returns (raw rows, rtt_ms). Lobby-only."""
    host, _, port = peer.rpartition(":")
    sk = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sk.settimeout(timeout)
    try:
        sk.connect((host, int(port)))
        t0 = time.time()
        sk.send(lobby_packet(T_HELLO, 1, {"client": "relay-peer/" + VERSION}))
        d = sk.recv(4096)
        rtt = round((time.time() - t0) * 1000, 1)
        tok = json.loads(d[8:].decode())["token"]
        rooms, off = [], 0
        for seq in range(2, 10):                      # at most 8 pages
            sk.send(lobby_packet(T_DIRECTORY, seq, {"token": tok, "nofed": True, "offset": off, "from": off}))
            while True:
                d = sk.recv(8192)
                if d[:4] == b"RDRL" and struct.unpack("<H", d[6:8])[0] == seq:
                    break
            body = json.loads(d[8:].decode())
            rooms += [r for r in body.get("rooms", []) if isinstance(r, dict) and not r.get("via")]
            nxt = body.get("next")
            if not isinstance(nxt, int) or nxt <= off or len(rooms) >= max_rooms:
                break
            off = nxt
        return rooms[:max_rooms], rtt
    finally:
        sk.close()


def send_heartbeat(cfg, info, bye=False, timeout=2.0):
    """Blocking: HELLO + HEARTBEAT to cfg["master"]. The master lists us at our source ip + info["port"]."""
    host, _, port = cfg["master"].rpartition(":")
    sk = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sk.settimeout(timeout)
    try:
        sk.connect((host, int(port)))
        sk.send(lobby_packet(T_HELLO, 1, {"client": "relay-hb/" + VERSION}))
        tok = json.loads(sk.recv(4096)[8:].decode())["token"]
        b = dict(info, token=tok, ts=int(time.time()))
        if bye:
            b["bye"] = True
        if cfg.get("master_key"):
            b["sig"] = Relay.hb_sig(cfg["master_key"], tok, b["name"], b["region"], b["port"], b["rooms"], b["version"], b["ts"])
        sk.send(lobby_packet(T_HEARTBEAT, 2, b))
        while True:
            d = sk.recv(4096)
            if d[:4] == b"RDRL" and struct.unpack("<H", d[6:8])[0] == 2:
                return d[5], json.loads(d[8:].decode())
    finally:
        sk.close()


LAN_NETS = [ipaddress.ip_network(n) for n in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "127.0.0.0/8",
                                              "169.254.0.0/16", "::1/128", "fe80::/10", "fc00::/7")]


def lan_ip_ok(ip):
    """LAN discovery only answers private / loopback / link-local senders."""
    try:
        a = ipaddress.ip_address(ip)
    except ValueError:
        return False
    return any(a in n for n in LAN_NETS)


class LanResponder(asyncio.DatagramProtocol):
    """Answers b"RDRLANQ1" + nonce (8-16 bytes) broadcasts with b"RDRLANR1" + JSON about this relay. Off by default."""
    def __init__(self, relay):
        self.relay, self.last, self.t = relay, {}, None

    def connection_made(self, transport):
        self.t = transport

    def datagram_received(self, data, addr):
        r = self.relay
        if not data.startswith(LAN_Q) or not 16 <= len(data) <= 24 or not lan_ip_ok(addr[0]) or r.banned(addr[0]):
            return
        now = time.time()
        if now - self.last.get(addr[0], 0) < 0.2:        # 5 answers/s per address
            return
        if len(self.last) > 1024:
            self.last.clear()
        self.last[addr[0]] = now
        ld, pl = r.load_hint(now)
        c = r.cfg
        body = {"nonce": data[8:].hex(), "name": c["relay_name"] or "", "region": c["region"], "port": c["port"],
                "rooms": sum(1 for x in r.rooms.values() if x.named and x.public), "players": pl, "load": ld,
                "max_rooms": c["max_rooms"], "version": VERSION, "proto": PROTO, "minor": PROTO_MINOR,
                "motd": c["motd"][:60]}
        self.t.sendto(LAN_R + json.dumps(body, separators=(",", ":")).encode()[:400], addr)


async def main(argv):
    cfg_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "relay.json")
    if "--config" in argv:
        i = argv.index("--config")
        cfg_path = argv[i + 1]
        del argv[i:i + 2]
    cfg = load_config(cfg_path)
    if len(argv) > 1:
        cfg["port"] = int(argv[1])
    if len(argv) > 2:
        cfg["admin_port"] = int(argv[2])
    logging.basicConfig(level=cfg["log_level"].upper(), format="%(asctime)s %(levelname)s %(message)s",
                        stream=sys.stdout)
    loop = asyncio.get_running_loop()
    transport, relay = await loop.create_datagram_endpoint(lambda: Relay(cfg, cfg_path),
                                                           local_addr=(cfg["bind"], cfg["port"]))

    async def handle(reader, writer):
        try:
            while line := await reader.readline():
                try:
                    out = relay.admin(json.loads(line))
                except Exception as e:
                    out = {"error": str(e)}
                writer.write((json.dumps(out) + "\n").encode())
                await writer.drain()
        finally:
            writer.close()

    server = await asyncio.start_server(handle, "127.0.0.1", cfg["admin_port"])
    log.info("rdr-relay %s on udp %s:%d, admin tcp 127.0.0.1:%d", VERSION, cfg["bind"], cfg["port"],
             cfg["admin_port"])
    stop = asyncio.Event()
    for sig in (signal.SIGTERM, signal.SIGINT):
        loop.add_signal_handler(sig, stop.set)

    async def periodic():
        while True:
            await asyncio.sleep(60)
            log.info(relay.summary())
            now = time.time()
            for ip in [ip for ip, b in relay.buckets.items() if now - b[2] > 60]:
                del relay.buckets[ip]
    async def sampler():
        prev = (relay.stats["rx"], relay.stats["rx_bytes"], relay.stats["tx_bytes"], time.time())
        while True:
            await asyncio.sleep(5)
            st, now = relay.stats, time.time()
            dt = now - prev[3]
            relay.history.append({"t": round(now), "players": sum(len(r.peers) for r in relay.rooms.values()),
                                  "rooms": len(relay.rooms), "pps": round((st["rx"] - prev[0]) / dt, 1),
                                  "rx_kbps": round((st["rx_bytes"] - prev[1]) * 8 / 1000 / dt, 1),
                                  "tx_kbps": round((st["tx_bytes"] - prev[2]) * 8 / 1000 / dt, 1)})
            prev = (st["rx"], st["rx_bytes"], st["tx_bytes"], now)
            relay.sweep(now)
            if len(relay.rooms) >= relay.cfg["alert_rooms_pct"] * relay.cfg["max_rooms"]:
                relay.alert("rooms", "RDR relay nearly full", "%d of %d rooms in use" % (len(relay.rooms), relay.cfg["max_rooms"]))
    async def federate():
        while True:
            for peer in list(relay.cfg.get("peers") or []):
                try:
                    raw, rtt = await loop.run_in_executor(None, poll_peer, peer)
                    rooms = [x for x in (relay.clean_row(r, peer) for r in raw) if x]
                    relay.peer_cache[peer] = {"t": time.time(), "rooms": rooms, "rtt": rtt,
                                              "region": rooms[0]["region"] if rooms else "",
                                              "version": rooms[0]["version"] if rooms else "?"}
                except Exception as e:
                    log.debug("peer %s: %s", peer, e)
            await asyncio.sleep(max(5, relay.cfg["peer_poll"]))

    async def poll_registered():
        """Master: fetch each registered relay's public rooms. A relay is only listed after it answers (verified)."""
        while True:
            await asyncio.sleep(1)
            now = time.time()
            due = [e for e in list(relay.registry.values()) if now - e.get("polled", 0) >= max(5, relay.cfg["master_poll"])
                   and now - e.get("tried", 0) >= 5]
            async def one(e):
                e["tried"] = time.time()
                try:
                    raw, rtt = await loop.run_in_executor(None, poll_peer, e["via"])
                    e["rooms"] = [x for x in (relay.clean_row(r, e["via"], e.get("name", ""), e.get("region", ""))
                                              for r in raw) if x]
                    e.update(verified=True, rtt=rtt, polled=time.time(), fails=0)
                except Exception as ex:
                    e["fails"] = e.get("fails", 0) + 1
                    if e["fails"] >= 2:
                        e.update(verified=False, rooms=[])
                    log.debug("registered relay %s: %s", e["via"], ex)
            if due:
                await asyncio.gather(*(one(e) for e in due[:16]))

    def hb_info():
        ld, pl = relay.load_hint(time.time())
        return {"name": relay.cfg["relay_name"] or "", "region": relay.cfg["region"], "port": relay.cfg["port"],
                "rooms": sum(1 for r in relay.rooms.values() if r.named and r.public), "players": pl, "load": ld,
                "version": VERSION}

    async def heartbeat():
        while relay.cfg.get("master"):
            try:
                t, b = await loop.run_in_executor(None, send_heartbeat, relay.cfg, hb_info())
                relay.hb_state = {"master": relay.cfg["master"], "ok": t == T_HEARTBEAT, "t": round(time.time()),
                                  "listed": b.get("listed"), "err": b.get("code") if t != T_HEARTBEAT else None}
            except Exception as e:
                relay.hb_state = {"master": relay.cfg["master"], "ok": False, "t": round(time.time()), "err": str(e)[:80]}
            await asyncio.sleep(max(5, min(60, relay.cfg["heartbeat_every"])))
    tasks = [asyncio.create_task(poll_registered()), asyncio.create_task(heartbeat())]
    lan_t = None
    if cfg["lan_discovery"]:
        try:
            lsk = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            lsk.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)   # several relays on one box all answer
            lsk.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
            lsk.bind(("", cfg["lan_port"]))
            lan_t, _ = await loop.create_datagram_endpoint(lambda: LanResponder(relay), sock=lsk)
            log.info("LAN discovery on udp %d", cfg["lan_port"])
        except OSError as e:
            log.warning("LAN discovery off: %s", e)
    task3 = asyncio.create_task(federate())
    task = asyncio.create_task(periodic())
    task2 = asyncio.create_task(sampler())
    await stop.wait()
    task.cancel(); task2.cancel(); task3.cancel()
    for t_ in tasks:
        t_.cancel()
    if lan_t:
        lan_t.close()
    if cfg.get("master"):     # tell the master we are gone (best effort, short)
        try:
            await asyncio.wait_for(loop.run_in_executor(None, send_heartbeat, cfg, hb_info(), True, 0.5), 1.0)
        except Exception:
            pass
    log.info("shutting down; " + relay.summary())
    server.close()
    transport.close()


if __name__ == "__main__":
    asyncio.run(main(sys.argv))
