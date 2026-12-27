#!/usr/bin/env python3
"""Give your own default.xbe the 96 MB heap RDR Online is built with (needed for 8 players and content packs).
usage: python tools/big_heap.py src/assets/default.xbe      keeps the original as default.xbe.orig"""
import os, shutil, sys
STOCK, BIG = bytes.fromhex("680000E00251"), bytes.fromhex("680000000651")
if len(sys.argv) != 2: sys.exit(__doc__)
p = sys.argv[1]; d = open(p, "rb").read()
if d.count(BIG) == 1 and d.count(STOCK) == 0: sys.exit("Already done, nothing changed.")
if d.count(STOCK) != 1: sys.exit(f"This file does not hold the expected heap code ({d.count(STOCK)} matches). Nothing changed.")
if not os.path.exists(p + ".orig"): shutil.copy2(p, p + ".orig")
open(p, "wb").write(d.replace(STOCK, BIG)); print("Done. The original is", p + ".orig")
