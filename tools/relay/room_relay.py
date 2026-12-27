#!/usr/bin/env python3
"""RDR-Online room relay (D117): the game's own small relay (src/net/hostlocal.cpp LocalRelay) as a program for a rented server.
The HOST dials OUT to it (ini host_mode=server + relay_addr), players join it with a join code that holds only THIS server's
address. Nobody ever sends a packet to the host's home, and no reply carries any player's address.
One room per UDP port (a joiner's code names address + port, as with a room on a host's own PC).
  room_relay.py --port 27050 [--port 27060 ...] [--keyfile /etc/rdr-relay.key] [--bind 0.0.0.0]
--keyfile: only a CREATE that carries this key ("hostkey") may open a room; without the file anybody may (bench use).
A keyed CREATE from a new address replaces a room whose host is another address (a server that restarted).
Logs: events, names, seats. Never an address (ops: --log-addr for a bench)."""
import argparse, json, os, random, re, select, socket, sys, time

SEATS = 8                       # = hostlocal.cpp kRoomSlots = net.cpp kMaxSlots; the house (a dedicated server) is id 8
MAX_PEERS = 64                  # per room (a join = a short probe socket + the game's socket; browsers refresh)
MEMBER_SILENT = 20.0            # as the game's relay
HOST_SILENT = 60.0              # the room's host: its lobby thread pings every 5 s even in a map load; a restart re-creates (takeover)
NEW_PEERS_PER_ADDR = 20         # peers one address may hold at a time (a whole household / LAN party sits behind one address)
NEW_PEERS_PER_SEC = 10          # per room, burst
AL = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"
rnd = random.SystemRandom()
LOG_ADDR = False
next_error_log = 0.0

def log(port, msg):
    print(time.strftime("%F %T"), f"[{port}]", msg, flush=True)

def esc(s):
    return "".join(("\\" + c) if c in '"\\' else c for c in s if ord(c) >= 32)

def jkey(j, key):
    """position just after the ':' of the KEY "key" (never a value that reads the same), or -1"""
    k = '"' + key + '"'; p = 0
    while True:
        p = j.find(k, p)
        if p < 0: return -1
        q = p + len(k)
        while q < len(j) and j[q] == ' ': q += 1
        if q < len(j) and j[q] == ':':
            q += 1
            while q < len(j) and j[q] == ' ': q += 1
            return q
        p += len(k)

def jstr(j, key):
    p = jkey(j, key)
    if p < 0 or p >= len(j) or j[p] != '"': return None
    o = []; p += 1
    while p < len(j) and j[p] != '"':
        if j[p] == '\\' and p + 1 < len(j): p += 1
        o.append(j[p]); p += 1
    return "".join(o)

def lobby_name(body, key, limit):
    return "".join(c for c in jstr(body, key) or "" if 32 <= ord(c) < 127)[:limit]

def jnum(j, key):
    p = jkey(j, key)
    if p < 0: return None
    m = re.match(r"-?\d+(\.\d+)?(?:[eE][+-]?\d+)?", j[p:])
    return float(m.group(0)) if m else None

def jobj(j, key):
    k = '"' + key + '"'; p = j.find(k)
    if p < 0: return ""
    p = j.find('{', p + len(k))
    if p < 0: return ""
    d = 0; ins = False; i = p
    while i < len(j):
        c = j[i]
        if ins:
            if c == '\\': i += 1
            elif c == '"': ins = False
        elif c == '"': ins = True
        elif c == '{': d += 1
        elif c == '}':
            d -= 1
            if d == 0: return j[p:i + 1]
        i += 1
    return ""

def valid_obj(s):
    """a rules / meta object is stored and sent to members: it must be plain JSON, small, and carry nothing that looks like an address"""
    if len(s) > 1500: return False
    try: json.loads(s)
    except Exception: return False
    return not re.search(r"(?<![\d.])(?:\d{1,3}\.){3}\d{1,3}(?![\d.])", s)

# (magic, payload size) -> (sender offset, host only), as in relay_guard.h
GAME = {
    (b"RDON", 148): (20, False), (b"RDS3", 124): (8, False), (b"RDC1", 124): (4, False),
    (b"RDK1", 12): (6, True),    (b"RDP1", 110): (6, False), (b"RDO1", 66): (12, True),
    (b"RDB1", 492): (8, True),   (b"RDI1", 16): (4, False),  (b"RDM1", 12): (4, False),
    (b"RDB1", 16): (4, False),   (b"RDH1", 36): (4, False),  (b"RDG1", 16): (4, True),
    (b"RDW1", 20): (4, False),   (b"RDA1", 44): (4, True),   (b"RDQ1", 16): (4, False),
}

def may_forward(buf, member, host):
    if member == host: return True   # the host also reports hits for its bots
    rule = GAME.get((buf[8:12], len(buf) - 8))
    if not rule: return True
    sender, host_only = rule
    return not host_only and buf[8 + sender] != host   # older clients can keep a previous seat after a relay restart

class Traffic:
    def __init__(self, now):
        self.start = now; self.second = int(now)
        self.packets = self.bytes = self.peak_packets = self.peak_bytes = 0
        self.total_packets = self.total_bytes = 0
    def count(self, now, size):
        if int(now) != self.second:
            self.second = int(now); self.packets = self.bytes = 0
        self.packets += 1; self.bytes += size
        self.total_packets += 1; self.total_bytes += size
        self.peak_packets = max(self.peak_packets, self.packets)
        self.peak_bytes = max(self.peak_bytes, self.bytes)
    def summary(self, now):
        elapsed = max(1.0, now - self.start)
        return (f"packets/s avg {self.total_packets / elapsed:.1f} peak {self.peak_packets}, "
                f"bytes/s avg {self.total_bytes / elapsed:.1f} peak {self.peak_bytes}")

class Peer:
    __slots__ = ("a", "token", "name", "slot", "seen", "member", "traffic", "plays")
    def __init__(self, a):
        self.a = a; self.token = "%08x" % rnd.getrandbits(32); self.name = ""; self.slot = -1; self.seen = time.monotonic(); self.member = False; self.plays = -1   # plays: the seat its last pad packet named, after a reconnect not always the one it was given

class Room:
    def __init__(self):
        self.open = False; self.name = ""; self.pw = ""; self.code = ""; self.rules = "{}"; self.meta = "{}"; self.id = 0; self.max = SEATS; self.pub = True; self.bots = 0; self.host = 0

class Relay:
    def __init__(self, bind, port, key):
        self.port = port; self.key = key
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
        self.sock.bind((bind, port)); self.sock.setblocking(False)
        self.peers = {}; self.room = Room(); self.bucket = NEW_PEERS_PER_SEC; self.bucket_t = time.monotonic()
        self.fwd = 0; self.fwd_t = time.monotonic()
        log(port, "listening" + (" (host key needed to open a room)" if key else " (NO host key: anybody may open a room)"))

    def who(self, p):
        return (p.name or "?") + (f" {p.a[0]}:{p.a[1]}" if LOG_ADDR else "")
    def send(self, a, data):
        try: self.sock.sendto(data, a)
        except OSError: pass
    @staticmethod
    def frame(t, seq, body):
        return b"RDRL" + bytes((1, t, seq & 255, seq >> 8)) + body.encode("utf-8", "replace")
    def roster(self):
        return '{"players":[' + ",".join('{"slot":%d,"name":"%s","host":%s}' % (p.slot, esc(p.name), "true" if p.slot == self.room.host else "false") for p in self.peers.values() if p.member and p.slot >= 0) + "]}"
    def push_roster(self):
        f = self.frame(19, 0, self.roster())
        for p in self.peers.values():
            if p.member: self.send(p.a, f)
    def humans(self):
        return sum(1 for p in self.peers.values() if p.member and p.slot != SEATS)
    def joined(self, me):
        r = self.room
        return ('{"id":%d,"room":"%s","host":%s,"slot":%d,"code":"%s","max":%d,"public":%s,"meta":%s,"rules":%s,' %
                (r.id, esc(r.name), "true" if me.slot == r.host else "false", me.slot, r.code, r.max, "true" if r.pub else "false", r.meta, r.rules)) + self.roster()[1:]
    def err(self, a, seq, code, msg):
        self.send(a, self.frame(127, seq, '{"code":"%s","msg":"%s"}' % (code, msg)))
    def close_room(self, why):
        if self.room.open: log(self.port, f"room '{self.room.name}' closed: {why}")
        self.room = Room()
        for p in self.peers.values(): p.member = False; p.slot = -1
    def drop(self, a, why):
        p = self.peers.pop(a, None)
        if not p: return
        if p.member and p.slot == self.room.host: self.close_room(f"its host {why}")
        elif p.member: log(self.port, f"{self.who(p)} (seat {p.slot}) {why}"); self.push_roster()

    def lobby(self, p, buf):
        t = buf[5]; seq = buf[6] | (buf[7] << 8); body = buf[8:].decode("utf-8", "replace")
        reply = lambda ty, b: self.send(p.a, self.frame(ty, seq, b))
        p.seen = time.monotonic(); r = self.room
        if t == 1: reply(2, '{"token":"%s","proto":1,"server":"local","version":"local","ok":true}' % p.token); return
        if t == 9:
            t_ms = jnum(body, "t") or 0
            if not 0 <= t_ms <= 2**53: t_ms = 0   # keep the echo within the exact integer range of a double
            reply(10, '{"t":%d,"now":%d}' % (int(t_ms), int(time.monotonic() * 1000) & 0xFFFFFFFF)); return
        if jstr(body, "token") != p.token: self.err(p.a, seq, "token", "say HELLO first"); return
        if t == 20: self.err(p.a, seq, "nochar", "no characters on a local relay")
        elif t in (3, 18):   # LIST: the room's name and counts; never its code, never an address
            rooms = ""
            if r.open and r.pub:
                rooms = ('{"id":%d,"hex":"%08x","name":"%s","code":"","locked":%s,"players":%d,"max":%d,"bots":%d,"meta":%s,"relay":"local"}' %
                         (r.id, rnd.getrandbits(32), esc(r.name), "true" if r.pw else "false", self.humans(), r.max, r.bots, r.meta))
            reply(4, '{"motd":"","total":%d,"rooms":[%s]}' % (1 if rooms else 0, rooms))
        elif t == 5:   # CREATE
            if self.key and (jstr(body, "hostkey") or "") != self.key: self.err(p.a, seq, "key", "this server opens rooms for its own host only"); return
            if r.open and p.member and p.slot == r.host: reply(7, self.joined(p)); return   # the same host asked again (its first answer was lost)
            if r.open:
                if not self.key: self.err(p.a, seq, "exists", "a room is already open here"); return
                self.close_room("a keyed host opened it again from a new address (restart)")
            meta = jobj(body, "meta"); rules = jobj(body, "rules")
            if (meta and not valid_obj(meta)) or (rules and not valid_obj(rules)): self.err(p.a, seq, "body", "bad rules"); return
            r = self.room = Room(); r.open = True
            r.name = lobby_name(body, "room", 40) or "Room"; r.pw = jstr(body, "password") or ""
            mx = jnum(body, "max"); r.max = int(max(2, min(SEATS, mx))) if mx is not None else SEATS
            r.pub = '"public":false' not in body
            if meta: r.meta = meta
            if rules: r.rules = rules
            r.id = 0x80000000 | rnd.getrandbits(31); r.code = "".join(rnd.choice(AL) for _ in range(6))
            p.name = lobby_name(body, "player", 24); p.member = True; p.traffic = Traffic(p.seen)
            r.host = SEATS if (jnum(body, "house") or 0) > 0 else 0; p.slot = r.host
            log(self.port, f"room '{r.name}' created (max {r.max})" + (", the creator is a dedicated server (house id, no seat)" if r.host else "") + f" by {self.who(p)}")
            reply(7, self.joined(p)); self.push_roster()
        elif t == 6:   # JOIN: the one room of this port
            if not r.open: self.err(p.a, seq, "noroom", "no room open"); return
            if r.pw and (jstr(body, "password") or "") != r.pw: self.err(p.a, seq, "password", "wrong password"); return
            if not p.member:
                used = {q.slot for q in self.peers.values() if q.member}
                played = {q.plays for q in self.peers.values() if q.member}
                free = [i for i in range(min(r.max, SEATS)) if i not in used]
                s = next((i for i in free if i not in played), free[0] if free else -1)   # a seat somebody still plays under is given last: he would be thrown out of the match
                if s < 0: self.err(p.a, seq, "full", "room full"); return
                w = jnum(body, "seat")   # a player who comes back after a reconnect asks for the seat it had
                if w is not None and 0 <= w < min(r.max, SEATS) and w == int(w) and int(w) not in used | played: s = int(w)
                p.name = lobby_name(body, "player", 24); p.member = True; p.traffic = Traffic(p.seen); p.slot = s; p.plays = -1
                log(self.port, f"{self.who(p)} joined seat {s} ({self.humans()} people)")
            reply(7, self.joined(p)); self.push_roster()
        elif t == 8:
            reply(8, '{"ok":true}')
            if p.member:
                if p.slot == r.host: self.close_room("its host left")
                else: log(self.port, f"{self.who(p)} (seat {p.slot}) left"); p.member = False; p.slot = -1; self.push_roster()
        elif t == 19: reply(19, self.roster())
        elif t == 14: reply(14, '{"name":"%s","matches":0,"wins":0,"kills":0,"deaths":0,"kd":0,"xp":0,"level":1}' % esc(p.name))
        elif t == 47: r.bots = body.count('"slot"'); reply(47, '{"ok":true}')
        elif t == 22: reply(22, '{"ok":true,"applied":{}}')
        elif t == 13: reply(13, '{"ok":true,"match":0}')
        elif t == 17:   # RULES from the room's host (a server that changes mode between matches): kept for the next joiner, told to every member
            if not (r.open and p.member and p.slot == r.host): self.err(p.a, seq, "host", "only the room's host sets rules"); return
            rules = jobj(body, "rules"); meta = jobj(body, "meta")
            if not rules or not valid_obj(rules) or (meta and not valid_obj(meta)): self.err(p.a, seq, "body", "bad rules"); return
            changed = rules != r.rules
            r.rules = rules
            if meta: r.meta = meta
            f = self.frame(17, 0, '{"rules":' + rules + "}")
            for q in self.peers.values():
                if q.member and q.slot != r.host: self.send(q.a, f)
            if changed: log(self.port, "the host set new rules")
        elif t == 21: self.err(p.a, seq, "nochar", "no characters")
        else: self.err(p.a, seq, "type", "not supported")

    def readable(self):
        now = time.monotonic()
        self.bucket = min(NEW_PEERS_PER_SEC, self.bucket + (now - self.bucket_t) * NEW_PEERS_PER_SEC); self.bucket_t = now
        for _ in range(256):
            try: buf, a = self.sock.recvfrom(2200)
            except (BlockingIOError, OSError): break
            try:
                self.datagram(buf, a, now)
            except Exception as e:
                global next_error_log
                when = time.monotonic()
                if when >= next_error_log:
                    next_error_log = when + 10
                    log(self.port, "Dropped packet: " + type(e).__name__)
    def datagram(self, buf, a, now):
        n = len(buf)
        if n < 8 or n > 2100: return
        p = self.peers.get(a)
        if p is not None and p.member: p.traffic.count(now, n)   # count incoming bytes once, before filtering or fan-out
        if buf[:4] == b"RDRL":
            if p is None:
                if buf[5] != 1 or len(self.peers) >= MAX_PEERS or self.bucket < 1: return   # only HELLO makes a peer
                if sum(1 for q in self.peers if q[0] == a[0]) >= NEW_PEERS_PER_ADDR: return
                self.bucket -= 1; p = self.peers[a] = Peer(a)
            self.lobby(p, buf)
        elif buf[:4] == b"RDRR" and p is not None and p.member:
            p.seen = now
            if n == 8 + 148 and buf[8:12] == b"RDON": p.plays = buf[8 + 20]
            if not may_forward(buf, p.slot, self.room.host): return
            for q in self.peers.values():
                if q.member and q is not p: self.send(q.a, buf); self.fwd += 1
    def tick(self):
        now = time.monotonic()
        for a, p in list(self.peers.items()):
            lim = HOST_SILENT if (p.member and p.slot == self.room.host) else MEMBER_SILENT
            if now - p.seen > lim: self.drop(a, "timed out")
        if now - self.fwd_t > 300:
            if self.room.open:
                rates = []
                for p in self.peers.values():
                    if not p.member: continue
                    role = "host" if p.slot == self.room.host else "member"
                    rates.append(f"seat {p.slot} {role} {p.traffic.summary(now)}")
                    p.traffic = Traffic(now)
                log(self.port, f"{self.humans()} people, {self.fwd} packets passed on in 5 min. " + " | ".join(rates))
            self.fwd = 0; self.fwd_t = now

def main():
    global LOG_ADDR
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, action="append"); ap.add_argument("--bind", default="0.0.0.0")
    ap.add_argument("--keyfile"); ap.add_argument("--log-addr", action="store_true")
    a = ap.parse_args(); LOG_ADDR = a.log_addr
    key = ""
    if a.keyfile:
        key = open(a.keyfile).read().strip()
        if len(key) < 16: sys.exit("the key file must hold at least 16 characters")
    relays = [Relay(a.bind, p, key) for p in (a.port or [27050])]
    socks = {r.sock: r for r in relays}
    while True:
        rd, _, _ = select.select(list(socks), [], [], 0.1)
        for s in rd: socks[s].readable()
        for r in relays: r.tick()

if __name__ == "__main__":
    main()
