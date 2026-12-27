# Extending RDR Online (programmer guide)

Where things live (all in `src/net/` unless noted):

| What | Where |
|---|---|
| Protocol constants, packet structs, session state, rules globals | top of `net.cpp` (`GamePacket`, `AdminPacket`, `g_rule_*`) |
| Room rules sent to the relay and read back by everyone | `MyRulesJson()` (host writes) and `ApplyServerRules()` (every client reads) in `net.cpp` |
| Settings file | `rdr-online.ini`: parsed in the ini loader in `net.cpp` (`else if (k == "...")` chain), written by `IniSave()` in `online_menu.inc` |
| In-game menu (host game, browser, lobby, pause, admin) | `online_menu.inc`: `BuildItems()` builds the rows of each screen (`Btn`, `IntRow`, `BoolRow`, `TextRow`, `Hdr`) |
| Game modes | `LoadModes()` / `ApplyMode()` in `online_menu.inc`; custom ones are `modes\*.ini` |
| Kill / death handling and win conditions | `OnKill()` in `net.cpp` (kill limit, team total, last man standing) |
| Map rotation | `g_rotation`, the block after the time-limit check in `DrawOverlay()`, host rows in `BuildItems()` |
| Content packs | `ScanPacks()`, `ApplyRoomPacks()` in `net.cpp`; file redirect `PackFile()` in `sdk/runtime/kernel/files.cpp` |
| Game hooks (functions we override or call) | `src/game/level_pick.cpp` (`X86_FUNC(sub_XXXX)`), see the SDK README for `X86_FUNC` / `__imp__sub_XXXX` |
| Relay protocol | `docs/PROTOCOL.md` |

## Add a host option (a new rule everyone obeys)

1. Declare a global next to the other `g_rule_*` in `net.cpp`.
2. Host side: add it to `MyRulesJson()` (`add("\"myrule\":" + std::to_string(g_rule_my));`).
3. Client side: read it in `ApplyServerRules()` with `JNum(r, "myrule", v)`.
4. Ini: add an `else if (k == "myrule")` line to the ini loader and a `{"myrule", ...}` pair to `IniSave()`.
5. Menu: add a row in the `HostSetup` case of `BuildItems()` (`v.push_back(IntRow("My rule", g_rule_my, 0, 9, 1, nullptr));`).
6. Use it where it matters (damage, spawn, win check). Every peer runs the same code with the same value.

The relay stores the rules object as it is (max 400 bytes), so no server change is needed.

## Add a game mode

A mode is a preset of rules. For a file based one, drop `modes\My Mode.ini` (keys: `name description kills time teams lives ff hp dmg bots maxp`).
For a built-in one add a line in `LoadModes()` (`add("Name", "description", kills, time, teams, lives, ff, maxp, bots)`).
If the mode needs a new win condition, extend `OnKill()` (it runs on every peer from the same replicated kill events, so all peers
reach the same winner) and set `g_winner` (slot 0..7, or -2 for a draw).

## Add a synced event

Small fire-and-forget messages use `GamePacket` (`magic`, `slot`, `cmd`, two `uint32`s) sent with `Tx()` several times (UDP, no acks yet).
Pick a new `cmd` number, send it from the host (`for (int i = 0; i < 6; i++) Tx(&gp, sizeof(gp));`), and handle it in the
receive loop where the other `kGameMagic` commands (`cmd == 1` start, `cmd == 4` rematch) are handled. Dedupe with the `b` field
(an id) like the rematch does. Anything per-player and frequent belongs in the state packet instead.

## Add a game hook

`src/game/level_pick.cpp` holds the overrides. `X86_FUNC(sub_000833D0)` replaces the recompiled function; call the original with
`__imp__sub_000833D0(...)`. Keep the hook small and call into `net::` functions for the logic. Use the hook notes
(address table) for what is known about the engine.

## Build and test

* Build: `tools\cfg.cmd ninja -C out\build\release -j2 RDR` (see `docs/MULTIPLAYER.md` section 4).
* Two instances on one PC: `A` hosts, `B` joins; `autotest=` in `rdr-online.ini` scripts the menu (tokens: `wopen`, `pick:<row prefix>`, `o` ok, `u d l r`, `w<ms>`, `wlobby2`).
* The log is `logs\rdr.log`; `LOGR(...)` lines are always written.

## Rules of the house

* Core (netcode, session, relay protocol, hooks) stays separate from content (modes, maps, packs). Another edition can reuse the core with its own menu and modes.
* No game data and no real names or addresses in anything shareable (`release\make_install_zip.sh` checks for IPs).
* Plain, professional names for everything players see.
