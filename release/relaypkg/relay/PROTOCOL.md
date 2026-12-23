# RDR-Online Relay Wire Protocol

Transport: UDP, default port **27050**. All integers are little-endian. Two packet families share the port,
distinguished by the first 4 bytes (magic).

| Magic  | Purpose                              | Since |
|--------|--------------------------------------|-------|
| `RDRR` | Game traffic relay (legacy, frozen)  | v0    |
| `RDRL` | Lobby / control (JSON body)          | proto 1 |

Anything else is silently dropped. Max datagram size is server-configurable (default 2048 bytes); larger
packets are dropped. Keep game packets under ~1200 bytes to avoid IP fragmentation on the internet.

## 1. RDRR — relay (frozen, byte-for-byte compatible)

```
offset size field
0      4    magic  "RDRR"
4      4    room   u32
8      n    payload (n >= 1, opaque to the server)
```

* The server forwards the **entire datagram unchanged** (header included) to every other peer in `room`.
* **Server >= 1.5.0: game traffic is only relayed for addresses that completed `HELLO` -> `WELCOME`** (section 2).
  That round trip proves the sender really receives at its source address; without it one spoofed packet could aim
  a room's whole traffic at a victim. So: always HELLO first, from the same socket you play on.
* **Named rooms (id top bit set) are members-only**: RDRR is forwarded only from/to addresses that are in the room
  through RDRL `CREATE`/`JOIN`. Knowing a room id is not enough to inject or listen.
* If you send RDRR for a room you are not in (relay restarted, you timed out), the relay answers at most once per 2 s
  with a pushed `ERROR {"code":"token"}` (seq 0): do HELLO + JOIN again. 0.8 clients already do this.
* Legacy unnamed rooms (small ids, no RDRL join) still exist for HELLO'd addresses: a peer is "in" once it sends an
  RDRR packet for it. Server setting `legacy_rooms`: `hello` (default) | `open` (old behaviour, LAN only) | `off`.
* Any peer is dropped after `peer_timeout` seconds (default 20) of silence. Game packets and lobby `PING`s both
  count (server >= 1.5.1), so keep the 5 s PING running on its own thread during level loads.
* Legacy (unnamed) rooms cap at `default_max_players` (default 4) and only use slots 0-3. Extra peers are ignored.
* Rooms that are **locked** (created via RDRL with a password, or listed in the server's
  `room_passwords`) only accept RDRR from peers that joined through RDRL `JOIN`/`CREATE`.
* Per-IP rate limits apply (default 400 packets/s and 600 KB/s); excess packets are dropped silently.

A legacy client that never speaks RDRL only works against a relay set to `legacy_rooms: open`.

## 2. RDRL — lobby / control

```
offset size field
0      4    magic "RDRL"
4      1    ver   protocol version (currently 1)
5      1    type  message type (table below)
6      2    seq   u16, chosen by the client, echoed in the reply
8      n    body  UTF-8 JSON object (may be empty = {})
```

Every request gets exactly one reply with the same `seq`. UDP is lossy: retry after ~500 ms, up to 3 times.

| type | name    | dir | body |
|------|---------|-----|------|
| 1    | HELLO   | C→S | `{"client":"rdr-online/0.3","player":"John"}` (all optional) |
| 2    | WELCOME | S→C | `{"token":"a1b2c3d4","proto":1,"server":"1.0.0","ok":true}`; server >= 1.9.0 adds `"minor":2,"slots":8` (largest room this relay allows) |
| 3    | LIST    | C→S | `{"token":...}` |
| 4    | ROOMS   | S→C | `{"motd":"...","rooms":[{"id":2864434397,"hex":"aabbccdd","name":"Showdown","locked":true,"players":2,"max":4}]}` |
| 5    | CREATE  | C→S | `{"token":...,"room":"Showdown","password":"opt","player":"John","max":4}`; 8-slot clients add `"slots":8` (section 1.1) |
| 6    | JOIN    | C→S | `{"token":...,"room":"Showdown"}` or `{"token":...,"id":2864434397}` plus `"password"`, `"player"`, and `"slots":8` from 8-slot clients |
| 7    | JOINED  | S→C | `{"id":2864434397,"room":"Showdown","host":true,"motd":"...","players":[{"name":"John","host":true}]}` |
| 8    | LEAVE   | C↔S | request `{"token":...}`, reply `{"ok":true}` |
| 9    | PING    | C→S | `{"t":<client ms>, "rtt":<optional last measured RTT ms>}` (no token needed; `rtt`, if sent from a joined address, is shown in the panel ping column) |
| 10   | PONG    | S→C | `{"t":<echoed>,"now":<server ms>}` → RTT = now_client − t |
| 11   | CHAT    | C→S | `{"token":...,"text":"howdy"}` — must be in a room; reply type 11 `{"ok":true}` (or ERROR `muted|slow|chat|noroom`) |
| 12   | CHATMSG | S→C | **Pushed, seq = 0** (not a reply): `{"from":"John","text":"howdy","sys":false,"t":<server ms>}` |
| 13   | REPORT  | C→S (host) | match result: `{"token":...,"mode":"deathmatch","map":"Coffin Cut","duration":300,"players":[{"name":"Ann","kills":7,"deaths":2,"xp":250,"win":true}]}` → reply 13 `{"ok":true,"match":42}`. Max 8 players, 1 report / 20 s / room. Host-reported, unauthenticated. |
| 14   | PROFILE | C→S | `{"token":...,"name":"Ann"}` → reply 14 `{"name","matches","wins","kills","deaths","kd","xp","level"}` |
| 15   | BOARD   | C→S | `{"token":...,"by":"kills|xp|wins|kd|matches","n":10}` → reply 15 `{"by":...,"rows":[{"rank","name","matches","wins","kills","deaths","kd","xp","level"}]}` |
| 16   | RULES   | C→S (host) | `{"token":...,"preset":"Hardcore","rules":{"score_limit":5}}` (preset optional, from server `rule_presets`; `rules` override it) → reply 16 `{"ok":true,"rules":{...}}` |
| 17   | RULESMSG| S→C | **Pushed, seq = 0** to every peer in the room whenever the host changes rules: `{"rules":{...},"preset":"Hardcore"}`. Current rules are also in `JOINED.rules`. |
| 18   | DIRECTORY | C→S | `{"token":...}` → reply type 4 ROOMS with `"directory":true`; rooms from this relay plus its configured `peers` (each has `relay` and, for remote rooms, `via` = `host:port` of the owning relay). **Join a remote room by sending JOIN to `via`**, not to this relay. Added in server 1.3.0, additive (proto stays 1). |
| 19   | ROSTER  | S→C / C→S | **Pushed, seq = 0** to everyone in a named room whenever someone joins, leaves, logs in or the host changes: `{"players":[{"slot":0,"name":"Colt","host":true,"pid":12}]}` (`pid` only for logged-in characters). A client may also ask: `{"token":...}` -> reply 19. Server >= 1.5.0. |
| 20-34 | characters / world | | see section 3 |
| 45-48 | server browser | | ROOMINFO, HEARTBEAT, BOTS, RELAYS: see section 4 (server >= 1.8.0) |
| 127  | ERROR   | S→C | `{"code":"token|version|password|noroom|exists|full|name|type|muted|slow|chat|host|rules|report","msg":"..."}` |

### Flow

1. `HELLO` → `WELCOME`. Store `token`; it is bound to your source ip:port. Include it in every later
   request except `PING`. (The token handshake prevents the server from being used as a UDP amplifier
   with spoofed source addresses, so WELCOME is deliberately small and carries no MOTD.)
2. `LIST` to browse, or `CREATE` / `JOIN` a room by name (case-insensitive) or id.
3. On `JOINED`, use `id` as the RDRR room id **from the same socket** (same source port) and start relaying.
   `host:true` means you are the room host (first in; passed to the next peer if the host leaves or times out).
4. Keep sending RDRR traffic or keepalives. Send `LEAVE` when quitting (optional; timeout also cleans up).

**Slots (server >= 1.5.0).** `JOINED` carries `"slot"`: your player number 0-3 (0-7 in 8-slot rooms, section 1.1), the lowest free one in the room, and
every entry of `players` carries its `slot`. USE IT as the game slot (pad port). Do not derive the slot from the
number of players: after someone leaves and another joins, a count gives two clients the same slot. The host is slot 0
at creation; if the host leaves, the lowest remaining slot becomes host and a ROSTER push says so (slots never change).
A logged-in character (section 3) that re-joins from a new port takes its old slot back.

`JOINED` is kept under 500 bytes (0.8 clients read lobby packets into a 512-byte buffer; make yours 2048):
the MOTD in it is cut to 60 chars and dropped if needed. `LIST` replies stay under ~1200 bytes: the reply has
`"total"` and, when not everything fit, `"next": n` - ask again with `{"token":...,"from": n}`.

Other 1.5.0 rules: a named room that stays empty for 2 minutes is removed (its name and code are free again);
4 named rooms per address; 10 wrong passwords / unknown invite codes per minute from one address = a 5 minute ban;
names are stripped of quotes, backslashes and control characters; "Server"/"Admin" are not allowed as player names.
`REPORT` only counts players that were really in the room, and `xp` is capped at `kills*50 + 100 for a win`.

Named-room ids always have the top bit set (`id & 0x80000000`), so they never collide with small legacy ids.

### Server browser, invite codes, rules (server >= 1.2.0)

* `CREATE` accepts `"public":true|false` (default true), `"meta":{"mode":"duel","map":"..."}` (strings, shown in the browser)
  and `"rules":{...}`. The server adds `meta.region`.
* `JOINED` now also returns `code` (6-char invite code, e.g. `K7QX2M`), `public`, `meta`, `rules`.
* `LIST` returns only **public named** rooms, each with `code`, `meta`, `host`; optional filter `{"mode":"duel"}`.
  Private rooms are hidden and joinable only by `JOIN {"code":"K7QX2M"}` (case-insensitive; a valid code bypasses the room password).
* Per-IP connection cap `max_per_ip` (default 16) applies to new peers.

### Chat (proto 1, server >= 1.1.0)

* The sender receives its own message back as a CHATMSG too (render only from CHATMSG so everyone sees the same order/filtering).
* CHATMSG has `seq` 0 and may arrive at any time; **clients must not treat seq-0 packets as replies** to a pending request.
  After `JOINED` the server pushes the MOTD as `{"from":"Server","sys":true}` (when chat is enabled and a MOTD is set).
  Admin broadcasts also arrive as `sys:true` lines.
* Server rules (all configurable): max length `chat_max_len` (200), token bucket `chat_burst` 5 / `chat_per_sec` 1,
  optional profanity filter (`chat_filter`, words become `****`), mute list, per-room chat log (`chat_log`), master switch `chat_enabled`.
  Non-printable characters are stripped. Text is sanitised server-side; still escape on display.
* Chat travels over the lobby channel (not RDRR), so a client must have JOINed/CREATEd via RDRL to chat.
  Send CHAT from the same socket you joined with.

### Spectators (server >= 1.7.0, proto stays 1)
`JOIN` (not `CREATE`) may carry `"spectator": true`. A spectator receives all room traffic (RDRR forwards, ROSTER, chat, FX) but its own RDRR game packets are NOT forwarded (dropped). It takes no player seat (`max` counts players only), is never host, and gets a slot >= 100. Roster entries for spectators carry `"spec": true`; room listings count players only. Server cap: config `max_spectators` (default 8, error `full` "spectator seats full"). Chat is allowed.

### Versioning

* `ver` is the RDRL protocol version. A server answers a `HELLO` of any version with `WELCOME`
  (`ok:false` if it is unsupported) so clients can show "server too old/new". Other types with a wrong
  version get `ERROR {"code":"version"}`.
* New fields may be added to JSON bodies at any time; clients must ignore unknown fields.
* New message types get new numbers; removing or changing a field's meaning bumps `ver`.
* RDRR is frozen and will never change. Any future binary game framing goes inside the RDRR payload.

## 1.1 Rooms of up to 8 players (server >= 1.9.0, proto stays 1, minor 2)

The engine limit is 8 player slots (0-7). Backward compatible with every 4-slot game build:

* **Client capability.** CREATE and JOIN may carry `"slots": N` = how many player slots the game build understands
  (4-8). Absent or junk = **4** (all pre-1.9 builds). WELCOME's `"slots"` = the relay's per-room cap
  (`max_players`, default 8 on 1.9.0, 2-8).
* **Room size is advertised by the host.** CREATE `"max"` is clamped to `2 .. min(max_players, host "slots")`;
  no `"max"` = `default_max_players` (default 4). So an old host always makes a 4-room, and an 8-slot host gets 8
  only if it asks for it. `JOINED` carries `"max"` (the room size); LIST/ROOMS/ROOMINFO rows already carry `"max"`.
* **Seats.** A joiner gets the lowest free slot below `min(room max, its "slots")`. An old (4-slot) client in an
  8-room therefore only ever gets slots 0-3; if seats are free but only slots 4-7, JOIN fails with
  `ERROR {"code":"full","need":8,"msg":"room full for this game version: update to join 8-player rooms"}`.
  A returning player (pid / same name, see above) gets its old slot back only if its build can use it.
* **Rosters.** ROSTER pushes / replies and `JOINED.players` to a 4-slot client list only slots 0-3 plus the client
  itself (old builds ignore slots > 3 and read lobby packets into 512 bytes). 8-slot clients see every slot.
  `JOINED` stays under 500 bytes for 4-slot clients (drops motd, then meta, then rules); 8-slot clients must use a
  >= 2048-byte receive buffer.
* Everything keyed by slot already takes 0-7: POWERS/FX `slot`, EVENT `who`/`target`, PERM, REPORT (8 players).
  BOTS rows may use any free slot 0-99 (current builds use 10+).

## 3. Characters and world state (server >= 1.5.0, types 20-34, proto stays 1)

Same RDRL framing, same token. Everything here is optional: a client that never sends these keeps working.
Errors come back as type 127 with `code` one of `auth|key|banned|nochar|noitem|qty|level|money|full|save|noquest|done|
noworld|world|owner|set|host|noroom|slow`.

**Identity (no accounts).** On first run the client makes a random secret, 32+ characters (e.g. 32 hex chars from the
OS random source), stores it next to the exe (`rdr-online.key`, never in the ini, never shown, never in logs or
screenshots) and sends it in `AUTH`. Whoever holds the key is that character; the server stores only a hash. Copying
the key file to another PC moves the character. Losing it loses the character (an admin can re-link by hand).
Honest limit: the key crosses the network in clear UDP; that is fine for a hobby server, not for anything valuable.

**Who may change what.**
* A client can never set its own xp, money or inventory.
* XP and money come only from `EVENT`s sent by the **host of the room**, and the server prices them from its own table
  (below), with caps: 3000 xp and $600 per character per hour, and the 6th+ PvP kill of the same victim within 10
  minutes pays nothing. Events about slots with no logged-in character are ignored.
* Spending (`BUY`) is checked on the server. `USE` can only lower your own stock.
* `SAVE` is yours to write, 600 bytes: where you were, what you had picked. Nothing of value may depend on it.
* A world (key/value store) is written only by the character that created it, while hosting a room.

| type | name | dir | body -> reply |
|------|------|-----|---------------|
| 20 | AUTH | C→S | `{"token":...,"key":"<secret>","name":"Colt"}` -> 20 `{"ok":true,"new":false,"char":{"pid":12,"name":"Colt","xp":250,"level":2,"next":300,"kills":9,"deaths":4,"money":45,"playtime":0,"inv":{"health_tonic":2},"save":{...}}}`. Send it after HELLO, **before JOIN** (so the roster carries your pid and a re-join gets your slot back). |
| 21 | CHAR | C→S | `{"token":...}` -> your full character (as in AUTH). `{"token":...,"pid":12}` or `{"name":"Colt"}` -> the public card only (`pid,name,xp,level,next,kills,deaths`). |
| 22 | EVENT | C→S (host) | `{"token":...,"events":[{"t":"pvp_kill","who":1,"target":0},{"t":"npc_kill","who":0,"tag":"outlaw"}]}` (`who`/`target` = slots; up to 32 per packet, about 2 packets/s) -> 22 `{"ok":true,"applied":{"1":{"dxp":50,"dmoney":5,"done":[]}}}` |
| 23 | GRANT | S→C | **Pushed, seq 0** to the player who earned it: `{"dxp":50,"dmoney":5,"done":["first_blood"],"xp":300,"money":50,"level":3}`. Show "+50 XP"; level up when `level` rises. |
| 24 | SHOP | C→S | `{"token":...}` -> `{"items":[{"id":"health_tonic","name":"Health tonic","price":25,"level":1,"locked":false}]}` |
| 25 | BUY | C→S | `{"token":...,"item":"health_tonic","qty":1}` -> `{"ok":true,"money":20,"inv":{...}}` |
| 26 | SAVE | C→S | `{"token":...,"save":{"map":"brimstone","pos":[x,y,z],"skin":"srd"}}` -> `{"ok":true}` |
| 27 | WGET | C→S | `{"token":...,"world":"dry gulch","since":0}` -> `{"world":...,"owner":12,"ver":7,"kv":{"bank.robbed":true,"gone.key":null},"more":false}`. Only keys changed after `since`; `null` = deleted; if `more`, ask again with `since` = the returned `ver`. |
| 28 | WSET | C→S (host, owner) | `{"token":...,"world":"dry gulch","set":{"sheriff":{"alive":false}},"del":["old.key"]}` (16 keys per call; key <= 48 chars, value <= 512 bytes of JSON; 256 keys per world) -> `{"ok":true,"ver":8}` |
| 29 | WDELTA | S→C | **Pushed, seq 0** to the other players in the host's room after each WSET: `{"world":...,"ver":8,"set":{...},"del":[...]}` |
| 30 | QUESTS | C→S | `{"token":...}` -> `{"quests":[{"id":"varmints","title":"Varmint Control","text":"...","goal":{"type":"npc_kill","count":10},"xp":150,"money":40,"level":1,"locked":false,"active":true,"progress":3,"times":0}]}` |
| 31 | QACCEPT | C→S | `{"token":...,"quest":"varmints"}` -> `{"ok":true}`. Progress counts from the host's EVENTs of the goal's type (and `tag`, if the goal has one); completion pays through GRANT with `done`. |
| 32 | USE | C→S | `{"token":...,"item":"health_tonic","qty":1}` -> `{"ok":true,"inv":{...}}` |
| 33 | WOPEN | C→S | `{"token":...,"world":"Dry Gulch"}` -> `{"world":"dry gulch","owner":12,"ver":7,"mine":true}`. Creates the world if the name is free (3 per character). Sent by a room's host it also binds the room to that world (`JOINED.world` for later joiners). |
| 34 | CBOARD | C→S | `{"token":...,"by":"xp|kills|money","n":10}` -> `{"rows":[{"rank":1,"pid":12,"name":"Colt","xp":900,"level":4,"kills":20,"deaths":7}]}` (max 12) |

**Event price list (server side, `world.py REWARDS`):** `pvp_kill` 50 xp / $5 (also counts kills/deaths),
`npc_kill` 10 / $2, `boss_kill` 150 / $40, `match_win` 100 / $25, `match_played` 20 / $0, `revive` 15 / $0.
Level n starts at `100*n*(n-1)/2` xp (100, 300, 600, 1000 ...), max 60.

**Minimal client integration, in order:** (1) make/load the key, `AUTH` after `HELLO`; show level + money in the lobby.
(2) Use `JOINED.slot`. (3) Host: on each confirmed kill send one `EVENT` (resend with the same content is NOT
deduplicated: send once, after the kill is final; a lost packet loses 50 xp, which is acceptable). (4) On `GRANT`
show the toast. (5) Shop/quests screens in the ONLINE menu. (6) Co-op: host stores level progress with WSET, joiners
read it with WGET at level start and follow WDELTA.

**REST (read-only, on the panel port, LAN only):** `GET /api/world/board?by=xp&n=20`, `/api/world/char?name=Colt`
or `?pid=12` (public card), `/api/world/worlds`, `/api/world/state?world=dry%20gulch`. Admin (panel POST or
`relayctl`-style JSON on the admin port): `w_grant {pid,xp,money}`, `w_ban {pid[,unban]}`.

## Admin / mod powers (relay 1.6.0, types 40-44)

Who is an admin: the room **host**, any player the host grants (`PERM`), and any logged-in character whose `pid` is in
the server config `"admins"` list. Admins appear in `ROSTER`/`JOINED.players` with `"adm":true` (the host has `host:true`).
The relay checks permission, shape and rate (3/s, burst 10) and then pushes the effect to **everyone in the room**
(including the sender) as `FX`. It does not know game semantics: each client applies the FX to its own game so all
worlds stay in sync. Disabled server-wide with `"powers_enabled": false`.

| type | name | dir | body -> reply |
|------|------|-----|---------------|
| 40 | POWER | C→S | `{"token":...,"cmd":"spawn","args":{...}}` -> 40 `{"ok":true,"n":12}`, or error `perm` (not admin) / `power` (bad command, msg says why) / `slow` |
| 41 | FX | S→C | **Pushed, seq 0** to every player in the room: `{"n":12,"by":0,"cmd":"spawn","args":{...}}`. `by` = slot of the sender, or `"server"` (panel/relayctl). `n` increases per room: ignore `n` you already applied. Apply it locally, show a chat/toast line. |
| 42 | PERM | C→S (host) | `{"token":...,"slot":1,"admin":true}` -> `{"ok":true}`; the roster is re-pushed with `adm` |
| 43 | FXSTATE | S→C | **Pushed, seq 0** to a late joiner: `{"state":{"slowmo":0.5,"weather":"rain","infinite_ammo":true}}` = the sticky `set` values; apply them all |
| 44 | POWERS | C→S | `{"token":...}` -> `{"admin":true,"cmds":[...],"kinds":["horse","weapon","item","npc","bot"],"bools":[...],"weather":[...],"max_spawn":10,"state":{...}}`. Use it to build the admin menu and to hide it for non-admins. |

**Commands** (`cmd` + `args`; unknown keys are dropped, values are clamped by the relay, `slot` = player slot 0-7 or `"all"`):

| cmd | args | meaning |
|-----|------|---------|
| `spawn` | `{"kind":"horse\|weapon\|item\|npc\|bot","id":"mustang","count":1-10,"at":"me\|front\|[x,y,z]","for":slot,"hostile":bool}` | every client creates the same thing; `"me"`/`"front"` = at the position of slot `for` (default `by`) so clients resolve the same spot. First spawnable: **horse**. |
| `set` | `{"key":K,"value":V}`; bool keys `infinite_ammo, god, no_reload, one_hit, infinite_dynamite, no_wanted, freeze_npcs`; `slowmo` 0.1-1.0 (1 = normal); `time` 0-24 (hour); `gravity` 0.1-3; `weather` clear\|cloudy\|rain\|storm\|fog\|snow | sticky: replayed to late joiners with FXSTATE. Clients that cannot do `weather`/`time` ignore it. |
| `give` | `{"slot":n\|"all","item":"revolver","count":1-999}` | weapon/item into inventory |
| `swap` | `{"slot":n\|"all","skin":"srd"}` | character swap |
| `heal` / `revive` | `{"slot":n\|"all"}` | |
| `teleport` | `{"slot":n\|"all","to_slot":m}` or `{"slot":n,"to":[x,y,z]}` | |
| `kill_npcs` / `despawn` | `{}` / `{"kind":"horse\|all"}` | clean up what admins spawned |
| `cheat` | `{"name":"snake_case","on":true}` | a Modding Studio cheat by its id |

Server side: panel/`relayctl fx <roomhex> <cmd> '<json>'` and `relayctl grant <roomhex> <slot> [off]` push the same FX
(`by:"server"`). Every power is written to the audit log. Because FX carry intent, not results, a client that joins late
only gets sticky `set` state; spawned entities are not replayed (spawn again if needed).

**Persistent spawns:** add `"persist":true` to a `spawn` in a room bound to a world (host did `WOPEN`) and sent by that
world's owner: the relay also stores it as world key `ent.<n>` (`{"kind","id","count","at"}`) and the POWER reply carries
`"saved":"ent.<n>"`. Late joiners / next sessions read them with `WGET` and respawn. `despawn {"kind":"horse|all"}` deletes
the matching `ent.*` keys (tombstones show up in WGET as null).

**Roadmap (not built):** persistent MMO-style world: one always-on shared world server on top of the character/world
store above (zones, NPC schedules, shared economy); the relay stays the transport.

## Public server-browser REST (panel port)
`GET /api/rooms` (no token, read-only) -> `{"rooms":[{name,players,max,locked,host,code,meta}],"motd":"..."}`. Public named rooms only; never contains addresses or peer lists. On a VPS the panel is localhost-only, so expose it via a reverse proxy only if you want a web browser page.

## 4. Server browser (server >= 1.8.0, proto 1 minor 1, additive)

`WELCOME` now carries `"minor":1`. Use the new types only when `minor >= 1`; older relays answer them with
`ERROR {"code":"type"}`. Nothing else changed, so old clients keep working. Same RDRL framing and token as everything else.
**Never reply to a packet of a server-to-client type** (WELCOME, ROOMS, JOINED, PONG, CHATMSG, RULESMSG, GRANT, WDELTA,
FX, FXSTATE, ERROR). Relays >= 1.8.0 silently drop those, so two programs can never ping-pong errors.

### 4.1 Browser rows: LIST (3) and DIRECTORY (18) -> ROOMS (4)

Request (all fields optional except token):
```
{"token":"a1b2c3d4","offset":0,"limit":20,"slim":true,"mode":"deathmatch","map":"Bounty Town","region":"home",
 "hide_full":true,"hide_locked":false}
```
Reply type 4 (DIRECTORY adds `"directory":true`):
```
{"motd":"Welcome","rooms":[ROW,...],"total":17,"offset":0,"next":5}
```
`total` = rows after filtering, `next` = offset of the next page (absent on the last page). Every reply stays under
~1200 bytes, so a page holds as many rows as fit (about 4 full or 6 slim rows), never more than `limit` (1-100).
The old `"from"` still works as an alias of `"offset"`.

ROW (every field the browser table needs; new clients send `"slim":true`, which drops `meta`, `hex`, `public`):
```
{"id":2864434397,"name":"Showdown","locked":true,"players":2,"max":4,"bots":1,"host":"Colt","code":"K7QX2M",
 "map":"Bounty Town","mode":"deathmatch","region":"home","version":"1.8.0","relay":"Home Relay",
 "via":"203.0.113.7:27050"}
```
* `players` counts humans only (no spectators, no bots). `bots` = host-declared bots (BOTS below).
* `via` is only on DIRECTORY rows from **another** relay: `host:port` of the relay that owns the room.
  To join, send `HELLO` + `JOIN {"id":...}` to `via`, never to the relay you browsed. Rows without `via` live on the
  relay you asked. Private rooms are never listed anywhere; only their invite code finds them.
* Paging loop: start with `offset=0`, send `LIST {"offset":offset,"slim":true}` and append `rooms`. Stop when `next` is
  absent, otherwise set `offset=next` and repeat.

### 4.2 ROOMINFO (45): one room in full

Request: `{"token":...,"id":2864434397}` or `{"token":...,"room":"Showdown"}` or `{"token":...,"code":"K7QX2M"}`.
Send it to the relay that owns the room (`via` if the row had one). Reply type 45:
```
{"id":2864434397,"hex":"aabbccdd","name":"Showdown","map":"Bounty Town","mode":"deathmatch",
 "rules":{"kills":10,"time":300,"friendly_fire":true,"bots":1,"health":50},
 "players":[{"name":"Colt","level":4,"slot":0,"is_bot":false,"host":true},
            {"name":"Ann","level":1,"slot":1,"is_bot":false},
            {"name":"Easy Bot","level":3,"slot":10,"is_bot":true,"skill":"easy"}],
 "humans":2,"specs":0,"max":4,"locked":true,"public":true,"region":"home","relay_name":"Home Relay",
 "motd":"Welcome to RDR-Online","uptime":431,"relay_uptime":86400,"version":"1.8.0","proto":1,"minor":1,
 "code":"K7QX2M","world":"dry gulch"}
```
* `rules.kills` and `rules.time` (seconds) come from the room's `score_limit` and `time_limit`; `null` = not set. Other
  simple rule keys are copied as they are. `uptime` = seconds since the room was created.
* `level` is the character level of a logged-in player (AUTH), 1 otherwise. Humans come first, then bots.
* If the reply would not fit in one datagram, the extra rule keys are dropped first, then the MOTD is shortened, then
  bots are cut (`"cut":true`). Real players are always listed.
* A private room is only described to a request that carries its invite `code`. By id or name the answer is
  `ERROR noroom`. Wrong codes count toward the 10-per-minute guessing ban.

### 4.3 BOTS (47): the host declares its bots (for the browser)

The relay does not run bots; the host does. So the browser can show them, the host sends its current bot list whenever
it changes (an empty list clears it):
```
{"token":...,"bots":[{"name":"Easy Bot","slot":10,"level":3,"skill":"easy"}]}   ->  47 {"ok":true,"bots":1}
```
Max 8. `slot` must not be a player's slot (bad entries are dropped silently); `level` 1-60; `skill` up to 8 chars.
A non-host gets `ERROR host`. The count shows as `bots` in rows and `rules.bots` in ROOMINFO. If a host never sends
BOTS, a numeric `rules.bots` set with RULES is used as the count.

### 4.4 PING (9) -> PONG (10): RTT + load hint
```
{"t":123456}   ->   {"t":123456,"now":1764330000000,"load":12,"pl":3}
```
No token needed, and nothing is computed per PING (the load figure is cached for 1 s). `load` is 0-100: the higher of
rooms in use and players against capacity. `pl` = players on that relay. Show RTT + a load bar per relay.

### 4.5 RELAYS (48): the server list
```
{"token":...,"offset":0}  ->  48 {"relays":[
  {"name":"Home Relay","region":"home","via":"","self":true,"rooms":3,"players":5,"load":8,"version":"1.8.0"},
  {"name":"Community One","region":"eu","via":"203.0.113.7:27050","rooms":1,"players":2,"load":3,"version":"1.8.0"}],
 "total":2,"offset":0}
```
`via:""` = the relay you asked. The other entries are static `peers` and relays that registered with this master
(listed only after the master has reached them itself). PING each `via` directly for its RTT; join rooms on `via`.
Paged like LIST.

### 4.6 HEARTBEAT (46): relay -> master (not for game clients)
A relay with config `master:"host:port"` sends HELLO and then, every `heartbeat_every` (30) s:
```
{"token":...,"name":"Community One","region":"eu","port":27050,"rooms":1,"players":2,"load":3,"version":"1.8.0",
 "ts":1764330000,"sig":"<hex, only if the master has a master_key>"}
-> 46 {"ok":true,"ttl":90,"every":30,"listed":true}
```
`sig` = HMAC-SHA256(master_key, `token|name|region|port|rooms|version|ts`) as hex; `ts` must be within 120 s.
`"bye":true` removes the entry at once (sent on clean exit). Errors: `master` (not a master), `token`, `heartbeat`
(bad fields), `slow` (more than one per 5 s), `sig`, `full` (3 relays per IP, 256 in total).

### 4.7 LAN discovery (its own UDP port, default 27051, off unless `lan_discovery: true`)
This is not RDRL. The client broadcasts to `255.255.255.255:27051` (and/or the subnet broadcast address):
```
"RDRLANQ1" + 8..16 random nonce bytes            (16-24 bytes in total)
```
Every relay on the LAN with discovery on answers the sender directly (unicast):
```
"RDRLANR1" + {"nonce":"<hex of your nonce>","name":"Home Relay","region":"home","port":27050,"rooms":3,"players":5,
              "load":8,"max_rooms":64,"version":"1.8.0","proto":1,"minor":1,"motd":"Welcome"}
```
The relay's address is the reply's source IP with `port`; HELLO + LIST it as usual. Only private, loopback and
link-local senders are answered, at most 5 times per second per address. Collect replies for ~600 ms and ignore
wrong nonces.
