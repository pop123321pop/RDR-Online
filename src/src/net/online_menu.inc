// RDR-Online in-game ONLINE menu (included into net.cpp's anonymous namespace; shares its state).
// Drawn with ImGui over the game, driven by the raw pad (SDL), the keyboard and the mouse, so the whole thing is usable with
// a gamepad only (Steam Deck). It opens by itself on the first menu screen, or with Back/Select / F9, and:
//   MAIN        HOST GAME / JOIN GAME / QUICK JOIN / OFFLINE / SETTINGS
//   HOST SETUP  rules + OPEN ROOM        BROWSE  relay room list, room code, direct IP
//   LOBBY       players, status, START (host)           PAUSE  in a match: resume, scoreboard, chat, settings, leave
//   SETTINGS    saved to rdr-online.ini        TEXT a text field (real keyboard; no on-screen keyboard since v40)
// START makes the host (and every client, through an RDG1 packet) walk the game's own Showdown menus with scripted pad
// presses (the macro below), so nobody has to match screens by hand.

bool StartNet(int bind_port, std::string bind_ip, std::string peer);

// ---- session helpers ----
void ResetSessionState() {
    {
        std::lock_guard lock(g_lock);
        for (int i = 0; i < kIds; i++) {   // kIds: the house's id 8 too (v48 review: a server's mismatch banner / "host left" line stayed up in the next room)
            g_peer_data[i] = 0;
            g_seen[i] = false;
            g_queues[i].clear();
            for (CamAt& a : g_cam_ring[i]) a = CamAt{};
            if (i < kNativeHumans) g_cam_play[i] = 0;
            g_next_seqs[i] = 0;
            g_remote_pads[i] = input::Pad{};
            g_remote_states[i] = StatePacket{};
            std::memset(g_names[i], 0, kChatName);
            g_peer_ver[i] = 0;
            g_hello_ms[i] = 0;
            g_last_rx_msv[i] = 0;
            g_busy_msv[i] = 0;
            g_state_msv[i] = 0;
            g_kills[i] = g_deaths[i] = 0;
            g_kill_seen[i] = 0;
            g_peer_screen[i] = 0;
            g_peer_state[i] = 0;
            g_peer_menu_ms[i] = 0;
            g_peer_char[i] = -1;
        }
        std::memset(g_history, 0, sizeof(g_history));
        g_local_seq = 0;
    }
    g_rx = g_tx = g_bad = g_state_rx = 0;
    g_direct_mask = 0; g_rematch = 0; g_rematch_mask = 0; g_keep_scores = false;   // a start or new match asked in the old room must not load a level without it, or in the next room
    g_last_rx_ms = 0;
    g_rtt = 0;
    g_winner = -1;
    g_match_start = 0;
    g_extras_eff = 0;   // A3: the extras count of the last room's START is not this room's
    g_reported = false;
    g_lobby_state = "off";
    g_lobby_code.clear();
    g_lobby_token.clear();
    g_auto_peer = false;
    g_join_slot = -1;
    g_claim_first = g_claim_last = 0;
    g_pw_ask = 0;
    g_game_cmd = 0;
    g_lobby_pong_ms = 0;
    g_lobby_rtt = 0;
    g_local_hp = g_local_hpmax = -1.f;
    { std::lock_guard lk(g_lobby_lock); g_lobby_in.clear(); }
    { std::lock_guard lk(g_feed_lock); g_feed.clear(); }
    { std::lock_guard lk(g_chat_lock); g_chat.clear(); }
}

// weapon names by type id (data/weapons.txt, from the static RE of swat.guns; ids are PROVEN to give a weapon, names STATIC)
static const char* const kWeaponNames[] = {"Rifle Testudine","Lightning Rifle","Black Pistol","Old Pistol","Old Pistol (upgraded)","Revolver","Revolver (upgraded)","Twin Revolvers","Twin Revolvers (upgraded)","Widowmaker","Widowmaker (upgraded)","Scorpion","Breech Loader","Breech Loader (upgraded)","The Lion (shotgun)","The Lion (upgraded)","Twelve Gauge","Twelve Gauge (upgraded)","Owl Rifle","Owl Rifle (upgraded)","Repeating Rifle","Repeating Rifle (upgraded)","High Calibre Rifle","High Calibre (upgraded)","Six Shooter","Six-Shooter (upgraded)","Pacificador","Pacificador (upgraded)","Inquisitor","Halcon Rifle","Halcon Rifle (upgraded)","Bayonet Rifle","Bayonet Rifle (upgraded)","Oppressor","Sawn Off Shotgun","Sawn-Off (upgraded)","Escopeta","Escopeta (upgraded)","Zwei Fasser","Knife","Bottle","Hunting Knife","Dynamite","Fire Bottle (Molotov)","Snake Oil","Showstoppers","Showstopper","Faith","Martillo Del Dios","Sacred Bow","Temperance","Gatling Gun (coffin, boss)","Gatling Gun (mounted, heavy)","Gatling Gun (mounted)","Hellfire (boss dynamite)"};
constexpr int kWeaponNameCount = 55;
static const char* WeaponNameOf(int id) { int f = ContentFind(2, std::to_string(id).c_str()); const char* n = f >= 0 ? ContentName(2, f) : nullptr; return n ? n : (id >= 0 && id < kWeaponNameCount ? kWeaponNames[id] : "?"); }
enum class Scr { Closed, Main, HostSetup, Browse, Settings, Text, Lobby, Pause, Admin, Shop, Quests, Story, Info, Cheats, Hud };
Scr g_scr = Scr::Closed, g_scr_prev = Scr::Main;
int g_sel = 0, g_scroll = 0;
int g_sess = 0;               // 0 none, 1 hosting/joined (lobby), 2 match started
bool g_menu_blocked = false;  // we hold input::SetBlocked
bool g_auto_done = false;
struct ShopItem { std::string id, name; int price = 0, level = 1; bool locked = false; };
struct QuestRow { std::string id, title; int xp = 0, level = 1, progress = 0, count = 0; bool locked = false, active = false; };
std::mutex g_rpg_ui_lock;
std::vector<ShopItem> g_shop;
std::vector<QuestRow> g_quests;
std::string g_rpg_msg;          // last answer ("Bought ...", "Not enough money")
Scr g_rpg_back = Scr::Lobby;
bool g_force_sb = false;      // pause menu: keep the scoreboard up
SafeStr g_status{"Offline"};
std::string g_msg;            // last error / notice shown in red/yellow
uint32_t g_msg_ms = 0;
bool g_via_relay = true;      // host setup: relay or direct
int g_conn = 0;               // host setup connection: 0 = host on THIS PC (the game's own relay, default), 1 = a relay server (Server address in SETTINGS), 2 = direct
bool g_local_host = false;
bool g_cfg_nat = true;       // ini nat=0: no router port mapping (suite)    // this session runs the local relay
std::string g_public_addr;   // ini public_addr: my public IPv4 address, for a player who opened the router port by hand (it goes into the join code)
std::string g_jc_cache; uint32_t g_jc_ms = 0; bool g_jc_warned = false;
std::string GetClipboardText();
void SetClipboardText(const std::string& t);
std::string g_direct_host_note;
int g_cfg_slot = 2;           // direct join: which player (2-4) this client is

// sessions started by the menu remember the stock port layout so leaving puts it back
app::Port g_saved_players[kNativeHumans];
bool g_saved_ok = false;
void SaveStockPlayers() {
    if (g_saved_ok) return;
    for (int i = 0; i < kNativeHumans; i++) g_saved_players[i] = app::Rdr().players[i];
    g_saved_ok = true;
}
void RestorePlayers() {
    if (!g_saved_ok) return;
    for (int i = 0; i < kNativeHumans; i++) app::Rdr().players[i] = g_saved_players[i];
}
void SetLocalSlot(int slot) {
    SaveStockPlayers();
    slot = HouseHere() && slot == kHouse ? kHouse : std::max(0, std::min(kMaxSlots - 1, slot));   // a dedicated server's own id is outside the seats
    g_slot_cfg = slot;
    g_local = slot;
    g_remote = slot == 0 ? 1 : 0;
    int pad = 0;
    for (int i = 0; i < kNativeHumans; i++) if (g_saved_players[i].pad >= 0) { pad = g_saved_players[i].pad; break; }
    auto& pl = app::Rdr().players;
    for (int i = 0; i < kNativeHumans; i++) pl[i] = app::Port{false, -1};
    pl[slot < kNativeHumans && !HouseRoom() ? slot : 0] = app::Port{true, pad};   // (in a dedicated server's room every PC plays its own body as record 0)   // a human in slot >= 4 plays on pad port 0 (its seat in the session is record 0)
    app::Rdr().letterbox = false;  // no split-screen frame art
}

// ---- ini ----
std::string Cfg(const std::string& v) { return v; }
// HUD options (net.cpp HudCfg). game_hud: the game's own HUD (health, ammo, map) through the No HUD cheat hook (game/hud.cpp), the same switch as
// the TOGGLE HUD key; the ini keeps the page's choice only, the key's toggles are not saved.
bool g_hud_game = true;
std::vector<std::pair<const char*, bool*>> HudBools() {
    return {{"hud_status", &g_hud.status}, {"hud_roster", &g_hud.roster}, {"hud_timer", &g_hud.timer}, {"hud_teamscore", &g_hud.teamscore}, {"hud_toasts", &g_hud.toasts},
            {"hud_lobby", &g_hud.lobby}, {"hud_chat", &g_hud.chat}, {"hud_feed", &g_hud.feed}, {"hud_scoreboard", &g_hud.scoreboard}, {"tag_hp", &g_hud.tag_hp},
            {"tag_aim", &g_hud.tag_aim}, {"game_hud", &g_hud_game}};
}
std::vector<std::pair<const char*, int*>> HudInts() {
    return {{"hud_scale", &g_hud.scale}, {"hud_alpha", &g_hud.alpha}, {"tag_size", &g_hud.tag_size}, {"tag_alpha", &g_hud.tag_alpha}, {"tag_dist", &g_hud.tag_dist}};
}
void HudClamp() {
    g_hud.scale = std::max(60, std::min(160, g_hud.scale)); g_hud.alpha = std::max(20, std::min(100, g_hud.alpha));
    g_hud.tag_size = std::max(50, std::min(160, g_hud.tag_size)); g_hud.tag_alpha = std::max(10, std::min(100, g_hud.tag_alpha));
    g_hud.tag_dist = std::max(0, std::min(500, g_hud.tag_dist));
}
bool HudIniKey(const std::string& k, const std::string& v) {
    for (auto& [n, p] : HudBools()) if (k == n) { *p = v != "0"; if (p == &g_hud_game) app::HudHidden() = !g_hud_game; return true; }
    for (auto& [n, p] : HudInts()) if (k == n) { *p = std::atoi(v.c_str()); HudClamp(); return true; }
    return false;
}
void IniSave() {
    auto path = app::ExeDir() / "rdr-online.ini";
    std::vector<std::string> lines;
    {
        std::ifstream in(path);
        std::string l;
        while (std::getline(in, l)) { while (!l.empty() && (l.back() == '\r' || l.back() == '\n')) l.pop_back(); lines.push_back(l); }
    }
    std::vector<std::pair<std::string, std::string>> kv = {
        {"name", g_name},
        {"relay_addr", g_relay_addr},
        {"public_addr", g_public_addr},
        {"direct_ip", g_direct_ip},
        {"direct_port", std::to_string(g_direct_port)},
        {"hp", std::to_string(int(g_own.saved ? g_own.hp : g_rule_hp))},
        {"dmg", [] { char b[16]; std::snprintf(b, sizeof(b), "%.2f", double(g_own.saved ? g_own.dmg : g_rule_dmg)); return std::string(b); }()},
        {"kills_to_win", std::to_string(g_own.saved ? g_own.kills : g_rule_kills)},
        {"bots", std::to_string(g_leg_bots)},
        {"extras", std::to_string(g_leg_extras)},
        {"fill", [] { int f = g_base_fill >= 0 ? g_base_fill : g_cfg_fill; return std::string(f == 1 ? "1" : f == 2 ? "legacy" : "0"); }()},
        {"botdiff", std::to_string(g_rule_botdiff)},
        {"time_limit", std::to_string(g_own.saved ? g_own.time : g_rule_time)},
        {"maxp", std::to_string(g_base_maxp >= 0 ? g_base_maxp : g_cfg_maxp)},
        {"map", std::to_string(g_map_pick)},
        {"rotation", [] { std::string s; for (size_t i = 0; i < g_rotation.size(); i++) s += (i ? "," : "") + std::to_string(g_rotation[i]); return s; }()},
        {"rotate_auto", g_rot_auto ? "1" : "0"},
        {"mode", g_own.saved ? g_own.mode : g_mode_name},
        {"packs", [] { std::string s; for (size_t i = 0; i < g_packs_on.size(); i++) s += (i ? "," : "") + g_packs_on[i]; return s; }()},
        {"lives", std::to_string(g_own.saved ? g_own.lives : g_rule_lives)},
        {"teams", std::to_string(g_own.saved ? g_own.teams : g_rule_teams)},
        {"character", g_cfg_char >= 0 ? std::string(CharCode(g_cfg_char)) : std::string()},
        {"ff", std::to_string(g_own.saved ? g_own.ff : g_rule_ff)},
        {"powerups", std::to_string(g_own.saved ? g_own.pu : g_rule_powerups)},
        {"chat", g_cfg_chat ? "1" : "0"},
        {"tags", g_tags ? "1" : "0"},
        {"sfx", g_sfx ? "1" : "0"},
        {"public", g_room_public ? "1" : "0"},
        {"password", g_room_password},
        {"menu", g_menu_auto ? "1" : "0"},
    };
    for (auto& [n, p] : HudBools()) kv.push_back({n, *p ? "1" : "0"});
    for (auto& [n, p] : HudInts()) kv.push_back({n, std::to_string(*p)});
    for (auto& [k, v] : kv) {
        bool found = false;
        for (auto& l : lines) {
            std::string t = Trim(l);
            size_t eq = t.find('=');
            if (t.empty() || t[0] == ';' || t[0] == '#' || eq == std::string::npos) continue;
            if (Trim(t.substr(0, eq)) == k) { l = k + "=" + v; found = true; break; }
        }
        if (!found) lines.push_back(k + "=" + v);
    }
    std::ofstream out(path, std::ios::trunc);
    for (auto& l : lines) out << l << "\n";
}

// ---- SERVER BROWSER (Source-style): relay DIRECTORY + peer relays, favorites, history, LAN; ROOMINFO panel (relay 1.8, PROTOCOL.md section 4) ----
struct RoomInfo { std::string name, code, mode, map, region, relay_name, version, host, owner; uint64_t id = 0; int players = 0, max = 4, bots = 0, ping = -1; bool locked = false, lan = false, builtin = false; };
std::vector<RoomInfo> g_rooms;          // everything the last refresh found; the tabs filter it
std::mutex g_rooms_lock;
std::atomic<bool> g_rooms_busy{false};
SafeStr g_rooms_status{"Press Refresh"};   // written by the browse threads, read by the draw thread
SafeStr g_rooms_motd;
bool g_quick_pending = false;
int g_br_tab = 0;                       // 0 INTERNET, 1 FAVORITES, 2 HISTORY, 3 LAN
int g_br_sort = 4;                      // 0 name 1 map 2 mode 3 players 4 ping
bool g_br_desc = false, g_br_hide_full = false, g_br_hide_empty = true, g_br_hide_locked = false, g_br_mine = false;
std::string g_br_mode, g_br_map;        // "" = any
std::string g_br_master_ver;            // the master relay's version (the "not my version" filter compares with it)
uint32_t g_br_last_ms = 0;
std::atomic<int> g_br_relays{0};
std::mutex g_servers_lock;   // g_fav / g_hist / g_extra_relays: the browse thread copies them, the UI edits them
std::vector<std::string> g_fav, g_hist, g_extra_relays;   // "name|owner", "name|owner", "host:port"
bool g_servers_loaded = false;
const char* kBrTabs[4] = {"INTERNET", "FAVORITES", "HISTORY", "LAN"};
const char* kBrSorts[5] = {"Name", "Map", "Mode", "Players", "Ping"};

bool RelayAddrOk() { return !g_relay_addr.empty() && g_relay_addr.rfind("RELAY_HOST", 0) != 0; }
// our own room (the Saloon, on the rented relay) is in every Internet tab on a fresh install. This built-in address serves the room LIST
// and joining a room from it only: a player who hosts never opens a room there (hosting reads g_relay_addr / RelayAddrOk only, unchanged), and the
// ini is not changed. A relay_addr set in SETTINGS replaces it. The address is the rented server's, never a home address.
const char kListAddr[] = "64.177.113.28:27050";
std::string ListAddr() { return RelayAddrOk() ? g_relay_addr : std::string(kListAddr); }
bool ListIsBuiltin() { return !RelayAddrOk(); }
bool ResolveAddr(const std::string& addr, sockaddr_in& out, int defport) {
    size_t colon = addr.rfind(':');
    std::string host = addr.substr(0, colon);
    int port = colon == std::string::npos ? defport : std::atoi(addr.c_str() + colon + 1);
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (host.empty() || getaddrinfo(host.c_str(), nullptr, &hints, &res) || !res) return false;
    out = *reinterpret_cast<sockaddr_in*>(res->ai_addr);
    out.sin_port = htons(uint16_t(port));
    freeaddrinfo(res);
    return true;
}
void LoadServers() {
    std::lock_guard lk(g_servers_lock);
    if (g_servers_loaded) return;
    g_servers_loaded = true;
    std::ifstream in(app::ExeDir() / "rdr-online-servers.txt");
    std::string l;
    while (std::getline(in, l)) {
        while (!l.empty() && (l.back() == '\r' || l.back() == '\n')) l.pop_back();
        if (l.rfind("fav|", 0) == 0) g_fav.push_back(l.substr(4));
        else if (l.rfind("hist|", 0) == 0) g_hist.push_back(l.substr(5));
        else if (l.rfind("relay|", 0) == 0) g_extra_relays.push_back(l.substr(6));
    }
}
void SaveServers() {   // caller holds g_servers_lock (or is the only user)
    std::ofstream o(app::ExeDir() / "rdr-online-servers.txt", std::ios::trunc);
    for (auto& s : g_fav) o << "fav|" << s << "\n";
    for (auto& s : g_hist) o << "hist|" << s << "\n";
    for (auto& s : g_extra_relays) o << "relay|" << s << "\n";
}
std::string RoomKey(const RoomInfo& r) { return r.name + "|" + r.owner; }
bool IsFav(const RoomInfo& r) { for (auto& f : g_fav) if (f == RoomKey(r)) return true; return false; }
void ToggleFav(const RoomInfo& r) {
    LoadServers();
    std::lock_guard lk(g_servers_lock);
    for (size_t i = 0; i < g_fav.size(); i++) if (g_fav[i] == RoomKey(r)) { g_fav.erase(g_fav.begin() + long(i)); SaveServers(); return; }
    g_fav.push_back(RoomKey(r));
    SaveServers();
}
void AddHistory(const RoomInfo& r) {
    LoadServers();
    std::lock_guard lk(g_servers_lock);
    std::string k = RoomKey(r);
    for (size_t i = 0; i < g_hist.size(); i++) if (g_hist[i] == k) { g_hist.erase(g_hist.begin() + long(i)); break; }
    g_hist.insert(g_hist.begin(), k);
    if (g_hist.size() > 20) g_hist.resize(20);
    SaveServers();
}
// one UDP conversation with one relay (own socket, works before any session)
struct Rq {
    SOCKET s = INVALID_SOCKET;
    sockaddr_in to{};
    std::string token;
    int minor = 0;
    uint16_t seq = 100;
    bool Open(const std::string& addr, int tmo_ms = 600) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        if (!ResolveAddr(addr, to, 27050)) return false;
        s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        DWORD tmo = DWORD(tmo_ms);
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
        return s != INVALID_SOCKET;
    }
    ~Rq() { if (s != INVALID_SOCKET) closesocket(s); }
    int Ask(uint8_t type, const std::string& body, std::string& reply, int tries = 3) {
        uint16_t my = ++seq;
        std::string pk = "RDRL";
        pk += char(1); pk += char(type); pk += char(my & 255); pk += char(my >> 8);
        pk += body;
        for (int t = 0; t < tries; t++) {
            sendto(s, pk.data(), int(pk.size()), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
            for (int k = 0; k < 4; k++) {
                char buf[4096];
                sockaddr_in from{};
                int fl = sizeof(from);
                int n = recvfrom(s, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &fl);
                if (n < 8) break;
                if (from.sin_addr.s_addr != to.sin_addr.s_addr || from.sin_port != to.sin_port) continue;   // only the relay we asked
                if (std::memcmp(buf, "RDRL", 4)) continue;
                if (uint16_t(uint8_t(buf[6]) | (uint8_t(buf[7]) << 8)) != my) continue;
                reply.assign(buf + 8, size_t(n - 8));
                return int(uint8_t(buf[5]));
            }
        }
        return -1;
    }
    bool Hello(std::string* version = nullptr) {
        std::string r;
        if (Ask(1, "{\"client\":\"rdr-online/menu\",\"player\":\"menu\"}", r) != 2 || !JStr(r, "token", token)) return false;
        double d;
        minor = JNum(r, "minor", d) ? int(d) : 0;
        if (version) JStr(r, "version", *version);
        return true;
    }
    int Ping() {   // best of 2 round trips, ms (-1 = no answer)
        int best = -1;
        for (int i = 0; i < 2; i++) {
            uint32_t t0 = Ms();
            std::string r;
            if (Ask(9, "{\"t\":" + std::to_string(t0) + "}", r, 1) == 10) { int d = int(Ms() - t0); if (best < 0 || d < best) best = d; }
        }
        return best;
    }
};
bool JBool(const std::string& j, const char* key) {
    std::string k = std::string("\"") + key + "\"";
    size_t p = j.find(k);
    if (p == std::string::npos) return false;
    p = j.find(':', p);
    if (p == std::string::npos) return false;
    p++;
    while (p < j.size() && j[p] == ' ') p++;
    return j.compare(p, 4, "true") == 0;
}
// every room of one relay (DIRECTORY pages on relays >= 1.8, plain LIST before) -> out; pings the owners
void FetchRelay(const std::string& addr, const std::string& relay_label, bool lan, std::vector<RoomInfo>& out, std::map<std::string, int>& pings, std::string* master_ver) {
    Rq q;
    if (!q.Open(addr) || !q.Hello(master_ver)) { LOGR("browser: relay %s did not answer", lan ? "(lan)" : addr.c_str()); return; }
    g_br_relays++;
    int mine = q.Ping();
    pings[addr] = mine;
    int offset = 0;
    for (int page = 0; page < 12; page++) {
        std::string r;
        std::string body = "{\"token\":\"" + q.token + "\",\"offset\":" + std::to_string(offset) + ",\"limit\":20,\"slim\":true}";
        int t = q.Ask(q.minor >= 1 ? 18 : 3, body, r);
        if (t != 4) break;
        if (page == 0) { std::string mt; if (JStr(r, "motd", mt)) g_rooms_motd = mt; }
        for (auto& o : SplitObjects(r, "rooms")) {
            RoomInfo ri;
            double d;
            JStr(o, "name", ri.name); JStr(o, "code", ri.code); JStr(o, "map", ri.map); JStr(o, "mode", ri.mode);
            JStr(o, "region", ri.region); JStr(o, "version", ri.version); JStr(o, "host", ri.host);
            if (!JStr(o, "relay", ri.relay_name)) ri.relay_name = relay_label;
            for (std::string* s : {&ri.name, &ri.code, &ri.map, &ri.mode, &ri.region, &ri.version, &ri.host, &ri.relay_name}) {   // no control characters or "|" (the favorites file is line + "|" based), bounded length
                std::string c;
                for (char ch : *s) if (uint8_t(ch) >= 32 && uint8_t(ch) < 127 && ch != '|' && c.size() < 40) c += ch;
                *s = c;
            }
            if (JNum(o, "id", d)) ri.id = uint64_t(d);
            if (JNum(o, "players", d)) ri.players = int(std::max(0.0, std::min(d, 64.0)));
            if (JNum(o, "max", d)) ri.max = int(std::max(0.0, std::min(d, 64.0)));
            if (JNum(o, "bots", d)) ri.bots = int(std::max(0.0, std::min(d, 16.0)));
            ri.locked = JBool(o, "locked");
            std::string via;
            ri.owner = JStr(o, "via", via) && !via.empty() && via.size() < 80 ? via : addr;
            ri.lan = lan;
            if (ri.mode.empty()) JStr(o.substr(o.find("\"meta\"") == std::string::npos ? 0 : o.find("\"meta\"")), "mode", ri.mode);
            if (ri.id && ri.players >= 0) out.push_back(ri);
        }
        double nx;
        if (!JNum(r, "next", nx) || nx <= double(offset) || nx > 100000.0) break;
        offset = int(nx);
    }
    for (auto& ri : out) {   // ping the relays that own rooms we have not timed yet
        if (!pings.count(ri.owner)) { if (pings.size() >= 8) pings[ri.owner] = -1; else { Rq pq; pings[ri.owner] = pq.Open(ri.owner, 400) ? pq.Ping() : -1; } }   // at most 8 relays are timed per refresh
        ri.ping = pings[ri.owner];
    }
}
// LAN: RDRLANQ1 + 8 nonce bytes broadcast to udp 27051; relays answer RDRLANR1 + json
std::vector<std::pair<std::string, std::string>> LanScan() {
    std::vector<std::pair<std::string, std::string>> found;   // addr, name
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return found;
    BOOL on = TRUE;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&on), sizeof(on));
    DWORD tmo = 150;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
    std::random_device rd;
    char nonce[8];
    for (auto& c : nonce) c = char(rd() & 255);
    std::string hex;
    for (auto c : nonce) { char b[4]; std::snprintf(b, sizeof(b), "%02x", uint8_t(c)); hex += b; }
    std::string pk = "RDRLANQ1";
    pk.append(nonce, 8);
    sockaddr_in bc{};
    bc.sin_family = AF_INET; bc.sin_port = htons(27051); bc.sin_addr.s_addr = INADDR_BROADCAST;
    sendto(s, pk.data(), int(pk.size()), 0, reinterpret_cast<sockaddr*>(&bc), sizeof(bc));
    {   // also the directed broadcast of every up interface (255.255.255.255 leaves through ONE adapter only; a VPN adapter can be the one)
        INTERFACE_INFO ifs[16];
        DWORD got = 0;
        if (WSAIoctl(s, SIO_GET_INTERFACE_LIST, nullptr, 0, ifs, sizeof(ifs), &got, nullptr, nullptr) == 0) {
            for (DWORD i = 0; i < got / sizeof(INTERFACE_INFO); i++) {
                if (!(ifs[i].iiFlags & IFF_UP) || (ifs[i].iiFlags & IFF_LOOPBACK) || !(ifs[i].iiFlags & IFF_BROADCAST)) continue;
                uint32_t a = ifs[i].iiAddress.AddressIn.sin_addr.s_addr, m = ifs[i].iiNetmask.AddressIn.sin_addr.s_addr;
                if (!a || !m) continue;
                sockaddr_in d = bc;
                d.sin_addr.s_addr = a | ~m;
                sendto(s, pk.data(), int(pk.size()), 0, reinterpret_cast<sockaddr*>(&d), sizeof(d));
            }
        }
    }
    uint32_t until = Ms() + 700;
    while (int32_t(Ms() - until) < 0) {
        char buf[1500];
        sockaddr_in from{};
        int fl = sizeof(from);
        int n = recvfrom(s, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&from), &fl);
        if (n < 9 || std::memcmp(buf, "RDRLANR1", 8)) continue;
        std::string j(buf + 8, size_t(n - 8)), nn, name;
        double port = 27050;
        if (!JStr(j, "nonce", nn) || nn != hex) continue;
        JNum(j, "port", port);
        JStr(j, "name", name);
        char ip[32];
        std::snprintf(ip, sizeof(ip), "%s", inet_ntoa(from.sin_addr));
        std::string addr = std::string(ip) + ":" + std::to_string(int(port));
        bool dup = false;
        for (auto& f : found) if (f.first == addr) dup = true;
        if (!dup) found.push_back({addr, name.empty() ? "LAN relay" : name});
    }
    closesocket(s);
    return found;
}
void BrowseThread(int tab) {
    struct Busy { Busy() { g_rooms_busy = true; } ~Busy() { g_rooms_busy = false; } } busy;
    g_rooms_status = "Searching...";
    g_br_relays = 0;
    LoadServers();
    std::vector<RoomInfo> rooms;
    std::map<std::string, int> pings;
    std::string mver;
    if (tab != 3) {
        std::vector<std::string> src, extra;
        { std::lock_guard lk(g_servers_lock); extra = g_extra_relays; }
        src.push_back(ListAddr());
        for (auto& e : extra) if (std::find(src.begin(), src.end(), e) == src.end()) src.push_back(e);
        if (src.empty()) { g_rooms_status = "No server address yet: open SETTINGS, or use ADD SERVER / a room code"; return; }
        bool first = true;
        for (auto& a : src) {
            size_t n0 = rooms.size();
            FetchRelay(a, "relay", false, rooms, pings, first ? &mver : nullptr);
            if (first && ListIsBuiltin()) for (size_t i = n0; i < rooms.size(); i++) rooms[i].builtin = true;   // shown even when empty
            first = false;
        }
    }
    if (tab == 3 || tab == 1 || tab == 2) {
        for (auto& [addr, name] : LanScan()) {
            bool dup = false;
            for (auto& r : rooms) if (r.owner == addr) dup = true;
            if (!dup) FetchRelay(addr, name, true, rooms, pings, nullptr);
        }
    }
    // the same room can come from two paths (master directory + LAN): keep one
    std::vector<RoomInfo> uniq;
    for (auto& r : rooms) { bool dup = false; for (auto& u : uniq) if (u.id == r.id && u.owner == r.owner) dup = true; if (!dup) uniq.push_back(r); }
    {
        std::lock_guard lk(g_rooms_lock);
        g_rooms = uniq;
        if (!mver.empty()) g_br_master_ver = mver;
    }
    g_br_last_ms = Ms();
    if (g_br_relays == 0) g_rooms_status = tab == 3 ? "No relay found on this network" : ListIsBuiltin() && tab == 0 ? "The Saloon server is offline right now. Try again later, or join a friend with a join code" : "The server did not answer (offline or wrong address)";
    else g_rooms_status = std::to_string(uniq.size()) + " room(s) on " + std::to_string(g_br_relays.load()) + " server(s)";
}
void RefreshBrowse() {
    if (g_rooms_busy) return;
    g_br_last_ms = Ms();
    g_rooms_busy = true;   // before the thread runs, so a second refresh / quick join cannot slip in
    std::thread(BrowseThread, g_br_tab).detach();
}
void RefreshRooms() {   // quick join + legacy callers: the internet list
    if (g_rooms_busy) return;
    g_br_last_ms = Ms();
    g_rooms_busy = true;
    std::thread(BrowseThread, 0).detach();
}
// the server info panel (ROOMINFO)
struct InfoPlayer { std::string name; int level = 1; bool bot = false, host = false; std::string skill; };
struct RoomDetail { RoomInfo base; bool loaded = false; std::string err, motd, rules; int uptime = 0, humans = 0, specs = 0; std::vector<InfoPlayer> players; };
RoomDetail g_info;
std::mutex g_info_lock;
void InfoThread(RoomInfo base) {
    Rq q;
    RoomDetail d; d.base = base;
    std::string r;
    if (!q.Open(base.owner) || !q.Hello()) d.err = "The server did not answer";
    else if (q.minor < 1) d.err = "This server is too old for room details";
    else {
        int t = q.Ask(45, "{\"token\":\"" + q.token + "\",\"id\":" + std::to_string(base.id) + (base.code.empty() ? "" : ",\"code\":\"" + JEsc(base.code) + "\"") + "}", r);
        if (t != 45) d.err = "Room details not available (the room may have closed)";
        else {
            d.loaded = true;
            double v;
            JStr(r, "motd", d.motd);
            if (JNum(r, "uptime", v)) d.uptime = int(v);
            if (JNum(r, "humans", v)) d.humans = int(v);
            if (JNum(r, "specs", v)) d.specs = int(v);
            size_t rp = r.find("\"rules\"");
            if (rp != std::string::npos) {
                size_t b = r.find('{', rp), e = r.find('}', rp);
                if (b != std::string::npos && e != std::string::npos && e > b) {
                    std::string ru = r.substr(b, e - b + 1);
                    char tmp[160];
                    std::string s;
                    if (JNum(ru, "kills", v)) { std::snprintf(tmp, sizeof(tmp), "first to %d kills", int(v)); s += tmp; }
                    if (JNum(ru, "time", v) && v > 0) { std::snprintf(tmp, sizeof(tmp), "%s%d:%02d min", s.empty() ? "" : ", ", int(v) / 60, int(v) % 60); s += tmp; }
                    if (ru.find("\"friendly_fire\"") != std::string::npos) s += std::string(s.empty() ? "" : ", ") + (JBool(ru, "friendly_fire") ? "friendly fire ON" : "friendly fire off");
                    if (JNum(ru, "bots", v) && v > 0) { std::snprintf(tmp, sizeof(tmp), "%s%d bot(s)", s.empty() ? "" : ", ", int(v)); s += tmp; }
                    if (JNum(ru, "health", v)) { std::snprintf(tmp, sizeof(tmp), "%shealth %d%%", s.empty() ? "" : ", ", int(v)); s += tmp; }
                    d.rules = s;
                }
            }
            for (auto& o : SplitObjects(r, "players")) {
                InfoPlayer p; double lv;
                JStr(o, "name", p.name); JStr(o, "skill", p.skill);
                if (JNum(o, "level", lv)) p.level = int(lv);
                p.bot = JBool(o, "is_bot"); p.host = JBool(o, "host");
                d.players.push_back(p);
            }
        }
    }
    std::lock_guard lk(g_info_lock);
    if (g_info.base.id == base.id && g_info.base.owner == base.owner) { d.base = g_info.base; g_info = d; }
}
void OpenInfo(const RoomInfo& r) {
    { std::lock_guard lk(g_info_lock); g_info = RoomDetail{}; g_info.base = r; }
    std::thread(InfoThread, r).detach();
}

// ---- starting / leaving a session ----
std::string RandomRoomName() {
    std::string n;
    for (char c : (g_name.empty() ? std::string("Cowboy") : g_name)) if (std::isalnum(uint8_t(c))) n += c;
    if (n.empty()) n = "Cowboy";
    if (n.size() > 10) n.resize(10);
    return n + "-" + std::to_string(100 + std::rand() % 900);
}
void Notice(const std::string& m) { g_msg = m; g_msg_ms = Ms(); }
bool StartHosting() {
    AdminReset("a new room");
    if (g_name.empty()) g_name = "Cowboy";
    g_host = true;
    g_slot_cfg = 0;
    g_join_code.clear();
    g_join_id = 0;
    g_host_slot = HouseHere() ? kHouse : 0;   // a dedicated server is the room's house (id 8), not seat 1; a person hosting is seat 1 and plays
    SetLocalSlot(g_host_slot);
    if (HouseHere()) LOGR("server: this PC is the house (id %d): no seat, the room has %d fighter seats", kHouse, kMaxSlots);
    bool ok;
    // (so a host's home address is never shown): host_mode=server is a CHOICE to host through a relay server and it never falls
    // back to a room on this PC: no address, or a relay that does not answer = no room (the old line here opened a local room + the router port instead,
    // and a dedicated server was forced local). The relay gives a dedicated server the house id the same way this PC's own relay does (CREATE "house":1).
    if (g_conn == 1 && !RelayAddrOk()) { LOGR("host: host_mode=server without a server address: NO room is opened (never a fallback to this PC)"); Notice("host_mode=server needs relay_addr (no room opened)"); RestorePlayers(); return false; }
    if (HouseHere() && g_conn == 2) { g_conn = 0; LOGR("server: a dedicated server cannot host direct: on this PC (its own relay gives it the house id, D86)"); }
    g_via_relay = g_conn != 2;
    LOGR("host: room %s", g_conn == 0 ? "on THIS PC (join code)" : g_conn == 1 ? "on a relay SERVER (ini host_mode=server): this PC opens no port, asks no router, answers no LAN search; the join code holds the relay's address only" : "direct (ini host_mode=direct)");
    if (g_conn == 0) {   // H1: host on this PC, no outside server
        if (!LocalRelayStart()) { Notice("Could not open the local relay (port busy?)"); RestorePlayers(); return false; }
        if (g_cfg_nat) NatOpen(LocalRelayPort());
        g_relay = true;
        g_lobby = true;
        g_local_host = true;
        g_room_name = RandomRoomName();
        ok = StartNet(0, "0.0.0.0", "127.0.0.1:" + std::to_string(LocalRelayPort()));
        g_status = "Opening room on this PC...";
        if (!ok) { LocalRelayStop(); NatClose(); g_local_host = false; }
    } else if (g_via_relay) {
        if (!RelayAddrOk()) { Notice("No server address set"); return false; }
        g_relay = true;
        g_lobby = true;
        g_local_host = false;
        g_room_name = RandomRoomName();
        ok = StartNet(0, "0.0.0.0", g_relay_addr);
        g_status = "Opening room...";
        { std::string jc = JoinCodeForAddr(g_relay_addr); g_jc_cache = jc; LOGR("host: relay join code %s", jc.empty() ? "(none: relay_addr is not a plain IPv4 address)" : jc.c_str()); }
    } else {
        g_relay = false;
        g_room_name.clear();
        ok = StartNet(g_direct_port, "0.0.0.0", "auto");
        g_status = "Hosting directly on UDP " + std::to_string(g_direct_port);
    }
    if (!ok) { Notice("Could not start networking (port busy?)"); RestorePlayers(); return false; }
    g_sess = 1;
    return true;
}
bool StartJoinRelay(uint64_t id, const std::string& code, const std::string& name, const std::string& password, const std::string& relay_override = "") {
    if (g_name.empty()) g_name = "Cowboy";
    std::string relay_to = relay_override.empty() ? ListAddr() : relay_override;   // a 6-letter room code: a room on the list server
    g_host = false;
    g_relay = true;
    g_lobby = true;
    g_join_id = id;
    g_join_code = code;
    g_room_name = name.empty() ? "room" : name;
    g_join_password = password;
    SetLocalSlot(1);
    if (!StartNet(0, "0.0.0.0", relay_to)) { Notice("Could not start networking"); RestorePlayers(); return false; }
    g_sess = 1;
    g_status = "Joining...";
    return true;
}
bool StartJoinDirect() {
    if (g_name.empty()) g_name = "Cowboy";
    if (g_direct_ip.empty()) { Notice("Enter the host's address first"); return false; }
    std::string peer = g_direct_ip.find(':') == std::string::npos ? g_direct_ip + ":" + std::to_string(g_direct_port) : g_direct_ip;
    g_host = false;
    g_relay = false;
    g_room_name.clear();
    SetLocalSlot(std::max(1, std::min(3, g_cfg_slot - 1)));
    if (!StartNet(0, "0.0.0.0", peer)) { Notice("Could not reach that address"); RestorePlayers(); return false; }
    g_sess = 1;
    g_status = "Connecting...";
    return true;
}
void MacroStop();
bool g_puppet_menu = false;
void LeaveSession();
void GoMain();
// leave guard: its own thread, so it still works when the draw thread or the game thread is the one that hangs
// (MenuFrame's 60 s check could not fire in a frozen game: the 11/30 Deck freeze was exactly that, a frozen frame). While a leave
// waits for the front end: no draw frame or no game step for 25 s, or 60 s in total -> the game ends itself, logged.
// A suspended PC (Deck sleep) is not a hang: when this thread itself was stopped the clocks start again.
void LeaveArenaGuard(uint32_t token) {
    std::thread([token] {
        const uint32_t first = Ms(); uint32_t t0 = first, last = t0, resumed = t0;
        for (;;) {
            Sleep(500);
            uint32_t now = Ms();
            if (g_leave_arena_ms.load() != token) return;                 // at the front end, in a new room, or a newer leave has its own guard
            if (now - last > 5000) { t0 += now - last; resumed = now; }   // we were stopped ourselves (suspend): not the game's fault
            last = now;
            if (g_gs_loading.load() && Since(now, g_game_work_ms.load()) < 20000 && now - first < 180000) t0 = now;   // left during a map load that still does its work (up to a minute on a slow PC, no step and no picture meanwhile): the clocks start when it is through
            uint32_t draw = std::max(g_menu_frame_ms.load(), resumed), step = std::max(g_game_step_ms.load(), resumed);
            const char* why = now - t0 > 60000 ? "the arena did not close in 60 s" : Since(now, std::max(draw, t0)) > 25000 && !IsIconic(static_cast<HWND>(app::Window())) ? "the game stopped drawing for 25 s during a leave" : Since(now, std::max(step, t0)) > 25000 ? "the game stopped running for 25 s during a leave" : nullptr;
            if (why) { LOGR("leave: %s, ending the game so the player is never stuck (watchdog)", why); TerminateProcess(GetCurrentProcess(), 3); }
        }
    }).detach();
}
// hang evidence (freeze bug 12/01): the game thread's host stack (module + offset + the nearest RDR.dll export = the recompiled guest function)
// and the guest return addresses left on the guest stack below the esp the rematch teardown started with. Nothing allocates while the thread is stopped.
HANDLE g_game_thread = nullptr;
std::atomic<uint32_t> g_hang_esp{0};   // guest esp when the rematch teardown (SwitchState) began
static std::string NearestExport(uint64_t pc) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(pc), &m) || !m) return "?";
    char path[MAX_PATH] = {}; GetModuleFileNameA(m, path, MAX_PATH);
    const char* nm = std::strrchr(path, '\\'); nm = nm ? nm + 1 : path;
    auto* b = reinterpret_cast<const uint8_t*>(m); uint64_t rva = pc - uint64_t(b);
    std::string best; uint32_t best_rva = 0;
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(b);
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(b + dos->e_lfanew);
    const auto& dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (dd.VirtualAddress && dd.Size) {
        auto* ex = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(b + dd.VirtualAddress);
        auto* fn = reinterpret_cast<const uint32_t*>(b + ex->AddressOfFunctions);
        auto* names = reinterpret_cast<const uint32_t*>(b + ex->AddressOfNames);
        auto* ord = reinterpret_cast<const uint16_t*>(b + ex->AddressOfNameOrdinals);
        for (uint32_t i = 0; i < ex->NumberOfNames; i++) {
            uint32_t f = fn[ord[i]];
            if (f <= rva && f >= best_rva && (f < dd.VirtualAddress || f >= dd.VirtualAddress + dd.Size)) { best_rva = f; best = reinterpret_cast<const char*>(b + names[i]); }
        }
    }
    char o[200]; std::snprintf(o, sizeof(o), "%s+%llX(%s+%llX)", nm, (unsigned long long)rva, best.empty() ? "-" : best.c_str(), (unsigned long long)(rva - best_rva));
    return o;
}
// crash evidence (dev ini crashmem=1, rig only): the crash dump holds no guest memory, so an unhandled exception first writes the guest's committed
// memory (image data, the heap, the stacks) to logs\\crash_guest.bin as records {guest address, size, bytes}; then the normal crash dump runs.
static LPTOP_LEVEL_EXCEPTION_FILTER g_prev_crash_filter = nullptr;
static LONG WINAPI CrashMemFilter(EXCEPTION_POINTERS* e) {
    static std::atomic<bool> done{false};
    if (!done.exchange(true)) {
        auto path = app::ExeDir() / "logs" / "crash_guest.bin";
        HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            static const uint64_t kRanges[][2] = {{0x10000ull, 0x1000000ull}, {0x80000000ull, 0x88000000ull}, {0xD0000000ull, 0xD1000000ull}};
            uint64_t total = 0; DWORD wr = 0;
            for (auto& r : kRanges) {
                for (uint64_t va = r[0]; va < r[1];) {
                    MEMORY_BASIC_INFORMATION mi{};
                    if (!VirtualQuery(kernel::g_base + va, &mi, sizeof(mi)) || !mi.RegionSize) break;
                    uint64_t beg = uint64_t(static_cast<uint8_t*>(mi.BaseAddress) - kernel::g_base), end = std::min<uint64_t>(beg + mi.RegionSize, r[1]);
                    if (beg < va) beg = va;
                    bool ok = mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && mi.Protect != 0;
                    if (ok && end > beg) {
                        uint32_t hdr[2] = {uint32_t(beg), uint32_t(end - beg)};
                        WriteFile(f, hdr, 8, &wr, nullptr);
                        for (uint64_t o = beg; o < end; o += 0x1000000) WriteFile(f, kernel::g_base + o, DWORD(std::min<uint64_t>(0x1000000, end - o)), &wr, nullptr);
                        total += end - beg;
                    }
                    va = std::max<uint64_t>(end, va + 0x1000);
                }
            }
            CloseHandle(f);
            LOGR("crash: guest memory written to logs\\crash_guest.bin (%llu MB) (ini crashmem=1)", (unsigned long long)(total >> 20));
        }
    }
    return g_prev_crash_filter ? g_prev_crash_filter(e) : EXCEPTION_CONTINUE_SEARCH;
}
void CrashMemArm() {   // called once from the first drawn frame (after the host set its own filter)
    static bool armed = false;
    if (armed || !g_crashmem) return;
    armed = true; g_prev_crash_filter = SetUnhandledExceptionFilter(CrashMemFilter);
    LOGR("crash: guest memory capture armed (ini crashmem=1)");
}
static void HangSample(int k) {
    HANDLE t = g_game_thread;
    if (!t) { LOGR("hang sample %d: no game thread handle", k); return; }
    uint64_t pcs[40]; int n = 0;
    if (SuspendThread(t) == DWORD(-1)) { LOGR("hang sample %d: suspend failed %lu", k, GetLastError()); return; }
    CONTEXT c; std::memset(&c, 0, sizeof(c)); c.ContextFlags = CONTEXT_FULL;
    if (GetThreadContext(t, &c)) {
        for (n = 0; n < 40 && c.Rip;) {
            pcs[n++] = c.Rip;
            DWORD64 img = 0; PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &img, nullptr);
            if (!f) { c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp); c.Rsp += 8; continue; }
            void* hd = nullptr; DWORD64 ef = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, c.Rip, f, &c, &hd, &ef, nullptr);
        }
    }
    ResumeThread(t);
    std::string o;
    for (int i = 0; i < n; i++) { o += i ? " < " : ""; o += NearestExport(pcs[i]); }
    LOGR("hang sample %d: game thread host stack: %s", k, o.c_str());
    uint32_t esp = g_hang_esp.load();
    if (k == 0 && esp >= 0x10000u) {   // guest return addresses (a call right before them) below the teardown's esp, outer -> inner
        std::string g; int cnt = 0;
        for (uint32_t a = esp - 4; a > esp - 0x3000 && cnt < 60; a -= 4) {
            uint32_t v = kernel::R32(a);
            if (v < 0x11000u || v > 0x2C0000u) continue;
            bool call = kernel::G<uint8_t>(v - 5) == 0xE8 || (kernel::G<uint8_t>(v - 6) == 0xFF && kernel::G<uint8_t>(v - 5) == 0x15) || (kernel::G<uint8_t>(v - 2) == 0xFF && (kernel::G<uint8_t>(v - 1) & 0xF8) == 0xD0) || (kernel::G<uint8_t>(v - 3) == 0xFF && (kernel::G<uint8_t>(v - 2) & 0x38) == 0x10);
            if (!call) continue;
            char b[24]; std::snprintf(b, sizeof(b), "%s%X@%X", cnt ? " " : "", v, esp - a); g += b; cnt++;
        }
        LOGR("hang sample: guest return addresses below esp %08X: %s", esp, g.c_str());
    }
    uint32_t sm = kernel::R32(0x65B944), slots = sm ? kernel::R32(sm + 8) : 0;
    if (k == 0 && slots >= 0x10000u && slots < 0x87FFF000u) {   // the sound voices still not done 10 s into the stall (the front end's voice close waits for those)
        for (uint32_t i = 0; i < 0x9C0 / 0x34; i++) {
            uint32_t v = slots + i * 0x34, obj = kernel::R32(v + 4), vo = kernel::R32(v);
            if (!obj) continue;
            char nm[17] = {}; for (int j = 0; j < 16; j++) { char ch = char(kernel::G<uint8_t>(obj + uint32_t(j))); nm[j] = ch >= 32 && ch < 127 ? ch : '.'; }
            LOGR("hang sample: voice %u '%s' paused %u repeats %d snd+40 %u | voice %08X: %08X %08X %08X %08X %08X %08X %08X %08X", i, nm, unsigned(kernel::G<uint8_t>(v + 0x10)), int(kernel::R32(v + 0x14)), unsigned(kernel::G<uint8_t>(obj + 0x40)),
                 vo, kernel::R32(vo), kernel::R32(vo + 4), kernel::R32(vo + 8), kernel::R32(vo + 12), kernel::R32(vo + 16), kernel::R32(vo + 20), kernel::R32(vo + 24), kernel::R32(vo + 28));
        }
    }
}
// freeze guard: while the player is in a room or a match, a game that stops drawing or stops stepping for 45 s is frozen for good
// (12/01 rig: the host hung inside the arena teardown of a rematch, picture and game thread both dead, only the relay thread alive). It ends itself,
// logged, so nobody sits in front of a frozen frame that cannot be closed with a pad. Not counted: a minimized window, a suspended PC.
void FreezeGuardStart() {
    static std::atomic<bool> on{false};
    if (on.exchange(true)) return;
    std::thread([] {
        uint32_t last = Ms(), resumed = last, in_since = 0;
        for (;;) {
            Sleep(1000);
            uint32_t now = Ms();
            if (now - last > 5000) resumed = now;   // this thread was stopped too (suspend / debugger): start the clocks again
            last = now;
            if (g_sess == 0) { in_since = 0; continue; }
            if (!in_since) in_since = now;
            uint32_t base = std::max(resumed, in_since);
            uint32_t draw = std::max(g_menu_frame_ms.load(), base), step = std::max(g_game_step_ms.load(), base);
            bool icon = IsIconic(static_cast<HWND>(app::Window())) != 0;
            uint32_t stuck = Since(now, step), undrawn = Since(now, draw);   // the game thread can stamp after this thread read its clock: a plain "now - step" then wraps to 4 billion ms and the guard would end a healthy game
            if (stuck > 1500 && stuck < 180000) {   // (A11: as long as the guard below lets a load run) the others must not call this PC gone while its game thread is only busy (pad packets = presence, and a load sends none)
                TxBusy(stuck);
                static uint32_t told = 0; if (g_cfg_busyword && now - told > 10000) { told = now; LOGR("net: the game thread has not stepped for %u ms in a session: telling the others it is busy, not gone (word %u, send %d, room %d)", stuck, g_busy_tx.load(), g_busy_tx_rc.load(), int(g_room_ready.load())); }
            }
            if (stuck > 10000 && stuck < 16000) HangSample(int((stuck - 10000) / 1000));   // the stuck game thread, sampled ~6 times before the guard ends it
            // (no picture is drawn during a load either: the drawing rule does not count while the game thread does load work without stepping)
            uint32_t idle = std::min(stuck, Since(now, std::max(g_game_work_ms.load(), base)));   // neither a step nor load work (a slow PC's map load took 52 s on 12/13 and was ended as "frozen")
            const char* why = idle > 45000 ? "the game stopped running for 45 s" : stuck > 180000 ? "the game did not get through a load in 3 minutes" : (undrawn > 45000 && !icon && !(stuck > 1500 && idle <= 45000)) ? "the game stopped drawing for 45 s" : nullptr;
            if (why) { LOGR("freeze guard: %s in a session (sess %d; %u ms without a step, %u ms without load work), ending the game so the player is never stuck on a frozen frame (watchdog)", why, int(g_sess), stuck, idle); TerminateProcess(GetCurrentProcess(), 4); }
        }
    }).detach();
}
// leave the session AND the arena: back to the ONLINE menu with a plain reason
void LeaveMatchToMenu(const std::string& why) {
    bool arena = !g_gs_frontend.load();
    LeaveSession();
    if (arena) { uint32_t tk = Ms() | 1u; g_exit_menu = int(tk); g_leave_arena_ms = tk; g_leave_arena_tries = 0; LeaveArenaGuard(tk); }
    GoMain();
    g_status = why;
    Notice(why);
    LOGR("session: %s", why.c_str());
}
// leave watchdog (11/30 leave freeze): a leave must never spin forever. Each LeaveSession arms a 10 s timer; if the
// teardown has not finished by then the process ends itself (logged), so the player is never stuck on a frozen frame.
std::atomic<uint32_t> g_leave_gen{0};
void LeaveWatchdogArm(uint32_t gen) {
    std::thread([gen] {
        Sleep(10000);
        if (g_leave_gen.load() != gen) return;   // finished (or a newer leave re-armed it)
        LOGR("leave: teardown stuck for 10 s, ending the game so it never hangs (watchdog)");
        TerminateProcess(GetCurrentProcess(), 3);
    }).detach();
}
void LeaveSession() {
    AdminReset("the room is left");
    uint32_t lg = (g_leave_gen.fetch_add(2) + 2) | 1u;   // odd = a leave in progress
    g_leave_gen = lg;
    LeaveWatchdogArm(lg);
    if (g_test_hang == 1) { LOGR("test: testhang=1, the session teardown hangs here"); for (;;) Sleep(1000); }
    RestoreOwnRules();
    for (int i = 1; i < kNativeHumans; i++) g_keep_conn[i] = i == g_local || i == g_remote || g_seen[i];
    if (g_puppet_menu) { g_puppet = false; g_puppet_menu = false; }
    if (g_sock != INVALID_SOCKET && g_enabled && g_host && g_local == g_host_slot && g_sess >= 1) {   // tell everybody the host is going (RDG1 cmd 2)
        GamePacket gp{};
        gp.magic = kGameMagic; gp.slot = uint8_t(g_host_slot); gp.cmd = 2; gp.b = Ms() | 1u;
        for (int i = 0; i < 4; i++) Tx(&gp, sizeof(gp));
    }
    if (g_sock != INVALID_SOCKET && g_relay && !g_lobby_token.empty()) LobbySend(8, 0, "{\"token\":\"" + g_lobby_token + "\"}");
    g_enabled = false;
    g_gen++;
    if (g_sock != INVALID_SOCKET) { closesocket(g_sock); g_sock = INVALID_SOCKET; }
    if (g_local_host) { Sleep(350); LocalRelayStop(); NatClose(); g_local_host = false; }   g_jc_cache.clear();   // the leave packets are forwarded first
    MacroStop();
    RestorePlayers();
    g_sess = 0;
    g_status = "Offline";
    g_force_sb = false;
    g_join_password.clear();
    for (auto& l : g_left) l = false;
    if (!g_host) { g_srv_seat = false; g_srv_house = false; g_host_slot = 0; }   // the next room says again who its host is
    ResetSessionState();
    g_leave_gen.fetch_add(1);   // even = done: the watchdog stands down
    LOGR("menu: left the session");
}

// ---- macro: scripted pad presses that walk the game's own menus ----
struct MStep { uint32_t start, hold; uint16_t btn; uint8_t a; };
std::vector<MStep> g_macro;
size_t g_mi = 0;
bool g_macro_on = false, g_macro_pressing = false;
int g_macro_role = 0;           // 1 host (timeline), 2 client (follows the host's A presses)
uint32_t g_macro_t0 = 0, g_macro_press_end = 0, g_macro_resume = 0;
int g_host_edges = 0;
bool g_host_a_prev = false;
struct ClEvt { int edge; uint32_t delay; };
std::vector<ClEvt> g_cl_events;
std::vector<uint32_t> g_cl_due;  // absolute times a client A press is due
uint32_t g_macro_log = 0, g_cl_t0 = 0;
const uint8_t kA = 0xFF;
void MacroStop() { g_macro_on = false; g_macro_pressing = false; g_macro_role = 0; }
bool g_macro_off = false;
void HostRematch();
void HostEndMatch();   // net.cpp: host NEW MATCH = MATCH OVER + 12 s countdown, then the rematch
void HostLateJoin(uint32_t mask, bool left = false);
static const char* kMapNamesBuiltin[14] = {"Twin Rocks", "Desert Fortress", "Widows Patch", "The Bridge", "Fairground", "Sunset Canyon", "Broken Creek", "The Ranch", "The Mine", "Ghost Town", "Fallen Creek (snow)", "Mansion Grounds", "The Mansion (indoors)", "The Coliseum"};
static const char* MapName(int i) { i = std::max(0, std::min(13, i)); const char* n = ContentName(1, i); return n ? n : kMapNamesBuiltin[i]; }
constexpr int kMacroMap = 0;   // the level is set in CommitSession now (the poster page did not take injected presses)
bool g_mp_active = false;   // the map pick is pressing: the host's menu gate must not eat the presses
void MacroStartHost() {
    if (g_macro_off) return;
    // jmatch.txt, timed from the host's own START: LEFT to Showdown, then the same A presses the test rig used
    g_macro.clear();
    g_macro.push_back({600, 300, 0x0004, 0});  // D-pad left: the Showdown entry
    uint32_t t[] = {3000, 7700, 11700, 17200, 21900};
    for (uint32_t x : t) g_macro.push_back({x, 220, 0, kA});
    g_mi = 0;
    g_macro_t0 = Ms();
    g_macro_on = true;
    g_macro_pressing = false;
    g_macro_role = 1;
    g_macro_resume = 0;
    LOGR("macro: host script started");
}
void MacroStartRematch() {
    g_macro.clear();
    g_macro_t0 = Ms();
    g_macro_on = true;
    g_macro_pressing = false;
    g_macro_role = 3;
    LOGR("macro: rematch pulse script started");
}
void MacroStartClient() {
    if (g_macro_off) return;
    g_cl_events = {{2, 3000}, {3, 2000}};
    g_cl_due.clear();
    g_cl_t0 = 0;
    g_host_edges = 0;
    g_host_a_prev = false;
    g_macro_t0 = Ms();
    g_macro_on = true;
    g_macro_pressing = false;
    g_macro_role = 2;
    LOGR("macro: client script started");
}
void MacroObserve(int port, const input::Pad& rp) {
    if (!g_macro_on || g_macro_role != 2 || port != 0) return;
    bool a = rp.analog[0] > 128;
    if (a && !g_host_a_prev) {
        g_host_edges++;
        for (auto& e : g_cl_events) if (e.edge == g_host_edges) g_cl_due.push_back(Ms() + e.delay);
        LOGR("macro: host A press #%d", g_host_edges);
    }
    g_host_a_prev = a;
}
void MacroUndo() { if (g_macro_on && g_macro_role == 1 && g_macro_pressing) { g_macro_pressing = false; g_macro_resume = Ms() + 150; } }
void MacroInject(input::Pad& p, bool gt) {
    if (gt) { static uint32_t ls = 0xFFFFFFFF; static int lsc = -1; uint32_t st = kernel::R32(SYM(CurrentState)); int sc = int(input::GetScreen()); if (st != ls || sc != lsc) { ls = st; lsc = sc; LOGR("menu state: screen %d state %08X", sc, st); } }
    if (!g_macro_on || !gt) return;
    uint32_t now = Ms();
    bool play = input::GetScreen() == input::Screen::Play;
    if (play && now - g_macro_t0 > 8000) { LOGR("macro: in play, script done"); MacroStop(); if (g_sess) g_sess = 2; return; }
    if (now - g_macro_t0 > 150000) { LOGR("macro: gave up (150 s)"); MacroStop(); return; }
    // pulse trains: every native Showdown page advances on A, and an extra A on a page that already took it does nothing, so
    // the host presses A every 2.8 s (first LEFT, to the Showdown entry) and the client every 2.8 s offset by 1.4 s (its
    // character pick) until the match is in play. No page needs to be recognised.
    uint32_t t = now - g_macro_t0;
    // the host's pulse presses Start instead of A while the page shows "press start" (the character and level pages start
    // the match on Start; A only picks a character there) - the same choice the keyboard's Enter makes
    auto pulse = [&](bool host) {
        static bool use_start = false;
        static bool was_on = false;
        if (!was_on) use_start = host && input::StartPromptNow();
        was_on = true;
        if (use_start) p.buttons |= uint16_t(1u << 4);
        else p.analog[0] = kA;
    };
    static bool h_on = false, c_on = false;
    if (g_macro_role == 3) {   // rematch: only dismiss the pre-match instruction page(s) until the arena is in play
        if (t >= 1500 && (t - 1500) % 2200 < 320) { if (input::StartPromptNow()) p.buttons |= uint16_t(1u << 4); else p.analog[0] = kA; }
        return;
    }
    if (g_macro_role == 1) {
        if (t >= 600 && t < 900) p.buttons |= 0x0004;
        bool on = t >= 3000 && (t - 3000) % 2200 < 320;
        {   // map pick: once the character page is gone the poster page is up; hold the pulses and press RIGHT <map> times
            // the first Start pulse on the character page opens the level page: from then on only the map pick may press
            static bool mp_started = false; static uint32_t mp_gen = 0, mp_start_ms = 0;
            if (mp_gen != g_macro_t0) { mp_gen = g_macro_t0; mp_started = false; g_char_left_ms = 0; }
            if (kMacroMap > 0 && !mp_started && on && input::StartPromptNow()) {
                mp_started = true; mp_start_ms = now; g_char_left_ms = now;
                LOGR("macro: Start pressed on the character page, map pick %d starts", kMacroMap);
            }
            // frame-counted (a page change stalls the game thread ~2 s, so wall-clock timing missed presses):
            // wait for 100 consecutive steady polls after the character page, then RIGHT x map: 8 polls down, 40 up
            static uint32_t last_call = 0, steady = 0, mp_step = 0; static int mp_done = 0;
            if (!g_char_left_ms) { steady = 0; mp_step = 0; mp_done = 0; g_mp_active = false; }
            else {
                if (now - last_call > 300) steady = 0; else steady++;
                last_call = now;
                g_mp_active = mp_done < kMacroMap;
                if (mp_done < kMacroMap) {
                    if (now - mp_start_ms >= 250) on = false;   // no more pulses: a 2nd Start would begin the match before the pick
                    static uint32_t mp_t0 = 0;
                    if (steady < 100) mp_t0 = 0;
                    else {
                        if (!mp_t0) mp_t0 = std::max(now, mp_start_ms + 4000);   // the level page needs ~4 s after Start before it takes input
                        if (now < mp_t0) goto mp_wait;
                        uint32_t el = now - mp_t0;
                        {   // a real RIGHT key event: the level page answered the keyboard but not the injected pad bit
                            static bool kd = false;
                            bool want = el >= 2500 && (el - 2500) % 900 < 150;
                            if (want && !kd) { keybd_event(VK_RIGHT, 0x4D, KEYEVENTF_EXTENDEDKEY, 0); kd = true; }
                            if (!want && kd) { keybd_event(VK_RIGHT, 0x4D, KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP, 0); kd = false; }
                        }
                        if (el >= 2500 + 900) { mp_t0 = now - 2500; mp_done++; LOGR("macro: map pick RIGHT %d/%d", mp_done, kMacroMap); }
                    }
                    mp_wait:;
                } else if (kMacroMap > 0 && steady < 160) on = false;   // let the page settle before the A pulses resume
            }
        }
        if (on) { bool us = input::StartPromptNow(); if (us) p.buttons |= uint16_t(1u << 4); else p.analog[0] = kA; if (!h_on || us) { static uint32_t ll = 0; if (Ms() - ll > 900) { ll = Ms(); LOGR("macro: host pulse (%s)", us ? "Start" : "A"); } } }
        h_on = on;
    } else if (g_macro_role == 2) {
        // the client's pick comes once the host has walked the desk, poster and roster pages (three A presses)
        if (g_host_edges >= 3) {
            if (!g_cl_t0) g_cl_t0 = now + 1400;
            bool on = now >= g_cl_t0 && (now - g_cl_t0) % 2800 < 240;
            if (kMacroMap > 0 && g_host_edges == 5) on = false;   // the host is choosing the map: a client A would start the match early
            if (on) { p.analog[0] = kA; if (!c_on) LOGR("macro: client A pulse"); }
            c_on = on;
        }
    }
    (void)pulse;
}

// ---- input ----
uint32_t g_padp_frame = 0;        // this frame's pad button-down events (PollIn), for the hotkeys read while the menu is closed
bool g_ktap_frame[256] = {};      // this frame's key taps that the state sample never showed
uint32_t g_tap_saved = 0;         // presses taken from an event that state sampling would have lost (rig\menu.txt "taps")
struct In {
    bool up = false, down = false, left = false, right = false, ok = false, back = false, x = false, y = false, start = false, lb = false, rb = false;
    bool click = false, rclick = false, moved = false;
    float mx = 0, my = 0;
    std::string typed;   // keyboard text for a text field
    bool bs = false, enter = false, esc = false;
};
In PollIn(bool want_text) {
    In in;
    static uint32_t pprev = 0, dir_t[4] = {}, dir_first[4] = {}, kpend_ms[256] = {};
    static uint8_t kpend[256] = {};       // presses the key STATE showed whose key message has not come yet
    static bool kprev[256] = {};
    static POINT mprev{-1, -1};
    bool fg = input::FgOurs();
    // a press counts when the button went DOWN since the last poll (SDL button event / key message), not only when
    // this frame's sample differs from the last one: a tap shorter than one slow frame was lost.
    uint32_t padp = 0;
    uint32_t pad = input::MenuPadPoll(&padp);
    padp &= ~pprev;                       // held at the last poll already: that press was taken then
    bool k[256] = {}, kt[256] = {};
    uint32_t now = Ms();
    for (int i = 8; i < 256; i++) {
        int msgs = input::TakeKeyDown(i);
        if (!fg) { kpend[i] = 0; continue; }
        k[i] = input::AsyncDown(i);
        // One press = one key message, and the state may or may not show it. A press the state showed waits here for its message, however late the
        // window thread delivers it (v32 gate 12/02, keyboard walk on a loaded PC: a message 150+ ms late counted the same press twice);
        // only a message with no such press waiting is a tap the state never showed.
        if (kpend[i] && now - kpend_ms[i] > 2000) kpend[i] = 0;
        if (k[i] && !kprev[i]) { if (kpend[i] < 8) kpend[i]++; kpend_ms[i] = now; }
        int matched = std::min(msgs, int(kpend[i]));
        kpend[i] = uint8_t(kpend[i] - matched);
        if (msgs > matched) { kt[i] = true; g_tap_saved++; }
    }
    if (padp & ~pad) g_tap_saved++;
    {   // said in the log: on a player's PC this line is the proof that a tap was shorter than a frame
        static uint32_t said = 0;
        if (g_tap_saved != said) { said = g_tap_saved; LOGR("menu: a short tap was taken from its button-down event (%u so far, pad %X)", said, padp & ~pad); }
    }
    g_padp_frame = padp;
    std::memcpy(g_ktap_frame, kt, sizeof(kt));
    auto kp = [&](int v) { return (k[v] && !kprev[v]) || kt[v]; };
    bool wasd = !want_text;   // the recomp PC binds (the Deck's Steam Input sends these keys); in a text field letters type
    bool held[4] = {(pad & 1) || k[VK_UP] || (wasd && k['W']), (pad & 2) || k[VK_DOWN] || (wasd && k['S']), (pad & 4) || k[VK_LEFT] || (wasd && k['A']), (pad & 8) || k[VK_RIGHT] || (wasd && k['D'])};
    bool* out[4] = {&in.up, &in.down, &in.left, &in.right};
    bool tapd[4] = {(padp & 1) || kt[VK_UP] || (wasd && kt['W']), (padp & 2) || kt[VK_DOWN] || (wasd && kt['S']), (padp & 4) || kt[VK_LEFT] || (wasd && kt['A']), (padp & 8) || kt[VK_RIGHT] || (wasd && kt['D'])};
    for (int d = 0; d < 4; d++) {
        if (!held[d]) { dir_first[d] = 0; if (tapd[d]) *out[d] = true; continue; }
        if (!dir_first[d]) { dir_first[d] = now; dir_t[d] = now; *out[d] = true; }
        else if (now - dir_first[d] > 380 && now - dir_t[d] > 90) { dir_t[d] = now; *out[d] = true; }
    }
    auto pe = [&](uint32_t bit) { return ((pad | padp) & bit) && !(pprev & bit); };
    in.ok = pe(16) || kp(VK_RETURN);
    in.back = pe(32) || kp(VK_ESCAPE);
    in.x = pe(64);
    in.y = pe(128);
    in.start = pe(256);
    in.lb = pe(1024);
    in.rb = pe(2048);
    in.enter = kp(VK_RETURN);
    in.esc = kp(VK_ESCAPE);
    in.bs = kp(VK_BACK);
    if (!want_text && kp(VK_BACK)) in.back = true;
    if (wasd) {   // Space = A, E = B, F = X, R = Y
        if (kp(VK_SPACE)) in.ok = true;
        if (kp('E')) in.back = true;
        if (kp('F')) in.x = true;
        if (kp('R')) in.y = true;
    }
    input::MenuText(want_text);
    if (want_text) {   // the characters the window got (WM_CHAR): every keyboard layout, the Deck's STEAM + X keyboard, the rig's key messages
        in.typed = input::TakeMenuTyped();
        if (fg && k[VK_CONTROL] && kp('V')) { std::string cb = GetClipboardText(); for (char c : cb) if (uint8_t(c) >= 32 && uint8_t(c) < 127 && in.typed.size() < 64) in.typed += c; }
    }
    if (fg && input::RealFocus()) {   // the real cursor: never under rigctl with the window in the background
        POINT mp;
        HWND w = GetForegroundWindow();
        RECT rc;
        if (GetCursorPos(&mp) && ScreenToClient(w, &mp) && GetClientRect(w, &rc) && rc.right > 0) {
            ImVec2 disp = ImGui::GetIO().DisplaySize;
            in.mx = float(mp.x) * disp.x / float(rc.right);
            in.my = float(mp.y) * disp.y / float(rc.bottom);
            in.moved = std::abs(mp.x - mprev.x) + std::abs(mp.y - mprev.y) > 3;
            if (in.moved) mprev = mp;
        }
        in.click = kp(VK_LBUTTON);
        in.rclick = kp(VK_RBUTTON);
    }
    pprev = pad | padp;
    std::memcpy(kprev, k, sizeof(kprev));
    return in;
}

// ---- menu model ----
struct Item {
    std::string label, value;
    bool enabled = true, header = false, adjustable = false;
    std::function<void()> act;
    std::function<void(int)> adj;
    std::vector<std::string> cols;   // table row: cols[0] = "L" if locked, then name, map, mode, players, ping, region
    ImVec2 a{}, b{};  // layout rect
};
std::vector<Item> g_items;

// a text field (v40: the on-screen keyboard is gone; a hardware keyboard is assumed). The text
// comes from the window's WM_CHAR (any real keyboard, the Deck's STEAM + X keyboard, a paste). Enter / pad A / Start = done, Esc / pad B / Select = cancel.
std::string g_txt_title, g_txt_buf;
size_t g_txt_max = 20;
bool g_txt_codes = false;
std::function<void(const std::string&)> g_txt_done;
std::function<void()> g_txt_cancel;   // set after OpenText by a field whose cancel means something (OpenText clears it)
std::string GetClipboardText() {
    std::string r;
    if (OpenClipboard(nullptr)) { HANDLE h = GetClipboardData(CF_TEXT); if (h) { const char* p = static_cast<const char*>(GlobalLock(h)); if (p) { r = p; GlobalUnlock(h); } } CloseClipboard(); }
    return r;
}
void SetClipboardText(const std::string& t) {
    if (!OpenClipboard(nullptr)) return;
    EmptyClipboard();
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, t.size() + 1);
    if (h) { char* p = static_cast<char*>(GlobalLock(h)); std::memcpy(p, t.c_str(), t.size() + 1); GlobalUnlock(h); SetClipboardData(CF_TEXT, h); }
    CloseClipboard();
}
void OpenText(const std::string& title, const std::string& cur, size_t max, bool upper, std::function<void(const std::string&)> done) {
    g_scr_prev = g_scr;
    g_scr = Scr::Text;
    g_txt_title = title;
    g_txt_buf = cur;
    g_txt_max = max;
    g_txt_codes = upper;
    g_txt_done = std::move(done);
    g_txt_cancel = nullptr;
    input::MenuText(true); input::TakeMenuTyped();   // nothing typed before it opened
}

std::string MapNameForMeta() { std::string m = MapName(std::max(0, std::min(13, g_map_pick))); while (!m.empty() && m.back() == '?') m.pop_back(); return m; }
std::string RuleHpText() { return g_rule_hp > 0 ? std::to_string(int(g_rule_hp / 150.f * 100.f + 0.5f)) + "%" : "100% (default)"; }
std::string Num(int v, const char* zero) { return v <= 0 ? zero : std::to_string(v); }
int PeerCount() {
    int n = 1;
    for (int i = 0; i < kMaxSlots; i++) if (i != g_local && g_seen[i] && QuietMs(i) < 4000) n++;
    return n;
}
bool PeerMismatch() {
    for (int i = 0; i < kMaxSlots; i++) if (i != g_local && g_peer_ver[i] && g_peer_ver[i] != kVersion) return true;
    return false;
}
void CloseMenu() { g_scr = Scr::Closed; }
void GoMain() { g_scr = Scr::Main; g_sel = 0; g_scroll = 0; }
void GoHostSetup() { g_scr = Scr::HostSetup; g_sel = 0; g_scroll = 0; }
void GoBrowse() { g_scr = Scr::Browse; g_sel = 0; g_scroll = 0; LoadServers(); RefreshBrowse(); }
void GoSettings() { g_scr_prev = g_scr; g_scr = Scr::Settings; g_sel = 0; g_scroll = 0; }
void GoLobby();
// Back out of SETTINGS: where the player is decides, not a remembered screen (the on-screen keyboard shares g_scr_prev, so after editing the name
// in a match BACK landed on the MAIN menu with the match still running: suite_ui UIM, 11/30)
void SettingsBack() { IniSave(); g_sel = 0; g_scroll = 0; if (g_sess == 2) g_scr = Scr::Pause; else if (g_sess == 1) GoLobby(); else g_scr = Scr::Main; }
void GoLobby() { g_scr = Scr::Lobby; g_sel = 0; g_scroll = 0; }
std::string g_ini_joincode;
void JoinByCode(const std::string& c) {   // a host-on-this-PC join code (or a 6-letter relay room code)
    if (c.empty()) return;
    std::vector<std::string> cands;
    if (c.size() > 8 && DecodeJoinCode(c, cands)) {   // try the LAN address, then the public one
        for (auto& a : cands) { Rq q; if (q.Open(a, 450) && q.Hello()) { LOGR("join code: reached %s", a.c_str()); if (StartJoinRelay(0, "", "Host", "", a)) GoLobby(); return; } }
        Notice("Could not reach that host (wrong code? the host may be closed or behind a router that needs a port forward)");
        return;
    }
    if (c.size() > 8) { Notice("That join code does not look right"); return; }
    if (StartJoinRelay(0, c, "code " + c, "")) GoLobby();
}
void GoPause() { g_scr = Scr::Pause; g_sel = 0; g_scroll = 0; }
void HostStart();
// a bought item takes effect in the game (the game thread picks the pending values up)
void ApplyPurchase(const std::string& id) {
    if (id == "ammo_revolver") g_add_ammo += 24;
    else if (id == "ammo_rifle") g_add_ammo += 12;
    else if (id == "health_tonic") g_adm_action = 2;
    else if (id == "wpn_scattergun" && g_wid_scattergun >= 0) g_give_weapon = g_wid_scattergun;
    else if (id == "wpn_repeater" && g_wid_repeater >= 0) g_give_weapon = g_wid_repeater;
    else if (id == "dynamite" && g_wid_dynamite >= 0) g_give_weapon = g_wid_dynamite;
    LOGR("shop: applied %s", id.c_str());
}

Item Hdr(const std::string& t) { Item i; i.label = t; i.header = true; i.enabled = false; return i; }
Item Btn(const std::string& l, std::function<void()> act, bool en = true, const std::string& v = "") { Item i; i.label = l; i.value = v; i.act = std::move(act); i.enabled = en; return i; }
Item IntRow(const std::string& l, int& v, int lo, int hi, int step, std::string (*fmt)(int)) {
    Item i; i.label = l; i.adjustable = true;
    i.value = fmt ? fmt(v) : std::to_string(v);
    int* pv = &v;
    i.adj = [pv, lo, hi, step](int d) { *pv = std::max(lo, std::min(hi, *pv + d * step)); IniSave(); };
    return i;
}
Item BoolRow(const std::string& l, bool& v) {
    Item i; i.label = l; i.adjustable = true; i.value = v ? "ON" : "OFF";
    bool* pv = &v;
    i.adj = [pv](int) { *pv = !*pv; IniSave(); };
    i.act = [pv] { *pv = !*pv; IniSave(); };
    return i;
}
Item TextRow(const std::string& l, std::string& v, size_t max, bool upper, bool hide = false) {
    Item i; i.label = l;
    i.value = hide ? (v.empty() ? "(none)" : std::string(v.size(), '*')) : (v.empty() ? "(none)" : v);
    std::string* pv = &v;
    std::string title = l;
    i.act = [pv, title, max, upper] { OpenText(title, *pv, max, upper, [pv](const std::string& s) { *pv = s; IniSave(); }); };
    return i;
}
std::string FmtPct(int v) { return std::to_string(v) + "%"; }
std::string FmtDist(int v) { return v <= 0 ? "any" : std::to_string(v) + " m"; }
std::string FmtKills(int v) { return v <= 0 ? "off" : std::to_string(v); }
std::string FmtTime(int v) { return v <= 0 ? "off" : std::to_string(v) + " min"; }
std::string FmtHp(int v) { return std::to_string(v) + "%"; }
std::string FmtDmg(int v) { char b[16]; std::snprintf(b, sizeof(b), "x%.2f", double(v) / 100.0); return b; }

// rule rows share the globals: hp is kept in game units (150 = 100%), damage as a float
int g_ui_hp = 100, g_ui_dmg = 100;
void SyncRuleUi() { g_ui_hp = g_rule_hp > 0 ? int(g_rule_hp / 150.f * 100.f + 0.5f) : 100; g_ui_dmg = int(g_rule_dmg * 100.f + 0.5f); }
void ApplyRuleUi() { g_rule_hp = g_ui_hp == 100 ? 0.f : 150.f * float(g_ui_hp) / 100.f; g_rule_dmg = float(g_ui_dmg) / 100.f; }
// ---- game modes ----
// A mode may cap the room (Duel = 2 seats, no bots). That is laid OVER the host's own Max players / bots setting, which waits in g_base_* and comes back with the next mode
// (it used to be written into the setting: Duel then Deathmatch left a 2-seat room with no bots). The ini always holds the host's own values.
void ModeSeats(const ModeDef& d) {
    if (g_base_maxp >= 0) { g_cfg_maxp = g_base_maxp; g_base_maxp = -1; }
    if (g_base_fill >= 0) { g_cfg_fill = g_base_fill; g_base_fill = -1; }
    if (d.maxp >= 2 && d.maxp < g_cfg_maxp) { g_base_maxp = g_cfg_maxp; g_cfg_maxp = std::max(2, std::min(kMaxSlots, d.maxp)); }
    if (d.bots >= 0 && (d.bots > 0) != (g_cfg_fill != 0)) { g_base_fill = g_cfg_fill; g_cfg_fill = d.bots > 0 ? 1 : 0; }
}
void LoadModes() {
    if (!g_modes.empty()) return;
    auto add = [](const char* nm, const char* ds, int kills, int time, int teams, int lives, int ff, int maxp, int bots) {
        ModeDef d; d.name = nm; d.desc = ds; d.kills = kills; d.time = time; d.teams = teams; d.lives = lives; d.ff = ff; d.maxp = maxp; d.bots = bots; g_modes.push_back(d);
    };
    add("Deathmatch", "Free for all: first to 10 kills", 10, 0, 0, 0, -1, -1, -1); g_modes.back().pu = 1;
    add("Team Deathmatch", "RED against BLUE (seats alternate): team kills add up, no friendly fire", 20, 0, 2, 0, 0, -1, -1); g_modes.back().pu = 1;
    add("Last Man Standing", "Three lives each; the match ends when only one player has lives left", 0, 0, 0, 3, -1, -1, -1); g_modes.back().pu = 1;
    add("Duel", "One on one, first to 5 kills", 5, 0, 0, 0, -1, 2, 0); g_modes.back().pu = 0;
    add("Bounty Hunter", "Showdown's classic: first to a $3000 bounty (6 kills x $500), pickups on", 6, 0, 0, 0, -1, -1, -1); g_modes.back().pu = 1;
    add("Sundown", "Showdown's timed mode: 5 minutes, the most kills when the sun sets wins", 0, 5, 0, 0, -1, -1, -1); g_modes.back().pu = 1;
    add("Poker Showdown", "Showdown's poker pot: every kill drops a card; five cards make a hand", 8, 0, 0, 0, -1, -1, -1); g_modes.back().pu = 2;
    std::error_code ec;
    for (auto& e : std::filesystem::directory_iterator(app::ExeDir() / "modes", ec)) {
        if (e.path().extension() != ".ini") continue;
        ModeDef d; d.name = e.path().stem().string(); d.desc = "Custom mode (modes folder)";
        std::ifstream f(e.path()); std::string l;
        while (std::getline(f, l)) {
            while (!l.empty() && (l.back() == '\r' || l.back() == '\n')) l.pop_back();
            if (l.empty() || l[0] == ';' || l[0] == '#') continue;
            size_t q = l.find('='); if (q == std::string::npos) continue;
            std::string k = Trim(l.substr(0, q)), v = Trim(l.substr(q + 1)); int iv = std::atoi(v.c_str());
            if (k == "name") d.name = v.substr(0, 32); else if (k == "description") d.desc = v.substr(0, 90);
            else if (k == "kills") d.kills = iv; else if (k == "time") d.time = iv; else if (k == "teams") d.teams = iv == 2 ? 2 : 0;
            else if (k == "lives") d.lives = iv; else if (k == "ff") d.ff = iv; else if (k == "hp") d.hp = iv; else if (k == "dmg") d.dmg = iv;
            else if (k == "bots" || k == "fill") d.bots = iv; else if (k == "maxp") d.maxp = iv;
        }
        if (!d.name.empty() && g_modes.size() < 24) g_modes.push_back(d);
    }
    for (size_t i = 0; i < g_modes.size(); i++) if (g_modes[i].name == g_mode_name) g_mode_idx = int(i);
    ModeSeats(g_modes[size_t(g_mode_idx)]);
}
void ApplyMode(int idx) {
    LoadModes();
    if (idx < 0 || idx >= int(g_modes.size())) return;
    g_mode_idx = idx; const ModeDef& d = g_modes[size_t(idx)]; g_mode_name = d.name;
    g_rule_teams = d.teams; g_rule_lives = d.lives; g_rule_ff = d.ff;
    if (d.kills >= 0) g_rule_kills = d.kills;
    if (d.time >= 0) g_rule_time = d.time;
    if (d.hp > 0) g_rule_hp = 150.f * float(d.hp) / 100.f;
    if (d.dmg > 0) g_rule_dmg = float(d.dmg) / 100.f;
    if (d.pu >= 0) g_rule_powerups = d.pu;
    ModeSeats(d);
    LOGR("mode: '%s' kills_to_win=%d time=%d teams=%d lives=%d ff=%d powerups=%d max players %d fill %d", d.name.c_str(), g_rule_kills, g_rule_time, g_rule_teams, g_rule_lives, g_rule_ff, g_rule_powerups, g_cfg_maxp, g_cfg_fill);
    IniSave();
}
void RuleRows(std::vector<Item>& v) {
    SyncRuleUi();
    v.push_back(IntRow("Kills to win", g_rule_kills, 0, 50, 1, nullptr));
    v.back().value = FmtKills(g_rule_kills);
    v.push_back(IntRow("Time limit", g_rule_time, 0, 60, 1, nullptr));
    v.back().value = FmtTime(g_rule_time);
    v.push_back(IntRow("Health", g_ui_hp, 25, 400, 25, nullptr));
    v.back().value = FmtHp(g_ui_hp);
    { auto a = v.back().adj; v.back().adj = [a](int d) { a(d); ApplyRuleUi(); IniSave(); }; }
    v.push_back(IntRow("Damage", g_ui_dmg, 25, 400, 25, nullptr));
    v.back().value = FmtDmg(g_ui_dmg);
    { auto a = v.back().adj; v.back().adj = [a](int d) { a(d); ApplyRuleUi(); IniSave(); }; }
    {   // ONE bots setting (replaces 'Bots fill empty slots' 0-3 + 'Extra bots (up to 8 actors)' 0-4)
        Item b; b.label = "Fill empty seats with bots"; b.adjustable = true;
        b.value = g_cfg_fill == 1 ? "ON (up to Max players)" : g_cfg_fill == 2 ? "ON (" + std::to_string(g_leg_bots + g_leg_extras) + " from old settings)" : "OFF";
        b.adj = [](int) { g_cfg_fill = g_cfg_fill ? 0 : 1; g_leg_bots = g_leg_extras = 0; IniSave(); };
        b.act = [] { g_cfg_fill = g_cfg_fill ? 0 : 1; g_leg_bots = g_leg_extras = 0; IniSave(); };
        v.push_back(b);
    }
    v.push_back(IntRow("Bot difficulty", g_rule_botdiff, 0, 2, 1, [](int d) -> std::string { return d == 0 ? "Easy (bots have half health)" : d == 2 ? "Hard (bots have 1.5x health)" : "Normal (same health as players)"; }));
}

void GoShop();
void GoQuests();
void StartStory(int slot);
struct StoryLevel { const char* label; const char* file; };
const StoryLevel kStory[] = {
    {"Bridge", "lvl_bridge"}, {"Fort", "lvl_fort"}, {"Ghost town", "lvl_ghost"}, {"Coach", "lvl_coach"}, {"Saloon", "lvl_saloon"},
    {"Sher70 town", "lvl_sher70"}, {"Woods", "lvl_woods"}, {"Ranch", "lvl_ranch"}, {"Train", "lvl_train"}, {"Brimstone (tomb)", "lvl_tomb"},
    {"Mission msn", "lvl_msn"}, {"Canyon msncyn", "lvl_msncyn"}, {"Gunsmoke", "lvl_gunsmoke"}, {"Cemetery", "lvl_cemetery"}, {"Barfight", "lvl_barfight"}, {"Royale", "lvl_royale"}, {nullptr, nullptr}};
bool HaveChar() { std::lock_guard l(g_char_lock); return g_my_char.valid; }
void ShopRefresh() {
    JobPush(24, "", [](const std::string& body, uint8_t type) {
        std::vector<ShopItem> v;
        if (type == 24) for (auto& o : SplitObjects(body, "items")) {
            ShopItem it; double d; std::string s;
            if (JStr(o, "id", s)) it.id = s;
            if (JStr(o, "name", s)) it.name = s;
            if (JNum(o, "price", d)) it.price = int(d);
            if (JNum(o, "level", d)) it.level = int(d);
            it.locked = o.find("\"locked\":true") != std::string::npos || o.find("\"locked\": true") != std::string::npos;
            if (!it.id.empty()) v.push_back(it);
        }
        std::lock_guard l(g_rpg_ui_lock);
        g_shop = v;
        if (type != 24) g_rpg_msg = "Shop not available";
    });
}
void QuestRefresh() {
    JobPush(30, "", [](const std::string& body, uint8_t type) {
        std::vector<QuestRow> v;
        if (type == 30) for (auto& o : SplitObjects(body, "quests")) {
            QuestRow q; double d; std::string s;
            if (JStr(o, "id", s)) q.id = s;
            if (JStr(o, "title", s)) q.title = s;
            if (JNum(o, "xp", d)) q.xp = int(d);
            if (JNum(o, "level", d)) q.level = int(d);
            if (JNum(o, "progress", d)) q.progress = int(d);
            if (JNum(o, "count", d)) q.count = int(d);
            q.locked = o.find("\"locked\":true") != std::string::npos;
            q.active = o.find("\"active\":true") != std::string::npos;
            if (!q.id.empty()) v.push_back(q);
        }
        std::lock_guard l(g_rpg_ui_lock);
        g_quests = v;
        if (type != 30) g_rpg_msg = "Quests not available";
    });
}
void GoShop() { g_rpg_back = g_scr == Scr::Shop || g_scr == Scr::Quests ? g_rpg_back : g_scr; g_scr = Scr::Shop; g_sel = 0; g_scroll = 0; { std::lock_guard l(g_rpg_ui_lock); g_rpg_msg.clear(); } ShopRefresh(); }
void GoQuests() { g_rpg_back = g_scr == Scr::Shop || g_scr == Scr::Quests ? g_rpg_back : g_scr; g_scr = Scr::Quests; g_sel = 0; g_scroll = 0; { std::lock_guard l(g_rpg_ui_lock); g_rpg_msg.clear(); } QuestRefresh(); }


bool g_br_dirty = false;
void JoinRow(const RoomInfo& rc) {
    auto go = [rc](const std::string& pw) { if (StartJoinRelay(rc.id, "", rc.name, pw, rc.owner)) { AddHistory(rc); GoLobby(); } };
    if (rc.locked) OpenText("Room password", "", 12, false, go); else go("");
}
// a row passes the tab + filters?
bool BrShow(const RoomInfo& r) {
    if (g_br_tab == 0 && r.lan) return false;
    if (g_br_tab == 3 && !r.lan) return false;
    if (g_br_tab == 1 && !IsFav(r)) return false;
    if (g_br_tab == 2) { bool in = false; for (auto& h : g_hist) if (h == RoomKey(r)) in = true; if (!in) return false; }
    if (g_br_hide_full && r.players >= r.max) return false;
    if (g_br_hide_empty && r.players + r.bots <= 0 && !r.builtin) return false;
    if (g_br_hide_locked && r.locked) return false;
    if (!g_br_mode.empty() && r.mode != g_br_mode) return false;
    if (!g_br_map.empty() && r.map != g_br_map) return false;
    if (g_br_mine && !g_br_master_ver.empty() && !r.version.empty() && r.version != g_br_master_ver) return false;
    return true;
}
std::string Trunc(const std::string& t, float maxw) {
    if (ImGui::CalcTextSize(t.c_str()).x <= maxw) return t;
    std::string o = t;
    while (o.size() > 1 && ImGui::CalcTextSize((o + "..").c_str()).x > maxw) o.pop_back();
    return o + "..";
}
std::string CycleSeen(const std::string& cur, int d, bool map) {
    std::vector<std::string> vals{""};
    { std::lock_guard lk(g_rooms_lock); for (auto& r : g_rooms) { const std::string& v = map ? r.map : r.mode; if (!v.empty() && std::find(vals.begin(), vals.end(), v) == vals.end()) vals.push_back(v); } }
    size_t i = 0;
    for (size_t k = 0; k < vals.size(); k++) if (vals[k] == cur) i = k;
    return vals[(i + size_t(int(vals.size()) + d)) % vals.size()];
}

// QUIT GAME (Main + Pause): two presses within 4 s; leaves the room first so the others see "left", then closes the window.
// A pad-only player (Deck) had no way out of the game from the ONLINE menu. If the window does not close in 5 s the process ends itself.
void QuitRow(std::vector<Item>& v) {
    static uint32_t armed = 0;
    bool live = armed && Ms() - armed < 4000;
    v.push_back(Btn(live ? "PRESS AGAIN TO QUIT THE GAME" : "QUIT GAME", [] {
        if (armed && Ms() - armed < 4000) {
            armed = 0;
            LOGR("menu: QUIT GAME confirmed (sess %d)", g_sess);
            std::thread([] { Sleep(5000); LOGR("quit: the window did not close in 5 s, ending the game (watchdog)"); TerminateProcess(GetCurrentProcess(), 0); }).detach();
            if (g_sess) LeaveSession();
            if (g_test_hang == 3) { LOGR("test: testhang=3, the window is not asked to close"); return; }
            PostMessageW(static_cast<HWND>(app::Window()), WM_CLOSE, 0, 0);
        } else { armed = Ms(); LOGR("menu: QUIT GAME armed (press again within 4 s)"); }
    }));
}

// TEST RIG ONLY (rigctl=1, never in a shipped ini): the menu's state as rig\menu.txt, so the UI-walk test (tools/rig/suite_ui.py) can press every
// row a player sees with real key / pad input, and tell a hang (ms / gt stop moving) from a slow screen.
void RigMenuDump() {
    if (!input::RigOn()) return;
    static uint32_t last_ms = 0;
    static std::string last;
    char b[320];
    std::snprintf(b, sizeof(b), "scr=%d sess=%d sel=%d host=%d local=%d gscr=%d fe=%d load=%d winner=%d peers=%d\n", int(g_scr), g_sess, g_sel, int(g_host), g_local,
                  int(input::GetScreen()), int(g_gs_frontend.load()), int(g_gs_loading.load()), int(g_winner), PeerCount());
    std::string s = b;
    s += "status=" + g_status + "\n";
    s += "taps=" + std::to_string(g_tap_saved) + "\n";
    s += "notice=" + (Ms() - g_msg_ms < 6000 ? g_msg : std::string()) + "\n";
    if (g_scr == Scr::Text) s += "text=" + g_txt_title + "|" + g_txt_buf + "\n";
    else if (g_scr != Scr::Closed) for (size_t i = 0; i < g_items.size(); i++) {
        const Item& it = g_items[i];
        std::string lab = it.label;
        if (lab.empty()) for (auto& c : it.cols) lab += (lab.empty() ? "" : " / ") + c;
        s += std::to_string(i) + "\t" + (it.header ? "H" : it.enabled ? "E" : "D") + (it.adjustable ? "A" : "") + "\t" + lab + "\t" + it.value + "\n";
    }
    uint32_t now = Ms();
    if (s == last && now - last_ms < 300) return;
    std::error_code ec;
    std::filesystem::path dir = app::ExeDir() / "rig", tmp = dir / "menu.new";
    { std::ofstream f(tmp, std::ios::trunc | std::ios::binary); f << "ms=" << now << " gt=" << g_game_step_ms.load() << "\n" << s; }
    std::filesystem::rename(tmp, dir / "menu.txt", ec);
    if (!ec) { last = s; last_ms = now; }
}

void BuildItems() {
    g_items.clear();
    auto& v = g_items;
    switch (g_scr) {
    case Scr::Main:
        v.push_back(Btn("HOST GAME", [] { GoHostSetup(); }));
        v.push_back(Btn("JOIN GAME", [] { GoBrowse(); }));
        // QUICK JOIN takes the first open room of the internet room list. A release has no such list (rooms live on the host's PC, friends use the join
        // code or the LAN tab), so the row would only ever say "no room list": it is shown only when a list server is set
        v.push_back(Btn("QUICK JOIN", [] { g_quick_pending = true; RefreshRooms(); g_status = "Looking for an open room..."; }));
        v.push_back(Btn("OFFLINE / SINGLE PLAYER", [] { CloseMenu(); g_status = "Offline"; }));
        if (g_story_dev) v.push_back(Btn("STORY LEVELS (dev)", [] { g_scr = Scr::Story; g_sel = 0; g_scroll = 0; }));
        v.push_back(Btn("SETTINGS", [] { GoSettings(); }));
        QuitRow(v);
        {   // out-of-date banner: two plain rows under the buttons, nothing to press, nothing blocked
            std::lock_guard lk(g_upd_lock);
            if (!g_upd_line1.empty()) v.push_back(Hdr(g_upd_line1));
            if (!g_upd_line1.empty() && !g_upd_line2.empty()) v.push_back(Hdr(g_upd_line2));
        }
        break;
    case Scr::HostSetup: {
        LoadModes();
        {
            Item mo; mo.label = "Game mode"; mo.adjustable = true; mo.value = g_mode_name;
            mo.adj = [](int d) { LoadModes(); ApplyMode((g_mode_idx + d + int(g_modes.size())) % int(g_modes.size())); };
            mo.act = [] { LoadModes(); ApplyMode((g_mode_idx + 1) % int(g_modes.size())); };
            v.push_back(mo);
            if (g_mode_idx >= 0 && g_mode_idx < int(g_modes.size())) v.push_back(Hdr(g_modes[size_t(g_mode_idx)].desc));
        }
        v.push_back(Hdr("Match rules (the host's rules apply to everyone)"));
        RuleRows(v);
        v.push_back(IntRow("Lives per player (0 = unlimited)", g_rule_lives, 0, 9, 1, nullptr));
        { Item t; t.label = "Teams"; t.adjustable = true; t.value = g_rule_teams == 2 ? "RED against BLUE (seats alternate)" : "off (free for all)";
          t.adj = [](int) { g_rule_teams = g_rule_teams == 2 ? 0 : 2; if (g_rule_teams == 2 && g_rule_ff < 0) g_rule_ff = 0; IniSave(); }; t.act = [] { g_rule_teams = g_rule_teams == 2 ? 0 : 2; if (g_rule_teams == 2 && g_rule_ff < 0) g_rule_ff = 0; IniSave(); }; v.push_back(t); }
        if (g_rule_teams == 2) {   // only a team match has friends; the row is on / off (it had a third value "game default" nobody could know the meaning of)
          Item t; t.label = "Friendly fire (hurt your own team)"; t.adjustable = true; t.value = g_rule_ff > 0 ? "on" : "off";
          t.adj = [](int) { g_rule_ff = g_rule_ff > 0 ? 0 : 1; IniSave(); }; t.act = [] { g_rule_ff = g_rule_ff > 0 ? 0 : 1; IniSave(); }; v.push_back(t); }
        { Item t; t.label = "Power ups"; t.adjustable = true; t.value = g_rule_powerups == 0 ? "off" : g_rule_powerups == 1 ? "on (cards, health, Dead Eye drop from kills)" : "poker pot (cards make a hand, best hand wins the pot)";
          t.adj = [](int d) { g_rule_powerups = std::max(0, std::min(2, g_rule_powerups + d)); IniSave(); }; t.act = [] { g_rule_powerups = (g_rule_powerups + 1) % 3; IniSave(); }; v.push_back(t); }
        Item mp = IntRow("Max players", g_cfg_maxp, 2, kMaxSlots, 1, nullptr);
        v.push_back(mp);
        {
            Item mi; mi.label = g_rotation.empty() ? "Map" : "Map (first of the rotation)"; mi.adjustable = true; mi.value = MapName(g_map_pick);
            mi.adj = [](int d) { { int n = std::max(1, ContentCount(1)); g_map_pick = ((g_map_pick + d) % n + n) % n; } IniSave(); };
            mi.act = [] { g_map_pick = (g_map_pick + 1) % std::max(1, ContentCount(1)); IniSave(); };
            v.push_back(mi);
            std::string rl; for (size_t i = 0; i < g_rotation.size(); i++) rl += (i ? " > " : "") + std::string(MapName(g_rotation[i]));
            v.push_back(Hdr(g_rotation.empty() ? "Map rotation: empty (the same map every match)" : "Map rotation: " + rl));
            v.push_back(Btn("ADD THIS MAP TO THE ROTATION", [] { if (g_rotation.size() < 32) g_rotation.push_back(g_map_pick); IniSave(); }));
            v.push_back(Btn("REMOVE LAST MAP FROM THE ROTATION", [] { if (!g_rotation.empty()) g_rotation.pop_back(); IniSave(); }, !g_rotation.empty()));
            v.push_back(Btn("CLEAR THE ROTATION", [] { g_rotation.clear(); g_rot_idx = 0; IniSave(); }, !g_rotation.empty()));
            v.push_back(BoolRow("Next map after each match", g_rot_auto));
        }
        if (!g_packs_scanned) ScanPacks();
        for (auto& pk : g_packs) {
            Item it; it.label = "Pack: " + pk.name + (pk.ver.empty() ? "" : " " + pk.ver); it.adjustable = true;
            bool on = std::find(g_packs_on.begin(), g_packs_on.end(), pk.name) != g_packs_on.end();
            it.value = on ? "ON" : "OFF";
            std::string nm = pk.name;
            auto flip = [nm] {
                auto f = std::find(g_packs_on.begin(), g_packs_on.end(), nm);
                if (f == g_packs_on.end()) g_packs_on.push_back(nm); else g_packs_on.erase(f);
                ApplyPackRoots(g_packs_on); IniSave();
            };
            it.adj = [flip](int) { flip(); }; it.act = flip;
            v.push_back(it);
        }
        v.push_back(Hdr("Your room runs on this PC: friends join with the join code"));
        v.push_back(BoolRow("Public room (listed)", g_room_public));
        v.push_back(TextRow("Room password", g_room_password, 12, false, true));
        v.push_back(Btn("OPEN ROOM", [] { if (!g_rotation.empty()) { g_rot_idx = 0; g_map_pick = g_rotation[0]; } IniSave(); if (StartHosting()) GoLobby(); }));
        v.push_back(Btn("BACK", [] { GoMain(); }));
        break;
    }
    case Scr::Browse: {
        LoadServers();
        std::vector<RoomInfo> rows;
        { std::lock_guard lk(g_rooms_lock); for (auto& r : g_rooms) if (BrShow(r)) rows.push_back(r); }
        std::stable_sort(rows.begin(), rows.end(), [](const RoomInfo& x, const RoomInfo& y) {
            int c = 0;
            switch (g_br_sort) {
            case 0: c = x.name.compare(y.name); break;
            case 1: c = x.map.compare(y.map); break;
            case 2: c = x.mode.compare(y.mode); break;
            case 3: c = (x.players + x.bots) - (y.players + y.bots); break;
            default: { int px = x.ping < 0 ? 99999 : x.ping, py = y.ping < 0 ? 99999 : y.ping; c = px - py; }
            }
            return g_br_desc ? c > 0 : c < 0;
        });
        Item tab; tab.label = "SERVERS"; tab.adjustable = true;
        for (int i = 0; i < 4; i++) tab.value += std::string(i ? "   " : "") + (i == g_br_tab ? "[" : "") + kBrTabs[i] + (i == g_br_tab ? "]" : "");
        tab.adj = [](int d) { g_br_tab = (g_br_tab + d + 4) % 4; g_sel = 0; g_scroll = 0; g_br_dirty = true; { std::lock_guard lk(g_rooms_lock); } };
        tab.act = [] { g_br_tab = (g_br_tab + 1) % 4; g_br_dirty = true; };
        v.push_back(tab);
        Item so; so.label = "SORT BY"; so.adjustable = true;
        so.value = std::string(kBrSorts[g_br_sort]) + (g_br_desc ? "  (high first)" : "  (low first)");
        so.adj = [](int d) { g_br_sort = (g_br_sort + d + 5) % 5; };
        so.act = [] { g_br_desc = !g_br_desc; };
        v.push_back(so);
        Item hd = Hdr(""); hd.cols = {"", "ROOM", "MAP", "MODE", "PLAYERS", "PING", "REGION"};
        { const char* arrow = g_br_desc ? " v" : " ^"; int ci = g_br_sort == 0 ? 1 : g_br_sort == 1 ? 2 : g_br_sort == 2 ? 3 : g_br_sort == 3 ? 4 : 5; hd.cols[size_t(ci)] += arrow; }
        v.push_back(hd);
        for (auto& r : rows) {
            Item it; it.label = r.name.empty() ? "(unnamed)" : r.name;
            char pl[24]; std::snprintf(pl, sizeof(pl), r.bots > 0 ? "%d/%d +%db" : "%d/%d", r.players, r.max, r.bots);
            it.cols = {r.locked ? "L" : "", it.label, r.map.empty() ? "-" : r.map, r.mode.empty() ? "-" : r.mode, pl, r.ping >= 0 ? std::to_string(r.ping) : "?", (IsFav(r) ? "* " : "") + r.region};
            RoomInfo rc = r;
            it.act = [rc] { OpenInfo(rc); g_scr = Scr::Info; g_sel = 0; g_scroll = 0; };
            it.enabled = true;
            v.push_back(it);
        }
        if (g_br_tab == 1 || g_br_tab == 2) {   // saved entries whose room is not open right now
            auto& saved = g_br_tab == 1 ? g_fav : g_hist;
            for (auto& sv : saved) {
                bool live = false;
                for (auto& r : rows) if (RoomKey(r) == sv) live = true;
                if (live) continue;
                { std::lock_guard lk(g_rooms_lock); for (auto& r : g_rooms) if (RoomKey(r) == sv) live = true; }
                if (live) continue;   // open but filtered out
                Item it; it.label = sv.substr(0, sv.find('|')); it.enabled = false; it.value = "not open right now";
                v.push_back(it);
            }
        }
        if (rows.empty() && !g_rooms_busy) v.push_back(Hdr(g_br_tab == 3 ? "No rooms on this network. Host one, or try INTERNET." : g_br_tab == 1 ? "No favorites open. Open a room's info and ADD TO FAVORITES." : g_br_tab == 2 ? "No rooms joined yet." : "No rooms match. Host one, or loosen the filters below."));
        v.push_back(Btn("REFRESH", [] { g_br_dirty = true; }, true, g_rooms_busy ? "refreshing..." : "auto every 15 s"));
        { Item f = BoolRow("Hide full rooms", g_br_hide_full); f.adj = [](int) { g_br_hide_full = !g_br_hide_full; }; f.act = [] { g_br_hide_full = !g_br_hide_full; }; v.push_back(f); }
        { Item f = BoolRow("Hide empty rooms", g_br_hide_empty); f.adj = [](int) { g_br_hide_empty = !g_br_hide_empty; }; f.act = [] { g_br_hide_empty = !g_br_hide_empty; }; v.push_back(f); }
        { Item f = BoolRow("Hide locked rooms", g_br_hide_locked); f.adj = [](int) { g_br_hide_locked = !g_br_hide_locked; }; f.act = [] { g_br_hide_locked = !g_br_hide_locked; }; v.push_back(f); }
        { Item f = BoolRow("Hide other versions", g_br_mine); f.adj = [](int) { g_br_mine = !g_br_mine; }; f.act = [] { g_br_mine = !g_br_mine; }; v.push_back(f); }
        { Item f; f.label = "Mode filter"; f.adjustable = true; f.value = g_br_mode.empty() ? "any" : g_br_mode; f.adj = [](int d) { g_br_mode = CycleSeen(g_br_mode, d, false); }; f.act = [] { g_br_mode = CycleSeen(g_br_mode, 1, false); }; v.push_back(f); }
        { Item f; f.label = "Map filter"; f.adjustable = true; f.value = g_br_map.empty() ? "any" : g_br_map; f.adj = [](int d) { g_br_map = CycleSeen(g_br_map, d, true); }; f.act = [] { g_br_map = CycleSeen(g_br_map, 1, true); }; v.push_back(f); }
        v.push_back(Btn("ADD SERVER / JOIN CODE@SERVER", [] {
            OpenText("Server  host:port   or invite code@host:port", "", 60, false, [](const std::string& in0) {
                std::string in; for (char c : in0) if (c != ' ') in += c;
                size_t at = in.find('@');
                if (at != std::string::npos) {
                    std::string code = in.substr(0, at), relay = in.substr(at + 1);
                    for (auto& c : code) c = char(std::toupper(uint8_t(c)));
                    if (!code.empty() && !relay.empty() && StartJoinRelay(0, code, "code " + code, "", relay)) GoLobby();
                } else if (!in.empty()) {
                    LoadServers();
                    { std::lock_guard lk(g_servers_lock); if (std::find(g_extra_relays.begin(), g_extra_relays.end(), in) == g_extra_relays.end()) { g_extra_relays.push_back(in); SaveServers(); } }
                    g_br_tab = 0; g_br_dirty = true;
                    Notice("Server added: " + in);
                }
            });
        }));
        v.push_back(Btn("ENTER ROOM CODE", [] {
            OpenText("Join code (paste with Ctrl+V) or 6-letter room code", "", 24, true, [](const std::string& c) { JoinByCode(c); });
        }));
        v.push_back(Btn("BACK", [] { GoMain(); }));
        break;
    }
    case Scr::Info: {
        RoomDetail d;
        { std::lock_guard lk(g_info_lock); d = g_info; }
        const RoomInfo& r = d.base;
        v.push_back(Hdr(r.name + (r.locked ? "   [password]" : "")));
        v.push_back(Hdr("Map: " + (r.map.empty() ? std::string("-") : r.map) + "      Mode: " + (r.mode.empty() ? std::string("-") : r.mode)));
        { char b[96]; std::snprintf(b, sizeof(b), "Players %d/%d%s", r.players, r.max, r.bots > 0 ? (" + " + std::to_string(r.bots) + " bot(s)").c_str() : ""); v.push_back(Hdr(b)); }
        if (d.loaded) {
            if (!d.rules.empty()) v.push_back(Hdr("Rules: " + d.rules));
            char b[128]; std::snprintf(b, sizeof(b), "Open for %d:%02d min", d.uptime / 60, d.uptime % 60);
            v.push_back(Hdr(b));
            if (!d.motd.empty()) v.push_back(Hdr("MOTD: " + d.motd));
            for (auto& p : d.players) {
                std::string t = (p.bot ? "[BOT] " : "") + p.name + "   Lv " + std::to_string(p.level) + (p.host ? "   (host)" : "") + (p.bot && !p.skill.empty() ? "   " + p.skill : "");
                v.push_back(Hdr(t));
            }
        } else if (!d.err.empty()) v.push_back(Hdr(d.err));
        else v.push_back(Hdr("Loading room details..."));
        v.push_back(Hdr("Server: " + (r.relay_name.empty() ? std::string("relay") : r.relay_name) + (r.region.empty() ? "" : " (" + r.region + ")") + (r.ping >= 0 ? "   ping " + std::to_string(r.ping) + " ms" : "")));
        v.push_back(Btn("JOIN", [r] { JoinRow(r); }, r.players < r.max, r.players < r.max ? "" : "room is full"));
        v.push_back(Btn(IsFav(r) ? "REMOVE FROM FAVORITES" : "ADD TO FAVORITES", [r] { ToggleFav(r); }));
        v.push_back(Btn("REFRESH INFO", [r] { OpenInfo(r); }));
        v.push_back(Btn("BACK", [] { g_scr = Scr::Browse; g_sel = 0; g_scroll = 0; }));
        break;
    }
    case Scr::Settings:
        v.push_back(Hdr("Player"));
        v.push_back(TextRow("Player name", g_name, 15, false));
        v.push_back(Hdr("Network"));
        v.push_back(TextRow("Custom room-list server (blank = the built-in list)", g_relay_addr, 60, false));
        v.push_back(Hdr("Public address: only if you opened the router port by hand"));
        {   // O3: for a host whose router refuses the automatic port: the address goes into the join code
            Item pa = TextRow("Public address", g_public_addr, 15, false);
            pa.act = [] { OpenText("Public address (four numbers with dots, empty = none)", g_public_addr, 15, false, [](const std::string& s) {
                if (!s.empty() && !join_code::PublicIPv4(s)) { Notice("Not saved: " + s + " is not a public internet address (use your router's)"); return; }   // the join code would leave it out
                g_public_addr = s; NatSetPublicAddr(s); IniSave();
            }); };
            v.push_back(pa);
        }
        v.push_back(Hdr("Interface"));
        v.push_back(BoolRow("Chat", g_cfg_chat));
        v.push_back(Btn("HUD OPTIONS", [] { g_scr = Scr::Hud; g_sel = 0; g_scroll = 0; }, true, "name tags, chat, kill feed, text size ..."));
        v.push_back(BoolRow("Sounds (kill / death / chat)", g_sfx));
        v.push_back(BoolRow("Open this menu at start", g_menu_auto));
        v.push_back(Btn("BACK", [] { SettingsBack(); }));
        break;
    case Scr::Hud: {   // each row is saved as it changes and shows as soon as the menu closes
        v.push_back(Hdr("Name tags"));
        v.push_back(BoolRow("Name tags over players (F2)", g_tags));
        v.push_back(IntRow("Name tag size", g_hud.tag_size, 50, 160, 10, FmtPct));
        v.push_back(IntRow("Name tag opacity", g_hud.tag_alpha, 10, 100, 10, FmtPct));
        v.push_back(IntRow("Name tag distance", g_hud.tag_dist, 0, 500, 25, FmtDist));
        v.push_back(BoolRow("Only near the crosshair", g_hud.tag_aim));
        v.push_back(BoolRow("Health on name tags", g_hud.tag_hp));
        v.push_back(Hdr("Screen"));
        v.push_back(IntRow("HUD text size", g_hud.scale, 60, 160, 10, FmtPct));
        v.push_back(IntRow("HUD opacity", g_hud.alpha, 20, 100, 10, FmtPct));
        v.push_back(BoolRow("Status line (name, ping, room)", g_hud.status));
        v.push_back(BoolRow("Player list (health)", g_hud.roster));
        v.push_back(BoolRow("Chat lines", g_hud.chat));
        v.push_back(BoolRow("Kill feed", g_hud.feed));
        v.push_back(BoolRow("Match timer", g_hud.timer));
        v.push_back(BoolRow("Team score", g_hud.teamscore));
        v.push_back(BoolRow("XP and level-up banners", g_hud.toasts));
        v.push_back(BoolRow("Lobby / relay ping line", g_hud.lobby));
        v.push_back(BoolRow("Scoreboard on Tab", g_hud.scoreboard));
        {
            Item g; g.label = "Game HUD (health, ammo, map)"; g.adjustable = true; g.value = app::HudHidden() ? "OFF" : "ON";
            g.act = [] { g_hud_game = app::HudHidden(); app::HudHidden() = !g_hud_game; IniSave(); };
            g.adj = [](int) { g_hud_game = app::HudHidden(); app::HudHidden() = !g_hud_game; IniSave(); };
            v.push_back(g);
        }
        v.push_back(Btn("RESET HUD TO DEFAULT", [] { g_hud = HudCfg{}; g_tags = true; g_hud_game = true; app::HudHidden() = false; IniSave(); Notice("HUD options are back to the default"); LOGR("hud: options reset to the default"); }));
        v.push_back(Btn("BACK", [] { g_scr = Scr::Settings; g_sel = 0; g_scroll = 0; }));
        break;
    }
    case Scr::Lobby: {
        int n = PeerCount();
        v.push_back(Hdr(g_host ? "Players in your room" : "Players in the room"));
        uint32_t lmask = 0;
        for (int i = 0; i < kMaxSlots; i++) if (i == g_local || (g_seen[i] && QuietMs(i) < 4000)) lmask |= 1u << i;
        int lb = 0, le = 0;
        if (g_host) { FillCounts(lmask, &lb, &le); g_cfg_bots = lb; }   // the same seat rule the match start uses (relay bot list + rules read g_cfg_bots)
        int bots_left = lb;
        for (int i = 0; i < kMaxSlots; i++) {
            Item it;
            it.header = true;
            it.enabled = false;
            bool present = (lmask >> i) & 1u;
            bool botseat = !present && ((i < 4 && bots_left > 0) || (i >= 4 && i < 4 + le));
            if (botseat) {   // the host's bots: empty native slots in order, then the extra actors 5..8 (exactly what the match start builds)
                static const char* kBn[8] = {"Bot", "Dusty", "Slim", "Rowdy", "Gus", "Pearl", "Hank", "Ruby"};
                if (i < 4) bots_left--;
                it.label = std::string("P") + std::to_string(i + 1) + "  [BOT] " + kBn[i];
                it.value = std::string(g_rule_botdiff == 0 ? "bot (easy)" : g_rule_botdiff == 2 ? "bot (hard)" : "bot") + (TeamsOn() ? std::string("  ") + TeamName(TeamOf(i)) : std::string());
                v.push_back(it);
                continue;
            }
            if (i >= g_cfg_maxp && !present) continue;
            char l[64];
            std::snprintf(l, sizeof(l), "P%d  %s%s", i + 1, present ? NameOf(i).c_str() : "- open -", present ? LvSuffix(i).c_str() : "");
            it.label = l;
            it.value = present ? std::string(i == g_local ? "you" : "connected") + (TeamsOn() ? std::string("  ") + TeamName(TeamOf(i)) : std::string()) : std::string(TeamsOn() ? TeamName(TeamOf(i)) : "");   // team deathmatch: every seat's side is on the lobby list (seats alternate, no auto-balance)
            v.push_back(it);
        }
        if (g_local_host) v.push_back(Btn("COPY JOIN CODE", [] { g_jc_cache = JoinCode(LocalRelayPort()); SetClipboardText(g_jc_cache); g_jc_warned = true; Notice("Join code copied - friends paste it into ENTER ROOM CODE"); }));
        else if (g_host && g_conn == 1 && !g_jc_cache.empty()) v.push_back(Btn("COPY JOIN CODE", [] { SetClipboardText(g_jc_cache); Notice("Join code copied - friends paste it into ENTER ROOM CODE"); }));   // the relay server's address, not this PC's
        // no 'Health display' Ours/Game/Both row - the native health option is gone, the room Health rule is the one health setting
        { Item ci; ci.label = "Your character (next match)"; ci.adjustable = true; ci.value = g_cfg_char < 0 ? "default" : CharName(g_cfg_char);
          ci.adj = [](int d) { g_cfg_char = CharStep(g_cfg_char, d); IniSave(); };
          ci.act = [] { g_cfg_char = CharStep(g_cfg_char, 1); IniSave(); }; v.push_back(ci); }
        if (g_host) v.push_back(Btn("START MATCH", [] { HostStart(); }, n >= 2 || lb + le > 0, (n >= 2 || lb + le > 0) ? "" : "(needs 2+ players or bots)"));
        if (g_host && g_story_dev) v.push_back(Btn("START STORY CO-OP (dev)", [] { g_scr = Scr::Story; g_sel = 0; g_scroll = 0; }, n >= 2, n >= 2 ? "" : "(needs 2+ players)"));
        else v.push_back(Hdr(g_seen[g_host_slot] && QuietMs(g_host_slot) < 3000 && g_peer_screen[g_host_slot] == uint8_t(input::Screen::Play) ? "Match in progress: you join at the next map or sooner if the host can bring you in" : "Waiting for the host to start..."));
        if (kRpgMenus) {
            v.push_back(Btn("SHOP", [] { GoShop(); }, HaveChar(), HaveChar() ? "" : "(no character on this server)"));
            v.push_back(Btn("QUESTS", [] { GoQuests(); }, HaveChar(), HaveChar() ? "" : "(no character on this server)"));
        }
        v.push_back(Btn(g_host ? "CLOSE ROOM" : "LEAVE", [] { LeaveSession(); GoMain(); g_status = "Left the room"; }));
        break;
    }
    case Scr::Pause:
        v.push_back(Btn("RESUME", [] { CloseMenu(); }));
        v.push_back(Btn("SCOREBOARD", [] { g_force_sb = !g_force_sb; CloseMenu(); }, true, g_force_sb ? "on" : "off"));
        v.push_back(Btn("CHAT", [] { OpenText("Say", "", 99, false, [](const std::string& t) { if (g_cfg_chat) ChatSend(t); CloseMenu(); }); }, g_cfg_chat, g_cfg_chat ? "" : "(off)"));
        {   // v61: everybody picks their next character here, not only the host (it stood in the host's block below)
            Item ci; ci.label = "CHANGE CHARACTER (next match)"; ci.adjustable = true; ci.value = g_cfg_char < 0 ? "default" : CharName(g_cfg_char);
            ci.adj = [](int d) { g_cfg_char = CharStep(g_cfg_char, d); IniSave(); };
            ci.act = [] { g_cfg_char = CharStep(g_cfg_char, 1); IniSave(); };
            v.push_back(ci);
        }
        if (kRpgMenus) v.push_back(Btn("SHOP / QUESTS", [] { GoShop(); }, HaveChar(), HaveChar() ? "" : "(no character)"));
        v.push_back(Btn("ADMIN POWERS", [] { g_scr = Scr::Admin; g_sel = 0; g_scroll = 0; }, g_host && g_local == g_host_slot, g_host ? "" : "(host only)"));
        v.push_back(Btn("SETTINGS", [] { GoSettings(); }));
        if (!g_host && g_srv_seat.load() && g_sess == 2) {   // on a dedicated server: the chat votes, for a player with no keyboard
            v.push_back(Hdr("Votes on this server (the answer shows in chat)"));
            v.push_back(Btn("VOTE: NEXT MAP", [] { ChatSend("!vote nextmap"); }));
            v.push_back(Btn("VOTE: BOTS OFF / ON", [] { ChatSend("!vote togglebots"); }));
            v.push_back(Btn("VOTE YES", [] { ChatSend("!yes"); }));
            v.push_back(Btn("VOTE NO", [] { ChatSend("!no"); }));
        }
        if (g_host && g_local == g_host_slot && g_sess == 2) {
            Item mi; mi.label = "NEXT MAP"; mi.adjustable = true; mi.value = MapName(g_map_pick);
            mi.adj = [](int d) { { int n = std::max(1, ContentCount(1)); g_map_pick = ((g_map_pick + d) % n + n) % n; } IniSave(); };
            mi.act = [] { g_map_pick = (g_map_pick + 1) % std::max(1, ContentCount(1)); IniSave(); };
            v.push_back(mi);
            {   // two presses within 4 s, then MATCH OVER + 12 s countdown (never an instant reload)
                static uint32_t armed = 0;
                bool live = armed && Ms() - armed < 4000;
                v.push_back(Btn(live ? "PRESS AGAIN: END MATCH, NEW MATCH IN 12 S" : "NEW MATCH (ends this match)", [] {
                    if (armed && Ms() - armed < 4000) { armed = 0; HostEndMatch(); CloseMenu(); }
                    else { armed = Ms(); LOGR("rematch: NEW MATCH armed (press again within 4 s)"); }
                }, g_winner == -1, g_winner == -1 ? "" : "(next match is counting down)"));
            }
        }
        v.push_back(Btn("LEAVE MATCH", [] { LeaveMatchToMenu(g_host ? "You closed the match" : "You left the match"); }));
        QuitRow(v);
        break;
    case Scr::Story: {
        v.push_back(Hdr(g_sess == 1 && g_host ? "Pick a story level: everybody in the room loads it (co-op, beta)" : "Story levels (offline test)"));
        for (int i = 0; kStory[i].file; i++) {
            int idx = i;
            v.push_back(Btn(kStory[i].label, [idx] { StartStory(idx); }));
        }
        v.push_back(Btn("BACK", [] { g_scr = g_sess ? Scr::Lobby : Scr::Main; g_sel = 0; g_scroll = 0; }));
        break;
    }
    case Scr::Shop: {
        CharCard me; { std::lock_guard l(g_char_lock); me = g_my_char; }
        char hd[96]; std::snprintf(hd, sizeof(hd), "Your money: $%.0f    Level %d    XP %.0f / %.0f", me.money, me.level, me.xp, me.next);
        v.push_back(Hdr(hd));
        {
            std::lock_guard l(g_rpg_ui_lock);
            if (g_shop.empty()) v.push_back(Hdr(g_rpg_msg.empty() ? "Loading the shop..." : g_rpg_msg));
            for (auto& it : g_shop) {
                bool afford = me.money >= it.price;
                std::string val = "$" + std::to_string(it.price) + (it.locked ? "   (needs level " + std::to_string(it.level) + ")" : afford ? "" : "   (not enough money)");
                ShopItem cp = it;
                v.push_back(Btn(it.name.empty() ? it.id : it.name, [cp] {
                    JobPush(25, "\"item\":\"" + cp.id + "\",\"qty\":1", [cp](const std::string& body, uint8_t type) {
                        std::string code; JStr(body, "code", code);
                        { std::lock_guard l(g_rpg_ui_lock); g_rpg_msg = (type == 25 && body.find("\"ok\":true") != std::string::npos) ? "Bought " + (cp.name.empty() ? cp.id : cp.name) : "Could not buy: " + (code.empty() ? "no answer" : code); }
                        if (type == 25) { double mny; if (JNum(body, "money", mny)) { std::lock_guard cl(g_char_lock); g_my_char.money = mny; } if (body.find("\"ok\":true") != std::string::npos) ApplyPurchase(cp.id); }
                    });
                }, !it.locked && afford, val));
            }
            if (!g_rpg_msg.empty() && !g_shop.empty()) v.push_back(Hdr(g_rpg_msg));
        }
        v.push_back(Btn("QUESTS", [] { GoQuests(); }));
        v.push_back(Btn("BACK", [] { g_scr = g_rpg_back; g_sel = 0; g_scroll = 0; }));
        break;
    }
    case Scr::Quests: {
        v.push_back(Hdr("Quests (the host's kills count toward them)"));
        {
            std::lock_guard l(g_rpg_ui_lock);
            if (g_quests.empty()) v.push_back(Hdr(g_rpg_msg.empty() ? "Loading quests..." : g_rpg_msg));
            for (auto& q : g_quests) {
                std::string val = q.active ? "ACTIVE " + std::to_string(q.progress) + "/" + std::to_string(q.count) : q.locked ? "needs level " + std::to_string(q.level) : "+" + std::to_string(q.xp) + " XP";
                QuestRow cp = q;
                v.push_back(Btn(q.title.empty() ? q.id : q.title, [cp] {
                    JobPush(31, "\"quest\":\"" + cp.id + "\"", [cp](const std::string& body, uint8_t type) {
                        std::string code; JStr(body, "code", code);
                        { std::lock_guard l(g_rpg_ui_lock); g_rpg_msg = (type == 31 && body.find("\"ok\":true") != std::string::npos) ? "Accepted: " + cp.title : "Could not accept: " + (code.empty() ? "no answer" : code); }
                        QuestRefresh();
                    });
                }, !q.locked && !q.active, val));
            }
            if (!g_rpg_msg.empty() && !g_quests.empty()) v.push_back(Hdr(g_rpg_msg));
        }
        v.push_back(Btn("SHOP", [] { GoShop(); }));
        v.push_back(Btn("BACK", [] { g_scr = g_rpg_back; g_sel = 0; g_scroll = 0; }));
        break;
    }
    case Scr::Admin: {
        v.push_back(Hdr("Host admin powers (everybody's game follows)"));
        Item who; who.label = "Target player"; who.adjustable = true;
        // Deck 11/30: every slot 1-8 (humans in slots 5-8 too), not only P1-P4
        // only seats that hold somebody (you, a connected player, a bot); empty seats are skipped
        static auto held = [](int t) { return t == g_local || BotSlot(t) || (g_seen[t] && !g_left[t].load()); };
        static auto step = [](int d) { int t = g_adm_target == 255 ? -1 : g_adm_target; for (int k = 0; k <= kMaxSlots; k++) { t += d; if (t < -1) t = kMaxSlots - 1; if (t > kMaxSlots - 1) t = -1; if (t < 0 || held(t)) break; } g_adm_target = t < 0 ? 255 : t; };
        if (g_adm_target != 255 && !held(g_adm_target)) g_adm_target = 255;
        who.value = g_adm_target == 255 ? "EVERYBODY" : "P" + std::to_string(g_adm_target + 1) + " " + NameOf(g_adm_target);
        who.adj = [](int d) { step(d < 0 ? -1 : 1); };
        who.act = [] { step(1); };
        v.push_back(who);
        auto flag = [&](const char* label, uint32_t bit) {
            bool on = g_adm_target == 255 ? (g_adm_flags[g_host_slot] >> bit) & 1u : (g_adm_flags[g_adm_target] >> bit) & 1u;
            Item i; i.label = label; i.adjustable = true; i.value = on ? "ON" : "OFF";
            i.adj = [bit, on](int) { AdminSetFlag(g_adm_target, bit, !on); };
            i.act = [bit, on] { AdminSetFlag(g_adm_target, bit, !on); };
            v.push_back(i);
        };
        flag("God mode (invincible)", 0);
        flag("Dead Eye always full", 1);
        flag("Max health 200", 4);
        flag("Infinite ammo", 2);
        flag("No clip (fly through walls: stick/WASD, D-pad up/down or Space/C)", 5);
        flag("One-hit kills", 6);
        // bit 7 Speed x2: NOT offered - any engine set-position (even every 150 ms) stops the native walk, the player got SLOWER (suite CH1 11/30); needs the mover's speed RE
        flag("Super jump (D-pad up / Space)", 8);
        flag("Freeze (can't move, shots do no damage)", 9);
        v.push_back(Btn("Bring to me (teleport)", [] { AdminTeleport(g_adm_target, true); }));
        v.push_back(Btn("Go to that player (teleport)", [] { AdminTeleport(g_adm_target, false); }, g_adm_target != 255 && g_adm_target != g_local, g_adm_target == 255 ? "(pick one player)" : ""));
        v.push_back(Btn("Heal to full", [] { AdminAction(g_adm_target, 2); }));
        v.push_back(Btn("Kill (respawn test)", [] { AdminAction(g_adm_target, 3); }));
        { Item w; w.label = "Weapon"; w.adjustable = true;   // the row shows the weapon's name (it was a bare type id with the name on a line below)
          w.value = std::string(g_adm_weapon >= 0 && g_adm_weapon < kWeaponNameCount && kWeaponNames[g_adm_weapon][0] ? WeaponNameOf(g_adm_weapon) : "(unnamed)") + "  #" + std::to_string(g_adm_weapon);
          w.adj = [](int d) { g_adm_weapon = (g_adm_weapon + (d < 0 ? -1 : 1) + kWeaponNameCount) % kWeaponNameCount; };
          w.act = [] { g_adm_weapon = (g_adm_weapon + 1) % kWeaponNameCount; };
          v.push_back(w); }
        v.push_back(Btn("Give that weapon", [] { AdminGiveWeapon(g_adm_target, g_adm_weapon); }));
        v.push_back(Btn("BACK", [] { g_scr = Scr::Pause; g_sel = 0; g_scroll = 0; }));
        break;
    }
#if RDR_PLAYTEST_CHEATS
    case Scr::Cheats: {   // PLAYTEST CHEATS : offline single player / story, no room: the local player only, nothing is sent
        v.push_back(Hdr("Cheats for you (single player / story)"));
        auto flag = [&](const char* label, uint32_t bit) {
            bool on = (g_adm_local.load() >> bit) & 1u;
            Item i; i.label = label; i.adjustable = true; i.value = on ? "ON" : "OFF";
            i.adj = [bit, on](int) { OfflineSetFlag(bit, !on); };
            i.act = [bit, on] { OfflineSetFlag(bit, !on); };
            v.push_back(i);
        };
        { Item r; r.label = "Run speed"; r.adjustable = true; static const char* nm[4] = {"1x", "1.5x", "2x", "3x"};
          r.value = nm[g_run_idx.load() & 3];
          r.adj = [](int d) { g_run_idx = (g_run_idx.load() + (d < 0 ? 3 : 1)) & 3; g_off_on = true; LOGR("cheats (offline): run speed %s", nm[g_run_idx.load()]); };
          r.act = [] { g_run_idx = (g_run_idx.load() + 1) & 3; g_off_on = true; LOGR("cheats (offline): run speed %s", nm[g_run_idx.load()]); };
          v.push_back(r); }
        { Item r; r.label = "Game speed"; r.adjustable = true; static const char* nm[3] = {"50%", "100%", "150%"};
          r.value = nm[g_gspd_idx.load() % 3];
          r.adj = [](int d) { g_gspd_idx = (g_gspd_idx.load() + (d < 0 ? 2 : 1)) % 3; g_off_on = true; LOGR("cheats (offline): game speed %s", nm[g_gspd_idx.load()]); };
          r.act = [] { g_gspd_idx = (g_gspd_idx.load() + 1) % 3; g_off_on = true; LOGR("cheats (offline): game speed %s", nm[g_gspd_idx.load()]); };
          v.push_back(r); }
        flag("God mode (invincible)", 0);
        flag("Dead Eye always full", 1);
        flag("Max health 200", 4);
        flag("Infinite ammo", 2);
        flag("No clip (fly: stick, D-pad up/down)", 5);
        flag("One-hit kills", 6);
        flag("Super jump (D-pad up)", 8);
        v.push_back(Btn("Heal to full", [] { g_adm_action = 2; g_off_on = true; }));
        { Item w; w.label = "Weapon"; w.adjustable = true;
          w.value = std::string(g_adm_weapon >= 0 && g_adm_weapon < kWeaponNameCount && kWeaponNames[g_adm_weapon][0] ? WeaponNameOf(g_adm_weapon) : "(unnamed)") + "  #" + std::to_string(g_adm_weapon);
          w.adj = [](int d) { g_adm_weapon = (g_adm_weapon + (d < 0 ? -1 : 1) + kWeaponNameCount) % kWeaponNameCount; };
          w.act = [] { g_adm_weapon = (g_adm_weapon + 1) % kWeaponNameCount; };
          v.push_back(w); }
        v.push_back(Btn("Give that weapon", [] { g_give_weapon = g_adm_weapon; g_off_on = true; LOGR("cheats (offline): give weapon %d", g_adm_weapon); }));
        v.push_back(Btn("RESUME", [] { CloseMenu(); }));
        break;
    }
#endif
    default: break;
    }
}

// story co-op: the host picks a level, every instance loads it (one actor each) and the other player shows up as the puppet ped
void StartStory(int slot) {
    if (g_sess == 1 && g_host && g_local == g_host_slot) {
        GamePacket gp{};
        gp.magic = kGameMagic; gp.slot = uint8_t(g_host_slot); gp.cmd = 3; gp.a = uint32_t(slot);
        for (int i = 0; i < 6; i++) Tx(&gp, sizeof(gp));
    }
    if (g_sess) { g_puppet = true; g_puppet_menu = true; g_sess = 2; }
    g_status = "Loading the story level...";
    LOGR("story: %s requested%s", kStory[slot].file, g_puppet ? " (co-op puppet on)" : " (offline)");
    if (!app::RequestLevelNamed(kStory[slot].file, 1)) { g_status = "Could not start that level"; return; }
    CloseMenu();
}

// host pause menu NEW MATCH (an unexpected reload mid-match came from this item, activated with no warning):
// never reload straight away - end the match (MATCH OVER on screen), tell everybody, and let MatchEndTick count 12 s down first
void HostEndMatch() {
    if (!(g_host && g_local == g_host_slot && g_sess == 2)) return;
    if (g_winner != -1) { LOGR("rematch: NEW MATCH ignored, the match is already over (countdown running)"); return; }
    g_winner = -3;
    LOGR("match: ended by the host (NEW MATCH): MATCH OVER, next match in 12 s");
    if (g_cfg_chat) ChatSend("Host ended the match - next match in 12 s");
}
// CANDIDATE (run 33, NOT gated, NOT built): the "new match" word (cmd 4 / 6) went out as ONE burst of 6 packets in the same instant. UI8-6 on v50 (12/11): one of 6 clients
// never got it and sat at MATCH OVER for 6 minutes while the room played on. The host now says it again every 400 ms for 6 s; a client acts once per id (gp.b, g_last_rematch_id).
static GamePacket g_again_gp{}; static uint32_t g_again_until = 0, g_again_ms = 0; static int g_again_n = 0;
static void SayAgainLater(const GamePacket& gp) { g_again_gp = gp; g_again_ms = Ms(); g_again_until = (Ms() + 6000) | 1u; g_again_n = 0; }
static void SayAgainTick() {
    if (!g_again_until) return;
    if (!g_host || g_sess != 2 || int32_t(Ms() - g_again_until) > 0) { LOGR("rematch: the new-match word (id %08X) was said again %d time(s)", g_again_gp.b, g_again_n); g_again_until = 0; return; }
    if (Ms() - g_again_ms < 400) return;
    g_again_ms = Ms(); g_again_n++; Tx(&g_again_gp, sizeof(g_again_gp));
}
void HostRematch() {   // host, in a match: load the chosen map again for everybody (no game restart)
    GamePacket gp{};
    gp.magic = kGameMagic;
    gp.slot = uint8_t(g_local);
    gp.cmd = 4;
    gp.a = uint32_t(g_map_pick) + 1;
    gp.b = Ms() | 1u;
    {   // the next match is for everybody who is in the room NOW: players who joined mid-match come in, players who left are out
        uint32_t mask = MyBit();   // (a dedicated server: no seat of its own)
        for (int i = 0; i < kMaxSlots; i++) if (i != g_local && g_seen[i] && QuietMs(i) < 4000) mask |= 1u << i;
        gp.pad_[0] = uint8_t(mask); gp.pad_[1] = FillByte(mask);
        g_rematch_bots = uint32_t(g_cfg_bots); g_rematch_mask = mask | HouseBit();
        g_last_mask = uint8_t(mask); g_last_bots = gp.pad_[1]; g_last_map = gp.a;
        g_direct_bots = g_cfg_bots;
    }
    for (int i = 0; i < 6; i++) Tx(&gp, sizeof(gp));
    SayAgainLater(gp);
    g_rematch = g_map_pick + 1;
    LOGR("rematch: host requested map %d", g_map_pick);
    g_status = "New match loading...";
    CloseMenu();
}

void HostLateJoin(uint32_t mask, bool left) {   // host, match running: a new player is in the room lobby -> the SAME map reloads for everybody, scores kept (join in progress, first cut)
    GamePacket gp{};
    gp.magic = kGameMagic; gp.slot = uint8_t(g_local); gp.cmd = 6;
    gp.a = g_last_map ? g_last_map : uint32_t(g_map_pick) + 1;
    gp.b = Ms() | 1u;
    gp.pad_[0] = uint8_t(mask); gp.pad_[1] = FillByte(mask);
    g_rematch_bots = uint32_t(g_cfg_bots); g_rematch_mask = mask | HouseBit();
    g_last_mask = uint8_t(mask); g_last_bots = gp.pad_[1]; g_last_map = gp.a;
    g_direct_bots = g_cfg_bots;
    g_keep_scores = true;
    for (int i = 0; i < 6; i++) Tx(&gp, sizeof(gp));
    SayAgainLater(gp);
    g_rematch = int(gp.a);
    if (left) LOGR("refill: a player left the running match: same map (%d) reloads for everybody with a bot in its seat, scores kept, players mask %X, bots byte %02X", int(gp.a) - 1, mask, unsigned(gp.pad_[1]));
    else LOGR("jip: a player joined the running match: same map (%d) reloads for everybody, scores kept, players mask %X", int(gp.a) - 1, mask);
    g_status = left ? "A player left: a bot takes the seat..." : "A player joined: reloading the map...";
    CloseMenu();
}

void HostStart() {
    GamePacket gp{};
    gp.magic = kGameMagic;
    gp.slot = uint8_t(g_local);
    gp.cmd = 1;
    gp.a = uint32_t(g_map_pick) + 1;   // the chosen Showdown map (index + 1; 0 = host did not say)
    g_level_sel = g_map_pick + 1;
    uint32_t mask = MyBit();   // (a dedicated server: no seat of its own)
    for (int i = 0; i < kMaxSlots; i++) if (i != g_local && g_seen[i] && QuietMs(i) < 4000) mask |= 1u << i;
    uint8_t fb = FillByte(mask);
    bool direct = g_direct_ok && ((mask & (mask - 1)) != 0 || fb != 0 || HouseHere());   // 2+ players (or bots); a dedicated server always (v48 review: its own bit left the mask with so one person with bots voted off made the SERVER walk the native menus)
    if (direct) { gp.pad_[0] = uint8_t(mask); gp.pad_[1] = fb; g_direct_bots = g_cfg_bots; }
    for (int i = 0; i < 6; i++) Tx(&gp, sizeof(gp));
    g_last_mask = gp.pad_[0]; g_last_bots = gp.pad_[1]; g_last_map = gp.a;
    g_sess = 2;
    g_status = "Starting the match...";
    CloseMenu();
    if (direct) { LOGR("start: menu-less, players mask %X", mask); g_direct_mask = mask | HouseBit(); }
    else MacroStartHost();
}

// ---- drawing ----
const ImU32 kGold = IM_COL32(255, 220, 120, 255), kWhite = IM_COL32(240, 240, 240, 255), kGrey = IM_COL32(140, 140, 140, 255);
void Shadow(ImDrawList* dl, ImVec2 p, ImU32 c, const char* t, float scale = 1.f) {
    ImFont* f = ImGui::GetFont();
    float sz = ImGui::GetFontSize() * scale;
    dl->AddText(f, sz, ImVec2(p.x + 1.5f, p.y + 1.5f), IM_COL32(0, 0, 0, 200), t);
    dl->AddText(f, sz, p, c, t);
}
std::string StatusLine() {
    if (g_sess == 0) return g_status;
    if (PeerMismatch()) return "VERSION MISMATCH: you and the host need the same RDR-Online build";
    if (g_relay && !g_lobby_state.empty() && g_lobby_state != "in room" && g_lobby_state != "off") return "Relay: " + g_lobby_state;
    if (g_sess == 2) return g_status;
    if (g_host) return std::to_string(PeerCount()) + "/" + std::to_string(g_cfg_maxp) + " players" + (g_lobby_code.empty() ? "" : "   code " + g_lobby_code);
    bool hostlive = g_seen[g_host_slot] && QuietMs(g_host_slot) < 4000;
    if (g_seen[g_host_slot] && !hostlive && BusyNow(g_host_slot, Ms())) return "The host is loading the map...";   // A11: it says so itself: not gone
    if (g_seen[g_host_slot] && !hostlive) return "Host left (no packets for " + std::to_string((QuietMs(g_host_slot)) / 1000) + " s)";
    return hostlive ? "In lobby" : "Connected to the relay, waiting for the host...";
}


// table row: lock flag, room, map, mode, players, ping, region (fractions of the row width)
void DrawCols(ImDrawList* dl, const Item& it, ImVec2 a, ImVec2 b, float rowh, ImU32 col) {
    static const float fx[7] = {0.0f, 0.045f, 0.33f, 0.52f, 0.675f, 0.80f, 0.875f};
    float w = b.x - a.x, y = a.y + rowh * 0.18f;
    for (size_t c = 0; c < it.cols.size() && c < 7; c++) {
        float x = a.x + w * fx[c] + (c == 0 ? 10.f : 4.f);
        float mw = w * ((c + 1 < 7 ? fx[c + 1] : 1.0f) - fx[c]) - 8.f;
        if (c == 0) {
            if (it.cols[0] == "L") {   // padlock
                float lh = ImGui::GetTextLineHeight();
                dl->AddRectFilled(ImVec2(x, y + lh * 0.38f), ImVec2(x + lh * 0.7f, y + lh * 0.95f), col, 2);
                dl->AddCircle(ImVec2(x + lh * 0.35f, y + lh * 0.38f), lh * 0.22f, col, 12, 2.f);
            }
            continue;
        }
        dl->AddText(ImVec2(x, y), col, Trunc(it.cols[c], mw).c_str());
    }
}
void DrawPanel(const In& in, ImVec2 disp) {
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    float lh = ImGui::GetTextLineHeight();
    float rowh = lh * 1.7f;
    float w = std::min(disp.x * 0.94f, (g_scr == Scr::Browse ? lh * 58.f : lh * 34.f));
    int maxrows = std::max(5, int((disp.y * 0.86f - lh * 8.f) / rowh));
    float x0 = (disp.x - w) / 2;
    dl->AddRectFilled(ImVec2(0, 0), disp, IM_COL32(0, 0, 0, g_scr == Scr::Pause ? 120 : 175));
    if (g_scr == Scr::Text) {
        float ow = std::min(disp.x * 0.92f, lh * 38.f);
        float ox = (disp.x - ow) / 2, oy = disp.y * 0.30f;
        dl->AddRectFilled(ImVec2(ox - 12, oy - 12), ImVec2(ox + ow + 12, oy + lh * 6.6f), IM_COL32(25, 20, 12, 245), 8);
        dl->AddRect(ImVec2(ox - 12, oy - 12), ImVec2(ox + ow + 12, oy + lh * 6.6f), kGold, 8);
        Shadow(dl, ImVec2(ox, oy), kGold, g_txt_title.c_str());
        std::string shown = g_txt_buf + ((Ms() / 400) % 2 ? "_" : " ");
        dl->AddRectFilled(ImVec2(ox, oy + lh * 1.5f), ImVec2(ox + ow, oy + lh * 3.4f), IM_COL32(0, 0, 0, 220), 4);
        Shadow(dl, ImVec2(ox + 8, oy + lh * 1.9f), kWhite, shown.c_str());
        char cnt[24]; std::snprintf(cnt, sizeof(cnt), "%zu/%zu", g_txt_buf.size(), g_txt_max);
        dl->AddText(ImVec2(ox + ow - ImGui::CalcTextSize(cnt).x - 8, oy + lh * 1.9f), kGrey, cnt);
        dl->AddText(ImVec2(ox, oy + lh * 4.0f), kGrey, "Type on the keyboard (Steam Deck: STEAM + X).  Ctrl+V pastes.");
        dl->AddText(ImVec2(ox, oy + lh * 5.1f), kGrey, "Enter / A = done     Esc / B = cancel");
        return;
    }
    const char* title = g_scr == Scr::Main ? "RDR  ONLINE" : g_scr == Scr::HostSetup ? "HOST A GAME" : g_scr == Scr::Browse ? "SERVER BROWSER" : g_scr == Scr::Info ? "SERVER INFO" : g_scr == Scr::Settings ? "SETTINGS" : g_scr == Scr::Hud ? "HUD OPTIONS" : g_scr == Scr::Lobby ? (g_host ? "LOBBY (HOST)" : "LOBBY") : g_scr == Scr::Admin ? "ADMIN POWERS" : (RDR_PLAYTEST_CHEATS && g_scr == Scr::Cheats) ? "CH" "EATS" : g_scr == Scr::Shop ? "SHOP" : g_scr == Scr::Quests ? "QUESTS" : g_scr == Scr::Story ? "STORY LEVELS" : "ONLINE";
    float y = disp.y * 0.07f;
    Shadow(dl, ImVec2(x0, y), kGold, title, 2.0f);
    y += lh * 2.6f;
    if (g_scr == Scr::Lobby && g_host && !g_local_host && g_conn == 1 && !g_jc_cache.empty()) {   // a room on a relay server: the code names the relay only
        Shadow(dl, ImVec2(x0, y), IM_COL32(150, 220, 255, 255), ("JOIN CODE   " + g_jc_cache).c_str(), 1.5f);
        y += lh * 1.9f;
        Shadow(dl, ImVec2(x0, y), IM_COL32(200, 200, 200, 255), "Room on a relay server: players do not see your address", 1.0f);
        y += lh * 1.6f;
    }
    if (g_scr == Scr::Lobby && g_local_host && LocalRelayRunning()) {
        if (g_jc_cache.empty() || Ms() - g_jc_ms > 2500) { std::string nc = JoinCode(LocalRelayPort()); if (nc != g_jc_cache) LOGR("host: join code %s (%s)", nc.c_str(), NatStatus().c_str()); g_jc_cache = nc; g_jc_ms = Ms(); }
        std::string c = "JOIN CODE   " + g_jc_cache;
        Shadow(dl, ImVec2(x0, y), IM_COL32(150, 220, 255, 255), c.c_str(), 1.5f);
        y += lh * 1.9f;
        Shadow(dl, ImVec2(x0, y), IM_COL32(200, 200, 200, 255), NatStatus().c_str(), 1.0f);
        y += lh * 1.7f;
        Shadow(dl, ImVec2(x0, y), IM_COL32(255, 200, 100, 255), "Anyone you give this code to can find your internet address.", 1.0f);
        y += lh * 1.4f;
        Shadow(dl, ImVec2(x0, y), IM_COL32(255, 200, 100, 255), "Share it only with people you trust.", 1.0f);
        y += lh * 1.7f;
        if (!JoinCodeHasPublic() && NatStatus().find("etting up") == std::string::npos) {   // O3: the router question is answered and the code holds no address a friend elsewhere could reach
            Shadow(dl, ImVec2(x0, y), IM_COL32(255, 200, 100, 255), "This code works on your home network only", 1.0f);
            y += lh * 1.7f;
        }
    } else if (g_scr == Scr::Lobby && g_relay && !g_lobby_code.empty()) {
        std::string c = "ROOM CODE   " + g_lobby_code;
        Shadow(dl, ImVec2(x0, y), IM_COL32(150, 220, 255, 255), c.c_str(), 1.5f);
        y += lh * 2.0f;
    } else if (g_scr == Scr::Lobby && g_sess && !g_relay) {
        Shadow(dl, ImVec2(x0, y), IM_COL32(150, 220, 255, 255), g_host ? "Direct room: friends join your address on the port in SETTINGS" : "Direct connection", 1.0f);
        y += lh * 1.8f;
    }
    // visible window of rows
    int total = int(g_items.size());
    if (g_sel < g_scroll) g_scroll = g_sel;
    if (g_sel >= g_scroll + maxrows) g_scroll = g_sel - maxrows + 1;
    g_scroll = std::max(0, std::min(g_scroll, std::max(0, total - maxrows)));
    for (int i = 0; i < total; i++) { g_items[i].a = ImVec2(-1, -1); g_items[i].b = ImVec2(-1, -1); }
    for (int i = g_scroll; i < total && i < g_scroll + maxrows; i++) {
        Item& it = g_items[i];
        ImVec2 a(x0, y), b(x0 + w, y + rowh - 4);
        it.a = a; it.b = b;
        bool sel = i == g_sel && !it.header;
        if (it.header && !it.cols.empty()) DrawCols(dl, it, a, b, rowh, kGold);
        else if (it.header) {
            Shadow(dl, ImVec2(a.x + 4, a.y + rowh * 0.18f), it.enabled ? kGold : IM_COL32(190, 190, 160, 255), it.label.c_str());
            if (!it.value.empty()) { float vw = ImGui::CalcTextSize(it.value.c_str()).x; dl->AddText(ImVec2(b.x - vw - 10, a.y + rowh * 0.18f), kGrey, it.value.c_str()); }
        } else {
            dl->AddRectFilled(a, b, sel ? IM_COL32(190, 140, 40, 235) : IM_COL32(40, 32, 22, 200), 5);
            if (sel) dl->AddRect(a, b, kGold, 5, 0, 2.f);
            ImU32 col = !it.enabled ? (sel ? IM_COL32(95, 70, 20, 255) : kGrey) : sel ? IM_COL32(0, 0, 0, 255) : kWhite;
            if (!it.cols.empty()) DrawCols(dl, it, a, b, rowh, col);
            else dl->AddText(ImVec2(a.x + 12, a.y + rowh * 0.18f), col, it.label.c_str());
            if (!it.value.empty() || it.adjustable) {
                std::string val = (it.adjustable && sel ? "<  " : "") + it.value + (it.adjustable && sel ? "  >" : "");
                float vw = ImGui::CalcTextSize(val.c_str()).x;
                dl->AddText(ImVec2(b.x - vw - 12, a.y + rowh * 0.18f), col, val.c_str());
            }
        }
        y += rowh;
    }
    if (total > maxrows) {
        char sc[32]; std::snprintf(sc, sizeof(sc), "%d-%d of %d", g_scroll + 1, std::min(total, g_scroll + maxrows), total);
        dl->AddText(ImVec2(x0 + w - ImGui::CalcTextSize(sc).x, y), kGrey, sc);
    }
    y = disp.y * 0.86f;
    std::string st = g_scr == Scr::Browse ? std::string(g_rooms_status) : StatusLine();
    ImU32 sc = (st.find("MISMATCH") != std::string::npos || st.find("left") != std::string::npos || st.find("not answer") != std::string::npos || st.find("WRONG") != std::string::npos || st.find("FULL") != std::string::npos) ? IM_COL32(255, 120, 120, 255) : IM_COL32(150, 230, 150, 255);
    Shadow(dl, ImVec2(x0, y), sc, ("Status: " + st).c_str());
    y += lh * 1.4f;
    if (!g_msg.empty() && Ms() - g_msg_ms < 7000) { Shadow(dl, ImVec2(x0, y), IM_COL32(255, 200, 100, 255), g_msg.c_str()); y += lh * 1.4f; }
    dl->AddText(ImVec2(x0, disp.y * 0.95f), kGrey, "A / Enter select      B / Esc back      D-pad / arrows move, left-right change values      mouse works too");
}

// ---- scripted menu input for unattended proofs (rdr-online.ini: autotest=wopen,o,d,...) ----
std::string g_autotest;
void AutoTest(In& in) {
    static std::vector<std::string> tok;
    static size_t ti = 0;
    static uint32_t until = 0, deadline = 0;
    static bool parsed = false;
    if (!parsed) {
        parsed = true;
        size_t a = 0;
        while (a <= g_autotest.size()) {
            size_t b = g_autotest.find(',', a);
            if (b == std::string::npos) b = g_autotest.size();
            if (b > a) tok.push_back(g_autotest.substr(a, b - a));
            a = b + 1;
        }
    }
    uint32_t now = Ms();
    if (ti >= tok.size() || int32_t(now - until) < 0) return;
    const std::string& t = tok[ti];
    auto adv = [&](uint32_t gap) { ti++; until = now + gap; deadline = 0; };
    if (t[0] == 'w' && std::isdigit(uint8_t(t[1]))) { adv(std::atoi(t.c_str() + 1)); return; }
    if (t == "wopen") { if (g_scr == Scr::Main) adv(500); return; }
    if (t.rfind("wlobby", 0) == 0) { if (g_scr == Scr::Lobby && PeerCount() >= std::max(1, std::atoi(t.c_str() + 6))) adv(500); return; }
    if (t == "wplay") { if (input::GetScreen() == input::Screen::Play) adv(500); return; }
    if (t.rfind("pick:", 0) == 0) {
        if (!deadline) deadline = now + 25000;
        std::string pre = t.substr(5);
        for (size_t i = 0; i < g_items.size(); i++) if (g_items[i].enabled && g_items[i].label.rfind(pre, 0) == 0) { g_sel = int(i); adv(600); return; }
        if (int32_t(now - deadline) > 0) adv(0);
        return;
    }
    if (t == "pause") { if (g_sess == 2) GoPause(); LOGR("autotest: pause (menu screen %d)", int(g_scr)); adv(700); return; }
    if (t == "close") { CloseMenu(); LOGR("autotest: close"); adv(500); return; }
    if (t == "items") { std::string all; for (auto& it : g_items) all += it.label + (it.value.empty() ? "" : "=" + it.value) + " | "; LOGR("autotest: items [screen %d] %s", int(g_scr), all.c_str()); adv(300); return; }
    if (t == "natpause") { g_test_start = 12; LOGR("autotest: natpause (native Start press)"); adv(1500); return; }
    if (t == "storyquit") { g_exit_any = true; g_exit_menu = int(Ms() | 1u); LOGR("autotest: storyquit (the game's own quit from single player, dev test only)"); adv(700); return; }
    if (t == "natquit") { g_exit_menu = int(Ms() | 1u); LOGR("autotest: natquit (the game's own quit, session left alone)"); adv(700); return; }
    if (t == "powers") { PowersReadout(); adv(300); return; }
    if (t.rfind("pos", 0) == 0) { LogLocalPos(t.size() > 4 ? t.c_str() + 4 : "now"); adv(200); return; }   // pos[:tag]
    if (t.rfind("hold:", 0) == 0) { unsigned b = 0; int ly = 0, ms = 0; std::sscanf(t.c_str() + 5, "%x:%d:%d", &b, &ly, &ms); AutoTestHold(uint16_t(b), int16_t(ly), uint32_t(ms)); adv(uint32_t(ms) + 100); return; }   // hold:BTNHEX:LY:MS (pad buttons + left stick y)
    if (t == "joincode") { JoinByCode(g_ini_joincode); adv(2000); return; }
    if (t == "status") { LOGR("autotest: status sess %d scr %d screen %d fe %d paused %u status '%s'", g_sess, int(g_scr), int(input::GetScreen()), int(g_gs_frontend.load()), unsigned(kernel::G<uint8_t>(0x65A934)), g_status.c_str()); adv(300); return; }
    if (t == "levels") { std::string all; for (int i = 0; i < app::LevelSlotCount(); i++) { std::string nm; uint32_t sub = 0; if (app::LevelSlotInfo(i, nm, sub)) all += std::to_string(i) + "=" + nm + ":" + std::to_string(sub) + " "; } LOGR("autotest: levels %s", all.c_str()); adv(300); return; }
    if (t.rfind("level:", 0) == 0) { int slot = std::atoi(t.c_str() + 6); std::string nm; uint32_t sub = 0; app::LevelSlotInfo(slot, nm, sub); CloseMenu(); app::RequestLevel(slot); LOGR("autotest: level slot %d = %s %u (offline, the recomp's own level pick)", slot, nm.c_str(), sub); adv(1000); return; }
#if RDR_PLAYTEST_CHEATS
    if (t == "cheats") { g_scr = Scr::Cheats; g_sel = 0; g_scroll = 0; LOGR("autotest: cheats screen (offline %d, screen %d)", int(g_sess == 0 && !g_enabled), int(input::GetScreen())); adv(800); return; }
    if (t.rfind("run:", 0) == 0) { g_run_idx = std::atoi(t.c_str() + 4) & 3; g_off_on = true; LOGR("autotest: run speed idx %d", g_run_idx.load()); adv(300); return; }
    if (t.rfind("flag:", 0) == 0) { int b = 0, v = 0; std::sscanf(t.c_str() + 5, "%d:%d", &b, &v); OfflineSetFlag(uint32_t(b), v != 0); adv(300); return; }   // flag:BIT:0|1 (offline cheats)
    if (t == "heal") { g_adm_action = 2; g_off_on = true; adv(300); return; }
    if (t.rfind("gspd:", 0) == 0) { g_gspd_idx = std::atoi(t.c_str() + 5) % 3; g_off_on = true; LOGR("autotest: game speed idx %d", g_gspd_idx.load()); adv(300); return; }
#endif
    if (t == "drop") { devtools::Press(5); LOGR("autotest: drop"); adv(300); return; }
    if (t == "f3" || t == "f4") { devtools::Press(t[1] - '0'); LOGR("autotest: %s", t.c_str()); adv(700); return; }
    if (t.rfind("type:", 0) == 0) { in.typed = t.substr(5); LOGR("autotest: type"); adv(500); return; }
    if (t == "s") in.start = true; else if (t == "u") in.up = true; else if (t == "d") in.down = true; else if (t == "l") in.left = true; else if (t == "r") in.right = true;
    else if (t == "o") in.ok = true; else if (t == "b") in.back = true;
    LOGR("autotest: %s", t.c_str());
    adv(700);
}

// ---- session watch (UI thread, every frame): leaving, a host that is gone, players that went silent ----
void SessionWatch(bool& open) {
    static bool seen_play = false;
    static uint32_t fe_since = 0;
    uint32_t now = Ms();
    if (g_sess == 1 && !g_host && g_game_cmd.load() == 2 && now - g_game_cmd_ms.load() < 15000) {   // the host closed the room while we sat in the lobby
        g_game_cmd = 0;
        LeaveSession(); GoMain(); g_status = "The host closed the room"; Notice(g_status); LOGR("session: the host closed the room"); open = true;
        return;
    }
    if (g_sess != 2) { seen_play = false; fe_since = 0; return; }
    if (g_rematch_transit.exchange(false)) { seen_play = false; fe_since = 0; }
    if (g_rematch_busy.load()) { seen_play = false; fe_since = 0; }   // a rematch / next map is loading: the front end in between is part of it
    bool fe = g_gs_frontend.load(), loading = g_gs_loading.load();
    uint32_t ps = g_play_since.load();
    bool settled = ps && now - ps > 10000;      // in play for 10 s: level loads on the other side are over too
    if (!fe && !loading) seen_play = true;
    // backing out through the game's own menus ends the session (not a level load, not a rematch reload)
    if (seen_play && fe && !RematchPending() && !DirectStartPending()) {
        if (!fe_since) fe_since = now;
        else if (now - fe_since > 6000) { LeaveSession(); GoMain(); g_status = "You left the match"; LOGR("session: back in the game's menus: the session is closed"); open = true; return; }
    } else fe_since = 0;
    // the host is gone: say so and go back to the ONLINE menu
    if (!g_host && g_local != g_host_slot) {
        bool told = g_game_cmd.load() == 2 && now - g_game_cmd_ms.load() < 15000;
        // a host this PC has not heard in this match yet (joined, but its load began before a packet got here) is quiet since this PC got in play. Before, the rule needed "seen", so such a host could die in its load and nobody was ever told (the 12/16 control run showed the race).
        bool counts = g_seen[g_host_slot] || !g_test_oldhostrule;
        uint32_t hquiet = g_seen[g_host_slot] ? QuietMs(g_host_slot, now) : now - ps;
        bool silent = settled && counts && hquiet > 20000 && !BusyNow(g_host_slot, now);   // a host that says "busy" (a long map load) is not gone; a host that died stops saying it and is gone 3 s later   // 20 s: a slow PC hosting can take that long over a map reload; a host that leaves on purpose says so at once
        if (!g_cfg_busyword) { static uint32_t dg = 0; if (now - dg > 5000) { dg = now; LOGR("session: (control) host slot %d: settled %d, heard %d, quiet %u ms, in play here %u ms, screen %d", int(g_host_slot), int(settled), int(g_seen[g_host_slot]), QuietMs(g_host_slot, now), ps ? now - ps : 0u, int(g_peer_screen[g_host_slot])); } }
        if (told || silent) {
            static uint32_t mig_t0 = 0;
            if (!mig_t0) mig_t0 = now;
            int nh = -1;   // HOST MIGRATION: the relay hands the room to the lowest remaining slot and says so in the ROSTER
            if (g_cfg_migrate && g_sess == 2 && settled) { std::lock_guard rl(g_roster_lock); for (int i = 0; i < kMaxSlots; i++) if (i != g_host_slot && !g_roster[i].empty() && g_roster[i].back() == '\x01') nh = i; }
            if (nh >= 0) {
                int old = g_host_slot; g_host_slot = nh; g_game_cmd = 0; mig_t0 = 0;
                g_left[old] = true;
                FeedLine_(NameOf(old) + " left: " + (nh == g_local ? std::string("you are") : NameOf(nh) + " is") + " the host now");
                if (nh == g_local) { g_host = true; g_cfg_bots = int(g_last_bots & 15); g_cfg_fill = 2; g_leg_bots = int(g_last_bots & 15); g_leg_extras = int(g_last_bots >> 4); g_snap_ms_reset = true; }   // the new host keeps the old host's bot counts (not saved)
                LOGR("migrate: host left (slot %d): slot %d is the host now%s (match goes on, bots %u, mask %X)", old, nh, nh == g_local ? " = ME" : "", unsigned(g_last_bots), unsigned(g_last_mask));
                return;
            }
            if (g_cfg_migrate && g_sess == 2 && settled && now - mig_t0 < 10000) { /* the ROSTER with the new host is on its way */ }
            else {
                mig_t0 = 0;
                g_game_cmd = 0;
                LOGR("session: host left (%s)", told ? "it said so" : "silent for 20 s");
                if (!told) { uint32_t bt = g_busy_msv[g_host_slot].load(); LOGR("session: host slot %d heard in this match %d, quiet %u ms, in play here %u ms, its last busy word %s%u ms ago (%u heard)", int(g_host_slot), int(g_seen[g_host_slot]), QuietMs(g_host_slot, now), ps ? now - ps : 0u, bt ? "" : "never / ", bt ? uint32_t(std::max(0, int32_t(now - bt))) : 0u, g_busy_rx[g_host_slot].load()); }
                LeaveMatchToMenu("HOST LEFT - the match is over");
                open = true;
                return;
            }
        }
    }
    if (g_host && g_local == g_host_slot && settled) {
        static uint32_t snap_ms = 0, menu_since[kIds] = {}, resend_ms[kIds] = {};
        if (g_snap_ms_reset) { g_snap_ms_reset = false; snap_ms = 0; }
        if (now - snap_ms > 3000) {   // SCORE snapshot: the host's tally is the scoreboard for everybody (also what a returning player starts from)
            snap_ms = now;
            GamePacket gp{};
            gp.magic = kGameMagic; gp.slot = uint8_t(g_host_slot); gp.cmd = 5;
            { std::lock_guard lock(g_lock); for (int i = 0; i < 4; i++) { gp.a |= uint32_t(std::min(255, std::max(0, g_kills[i]))) << (8 * i); gp.b |= uint32_t(std::min(255, std::max(0, g_deaths[i]))) << (8 * i); } }
            Tx(&gp, sizeof(gp));
            {   // slots 4..7 (humans, bots or extras): their tally rides a second snapshot, always (it was sent only when extras were bots)
                GamePacket g2{}; g2.magic = kGameMagic; g2.slot = uint8_t(g_host_slot); g2.cmd = 8;
                { std::lock_guard lock(g_lock); for (int i = 0; i < 4; i++) { g2.a |= uint32_t(std::min(255, std::max(0, g_kills[4 + i]))) << (8 * i); g2.b |= uint32_t(std::min(255, std::max(0, g_deaths[4 + i]))) << (8 * i); } }
                Tx(&g2, sizeof(g2));
            }
        }
        if (g_sess == 2 && (g_match_start || g_winner != -1)) {   // G7: the match clock + the winner are the host's: once a second, and 3 times the moment it ends
            static uint32_t clk_ms = 0, over_ms = 0; static int clk_w = -1;
            bool ended = g_winner != -1 && clk_w == -1;
            if (ended) over_ms = now | 1u;
            if (g_winner == -1) over_ms = 0;
            // the end is told for 9 s only: the next match's START comes 12 s after it, and an old "over" must never reach a PC that already loads the next one
            bool quiet = g_winner != -1 && over_ms && int32_t(now - over_ms) > 9000;   // (signed: over_ms is now | 1, one ahead of an even now; unsigned, that frame read as "9 s over" and the end's 3 sends + log line were skipped half the time: v47 gate d, DT1)
            if (!quiet && (ended || now - clk_ms > 1000)) {
                clk_ms = now;
                GamePacket gp{}; gp.magic = kGameMagic; gp.slot = uint8_t(g_host_slot); gp.cmd = 9; gp.a = g_match_start ? now - g_match_start : 0u; gp.b = uint32_t(int32_t(g_winner));
                for (int k = 0; k < (ended ? 3 : 1); k++) Tx(&gp, sizeof(gp));
                if (ended) LOGR("match: told everybody the match is over, winner %d", g_winner);
            }
            clk_w = g_winner;
        }
        if (g_cfg_jip && g_sess == 2 && (g_last_mask || HouseHere()) && g_winner == -1 && !RematchPending() && !DirectStartPending()) {   // JIP: a player who joined the room while the match runs
            static uint32_t new_since[kIds] = {}, jip_ms = 0;
            uint32_t add = 0;
            for (int i = HouseHere() ? 0 : 1; i < kMaxSlots; i++) {
                bool fresh = g_seen[i] && QuietMs(i, now) < 1500;
                if (fresh && !((g_last_mask >> i) & 1) && g_peer_screen[i] == uint8_t(input::Screen::Menu)) {
                    if (!new_since[i]) new_since[i] = now;
                    if (now - new_since[i] > 3000) {
                        if (i < kNativeHumans) add |= 1u << i;   // seats 5+ are never reloaded in mid-match (untested engine path): they join at the next map and are told so
                        else { static uint32_t told[kIds] = {}; if (now - told[i] > 30000) { told[i] = now; FeedLine_(NameOf(i) + " is waiting in the lobby and joins at the next map"); LOGR("jip: slot %d (%s) waits in the lobby for the next map (seat 5+)", i, NameOf(i).c_str()); } }
                    }
                }
                else new_since[i] = 0;
            }
            if (add && __builtin_popcount(uint32_t(g_last_mask) | add) > 3) {   // a reload that would seat a 4th HUMAN crashes the engine (suite O: the 4th viewport is not rebuilt): seat only up to 3, the rest wait in the lobby for the next map
                static uint32_t warn_ms = 0;
                while (add && __builtin_popcount(uint32_t(g_last_mask) | add) > 3) add &= ~(1u << (31 - __builtin_clz(add)));
                if (now - warn_ms > 20000) { warn_ms = now; LOGR("jip: a 4th human is waiting in the lobby: seated at the next map (an in-match reload for 4 humans crashes the engine)"); for (int i = HouseHere() ? 0 : 1; i < kMaxSlots; i++) if (g_seen[i] && !((uint32_t(g_last_mask) | add) >> i & 1) && QuietMs(i, now) < 1500 && g_peer_screen[i] == uint8_t(input::Screen::Menu)) FeedLine_(NameOf(i) + " is waiting in the lobby and joins at the next map"); }
            }
            if (add && now - jip_ms > 45000) { jip_ms = now; for (int i = 0; i < kMaxSlots; i++) new_since[i] = 0; HostLateJoin(uint32_t(g_last_mask) | add); return; }
            // REFILL (v44): a player who left the running match (silent 20 s; 12 s = "left", its cowboy is taken out)
            // gives its seat to a bot: the same reload a join makes, with the smaller players mask. Only when that changes the seat plan (fill on), never with a
            // seat 5+ human in the room (those are not reloaded in mid-match, see above), and not within 45 s of the last reload.
            uint32_t gone = 0;
            for (int i = HouseHere() ? 0 : 1; i < kMaxSlots; i++) if (((g_last_mask >> i) & 1) && g_left[i].load() && QuietMs(i, now) > 20000) gone |= 1u << i;
            if (g_cfg_refill && gone && !add && !(g_last_mask & 0xF0u) && now - jip_ms > 45000) {
                uint32_t m = uint32_t(g_last_mask) & ~gone;
                // not when nobody is left to see it (a dedicated server whose last player went): the next map seats bots anyway. Probe 12/06 (reg-v43/refill44b_1.log):
                // after such a reload with no human the three bots made no kill in 130 s (not understood yet, engine GAPS.md); with a player still in, they fight on.
                bool nobody = g_dedicated && !(m & ~MyBit());
                if (!nobody && FillByte(m) != g_last_bots) {
                    jip_ms = now;
                    HostLateJoin(m, true); return;
                }
            }
        }
        for (int i = HouseHere() ? 0 : 1; i < kMaxSlots; i++) {   // a player of this match who sits in the room lobby again (it restarted or rejoined): the same START brings it back into the arena
            bool fresh = g_seen[i] && QuietMs(i, now) < 1500;
            bool inmask = g_last_mask && (g_last_mask >> i) & 1;
            if (!fresh || !inmask || BotSlot(i) || g_peer_screen[i] != uint8_t(input::Screen::Menu)) { menu_since[i] = 0; continue; }
            if (!menu_since[i]) menu_since[i] = now;
            if (now - menu_since[i] > 3000 && now - resend_ms[i] > 6000 && g_winner == -1) {   // (not while the match is over: every START makes a joined PC ignore the end word for 3 s, and the next START is 12 s away anyway)
                resend_ms[i] = now;
                GamePacket gp{};
                gp.magic = kGameMagic; gp.slot = uint8_t(g_host_slot); gp.cmd = 1; gp.a = g_last_map; gp.pad_[0] = g_last_mask; gp.pad_[1] = g_last_bots;
                for (int k = 0; k < 4; k++) Tx(&gp, sizeof(gp));
                LOGR("session: slot %d (%s) is in the lobby while the match runs: START sent again (mask %X, bots %u)", i, NameOf(i).c_str(), unsigned(g_last_mask), unsigned(g_last_bots));
            }
        }
    }
    // another player went silent: the match goes on without it
    for (int i = 0; i < kMaxSlots; i++) {
        if (i == g_local || BotSlot(i) || !g_seen[i] || (i == g_host_slot && !g_host)) continue;
        uint32_t quiet = QuietMs(i, now);
        if (!g_left[i].load() && settled && quiet > 12000 && !BusyNow(i, now)) {   // (not while it says its game is busy)
            g_left[i] = true;
            FeedLine_(NameOf(i) + " left the match");
            LOGR("session: slot %d (%s) left the match (silent %u ms); the match goes on", i, NameOf(i).c_str(), quiet);
        } else if (g_left[i].load() && quiet < 1500) {
            g_left[i] = false;
            FeedLine_(NameOf(i) + " is back");
            LOGR("session: slot %d (%s) is back", i, NameOf(i).c_str());
        }
    }
}

// ---- dedicated server ----
// The 9th actor (the house + 8 fighters) needs the ShareHealth hooks in THIS PC's game code, which is compiled from compiler\config\game_us.toml (the server
// package's Start Server.bat adds them). Without them the server has room for 7 fighters only, as before: said once, the seats are capped to 7.
bool ShareHooksInConfig() {
    static int v = -1;
    if (net::ShareHooksRan()) return true;   // the hooks already ran in this game's code (a level init): they are compiled in
    if (net::ShareHooksMissing()) return false;   // a level wanted the 9th actor and the hooks did not run (config names them, code lacks them)
    if (v < 0) { std::ifstream f(app::ExeDir() / "compiler" / "config" / "game_us.toml"); std::string t((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()); v = t.find("ShareHealthStore") != std::string::npos ? 1 : 0;
        LOGR(v ? "server: compiler config names the ShareHealth hooks: 8 fighter seats (9 actors with the house)" : "server: compiler config has NO ShareHealth hooks (start the server with Server\\Start Server.bat): 7 fighter seats only"); }
    return v == 1;
}
void DedicatedClamp() { g_rot_auto = true; g_cfg_fill = g_srv_bots ? 1 : 0; if (!ShareHooksInConfig() && g_cfg_maxp > 7) g_cfg_maxp = 7; }   // the server owns no seat, so all 8 seats are fighters (4 against 4)'s 7-seat cap stays only for a server without the hooks
void DedicatedPushRules() {
    std::string meta = "{\"mode\":\"" + JEsc(g_mode_name) + "\",\"v\":" + std::to_string(kVersion) + ",\"map\":\"" + JEsc(MapNameForMeta()) + "\"}";
    if (g_local_host) LocalRelaySetRules(MyRulesJson(), meta); else LobbyPushRules(MyRulesJson(), meta);   // a server whose room is on a relay server says it over the lobby connection
}
void DedicatedMode(int at) {
    LoadModes();
    if (g_srv_modes.empty()) g_srv_modes = {"Team Deathmatch", "Deathmatch"};
    g_srv_mode_at = ((at % int(g_srv_modes.size())) + int(g_srv_modes.size())) % int(g_srv_modes.size());
    const std::string& want = g_srv_modes[size_t(g_srv_mode_at)];
    int idx = -1;
    for (size_t i = 0; i < g_modes.size(); i++) if (g_modes[i].name == want) idx = int(i);
    if (idx < 0) { LOGR("server: no game mode called '%s' (server_modes=), Deathmatch instead", want.c_str()); idx = 0; }
    ApplyMode(idx);
    DedicatedClamp();
    LOGR("server: game mode of the next match: %s (%d of %d)", g_mode_name.c_str(), g_srv_mode_at + 1, int(g_srv_modes.size()));
}
void DedicatedNextMode() { DedicatedMode(g_srv_mode_at + 1); DedicatedPushRules(); }
// ---- votes on a dedicated server. Players type in chat (or press the pause menu's VOTE rows, which send the same lines):
//   !vote nextmap | !vote nobots | !vote bots     then everybody: !yes / !no        !help lists them
// One vote at a time, 30 s, more than half of the players in the room must say yes, then a cooldown. The server answers in chat.
uint32_t VoteHumans() {
    uint32_t m = 0;
    for (int i = 0; i < kMaxSlots; i++) if (i != g_local && !BotSlot(i) && g_seen[i] && QuietMs(i) < 4000 && !g_left[i].load()) m |= 1u << i;
    return m;
}
int Bits(uint32_t m) { int n = 0; for (; m; m &= m - 1) n++; return n; }
void VoteTick() {
    static int kind = 0;                       // 0 none, 1 next map, 2 bots off, 3 bots on
    static uint32_t t0 = 0, cool_until = 0, yes = 0, no = 0, help_ms = 0, empty_since = 0;
    static const char* const kWhat[4] = {"", "skip to the next map", "play without bots", "bring the bots back"};
    uint32_t now = Ms(), hum = VoteHumans();
    auto say = [](const std::string& t) { ChatSend(t.substr(0, 99)); };
    static uint32_t refuse_ms = 0;             // "not now" answers: one per 3 s for the whole room, so nobody can make the server flood the chat
    auto refuse = [&](const std::string& t) { if (refuse_ms && now - refuse_ms < 3000) return; refuse_ms = now | 1u; ChatSend(t.substr(0, 99)); };
    std::deque<VoteIn> in;
    { std::lock_guard vl(g_vote_lock); in.swap(g_vote_in); }
    if (g_sess != 2) { if (kind) { kind = 0; LOGR("vote: dropped (no match running)"); } return; }
    if (!hum) { if (!empty_since) empty_since = now; if (!g_srv_bots && now - empty_since > 30000) { g_srv_bots = true; DedicatedClamp(); LOGR("vote: the server is empty, bots are back on for the next match"); } }
    else empty_since = 0;
    for (auto& v : in) {
        if (!((hum >> v.slot) & 1u)) continue;
        std::string t; for (char c : v.text) t += char(std::tolower(static_cast<unsigned char>(c)));
        while (!t.empty() && t.back() == ' ') t.pop_back();
        if (t == "!yes" || t == "!no") {
            if (!kind) continue;
            uint32_t b = 1u << v.slot;
            if (t == "!yes") { yes |= b; no &= ~b; } else { no |= b; yes &= ~b; }
            LOGR("vote: %s says %s", NameOf(v.slot).c_str(), t.c_str() + 1);
            continue;
        }
        if (t.rfind("!vote", 0) != 0) {
            if (now - help_ms > 8000 || !help_ms) { help_ms = now | 1u; say("Votes: !vote nextmap, !vote nobots, !vote bots - then everybody types !yes or !no"); }
            continue;
        }
        std::string w = t.size() > 6 ? t.substr(6) : "";
        if (w == "togglebots") w = g_srv_bots ? "nobots" : "bots";
        int k = w == "nextmap" || w == "map" ? 1 : w == "nobots" ? 2 : w == "bots" ? 3 : 0;
        if (!k) { refuse("Votes: !vote nextmap, !vote nobots, !vote bots - then everybody types !yes or !no"); continue; }
        if (kind) { refuse("A vote is running already: type !yes or !no"); continue; }
        if (int32_t(now - cool_until) < 0) { refuse("The next vote can start in " + std::to_string((cool_until - now) / 1000 + 1) + " s"); continue; }
        if (k == 1 && g_winner != -1) { refuse("The match is over already, the next map is loading"); continue; }
        if (k == 2 && !g_srv_bots) { refuse("The bots are off already (from the next match)"); continue; }
        if (k == 3 && g_srv_bots) { refuse("The bots are on already"); continue; }
        kind = k; t0 = now; yes = 1u << v.slot; no = 0;
        LOGR("vote: started by %s: %s", NameOf(v.slot).c_str(), kWhat[k]);
        say("VOTE by " + NameOf(v.slot) + ": " + kWhat[k] + "? Type !yes or !no (30 s)");
    }
    if (!kind) return;
    int h = Bits(hum), y = Bits(yes & hum), n = Bits(no & hum);
    bool pass = h > 0 && y * 2 > h, fail = !pass && (h == 0 || n * 2 >= h || now - t0 > 30000);
    if (!pass && !fail) return;
    int k = kind; kind = 0; cool_until = now + uint32_t(g_vote_cool_s) * 1000u;
    LOGR("vote: %s (%s): %d yes, %d no, %d player(s)", pass ? "PASSED" : "FAILED", kWhat[k], y, n, h);
    if (!pass) { say("Vote failed: " + std::to_string(y) + " yes, " + std::to_string(n) + " no of " + std::to_string(h)); return; }
    if (k == 1) {
        if (g_winner != -1) { say("Vote passed, but the match is over already"); return; }
        if (!g_rotation.empty()) { g_rot_idx = (g_rot_idx + 1) % int(g_rotation.size()); g_map_pick = g_rotation[size_t(g_rot_idx)]; }
        g_winner = -3;      // the host's NEW MATCH path: MATCH OVER, 12 s, then the picked map
        LOGR("vote: next map %d (%s): this match is ended", g_map_pick, MapName(g_map_pick));
        say(std::string("Vote passed: next map ") + MapName(g_map_pick) + " in 12 s");
    } else {
        g_srv_bots = k == 3; DedicatedClamp();
        say(k == 3 ? "Vote passed: the bots are back from the next match" : "Vote passed: no bots from the next match");
    }
}
void DedicatedTick() {
    VoteTick();
    static int st = 0;
    static uint32_t next = 0, gone_since = 0;
    uint32_t now = Ms();
    if (g_sess != 0) gone_since = 0;
    else if (st != 0 && !g_leave_arena_ms.load()) {
        if (!gone_since) gone_since = now;
        if (now - gone_since > 8000) { LOGR("server: the room is gone, opening it again"); st = 0; next = now; gone_since = 0; }
    }
    if (st == 0) {
        if (g_sess != 0 || !HooksOk() || !g_gs_frontend.load() || int32_t(now - next) < 0 || now < 4000) return;
        if (g_scr != Scr::Main) GoMain();
        if (g_name.empty() || g_name == "Cowboy") g_name = "Server";
        DedicatedMode(0);
        g_rot_idx = 0; if (!g_rotation.empty()) g_map_pick = g_rotation[0];
        if (StartHosting()) { GoLobby(); st = 1; next = now + 6000; LOGR("server: DEDICATED SERVER: room open, first match in 6 s (%d seats, bots fill, %d map(s) in the rotation)", g_cfg_maxp, int(std::max<size_t>(1, g_rotation.size()))); }
        else { next = now + 10000; LOGR("server: could not open the room, again in 10 s"); }
    } else if (st == 1) {
        if (g_sess == 1 && int32_t(now - next) >= 0) { LOGR("server: starting the first match"); HostStart(); st = 2; }
    }
}

// ---- per frame ----
void MenuFrame() {
    g_menu_frame_ms = Ms();
    FreezeGuardStart();
    if (g_test_hang == 5 && g_sess == 2 && g_play_since.load() && Ms() - g_play_since.load() > 15000) { LOGR("test: testhang=5, the draw thread hangs in a match"); for (;;) Sleep(1000); }
    if (g_test_hang == 4 && g_leave_arena_ms.load()) { LOGR("test: testhang=4, the draw thread hangs during the leave"); for (;;) Sleep(1000); }
    if (!g_menu_on && !g_sess) return;
    ImVec2 disp = ImGui::GetIO().DisplaySize;
    input::Screen scr = input::GetScreen();
    bool open = g_scr != Scr::Closed;
    In in = PollIn(open && g_scr == Scr::Text);
    if (!g_autotest.empty()) AutoTest(in);
    RigMenuDump();
    // the MAIN menu (HOST / JOIN) is for a player with no session: in a room it is the lobby, in a match the pause menu. No path may leave it up.
    if (g_scr == Scr::Main && g_sess == 2) { LOGR("menu: MAIN was up during a match: showing the pause menu instead"); GoPause(); }
    else if (g_scr == Scr::Main && g_sess == 1) { LOGR("menu: MAIN was up inside a room: showing the lobby instead"); GoLobby(); }
    // a leave must end at the game's front end: watch that the arena really closes (asked again every 4 s: a request made during the MATCH OVER countdown was not taken, suite_ui UIM10; at 60 s the game ends itself, logged, instead of leaving the player in a dead arena)
    if (uint32_t la = g_leave_arena_ms.load()) {
        if (g_gs_frontend.load()) { LOGR("session: back at the front end %u ms after the leave", Ms() - la); g_leave_arena_ms = 0; }
        else if (g_sess != 0) g_leave_arena_ms = 0;   // in a new room already
        else if (Ms() - la > 4000 * uint32_t(g_leave_arena_tries.load() + 1)) { g_leave_arena_tries++; g_exit_menu = int(Ms() | 1u); LOGR("leave: the arena is still up after %u ms, asking the game to quit it again", Ms() - la); }
    }
    const bool seat_known = g_room_ready || g_join_slot >= 0;   // read before the seat is taken over below: a START that comes with the JOINED is judged one frame later, with the right seat
    // keep the lobby / session honest
    {   // in a dedicated server's room my player is record 0 / pad port 0 whatever my seat: the port goes again once the room's rules said "house"
        static bool port_house = false;
        if (g_sess == 1 && !g_host && g_join_slot >= 0 && (g_join_slot != g_local || port_house != g_srv_house.load())) {
            port_house = g_srv_house.load();
            LOGR("menu: relay put us in slot %d%s", g_join_slot.load(), port_house ? " (a dedicated server's room: my player is record 0, pad port 0)" : ""); SetLocalSlot(g_join_slot);
        }
        // A10: a reconnect in a running match got another seat. The relays pass my packets on under the old one, so the match goes on; only when somebody else plays under it too must this PC go (two players in one seat)
        static int seat_said = -1;
        if (!(g_sess == 2 && !g_host && g_relay && g_join_slot >= 0 && g_join_slot != g_local)) seat_said = -1;
        else if (SeatTaken(g_claim_first, g_claim_last, Ms())) {
            LOGR("session: the relay moved this PC from slot %d to slot %d in a running match and another player has slot %d now", g_local, g_join_slot.load(), g_local);
            LeaveMatchToMenu("Another player has your seat now: join again with the same code"); open = true;
        } else if (seat_said != g_join_slot) { seat_said = g_join_slot; LOGR("session: the relay's seat for this PC is %d now, playing on as slot %d", seat_said, g_local); }
        if (!g_enabled) port_house = false;
    }
    if (g_sess && !g_enabled) { g_sess = 0; }
    SayAgainTick();
    SessionWatch(open);
    // the host started the match
    if (g_sess == 1 && !g_host && g_game_cmd.load() == 3 && Ms() - g_game_cmd_ms.load() < 15000) {
        g_game_cmd = 0;
        StartStory(int(g_game_arg.load()));
        open = false;
    }
    if (g_sess == 2 && !g_host && g_game_cmd.load() == 4 && Ms() - g_game_cmd_ms.load() < 15000) {
        g_game_cmd = 0;
        if (g_game_id.load() == g_last_rematch_id.load()) { /* a repeat of the request already acted on */ } else {
        g_last_rematch_id = g_game_id.load();
        g_keep_scores = g_game_keep.load();
        if (g_game_mask.load()) { g_rematch_bots = g_game_bots.load(); g_direct_bots = g_game_bots.load(); g_rematch_mask = g_game_mask.load(); }
        g_rematch = int(g_game_arg.load());
        g_status = "Host started a new match...";
        CloseMenu();
        open = false;
        }
    }
    if (g_sess == 1 && !g_host && seat_known && g_game_cmd.load() == 4 && Ms() - g_game_cmd_ms.load() < 15000 && g_direct_ok && ((g_game_mask.load() >> g_local) & 1u)) {
        // we joined the room while a match was running: the host's next map includes us, start with everybody
        g_game_cmd = 0;
        g_last_rematch_id = g_game_id.load();
        g_level_sel = int(g_game_arg.load());
        g_sess = 2;
        g_status = "Joining the next map...";
        CloseMenu();
        open = false;
        LOGR("start: joining the host's next map, players mask %X", g_game_mask.load());
        g_direct_bots = g_game_bots.load(); g_direct_mask = g_game_mask.load();
    }
    if (g_sess == 1 && !g_host && seat_known && g_game_cmd.load() == 1 && Ms() - g_game_cmd_ms.load() < 15000) {
        g_game_cmd = 0;
        uint32_t sm = g_game_mask.load();
        if ((sm || g_srv_house.load()) && !((sm >> g_local) & 1u)) {   // (mask 0 = the old menu start; a dedicated server never uses it: there it names nobody) A2: a START sent again for a returning player goes to the whole room: a player it does not name waits for the next map
            static uint32_t told = 0; if (!told || Ms() - told > 10000) { told = Ms() | 1u; LOGR("start: players mask %X is not for this seat (%d): staying in the lobby", sm, g_local); }
        } else {
        g_level_sel = int(g_game_arg.load());
        g_sess = 2;
        g_status = "Host started the match...";
        CloseMenu();
        open = false;
        if (g_direct_ok && g_game_mask.load()) { LOGR("start: menu-less, players mask %X", g_game_mask.load()); g_direct_bots = g_game_bots.load(); g_direct_mask = g_game_mask.load(); }
        else MacroStartClient();
        }
    }
    if (g_sess == 1 && !g_host && g_pw_ask.load() == 1 && g_scr != Scr::Text) {   // A8: the room wants a password: ask; Esc / B leaves the room
        g_pw_ask = 2;
        OpenText(g_join_password.empty() ? "This room needs a password" : "Wrong password - try again", "", 12, false, [](const std::string& s) { g_join_password = s; g_pw_ask = 0; });
        g_txt_cancel = [] { LeaveSession(); GoMain(); g_status = "Left the room (no password)"; };
        in = In{}; open = true;   // (a press of this frame was not meant for the field)
    }
    if (g_scr == Scr::Browse && !g_rooms_busy && (g_br_dirty || Ms() - g_br_last_ms > 15000)) { g_br_dirty = false; RefreshBrowse(); }
    {   // the room needs a content pack this PC does not have (or has another version of): leave it and say so
        std::string pb; { std::lock_guard<std::mutex> lk(g_pack_lock); pb = g_pack_block; if (!g_host && g_sess == 1) g_pack_block.clear(); else pb.clear(); }
        if (!pb.empty()) { LeaveSession(); GoMain(); g_status = pb; Notice(pb); open = true; }
    }
    // quick join: take the first open room from the list
    if (g_quick_pending && !g_rooms_busy) {
        g_quick_pending = false;
        RoomInfo pick;
        bool have = false;
        { std::lock_guard lk(g_rooms_lock); for (auto& r : g_rooms) if (!r.lan && !r.locked && r.players < r.max && r.players > 0) { pick = r; have = true; break; } }
        if (have) { if (StartJoinRelay(pick.id, "", pick.name, "", pick.owner)) { AddHistory(pick); g_scr = Scr::Lobby; g_sel = 0; open = true; } }
        else { Notice(g_rooms_status); if (g_scr == Scr::Closed) GoMain(); open = true; }
    }
    // auto open on the first menu screen, hotkeys any time
    if (g_scr == Scr::Closed && g_menu_on && g_menu_auto && !g_auto_done && scr == input::Screen::Menu && g_sess == 0 && Ms() > 2500 && HooksOk()) {   // opens once the desk (book) is up: START needs the state machine hook
        g_auto_done = true;
        GoMain();
        open = true;
    }
    if (g_dedicated) DedicatedTick();
    if (g_scr == Scr::Closed && !g_typing) {
        bool hot = in.start && false;
        bool fg = input::FgOurs();
        uint32_t pad = input::MenuPadBits();
        static bool back_prev = false;
        bool back = ((pad | g_padp_frame) & 512) != 0;
        bool f9 = fg && (input::AsyncDown(VK_F9) || g_ktap_frame[VK_F9]);
#if RDR_PLAYTEST_CHEATS
        bool off_play = g_sess == 0 && !g_enabled && scr == input::Screen::Play;   // playtest cheats: single player / story
#endif
        static bool f9_prev = false;
        bool bsk = fg && scr == input::Screen::Play && g_sess == 2 && (input::AsyncDown(VK_BACK) || g_ktap_frame[VK_BACK]);   // Backspace = the recomp's Back bind; in a match only (out of play it backs out of the game menus)
        static bool bsk_prev = false;
        bool esc = fg && scr == input::Screen::Play && g_sess == 2 && (input::AsyncDown(VK_ESCAPE) || g_ktap_frame[VK_ESCAPE]);   // in a match Start / Esc is OUR pause menu: the native pause (which stops the world) is off
        static bool esc_prev = false;
        bool st = scr == input::Screen::Play && g_sess == 2 && ((pad | g_padp_frame) & 256) != 0;
        static bool st_prev = false;
        if ((back && !back_prev) || (f9 && !f9_prev) || (bsk && !bsk_prev) || (esc && !esc_prev) || (st && !st_prev)) hot = true;
        back_prev = back; f9_prev = f9; bsk_prev = bsk; esc_prev = esc; st_prev = st;
        if (hot) { in.back = false; in.start = false; in.ok = false; }
        if (hot) {
            if (g_sess == 2 && scr == input::Screen::Play) { GoPause(); open = true; }
            else if (g_sess == 1) { GoLobby(); open = true; }
            else if (g_sess == 0 && g_menu_on && scr != input::Screen::Play) { GoMain(); open = true; }
#if RDR_PLAYTEST_CHEATS
            else if (off_play) { g_scr = Scr::Cheats; g_sel = 0; g_scroll = 0; open = true; LOGR("menu: CHEATS (single player)"); }
#endif
            else if (g_sess == 2) { GoPause(); open = true; }
        }
    }
    // a started match that is in play and the macro finished
    if (g_sess == 2 && scr == input::Screen::Play && g_status.find("tart") != std::string::npos) g_status = "In match";
    // input capture follows the menu
    bool want_block = g_scr != Scr::Closed;
    if (want_block != g_menu_blocked) { g_menu_blocked = want_block; input::SetBlocked(want_block); }
    {   // the netplay hook runs once the game reaches its main menu (the intro movies and the title screen run outside it); if it never does, the game code was not linked with our compiler\RDR.lib
        if (!HooksOk() && Ms() > 45000) {
            ImDrawList* dl = ImGui::GetForegroundDrawList();
            const char* a = "RDR ONLINE: waiting for the game's main menu (press Enter at the title screen).";
            const char* b = "Still this after the main menu (the desk with the book) shows: close the game, delete RDR.dll and RDR_built.txt, check compiler\\RDR.lib is the one from the zip, start RDR.exe again.";
            float w = std::max(ImGui::CalcTextSize(a).x, ImGui::CalcTextSize(b).x);
            ImVec2 p((disp.x - w) / 2, disp.y * 0.12f);
            dl->AddRectFilled(ImVec2(p.x - 12, p.y - 8), ImVec2(p.x + w + 12, p.y + ImGui::GetTextLineHeight() * 2.6f + 8), IM_COL32(110, 70, 0, 225), 6);
            dl->AddText(p, IM_COL32(255, 255, 255, 255), a);
            dl->AddText(ImVec2(p.x, p.y + ImGui::GetTextLineHeight() * 1.4f), IM_COL32(255, 230, 190, 255), b);
        }
    }
    if (g_scr == Scr::Closed) {
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        if (g_menu_on && g_sess == 0 && scr == input::Screen::Menu) {
            const char* t = "ONLINE: press Back / Select  (or F9)";
            ImVec2 sz = ImGui::CalcTextSize(t);
            ImVec2 p(disp.x - sz.x - 22, disp.y - sz.y - 18);
            dl->AddRectFilled(ImVec2(p.x - 8, p.y - 4), ImVec2(p.x + sz.x + 8, p.y + sz.y + 4), IM_COL32(0, 0, 0, 170), 4);
            dl->AddText(p, kGold, t);
        }
        // a session banner while the menu is closed: clients that lose the host
        if (g_sess == 2 && !g_host) {
            bool hostlive = g_seen[g_host_slot] && QuietMs(g_host_slot) < 4000;
            static bool red_told = false;
            if (hostlive) red_told = false;
            if (g_seen[g_host_slot] && !hostlive && QuietMs(g_host_slot) > 8000) {
                bool busy = BusyNow(g_host_slot, Ms());   // A11: a host in a long map load says it is busy: no red banner that sends its players away
                if (!busy && !red_told) { red_told = true; LOGR("banner: HOST LEFT shown (host quiet %u ms)", QuietMs(g_host_slot)); }
                const char* t = busy ? "The host is loading the map..." : "HOST LEFT. Press Back / F9 and choose LEAVE MATCH.";
                ImVec2 sz = ImGui::CalcTextSize(t);
                ImVec2 p((disp.x - sz.x) / 2, disp.y * 0.3f);
                dl->AddRectFilled(ImVec2(p.x - 10, p.y - 8), ImVec2(p.x + sz.x + 10, p.y + sz.y + 8), busy ? IM_COL32(60, 50, 30, 225) : IM_COL32(120, 0, 0, 225), 6);
                dl->AddText(p, IM_COL32(255, 255, 255, 255), t);
            }
        }
        return;
    }
    // ----- an open menu -----
    if (g_scr == Scr::Text) {
        auto done = [&](bool keep) {
            auto cb = g_txt_done; auto cx = g_txt_cancel;
            std::string txt = g_txt_buf;
            while (!txt.empty() && txt.back() == ' ') txt.pop_back();
            while (!txt.empty() && txt.front() == ' ') txt.erase(txt.begin());
            g_scr = g_scr_prev;
            input::MenuText(false);
            LOGR("menu: text field '%s' %s (%zu characters)", g_txt_title.c_str(), keep ? "done" : "cancelled", txt.size());
            if (keep && cb) cb(txt);
            if (!keep && cx) cx();
        };
        for (char c : in.typed) if (g_txt_buf.size() < g_txt_max) g_txt_buf += g_txt_codes ? char(std::toupper(uint8_t(c))) : c;
        if (in.bs && !g_txt_buf.empty()) g_txt_buf.pop_back();
        bool sel = false;
        { static bool sel_prev = false; bool sn = ((input::MenuPadBits() | g_padp_frame) & 512) != 0; sel = sn && !sel_prev; sel_prev = sn; }   // pad Back / Select
        if (in.ok || in.start) done(true);            // Enter, pad A, Start
        else if (in.back || sel) done(false);         // Esc, pad B, Select: the text stays as it was
        DrawPanel(in, disp);
        return;
    }
    BuildItems();
    int total = int(g_items.size());
    auto selectable = [&](int i) { return i >= 0 && i < total && !g_items[i].header; };
    if (!selectable(g_sel)) { g_sel = 0; while (g_sel < total && !selectable(g_sel)) g_sel++; }
    auto move = [&](int d) {
        int s = g_sel;
        for (int k = 0; k < total; k++) { s = (s + d + total) % total; if (selectable(s)) { g_sel = s; return; } }
    };
    if (in.up) move(-1);
    if (in.down) move(1);
    // mouse: hover selects (only when it moved), click activates
    if (in.moved) for (int i = 0; i < total; i++) if (selectable(i) && g_items[i].a.x >= 0 && in.mx >= g_items[i].a.x && in.mx < g_items[i].b.x && in.my >= g_items[i].a.y && in.my < g_items[i].b.y) g_sel = i;
    bool clicked_row = false;
    if (in.click) for (int i = 0; i < total; i++) if (selectable(i) && g_items[i].a.x >= 0 && in.mx >= g_items[i].a.x && in.mx < g_items[i].b.x && in.my >= g_items[i].a.y && in.my < g_items[i].b.y) { g_sel = i; clicked_row = true; }
    if (selectable(g_sel)) {
        Item& it = g_items[g_sel];
        if (in.left && it.adj) it.adj(-1);
        if (in.right && it.adj) it.adj(1);
        if ((in.ok || clicked_row) && it.enabled) {
            LOGR("menu: activate '%s' (screen %d)", it.label.c_str(), int(g_scr));
            if (it.act) it.act();
            else if (it.adj) it.adj(1);
        }
    }
    if (in.back || in.rclick) {
        switch (g_scr) {
        case Scr::Main: if (g_sess == 0) CloseMenu(); break;
        case Scr::HostSetup: case Scr::Browse: GoMain(); break;
        case Scr::Info: g_scr = Scr::Browse; g_sel = 0; g_scroll = 0; break;
        case Scr::Settings: SettingsBack(); break;
        case Scr::Hud: g_scr = Scr::Settings; g_sel = 0; g_scroll = 0; break;
        case Scr::Pause: CloseMenu(); break;
        case Scr::Admin: g_scr = Scr::Pause; g_sel = 0; g_scroll = 0; break;
        case Scr::Cheats: CloseMenu(); break;
        case Scr::Shop: case Scr::Quests: g_scr = g_rpg_back; g_sel = 0; g_scroll = 0; break;
        case Scr::Story: g_scr = g_sess ? Scr::Lobby : Scr::Main; g_sel = 0; g_scroll = 0; break;
        default: break;
        }
    }
    if (g_scr == Scr::Lobby && in.back) {
        // Back in the room lobby = leave the room (same as CLOSE ROOM / LEAVE). It used to only hide the menu "to peek at the game",
        // but before START the game is in its front end: the room stayed open with no menu and no hint, which read as a freeze (Deck 11/30)
        if (g_sess == 1) { LeaveSession(); GoMain(); g_status = g_host ? "You closed the room" : "Left the room"; Notice(g_status); LOGR("menu: Back in the lobby: left the room"); }
        else CloseMenu();
    }
    DrawPanel(in, disp);
}
