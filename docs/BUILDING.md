# Build your own version and your own installer

You can change the code, build the game program and make an installer for it. All of this runs on Windows 10 or 11, 64-bit.

## 1. What you need
- Your own copy of the game, extracted (not an ISO). No game files are in this repository.
- [Visual Studio 2022](https://visualstudio.microsoft.com/downloads/) with "Desktop development with C++", "C++ Clang tools for Windows"
  and "C++ CMake tools for Windows".
- [Git](https://git-scm.com/download/win), [Python 3](https://www.python.org/downloads/) and, for the installer,
  [NSIS 3](https://nsis.sourceforge.io).

## 2. Get the code and the recomp SDK
RDR Online needs TGP482's SDK at one exact commit, plus the small patch in this repository. The newest SDK will not do.
In the folder where you cloned this repository:
```
git clone https://github.com/TGP482/XboxXBE-Recomp.git src/sdk
cd src/sdk
git checkout cc9edda3a821a4204dc28783f429b88a27ade4f9
git apply --ignore-whitespace ../sdk-rdr-online.patch
cd ../..
```

## 3. Add your game files
Put the extracted game in `src/assets`: `default.xbe`, the `.dat` files and the `bik`, `bik50` and `lvls_*` folders. Then run
```
python tools/big_heap.py src/assets/default.xbe
```
It gives the game the 96 MB heap that RDR Online is built with, and keeps your original as `default.xbe.orig`.

## 4. Change something
The online code is in `src/src/net` (menus: `online_menu.inc`). See `EXTENDING.md` and `PROTOCOL.md`.
Everybody in a room should run the same version if you change what is sent between players. Then also raise `kBuild` and
`kBuildMarker` in `src/src/net/net.cpp`.

## 5. Build
Open "x64 Native Tools Command Prompt for VS 2022" in the `src` folder:
```
cmake --preset release
cmake --build out/build/release --target RDR
```
This makes the two files the installer needs: `src/out/build/release/RDR.exe` and `compiler/RDR.lib` beside it.

The first build also translates the game's code into `src/generated`. After a change in `src/config`, delete that folder so it is made again.

To play straight from the build folder, run `src/build.bat` instead. It also compiles the game's own code, which takes 30 to 90
minutes the first time.

## 6. Make the installer
```
release\installer\make_installer.bat v61-mymod 61
```
The result is `release\installer\out\RDR-Online-Setup-v61-mymod.exe`. The first word is the version people see, the number is optional.
- Texts and default settings that get installed: `release/installer/files`.
- The installer itself (pages, checks, uninstaller): `release/installer/rdr-online.nsi`.
- On Linux, `make_installer.sh` does the same with a finished Windows build.

It installs over recomp release V2, like the official one, and replaces an RDR Online that is already there. It is not signed, so
Windows may warn people before it runs. Please give your version its own name so nobody mixes it up with the official release, and
never put game files or compiled game code (`RDR.dll`) in it.
