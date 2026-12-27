# RDR Online room protocol

The built-in relay (`src/src/net/hostlocal.cpp`) and the server relay
(`tools/relay/room_relay.py`) each run one room per IPv4 UDP port. Both default
to 27050. The built-in relay tries 27060 through 27069 if needed. Its LAN
discovery socket on 27051 answers `RDRLANQ1` plus eight nonce bytes with
`RDRLANR1` and JSON containing the hex nonce, port and room name.

A join code identifies the endpoint. For a server room it contains only the
relay's IPv4 address and port. For a room on a player's PC it can include
both LAN and public addresses. The older [full relay](PROTOCOL-full-relay.md)
uses additional messages and different limits.

## Lobby

Each datagram starts with `RDRL`, version 1 (one byte), type (one byte) and
sequence (two bytes, little-endian), followed by a UTF-8 JSON object. Replies
echo the sequence. Pushes use zero. Only HELLO creates a peer. Use the same
source IP and port for the whole session and include the WELCOME token in
every request except HELLO and PING. Tokens and passwords travel in clear text.

| Request | Who sends | Reply or effect |
|---|---|---|
| 1 HELLO | Any client | 2 WELCOME with token and server name `local` |
| 3 LIST or 18 DIRECTORY | Peer | 4 ROOMS. The server lists only public rooms and omits the code value. The built-in relay lists its open room with its code. |
| 5 CREATE | Prospective host | 7 JOINED. Sets room name, player, password, max, public flag, rules, meta and optional `house`. A configured server requires `hostkey` and allows keyed takeover. |
| 6 JOIN | Peer | 7 JOINED for the port's room if the password matches and a seat is free. Optional `seat` (a number, sent only by a client that comes back after a reconnect) is the seat it had: given when free and below the room's max, else, and without the field, the lowest free seat. A seat another member's pad packets still name is given last. Both JOINED replies include room ID, slot, host flag, roster, rules and meta. |
| 8 LEAVE | Peer | 8 acknowledgement. A host leaving or timing out closes the room. |
| 9 PING | Peer | 10 PONG echoes `t` and includes `now` in milliseconds. Clients ping every 5 s. |
| 17 RULES | Server room host | Server stores rules and optional meta, then pushes 17 to other members without an acknowledgement. The built-in host calls LocalRelaySetRules directly for the same push. |
| 19 ROSTER | Peer or relay | 19 lists players, slots and host flags. Relays also push it on membership changes. |
| 47 BOTS | Normally the host | Both accept a peer's bot list for the browser count and acknowledge with 47. |
| 13, 14, 22 | Peer | Same-type compatibility replies for reports, profiles and events. No persistent progress. |
| 20, 21 or unsupported types | Peer | 127 ERROR with code and message. Failed requests also use 127. |

Rooms have 2–8 fighter seats numbered from 0. A playing host uses 0. A
dedicated host uses ID 8 outside the seats. Names use printable ASCII, up to
24 characters for players and 40 for rooms. Both relays accept datagrams of
8–2100 bytes. Keep replies within the game's 2048-byte receive buffer.

The built-in relay allows 24 peers. The server allows 64 per port, at most
20 per source IP, with a shared allowance of 10 new peers/s per port and a
burst of 10. It checks each supplied rules or meta object for valid JSON,
a 1500-character limit and IPv4-like text. Silent peers expire after 20 s,
except the server relay's host gets 60 s. The server reports incoming rates
for current members every five minutes. It enforces no per-member rate cap.

## Game traffic

`RDRR` is followed by the four-byte little-endian room ID and one packed
payload. Only members can send or receive. The relay forwards the whole
datagram unchanged to other members. The receiving game checks the relay
endpoint and room ID. The relay itself allows mismatched IDs, unknown magic
and unknown sizes. For the exact layouts below, it drops host-only packets
from other members and any member packet claiming the host's sender ID.
It allows other seat differences because v49–v55 clients can retain an old
seat after a relay restart. The host may report hits for its bots.

Wire version 12 uses little-endian fields. Size excludes the eight-byte
envelope. Sender is a zero-based byte offset from the payload magic. Rates
describe v55 sends, including repeats. Run `python3 tools/check_protocol_table.py`
to compare the layouts with net.cpp and the host-only rules with both relays.

| Packet | Magic | Bytes | Sender | Who sends | Typical rate |
|---|---|---:|---:|---|---|
| Packet | RDON | 148 | 20 | All | Once per polled game frame, last four pad samples |
| StatePacket | RDS3 | 124 | 8 | All | Each local look update, also up to 10/s while dead |
| ChatPacket | RDC1 | 124 | 4 | All | Once per chat message |
| KillPacket | RDK1 | 12 | 6 | Host | On death, last four repeated about every 250 ms for 2.5 s |
| PickPacket | RDP1 | 110 | 6 | Host and players | Host sends spawns and takes, players request takes, 1–3 copies per send |
| PokerPacket | RDO1 | 66 | 12 | Host | Three on change, otherwise about 1/s |
| BotPacket | RDB1 | 492 | 8 | Host | Up to 20/s with bots |
| HitPacket | RDI1 | 16 | 4 | Players and host for bots | Twice per reported hit |
| MenuPacket | RDM1 | 12 | 4 | All | About every 700 ms |
| BusyPacket | RDB1 | 16 | 4 | All | About 1/s while stalled between 1.5 and 180 s (v55: 90 s) |
| HelloPacket | RDH1 | 36 | 4 | All | About 1/s during local look updates |
| GamePacket | RDG1 | 16 | 4 | Host | Commands in bursts, clock about 1/s, two score snapshots every 3 s |
| ArmsPacket | RDW1 | 20 | 4 | Players in seats 0–3 | On inventory change and about 1/s |
| PosePacket | RDQ1 | 16 | 4 | All (v60+) | Crouch / roll: 3 copies on change, about 1/s in play; older builds drop it |
| AdminPacket | RDA1 | 44 | 4 | Host | Flags four times on change and about 1/s while set, actions six times |
