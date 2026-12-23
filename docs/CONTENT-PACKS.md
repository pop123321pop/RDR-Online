# Content packs (custom maps, characters, patched files)

A content pack is a folder that holds replacement files for the game. RDR Online serves them to the game instead of
your installed files, **without writing anything into your own game folder**. A pack never contains stock game data
that someone else owns: it holds only what its author made or patched. Anything you build with the Modding Studio
from your own copy is yours to share as a pack; do not put the original game files in one.

## Layout

```
<recomp folder>\packs\<Pack Name>\pack.ini
<recomp folder>\packs\<Pack Name>\files\<same relative path as in the game folder>
```

The path under `files\` is the path under the game's `assets\` folder, for example:

| Pack file | Replaces |
|---|---|
| `files\lvls_m2\mans2.dat` | the 2-player Showdown map "Mansion Grounds" |
| `files\lvls_m4\mans4.dat` | its 4-player version |
| `files\lvls_m2\mymap2.dat` | adds a new Showdown map (it also needs a row in the poster list, see the Studio's "New .dat") |
| `files\swat.dat`, `files\front.dat` | the game's rules / menu data (a map list, characters) |

Only **reads** are redirected, and only for files that exist in the pack. Saves and settings are never redirected.

## pack.ini

```
name=Pack Name           ; shown in the menu and sent to the server; default = the folder name
version=1.0              ; free text
description=What it does ; one line
```

## How it is used

* **Host:** HOST GAME lists every installed pack as a row ("Pack: Name 1.0 ON/OFF"). The packs switched ON are saved
  in `rdr-online.ini` (`packs=Name,Other`) and are active for the host's own game at once.
* **Room list:** the host's pack names and content hashes ride the room rules (`"packs":"Name:hash,Other:hash"`,
  8-hex-digit hash of the pack's file list and sizes).
* **Joining:** the client reads the list. If it has every pack with the same hash, those packs are switched on for
  the session. If one is missing the client leaves the room and shows `MISSING PACK: <name>`. If the name matches but
  the content differs it shows `PACK DIFFERS: <name> (other version)`. Nothing is downloaded (auto-download is later work;
  the hash is the manifest hook for it).
* When you leave the room your own `packs=` choice is used again.

## Making a pack

1. Build or patch the file with the Modding Studio from your own game copy.
2. Create `packs\<Name>\files\...` and put the file at its game-relative path.
3. Add `pack.ini`. Start the game: the log (`logs\rdr.log`) shows `packs: found <Name> <version> hash <hash>` and,
   when the game opens a replaced file, `pack file served: <path>`.
4. Give friends the whole `<Name>` folder (zip it). They drop it into their `packs` folder.

## Limits (version 1.0)

* Both sides need identical files (the hash checks names and sizes, not contents byte for byte).
* A new map still needs its menu row (`postermultiview.swui` in `swat.dat` / `front.dat`): ship those files in the pack too.
* Character models are `.dat` archives like maps; the Studio's character tools produce them. Which archive holds
  the character you replace is up to the pack author.
* The hook is `PackFile()` in `sdk/runtime/kernel/files.cpp` (the game's file-open path) plus `ScanPacks()` /
  `ApplyRoomPacks()` in `src/net/net.cpp`.
