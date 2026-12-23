# Adding content (characters, maps, guns): plain data, no recompile

RDR-Online reads three tab-separated tables from the `data\` folder next to `RDR.exe`. Add a line, restart the game.

| file | row | what the picker shows |
|---|---|---|
| `data\characters.txt` | `code<TAB>Display Name<TAB>source<TAB>notes` | the character pick (lobby + pause menu). `code` = the 3-letter `m<code>.cr` name in `swat.dat` |
| `data\maps.txt` | `levelid<TAB>Display Name<TAB>source<TAB>notes` | the map list. First 14 rows = the native poster order (`pick=0..13`); renaming is free |
| `data\weapons.txt` | `id<TAB>Name<TAB>class<TAB>ammo<TAB>confidence` | the host admin gun picker. `id` = index in the game's gun rack (docs/WEAPON-IDS.md) |

Rules
- `#` lines are comments; columns after the name are ignored by the game (notes for humans).
- **Order = index.** The 23 original characters keep their built-in positions (the wire value); rows with a new code are appended after them. Never reorder: players on the same file set must agree.
- A missing file or row falls back to the built-in name (a character with no row shows its 3-letter code).
- A new character needs its data in the game files (a content pack: `packs\<name>\files\...\m<code>.cr/.swt/.dam`, see docs/CONTENT-PACKS.md) AND one row here. Test it with `tools/rig/charsweep.py <code>` before sharing.
- Maps beyond the 14 poster entries cannot be picked yet (the host picks through the native poster); renaming the 14 works.
- Everyone in a room should have the same tables; a pick the other side does not have shows as the default character.
