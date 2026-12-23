"""Match history / profile / leaderboard store (sqlite, stdlib). Names are unauthenticated (see PROTOCOL.md)."""
import json, sqlite3, time


def level_for(xp):
    lvl = 1
    while xp >= 100 * lvl * (lvl + 1) // 2 * 1 and lvl < 99:   # 100, 300, 600, 1000 ...
        lvl += 1
    return lvl


class Stats:
    def __init__(self, path):
        self.db = sqlite3.connect(path, check_same_thread=False)
        self.db.executescript("""
        CREATE TABLE IF NOT EXISTS matches(id INTEGER PRIMARY KEY, t REAL, room TEXT, mode TEXT, map TEXT,
            duration INTEGER, players INTEGER, reporter TEXT);
        CREATE TABLE IF NOT EXISTS results(match_id INTEGER, name TEXT, kills INTEGER, deaths INTEGER,
            xp INTEGER, win INTEGER);
        CREATE INDEX IF NOT EXISTS r_name ON results(name COLLATE NOCASE);
        CREATE INDEX IF NOT EXISTS m_t ON matches(t);""")

    def report(self, room, mode, map_, duration, players, reporter=""):
        players = [p for p in players[:8] if str(p.get("name", "")).strip()]
        if len(players) < 1:
            raise ValueError("no players")
        cur = self.db.execute("INSERT INTO matches(t,room,mode,map,duration,players,reporter) VALUES(?,?,?,?,?,?,?)",
                              (time.time(), room, str(mode)[:24], str(map_)[:48], max(0, min(int(duration), 86400)),
                               len(players), reporter))
        mid = cur.lastrowid
        for p in players:
            c = lambda k: max(0, min(int(p.get(k, 0) or 0), 100000))
            self.db.execute("INSERT INTO results VALUES(?,?,?,?,?,?)",
                            (mid, str(p["name"])[:24], c("kills"), c("deaths"), c("xp"), 1 if p.get("win") else 0))
        self.db.commit()
        return mid

    def profile(self, name):
        r = self.db.execute("SELECT COUNT(*),SUM(win),SUM(kills),SUM(deaths),SUM(xp) FROM results WHERE name=? COLLATE NOCASE",
                            (name,)).fetchone()
        n, w, k, d, xp = r[0], r[1] or 0, r[2] or 0, r[3] or 0, r[4] or 0
        return {"name": name, "matches": n, "wins": w, "kills": k, "deaths": d,
                "kd": round(k / max(1, d), 2), "xp": xp, "level": level_for(xp)}

    def board(self, by="kills", n=10):
        col = {"kills": "SUM(kills)", "xp": "SUM(xp)", "wins": "SUM(win)", "kd": "1.0*SUM(kills)/MAX(1,SUM(deaths))",
               "matches": "COUNT(*)"}.get(by, "SUM(kills)")
        rows = self.db.execute("SELECT name,COUNT(*),SUM(win),SUM(kills),SUM(deaths),SUM(xp) FROM results "
                               "GROUP BY lower(name) ORDER BY %s DESC, name LIMIT ?" % col, (max(1, min(int(n), 50)),)).fetchall()
        return [{"rank": i + 1, "name": r[0], "matches": r[1], "wins": r[2] or 0, "kills": r[3] or 0,
                 "deaths": r[4] or 0, "kd": round((r[3] or 0) / max(1, r[4] or 0), 2), "xp": r[5] or 0,
                 "level": level_for(r[5] or 0)} for i, r in enumerate(rows)]

    def recent(self, n=20):
        out = []
        for m in self.db.execute("SELECT id,t,room,mode,map,duration,players FROM matches ORDER BY id DESC LIMIT ?", (n,)):
            res = self.db.execute("SELECT name,kills,deaths,xp,win FROM results WHERE match_id=?", (m[0],)).fetchall()
            out.append({"id": m[0], "t": round(m[1]), "room": m[2], "mode": m[3], "map": m[4], "duration": m[5],
                        "players": [dict(zip(("name", "kills", "deaths", "xp", "win"), r)) for r in res]})
        return out

    def totals(self):
        m = self.db.execute("SELECT COUNT(*) FROM matches").fetchone()[0]
        p = self.db.execute("SELECT COUNT(DISTINCT lower(name)) FROM results").fetchone()[0]
        return {"matches": m, "players": p}
