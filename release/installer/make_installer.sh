#!/bin/bash
# Makes RDR-Online-Setup-<version>.exe on Linux from a finished Windows build.
# usage: make_installer.sh <version> <number> <folder with RDR.exe and compiler/RDR.lib>      needs makensis (package nsis)
set -e
[ $# = 3 ] || { sed -n 3p "$0"; exit 1; }
B=$(readlink -f "$3"); cd "$(dirname "$0")"; S=$PWD/out/files; M="$S/Multiplayer Files"
rm -rf "$S"; mkdir -p "$S"; cp -r files/. "$S/"; mkdir -p "$M/compiler" "$M/data" "$S/docs"
cp "$B/RDR.exe" "$M/"; cp "$B/compiler/RDR.lib" "$M/compiler/"; cp ../../data/*.txt "$M/data/"
cp ../../docs/CONTENT-PACKS.md ../../docs/EXTENDING.md "$S/docs/"
makensis -V2 "-DVER=$1" "-DNUM=$2" "-DSRC=$S" "-DOUT=$PWD/out/RDR-Online-Setup-$1.exe" rdr-online.nsi
echo "Made $PWD/out/RDR-Online-Setup-$1.exe"
