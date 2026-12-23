#!/usr/bin/env python3
"""bench test of tools/relay/room_relay.py on loopback (no game): python3 tools/relay/test_room_relay.py   exits 1 on any miss"""
import os, re, socket, subprocess, sys, time, tempfile, json
HERE = os.path.dirname(os.path.abspath(__file__)); KEY = "benchkey-0123456789abcdef"
_s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); _s.bind(("127.0.0.1", 0)); PORT = _s.getsockname()[1]; _s.close()   # a free port: two runs at once disturbed each other on a fixed one
kf = tempfile.NamedTemporaryFile("w", suffix=".key", delete=False); kf.write(KEY); kf.close()
proc = subprocess.Popen([sys.executable, "-u", os.path.join(HERE, "room_relay.py"), "--bind", "127.0.0.1", "--port", str(PORT), "--keyfile", kf.name], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
time.sleep(0.6)
res = []; seen_bytes = []
def check(name, ok, info=""):
    res.append(ok); print(f"  [{'PASS' if ok else 'FAIL'}] {name}" + (f"  ({info})" if info else ""))
class C:
    def __init__(self, ip="127.0.0.1"):
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); self.s.bind((ip, 0)); self.s.settimeout(0.5); self.seq = 0; self.tok = ""; self.push = []
    def raw(self, b): self.s.sendto(b, ("127.0.0.1", PORT))
    def recv(self, t=0.5):
        self.s.settimeout(t)
        try: d = self.s.recvfrom(4096)[0]; seen_bytes.append(d); return d
        except socket.timeout: return None
    def req(self, ty, body):
        self.seq += 1
        if isinstance(body, dict):
            if self.tok: body = dict(body, token=self.tok)
            body = json.dumps(body)
        self.raw(b"RDRL" + bytes((1, ty, self.seq & 255, self.seq >> 8)) + body.encode())
        t0 = time.time()
        while time.time() - t0 < 1.0:
            d = self.recv()
            if d is None: continue
            if d[:4] == b"RDRL" and (d[6] | d[7] << 8) == self.seq: return d[5], d[8:].decode()
            self.push.append(d)
        return None, ""
    def hello(self):
        t, b = self.req(1, {"client": "bench", "player": "x"}); self.tok = json.loads(b)["token"] if t == 2 else ""; return t == 2
    def drain(self, t=0.3):
        out = self.push; self.push = []
        while True:
            d = self.recv(t)
            if d is None: return out
            out.append(d)
RULES = {"score_limit": 20, "mode": "Deathmatch", "server": 1, "house": 1}
try:
    host = C(); check("R1 HELLO gets a token", host.hello())
    for value, expected in [("9" * 400, 0), ("1e400", 0), ("-1", 0), ("4294967295", 4294967295)]:
        t, b = host.req(9, '{"t":' + value + '}')
        check("R1 PING echoes a bounded timestamp", t == 10 and json.loads(b)["t"] == expected)
    check("R1 HELLO still works after malformed pings", host.hello())
    t, b = host.req(5, {"room": "Saloon", "player": "Saloon", "house": 1, "max": 8, "public": True, "meta": {"mode": "Deathmatch", "v": 12, "map": "x"}, "rules": RULES})
    check("R2 CREATE without the host key is refused (code key)", t == 127 and '"key"' in b, b[:60])
    t, b = host.req(5, {"room": "Saloon", "player": "Saloon", "house": 1, "hostkey": KEY, "max": 8, "public": True, "meta": {"mode": "Deathmatch", "v": 12, "map": "x"}, "rules": RULES})
    j = json.loads(b) if t == 7 else {}
    check("R3 keyed CREATE with house: JOINED, the creator is id 8 and host", t == 7 and j.get("slot") == 8 and j.get("host") is True and j.get("rules", {}).get("house") == 1, b[:80])
    t2, b2 = host.req(5, {"room": "Saloon", "player": "Saloon", "house": 1, "hostkey": KEY})
    check("R4 the same host's repeated CREATE gets the same room (no second room, no 'exists')", t2 == 7 and json.loads(b2)["id"] == j["id"])
    cl = []
    for i in range(8):
        c = C(f"127.0.0.{2 + i}"); c.hello(); t, b = c.req(6, {"room": "Host", "player": ["Colt", "Jesse", "Wyatt", "Doc", "Ann", "Bo", "Cy", "Di"][i], "slots": 8}); cl.append((c, t, b))
    seats = [json.loads(b)["slot"] for c, t, b in cl if t == 7]
    check("R5 eight joiners get seats 0-7, each once, none is host", sorted(seats) == list(range(8)) and all(json.loads(b)["host"] is False for c, t, b in cl), str(seats))
    c9 = C("127.0.0.20"); c9.hello(); t, b = c9.req(6, {"room": "Host", "player": "Nine"})
    check("R6 a ninth fighter is refused (full)", t == 127 and '"full"' in b, b[:50])
    for c, _, _ in cl: c.drain(0.05)
    host.drain(0.05)
    pkt = b"RDRR" + b"\x01\x02\x03\x04" + b"payload-from-seat0"
    cl[0][0].raw(pkt); time.sleep(0.2)
    got = [pkt in c.drain(0.1) for c, _, _ in cl[1:]] + [pkt in host.drain(0.1)]
    check("R7 a member's game packet reaches the 7 others and the host, byte for byte", all(got), str(got))
    check("R8 ... and not the sender, not the refused ninth", pkt not in cl[0][0].drain(0.1) and pkt not in c9.drain(0.1))
    def game(sender, magic, size, offset, seat, passes):
        data = bytearray(size); data[:4] = magic; data[offset] = seat
        if magic == b"RDG1": data[5] = 2
        frame = pkt[:8] + data
        sender.raw(frame)
        check(f"R8 {magic.decode()} size {size} seat {seat} " + ("passed" if passes else "dropped"), (frame in cl[1][0].drain(0.1)) == passes)
    member = cl[0][0]
    game(member, b"RDG1", 16, 4, 8, False)
    game(member, b"RDG1", 16, 4, 0, False)
    game(host, b"RDG1", 16, 4, 8, True)
    game(member, b"RDS3", 124, 8, 0, True)
    game(member, b"RDS3", 124, 8, 8, False)
    game(member, b"RDS3", 124, 8, 3, True)
    game(member, b"RDI1", 16, 4, 0, True)
    game(member, b"RDB1", 16, 4, 0, True)
    game(member, b"RDB1", 492, 8, 0, False)
    game(member, b"RDX1", 16, 4, 8, True)
    game(member, b"RDG1", 17, 4, 8, True)
    out = C("127.0.0.30"); out.raw(pkt); out.raw(b"RDRL\x01\x06\x01\x00{}"); time.sleep(0.2)
    check("R9 a stranger (no HELLO) is not answered and its game packet is passed to nobody", out.drain(0.2) == [] and all(pkt not in c.drain(0.05) for c, _, _ in cl[1:]))
    t, b = cl[1][0].req(17, {"rules": {"mode": "evil"}})
    check("R10 a member that is not the host cannot set rules", t == 127 and '"host"' in b, b[:50])
    host.seq += 1; host.raw(b"RDRL" + bytes((1, 17, 0, 0)) + json.dumps({"token": host.tok, "rules": dict(RULES, mode="Sundown"), "meta": {"mode": "Sundown", "v": 12, "map": "y"}}).encode()); time.sleep(0.2)
    pushed = [any(d[:4] == b"RDRL" and d[5] == 17 and b"Sundown" in d for d in c.drain(0.1)) for c, _, _ in cl]
    check("R11 the host's rules push (type 17) reaches every member", all(pushed), str(pushed))
    late = cl[7][0]; late.req(8, {}); n = C("127.0.0.40"); n.hello(); t, b = n.req(6, {"room": "Host", "player": "Late"})
    check("R12 a seat left is given again and the new joiner gets the NEW rules", t == 7 and json.loads(b)["slot"] == 7 and json.loads(b)["rules"]["mode"] == "Sundown", b[:60])
    def rejoin(wish, *gone):   # the clients in seats `gone` leave, Late leaves and joins again with "seat": wish (raw JSON); -> the seat it gets
        n.req(8, {})
        for i in gone: cl[i][0].req(8, {})
        t, b = n.req(6, '{"token":"%s","room":"Host","player":"Late"%s}' % (n.tok, "" if wish is None else ',"seat":' + wish))
        return json.loads(b)["slot"] if t == 7 else (t, b[:50])
    seat_of = [json.loads(b)["slot"] for _, _, b in cl]; who = seat_of.index
    got = rejoin("5", who(2), who(5)); check("R12b JOIN with a wished seat that is free: given (2, 5 and 7 are free)", got == 5, str(got))
    got = rejoin("3"); check("R12b a wished seat that is taken: the lowest free one", got == 2, str(got))
    for wish in ("8", "-1", "7.5", "1e400", "9" * 400, "NaN", '"7"', "null", "[7]", "true"):
        got = rejoin(wish); check(f"R12b wished seat {wish[:12]}: ignored, the lowest free one", got == 2, str(got))
    got = rejoin(None); check("R12b no wished seat: the lowest free one, as before", got == 2, str(got))
    got = rejoin("7"); check("R12b seat 7 is given again on wish", got == 7, str(got))
    def pad(c, seat): d = bytearray(148); d[:4] = b"RDON"; d[20] = seat; c.raw(pkt[:8] + bytes(d)); time.sleep(0.05)
    pad(cl[who(0)][0], 2); got = rejoin(None); check("R12c a seat another member still plays under is given last (2 and 5 are free, 2 is played)", got == 5, str(got))
    got = rejoin("2"); check("R12c ... not on wish either", got == 5, str(got))
    pad(cl[who(1)][0], 5); got = rejoin(None); check("R12c ... but a full room uses it (7 free again, then only played seats)", got == 7, str(got))
    x = C("127.0.0.44"); x.hello(); t, b = x.req(6, {"room": "Host", "player": "Last"}); check("R12c only played seats left: the lowest of them", t == 7 and json.loads(b)["slot"] == 2, b[:40]); x.req(8, {})
    pad(cl[who(0)][0], 0); pad(cl[who(1)][0], 1)
    for i in (who(2), who(5)): cl[i][0].req(6, {"room": "Host", "player": "Back", "seat": seat_of[i]})
    small = json.loads(cl[0][0].req(19, {})[1])["players"]; check("R12b everybody is back in his own seat", sorted(p["slot"] for p in small) == list(range(9)), str(small)[:90])
    t, b = n.req(3, {})
    lj = json.loads(b) if t == 4 else {}
    check("R13 LIST shows the room without a code", t == 4 and lj["rooms"][0]["name"] == "Saloon" and lj["rooms"][0]["code"] == "" and lj["rooms"][0]["players"] == 8, b[:120])
    t, b = host.req(17, {"rules": {"note": "meet at 10.1.2.3"}})
    check("R14 rules that carry an address are refused", t == 127, b[:40])
    host2 = C("127.0.0.50"); host2.hello(); t, b = host2.req(5, {"room": "Saloon", "player": "Saloon", "house": 1, "hostkey": KEY, "rules": RULES})
    t3, b3 = cl[0][0].req(19, {})
    check("R15 a keyed CREATE from a new address takes the room over (a server restart): new room, old members out", t == 7 and json.loads(b)["id"] != j["id"] and json.loads(b3)["players"] == [{"slot": 8, "name": "Saloon", "host": True}], b3[:80])
    cl[0][0].raw(pkt); time.sleep(0.2)
    check("R16 an old member's packets are no longer passed on", pkt not in host2.drain(0.2))
    allb = b"".join(seen_bytes)
    ips = set(re.findall(rb"127\.0\.0\.\d+", allb)); raw = [socket.inet_aton(f"127.0.0.{k}") for k in (2, 3, 4, 20, 30, 40, 50)]
    check("R17 no reply or pushed packet of the whole run holds any peer's address (text or 4 raw bytes)", not ips and not any(r in allb for r in raw), str(ips))
    proc.terminate(); logtxt = proc.stdout.read()
    check("R18 the relay's log holds no address and not the key", not re.search(r"\d+\.\d+\.\d+\.\d+", logtxt) and KEY not in logtxt, logtxt[-200:].replace("\n", " | ") if re.search(r"\d+\.\d+\.\d+\.\d+", logtxt) else "")
finally:
    proc.kill(); os.unlink(kf.name)
print(f"{sum(res)} PASS, {len(res) - sum(res)} FAIL"); sys.exit(0 if all(res) else 1)
