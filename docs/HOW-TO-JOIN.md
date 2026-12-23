# How to join the RDR Online server ("Saloon")

Red Dead Revolver multiplayer, up to 8 players in a room that runs day and night. This is a **beta**: the first time people play it from different homes. Tell us what breaks.

## You need three things

1. **The PC game.** Your own working copy of the Red Dead Revolver PC recomp, release V2, on Windows. We cannot give you the game, and the installer has no game files in it.
2. **The installer.** `RDR-Online-Setup-v55.exe`, pinned in the Discord.
3. **The join code.** 18 letters and digits, like `ABCDEF-GHJKLM-NPQRST`, pinned in the Discord.

## Steps (about 5 minutes, most of it waiting once)

1. **Close the game**, then run the installer.
   Windows may say "Windows protected your PC" because the installer is not signed yet. Click **More info**, then **Run anyway**.
2. **Pick your game folder**: the one with `RDR.exe` in it. The Next button stays grey until the folder is right. Click Install.
   Your original files are saved first, and uninstalling puts them back.
3. **Start "RDR Online"** from your desktop.
   The first start rebuilds the game code once. That takes 1 to 5 minutes, and a box may ask you to press Start.
   If Windows asks about the firewall, click **Allow**.
4. Press Enter past the intro and the title screen. The **ONLINE** menu opens. Under **SETTINGS**, type your name.
5. **JOIN GAME > ENTER ROOM CODE.** Paste the code with Ctrl+V (or type it) and press Enter.

You land in a match that is already running. If four or more players are in, you wait in the lobby and come in at the next map; the lobby tells you.

## In the match

| Key | What it does |
|---|---|
| T | Chat |
| Tab | Scoreboard |
| Esc or Start | Pause menu (the match keeps going) |
| F1 | Help |

Nobody hosts this room, so the players vote. In chat: `!vote nextmap`, `!vote nobots` or `!vote bots`, then everybody types `!yes` or `!no`. The pause menu has the same votes for a gamepad.
Bots fill every empty seat, so there is always a fight.

## If it does not work

| What you see | What to do |
|---|---|
| The installer says the folder is not a recomp folder, or not the right version | You need recomp release V2 with its `compiler` folder. Extract V2 again, then run the installer again. |
| **BUILD MISMATCH** | Your version is not the server's. Get the installer that is pinned now and run it over the old one. |
| **DATA MISMATCH** | Your game files differ from the server's (a modded or different copy). Use an unmodded copy. |
| The code does nothing, or you never get in | Check the pin: the code changes when the server's address changes. If the pin is current, the server may be down. Say so in the Discord. |
| An amber "waiting for the game's main menu" box that never goes away | Close the game, delete `RDR.dll` and `RDR_built.txt` in the game folder, run the installer again, start the game. |
| You dropped out | Join again with the same code. You are put back into the match. |
| You sit on **MATCH OVER** while the others already play the next match | Fixed in v51. If it still happens: pause menu > LEAVE MATCH, then join again with the same code. Tell us. |

When you report a problem, attach `logs\rdr.log` from your game folder.

## Good to know

- Everybody needs the **same version**. When a new installer is pinned, run it over the old one.
- Game traffic and chat are **not encrypted**. Do not type secrets into chat.
- The join code holds the address of a rented relay server (not anybody's home). Still: **keep it inside this Discord.**
- To remove RDR Online: Windows Settings > Apps > Installed apps > RDR Online > Uninstall. Your original game files come back.
- More (hosting your own room, game modes, characters): `HOW-TO-PLAY.txt` in your game folder.
