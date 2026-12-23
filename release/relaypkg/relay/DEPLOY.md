# Deploying the RDR-Online relay

The relay is a single Python 3.11+ file with no dependencies. It needs ~20 MB RAM and very little CPU.
Ports: **UDP 27050** (game + lobby, public), TCP 27059 (admin, localhost only), TCP 8077 (panel, optional).

## Config

Edit `relay.json` (all keys optional; see the example in the repo). Changes made from the panel or
`relayctl set` are written back to this file. `bind`, `port` and `admin_port` need a restart.

## One command (fresh Ubuntu/Debian VPS, e.g. a $5 box)

```sh
git clone <your copy of this repo> rdr-relay && cd rdr-relay
sudo RELAY_NAME=relay.example.com RELAY_REGION=chi bash deploy/install.sh
```
Creates user `rdrrelay`, installs to /opt/rdr-relay, writes relay.json (8 players, world+stats DBs in data/), installs and
starts `rdr-relay` and `rdr-relay-panel` (systemd), opens **27050/udp** in ufw. The panel listens on **127.0.0.1 only**
(token in /opt/rdr-relay/panel.env): `ssh -L 8077:127.0.0.1:8077 you@relay.example.com`, then http://localhost:8077.
Re-running upgrades the code and keeps your relay.json. Make the server admin a player: set `"admins":[<pid>]` in relay.json.
Back up `data/` (characters, stats).

## Plain VPS, by hand

```sh
git clone <your copy of this repo> /opt/rdr-relay && cd /opt/rdr-relay
python3 relay.py --config relay.json          # test in foreground
sudo cp deploy/rdr-relay.service /etc/systemd/system/ && sudo systemctl enable --now rdr-relay
sudo ufw allow 27050/udp
```

Clients then point at `relay.example.com:27050`.

**Do not expose the panel (8077) to the internet unprotected.** Either keep it firewalled and use an
SSH tunnel (`ssh -L 8077:127.0.0.1:8077 user@relay.example.com`, then open http://localhost:8077),
or set `PANEL_TOKEN=<long random string>` so actions require the `X-Panel-Token` header
(in the browser: `localStorage.pt = "<token>"` in the dev console).

## Docker

```sh
docker build -t rdr-relay .
docker run -d --name rdr-relay --restart unless-stopped -p 27050:27050/udp \
  -v $PWD/relay.json:/app/relay.json rdr-relay
```

One-liner (no Docker): `python3 relay.py --config relay.json`

## Tunnels

Most HTTP tunnels (e.g. Cloudflare Tunnel) do **not** carry UDP game traffic. Options that do:
a VPS running this relay (simplest), a UDP-capable tunnel/VPN such as WireGuard or Tailscale
(players must join the same tailnet), or a port-forward of UDP 27050 on a home router.

## Operating

```sh
./relayctl status | rooms | kick <ip[:port]> | ban <ip> | unban <ip> | close <roomhex> | motd <text> | set key=value
```
SIGTERM shuts down cleanly and logs a final stats line. Stats are also logged every 60 s.

## Privacy

Never commit real hostnames/IPs into docs or configs; use `relay.example.com`.
The relay stores no game data — only ip:port, last-seen time, optional player names, and counters, all in memory.

## Notes for v1.2
* The image needs `stats.py` (included in the Dockerfile). Persist stats/audit with a volume:
  `docker run -d --name rdr-relay -p 27050:27050/udp -v rdr-data:/data rdr-relay` and set `"stats_db": "/data/stats.sqlite3"` in relay.json.
* Panel (optional): `python3 panel/panel.py 8077` with `PANEL_TOKEN=<secret>`; never expose it without a token. See FEDERATION.md for multi-relay.
* Load test any relay: `python3 tools/loadtest.py --host relay.example.com --clients 8 --secs 20 --loss 0.05`.

## Backups
install.sh adds a nightly cron (03:17) that writes `/opt/rdr-relay/backups/rdr-relay-*.tar.gz` (characters, stats, config; 7 kept).
Manual: `python3 backup.py /opt/rdr-relay /opt/rdr-relay/backups` · Restore: `python3 backup.py --restore <tar.gz> /opt/rdr-relay` (stop the relay first).
Copy the tarballs off the box occasionally (your choice where).

## Post-deploy smoke test
`python3 tools/smoke.py relay.example.com` (from any machine) checks HELLO, PING, create/join, RDRR forwarding and POWERS; exit 0 = healthy.
