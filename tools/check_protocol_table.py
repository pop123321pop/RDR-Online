#!/usr/bin/env python3
"""Check the documented packet layouts and both room relay tables with g++."""
import re, subprocess, sys, tempfile
from pathlib import Path
from relay.room_relay import GAME

ROOT = Path(__file__).resolve().parents[1]
NET = ROOT / "src/src/net"

def layouts():
    source = (NET / "net.cpp").read_text()
    packed = source[source.index("constexpr uint32_t kMagic"):source.index("#pragma pack(pop)")]
    code = ["#include <cstdint>\n#include <cstddef>\n#include <cstdio>\n#include \"net/match_rules.h\"\nusing namespace net;", packed, "#pragma pack(pop)", "int main() {"]
    for name, body in re.findall(r"struct (\w*Packet)\s*\{(.*?)\};", packed, re.S):
        magic = "k" + name[:-6] + "Magic"
        field = "src" if re.search(r"\bsrc\b", body) else "slot"
        code.append(f'printf("{name} %.4s %zu %zu\\n", (const char*)&{magic}, sizeof({name}), offsetof({name}, {field}));')
    with tempfile.TemporaryDirectory() as d:
        exe = Path(d) / "probe"
        subprocess.run(["g++", "-std=c++17", "-I", str(ROOT / "src/src"), "-x", "c++", "-", "-o", exe], input="\n".join(code + ["}"]), text=True, check=True)
        return subprocess.check_output([exe], text=True).splitlines()

def main():
    rows = []
    for line in (ROOT / "docs/PROTOCOL.md").read_text().splitlines():
        if line.startswith("| ") and line.count("|") == 7 and not line.startswith("| Packet | Magic |"):
            rows.append([v.strip() for v in line.split("|")[1:-1]])
    actual = layouts()
    documented = [" ".join(row[:4]) for row in rows]
    if not actual or sorted(actual) != sorted(documented):
        sys.exit(f"Packet layouts differ. net.cpp has {actual}\nPROTOCOL.md has {documented}")
    expected = {(magic.encode(), int(size)): (int(offset), who == "Host") for _, magic, size, offset, who, rate in rows}
    local = {(magic.encode(), int(size)): (int(offset), host == "true") for magic, size, offset, host in
             re.findall(r'\{"(....)",\s*(\d+),\s*(\d+),\s*(true|false)\}', (NET / "relay_guard.h").read_text())}
    if len(expected) != len(rows): sys.exit("Duplicate packet magic and size in PROTOCOL.md")
    for name, rules in [("relay_guard.h", local), ("room_relay.py", GAME)]:
        if rules != expected: sys.exit(f"{name} and PROTOCOL.md disagree about packet sizes, senders or host-only rules")
    print(f"{len(rows)} packet layouts and both relay tables agree.")

if __name__ == "__main__":
    main()
