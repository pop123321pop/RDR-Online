# RDR-Online

An online multiplayer framework (Showdown modes, up to 8 players, bots, room relays, content packs) built on top of the
Red Dead Revolver XBE recomp.

## Credit
This is a fork of **[RDR-XBERecomp](https://github.com/TGP482/RDR-XBERecomp)** by **TGP482**, made with TGP482's
[Xbox XBE Recomp](https://github.com/TGP482/XboxXBE-Recomp) tool. All of the recomp, renderer, input and port work is
theirs; this repository adds the online layer (`src/src/net`, the online menus and the relays). The upstream README is kept
as `src/README.md`.

No game assets, disc data, generated game code or binaries are included. You need your own legally acquired copy of the
game. The first start compiles the game's code for your PC.

## Play
Windows, with your own working recomp install (release V2). Download `RDR-Online-Setup-v62.exe` from the Releases page, close the
game, run it and pick your recomp folder (the one with `RDR.exe`). To update, run it over the same folder. The first start rebuilds
the game code once (1 to 5 minutes). Then: JOIN GAME > Internet tab. The program is not signed, so Windows may ask before it runs.
SETTINGS > HUD OPTIONS (also in the pause menu) hides, resizes or dims the name tags and the rest of the online HUD.

Known gaps in v62: crouch and roll are not shown to other players, and copies of other players sometimes cheer or throw a bottle
the player did not.

## Layout
| Path | What |
|---|---|
| `src/` | the game: CMake project (`build.bat`, `CMakePresets.json`), code in `src/src`, unit tests in `src/tests` |
| `src/src/net/` | the online layer: packets, rooms, bots, host-on-this-PC relay, online menu |
| `data/` | drop-in display-name tables read at runtime (characters, maps, weapons) |
| `docs/` | how to play, how to join, building, protocol, extending, content packs |
| `release/installer/` | the installer: script, texts and `make_installer.bat` |
| `src/sdk-rdr-online.patch` | the changes to TGP482's SDK this version needs |
| `tools/relay/` | the small room relay (`room_relay.py`) and its tests (`test_room_relay.py`) |
| `release/relaypkg/` | the full relay server (`relay.py`), its protocol, deploy notes and a systemd unit |
| `tools/check_protocol_table.py` | checks `docs/PROTOCOL.md` against the packet structs in the code (needs g++) |

## Build your own version and installer
Step by step in **[docs/BUILDING.md](docs/BUILDING.md)**: get the SDK, build the game program, make your own installer with
`release/installer/make_installer.bat`.

## Tests
- `python3 tools/relay/test_room_relay.py` - room relay
- `python3 tools/check_protocol_table.py` - protocol table vs code
- `src/tests/*.cpp` - join code, relay guard and match rule unit tests

## Run a relay
See `release/relaypkg/RUN-YOUR-OWN-RELAY.txt`, `release/relay-guide.txt` and `release/relaypkg/relay/DEPLOY.md`.

## Notes
- Players who join a room hosted on a PC can see that host's IP address. Hosting through a relay server hides it.
- The host trusts hits that players report, so play with people you trust.

