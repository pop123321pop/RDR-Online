// HOST ON THIS PC : the game carries its own small relay, so hosting needs no outside server.
//  * LocalRelay: the RDRR/RDRL subset the game client speaks (one room), UDP port 27050 (falls back to 27060..27069), plus the LAN discovery answer on 27051.
//  * Nat: UPnP IGD (Windows COM, natupnp.dll) then NAT-PMP maps the port; removed on exit. Fails quietly with a plain reason.
//  * Join code: public IP + LAN IP + port as 18 letters/digits (no ambiguous characters); friends paste it into Join.
// Nothing here knows any server address; the relay only forwards between the members of its one room.
#define NOMINMAX
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <objbase.h>
#include <oleauto.h>
#include <natupnp.h>

#include "core/log.h"
#include "net/net.h"
#include "net/relay_guard.h"
#include "net/join_code.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

namespace net {
namespace {
uint32_t NowMs() { return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }

// ---- tiny JSON helpers (flat lookups only) ----
bool JGetStr(const std::string& j, const char* key, std::string& out) {
    std::string k = std::string("\"") + key + "\"";
    size_t p = 0;
    for (;;) {   // the KEY "name": (v48 review: the first "name" anywhere also matched a VALUE, e.g. a player or mode called "house")
        p = j.find(k, p); if (p == std::string::npos) return false;
        size_t q = p + k.size(); while (q < j.size() && j[q] == ' ') q++;
        if (q < j.size() && j[q] == ':') { p = q; break; }
        p += k.size();
    }
    p++; while (p < j.size() && j[p] == ' ') p++;
    if (p >= j.size() || j[p] != '"') return false;
    std::string o;
    for (p++; p < j.size() && j[p] != '"'; p++) { if (j[p] == '\\' && p + 1 < j.size()) p++; o += j[p]; }
    out = o; return true;
}
std::string LobbyName(const std::string& body, const char* key, size_t limit) {
    std::string raw, name; JGetStr(body, key, raw);
    for (unsigned char c : raw) if (c >= 32 && c < 127 && name.size() < limit) name += char(c);
    return name;
}
bool JGetNum(const std::string& j, const char* key, double& out) {
    std::string k = std::string("\"") + key + "\"";
    size_t p = 0;
    for (;;) {   // the KEY "name": (v48 review: the first "name" anywhere also matched a VALUE, e.g. a player or mode called "house")
        p = j.find(k, p); if (p == std::string::npos) return false;
        size_t q = p + k.size(); while (q < j.size() && j[q] == ' ') q++;
        if (q < j.size() && j[q] == ':') { p = q; break; }
        p += k.size();
    }
    p++; while (p < j.size() && j[p] == ' ') p++;
    char* e = nullptr; double v = std::strtod(j.c_str() + p, &e);
    if (e == j.c_str() + p) return false;
    out = v; return true;
}
// the raw text of an object value: "key":{...}
std::string JGetObj(const std::string& j, const char* key) {
    std::string k = std::string("\"") + key + "\"";
    size_t p = j.find(k); if (p == std::string::npos) return "";
    p = j.find('{', p + k.size()); if (p == std::string::npos) return "";
    int d = 0; bool in = false;
    for (size_t i = p; i < j.size(); i++) {
        char c = j[i];
        if (in) { if (c == '\\') i++; else if (c == '"') in = false; continue; }
        if (c == '"') in = true; else if (c == '{') d++; else if (c == '}' && --d == 0) return j.substr(p, i - p + 1);
    }
    return "";
}
std::string Esc(const std::string& s) { std::string o; for (char c : s) { if (c == '"' || c == '\\') o += '\\'; if (uint8_t(c) >= 32) o += c; } return o; }

constexpr int kRoomSlots = 8;   // = net.cpp kMaxSlots (the one player-count constant; the 16-player step changes both, the suite lint checks they agree)
struct Peer { sockaddr_in a{}; std::string token, name; int slot = -1, plays = -1; uint32_t seen = 0; bool member = false; };   // plays = the seat its last pad packet named: after a reconnect it can differ from the seat it was given
struct Room { bool open = false; std::string name, pw, code, rules = "{}", meta = "{}"; uint32_t id = 0; int max = kRoomSlots; bool pub = true; int bots = 0; int host = 0; };   // host = the creator's slot: 0, or kRoomSlots for a dedicated server (CREATE "house":1: it owns no seat, the room has kRoomSlots seats for people + bots)

SOCKET g_sock = INVALID_SOCKET, g_lan = INVALID_SOCKET;
std::thread g_thr;
std::atomic<bool> g_run{false};
std::atomic<int> g_port{0};
std::mutex g_mu;
std::vector<Peer> g_peers;
Room g_room;
std::string g_lan_name = "RDR-Online host";

bool SameAddr(const sockaddr_in& a, const sockaddr_in& b) { return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port; }
void SendTo(const sockaddr_in& to, const std::string& d) { sendto(g_sock, d.data(), int(d.size()), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to)); }
std::string Frame(uint8_t type, uint16_t seq, const std::string& body) {
    std::string pk = "RDRL"; pk += char(1); pk += char(type); pk += char(seq & 255); pk += char(seq >> 8); pk += body; return pk;
}
std::string RosterJson() {
    std::string o = "{\"players\":[";
    bool first = true;
    for (auto& p : g_peers) if (p.member && p.slot >= 0) { o += std::string(first ? "" : ",") + "{\"slot\":" + std::to_string(p.slot) + ",\"name\":\"" + Esc(p.name) + "\",\"host\":" + (p.slot == g_room.host ? "true" : "false") + "}"; first = false; }
    return o + "]}";
}
void PushRoster() { std::string f = Frame(19, 0, RosterJson()); for (auto& p : g_peers) if (p.member) SendTo(p.a, f); }
int Humans() { int n = 0; for (auto& p : g_peers) if (p.member && p.slot != kRoomSlots) n++; return n; }   // (a dedicated server's own membership is no player)
std::string JoinedJson(const Peer& me) {
    std::string o = "{\"id\":" + std::to_string(g_room.id) + ",\"room\":\"" + Esc(g_room.name) + "\",\"host\":" + (me.slot == g_room.host ? "true" : "false") + ",\"slot\":" + std::to_string(me.slot) +
                    ",\"code\":\"" + g_room.code + "\",\"max\":" + std::to_string(g_room.max) + ",\"public\":" + (g_room.pub ? "true" : "false") + ",\"meta\":" + g_room.meta + ",\"rules\":" + g_room.rules + ",";
    std::string r = RosterJson();
    return o + r.substr(1);   // players:[...]
}
void Err(const sockaddr_in& to, uint16_t seq, const char* code, const char* msg) { SendTo(to, Frame(127, seq, std::string("{\"code\":\"") + code + "\",\"msg\":\"" + msg + "\"}")); }
void DropPeer(size_t i) {
    bool was_host = g_peers[i].member && g_peers[i].slot == g_room.host;
    bool was_member = g_peers[i].member;
    g_peers.erase(g_peers.begin() + long(i));
    if (was_host) { g_room = Room{}; for (auto& p : g_peers) { p.member = false; p.slot = -1; } LOGR("local relay: the host's own game left, room closed"); }
    else if (was_member) PushRoster();
}
std::string RandHex() { static std::mt19937 rg{std::random_device{}()}; char b[16]; std::snprintf(b, sizeof(b), "%08x", unsigned(rg())); return b; }
std::string RandCode() { static std::mt19937 rg{std::random_device{}()}; const char* al = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"; std::string c; for (int i = 0; i < 6; i++) c += al[rg() % 32]; return c; }

void HandleLobby(Peer& p, const char* buf, int n) {
    uint8_t type = uint8_t(buf[5]); uint16_t seq = uint16_t(uint8_t(buf[6]) | (uint8_t(buf[7]) << 8));
    std::string body(buf + 8, size_t(n - 8));
    auto reply = [&](uint8_t t, const std::string& b) { SendTo(p.a, Frame(t, seq, b)); };
    p.seen = NowMs();
    if (type == 1) { reply(2, "{\"token\":\"" + p.token + "\",\"proto\":1,\"server\":\"local\",\"version\":\"local\",\"ok\":true}"); return; }
    if (type == 9) {
        double t = 0; JGetNum(body, "t", t);
        if (!(t >= 0 && t <= 9007199254740992.0)) t = 0;   // reject NaN and values outside the exact integer range before the cast
        reply(10, "{\"t\":" + std::to_string(uint64_t(t)) + ",\"now\":" + std::to_string(NowMs()) + "}"); return;
    }
    std::string tk; if (!JGetStr(body, "token", tk) || tk != p.token) { Err(p.a, seq, "token", "say HELLO first"); return; }
    switch (type) {
    case 20: Err(p.a, seq, "nochar", "no characters on a local relay"); break;
    case 3: case 18: {
        std::string rooms = "[";
        if (g_room.open) rooms += "{\"id\":" + std::to_string(g_room.id) + ",\"hex\":\"" + RandHex() + "\",\"name\":\"" + Esc(g_room.name) + "\",\"code\":\"" + g_room.code + "\",\"locked\":" + (g_room.pw.empty() ? "false" : "true") +
                                  ",\"players\":" + std::to_string(Humans()) + ",\"max\":" + std::to_string(g_room.max) + ",\"bots\":" + std::to_string(g_room.bots) + ",\"meta\":" + g_room.meta + ",\"relay\":\"local\"}";
        reply(4, "{\"motd\":\"\",\"total\":" + std::string(g_room.open ? "1" : "0") + ",\"rooms\":" + rooms + "]}");
        break; }
    case 5: {   // CREATE
        if (g_room.open) { Err(p.a, seq, "exists", "a room is already open on this PC"); break; }
        g_room = Room{}; g_room.open = true;
        g_room.name = LobbyName(body, "room", 40); if (g_room.name.empty()) g_room.name = "Room";
        JGetStr(body, "password", g_room.pw);
        double mx = kRoomSlots; if (JGetNum(body, "max", mx)) g_room.max = int(std::max(2.0, std::min(double(kRoomSlots), mx)));
        g_room.pub = body.find("\"public\":false") == std::string::npos;
        { std::string m = JGetObj(body, "meta"); if (!m.empty()) g_room.meta = m; std::string r = JGetObj(body, "rules"); if (!r.empty()) g_room.rules = r; }
        g_room.id = 0x80000000u | (std::mt19937{std::random_device{}()}() & 0x7FFFFFFFu); g_room.code = RandCode();
        p.name = LobbyName(body, "player", 24); p.member = true; { double h = 0; g_room.host = JGetNum(body, "house", h) && h > 0 ? kRoomSlots : 0; } p.slot = g_room.host;
        LOGR("local relay: room '%s' created (max %d)%s", g_room.name.c_str(), g_room.max, g_room.host ? ", the creator is a dedicated server (house id, no seat)" : "");
        reply(7, JoinedJson(p)); PushRoster();
        break; }
    case 6: {   // JOIN: the one room, whatever the name / code / id says
        if (!g_room.open) { Err(p.a, seq, "noroom", "no room open"); break; }
        std::string pw; JGetStr(body, "password", pw);
        if (!g_room.pw.empty() && pw != g_room.pw) { Err(p.a, seq, "password", "wrong password"); break; }
        if (!p.member) {
            bool used[kRoomSlots] = {}, played[kRoomSlots] = {};
            for (auto& q : g_peers) if (q.member) { if (q.slot >= 0 && q.slot < kRoomSlots) used[q.slot] = true; if (q.plays >= 0 && q.plays < kRoomSlots) played[q.plays] = true; }
            int s = -1;
            for (bool any : {false, true}) for (int i = 0; i < g_room.max && i < kRoomSlots && s < 0; i++) if (!used[i] && (any || !played[i])) s = i;   // a seat somebody still plays under is given last: he would be thrown out of the match
            double w = -1; if (JGetNum(body, "seat", w) && w >= 0 && w < std::min(g_room.max, kRoomSlots) && w == double(int(w)) && !used[int(w)] && !played[int(w)]) s = int(w);   // A10: a player who comes back asks for the seat it had (NaN and out of range fail the comparisons)
            if (s < 0) { Err(p.a, seq, "full", "room full"); break; }
            p.name = LobbyName(body, "player", 24); p.member = true; p.slot = s; p.plays = -1;
            LOGR("local relay: %s joined slot %d", p.name.c_str(), s);
        }
        reply(7, JoinedJson(p)); PushRoster();
        break; }
    case 8: reply(8, "{\"ok\":true}"); if (p.member) { p.member = false; if (p.slot == g_room.host) { g_room = Room{}; for (auto& q : g_peers) { q.member = false; q.slot = -1; } } else PushRoster(); p.slot = -1; } break;
    case 19: reply(19, RosterJson()); break;
    case 14: reply(14, "{\"name\":\"" + Esc(p.name) + "\",\"matches\":0,\"wins\":0,\"kills\":0,\"deaths\":0,\"kd\":0,\"xp\":0,\"level\":1}"); break;
    case 47: { double b = 0; size_t q = 0; int cnt = 0; (void)b; while ((q = body.find("\"slot\"", q)) != std::string::npos) { cnt++; q += 6; } g_room.bots = cnt; reply(47, "{\"ok\":true}"); break; }
    case 22: reply(22, "{\"ok\":true,\"applied\":{}}"); break;
    case 13: reply(13, "{\"ok\":true,\"match\":0}"); break;
    case 21: Err(p.a, seq, "nochar", "no characters"); break;
    case 45: Err(p.a, seq, "type", "not supported"); break;
    default: Err(p.a, seq, "type", "not supported"); break;
    }
}
std::atomic<bool> g_serve_done{true};
void Serve() {
    while (g_run) {
        fd_set fs; FD_ZERO(&fs); FD_SET(g_sock, &fs); SOCKET mx = g_sock;
        if (g_lan != INVALID_SOCKET) { FD_SET(g_lan, &fs); mx = std::max(mx, g_lan); }
        timeval tv{0, 100000};
        int r = select(int(mx) + 1, &fs, nullptr, nullptr, &tv);
        std::lock_guard lk(g_mu);
        if (r > 0 && FD_ISSET(g_sock, &fs)) {
            for (int burst = 0; burst < 64; burst++) {
                char buf[2100]; sockaddr_in from{}; int fl = sizeof(from);
                int n = recvfrom(g_sock, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &fl);
                if (n < 8) break;
                size_t pi = g_peers.size();
                for (size_t i = 0; i < g_peers.size(); i++) if (SameAddr(g_peers[i].a, from)) { pi = i; break; }
                if (!std::memcmp(buf, "RDRL", 4) && n >= 8) {
                    if (pi == g_peers.size()) {
                        if (buf[5] != 1 || g_peers.size() >= 24) continue;   // only HELLO makes a peer
                        Peer np; np.a = from; np.token = RandHex(); np.seen = NowMs(); g_peers.push_back(np); pi = g_peers.size() - 1;
                    }
                    HandleLobby(g_peers[pi], buf, n);
                } else if (!std::memcmp(buf, "RDRR", 4) && pi < g_peers.size() && g_peers[pi].member) {
                    g_peers[pi].seen = NowMs();
                    if (n == 8 + 148 && !std::memcmp(buf + 8, "RDON", 4)) g_peers[pi].plays = uint8_t(buf[8 + 20]);
                    if (!RelayMayForward(buf + 8, n - 8, g_peers[pi].slot, g_room.host)) continue;
                    for (auto& q : g_peers) if (q.member && &q != &g_peers[pi]) sendto(g_sock, buf, n, 0, reinterpret_cast<const sockaddr*>(&q.a), sizeof(q.a));
                }
            }
        }
        if (r > 0 && g_lan != INVALID_SOCKET && FD_ISSET(g_lan, &fs)) {
            char buf[64]; sockaddr_in from{}; int fl = sizeof(from);
            int n = recvfrom(g_lan, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &fl);
            if (n >= 16 && !std::memcmp(buf, "RDRLANQ1", 8) && g_room.open) {
                std::string hex; for (int i = 8; i < 16; i++) { char b[4]; std::snprintf(b, sizeof(b), "%02x", uint8_t(buf[i])); hex += b; }
                std::string a = "RDRLANR1{\"nonce\":\"" + hex + "\",\"port\":" + std::to_string(g_port.load()) + ",\"name\":\"" + Esc(g_room.name) + "\"}";
                sendto(g_lan, a.data(), int(a.size()), 0, reinterpret_cast<const sockaddr*>(&from), sizeof(from));
            }
        }
        uint32_t now = NowMs();
        for (size_t i = 0; i < g_peers.size();) { if (now - g_peers[i].seen > 20000) { LOGR("local relay: %s timed out", g_peers[i].name.c_str()); DropPeer(i); } else i++; }
    }
    g_serve_done = true;
}
SOCKET BindUdp(uint16_t port, bool reuse) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return s;
    if (reuse) { BOOL on = TRUE; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on)); }
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = INADDR_ANY; a.sin_port = htons(port);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { closesocket(s); return INVALID_SOCKET; }
    u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);   // 11/30 leave freeze: Serve drains in a burst loop; a blocking recvfrom with nobody sending (bot-only match after our own socket closed) never returned and LocalRelayStop's join hung the game
    return s;
}

// ---- NAT: UPnP IGD through the Windows COM object, then NAT-PMP ----
std::mutex g_nat_mu;
std::string g_user_ip, g_pub_ip, g_lan_ip, g_nat_msg = "not tried", g_nat_how;
uint16_t g_mapped = 0;
bool g_nat_open = false;

std::string MappedStatus() {
    std::string msg = "UDP " + std::to_string(g_mapped) + " is open on your router";
    if (g_pub_ip.empty() && g_user_ip.empty()) return msg + ", but it gave no public address: friends outside your home may not reach this PC";
    return msg + " and the join code includes a public address";
}
std::string LanIp() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0); if (s == INVALID_SOCKET) return "";
    sockaddr_in d{}; d.sin_family = AF_INET; d.sin_port = htons(9); inet_pton(AF_INET, "192.0.2.1", &d.sin_addr);   // documentation address: connect() on UDP sends nothing, it only picks the route
    std::string r;
    if (connect(s, reinterpret_cast<sockaddr*>(&d), sizeof(d)) == 0) { sockaddr_in me{}; int l = sizeof(me); if (getsockname(s, reinterpret_cast<sockaddr*>(&me), &l) == 0) { char b[32]; inet_ntop(AF_INET, &me.sin_addr, b, sizeof(b)); r = b; } }
    closesocket(s); return r;
}
bool UpnpAdd(uint16_t port, const std::string& lan, std::string& ext) {
    bool ok = false;
    HRESULT hr0 = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IUPnPNAT* nat = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_UPnPNAT, nullptr, CLSCTX_ALL, IID_IUPnPNAT, reinterpret_cast<void**>(&nat))) && nat) {
        IStaticPortMappingCollection* col = nullptr;
        for (int t = 0; t < 4 && !col; t++) { nat->get_StaticPortMappingCollection(&col); if (!col) Sleep(500); }
        if (col) {
            std::wstring wl(lan.begin(), lan.end());
            BSTR proto = SysAllocString(L"UDP"), cl = SysAllocString(wl.c_str()), desc = SysAllocString(L"RDR-Online");
            IStaticPortMapping* m = nullptr;
            HRESULT hr = col->Add(port, proto, port, cl, VARIANT_TRUE, desc, &m);
            if (SUCCEEDED(hr) && m) {
                BSTR eip = nullptr;
                if (SUCCEEDED(m->get_ExternalIPAddress(&eip)) && eip) { for (int i = 0; eip[i]; i++) ext += char(eip[i]); SysFreeString(eip); }
                ok = true; m->Release();
            } else LOGR("nat: UPnP Add failed hr=%08lX", static_cast<unsigned long>(hr));
            SysFreeString(proto); SysFreeString(cl); SysFreeString(desc); col->Release();
        }
        nat->Release();
    }
    if (SUCCEEDED(hr0)) CoUninitialize();
    return ok;
}
void UpnpRemove(uint16_t port) {
    HRESULT hr0 = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IUPnPNAT* nat = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_UPnPNAT, nullptr, CLSCTX_ALL, IID_IUPnPNAT, reinterpret_cast<void**>(&nat))) && nat) {
        IStaticPortMappingCollection* col = nullptr; nat->get_StaticPortMappingCollection(&col);
        if (col) { BSTR proto = SysAllocString(L"UDP"); col->Remove(port, proto); SysFreeString(proto); col->Release(); }
        nat->Release();
    }
    if (SUCCEEDED(hr0)) CoUninitialize();
}

// raw UPnP IGD (SSDP + SOAP over winsock): works when Windows' own UPnP discovery services are off (the COM object then reports no gateway)
struct RawIgd { std::string host, path, svc; int port = 0; bool ok = false; } g_igd;
bool HttpReq(const std::string& host, int port, const std::string& req, std::string& resp) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); if (s == INVALID_SOCKET) return false;
    DWORD tmo = 2500; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo)); setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(uint16_t(port)); if (inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1) { closesocket(s); return false; }
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { closesocket(s); return false; }
    send(s, req.data(), int(req.size()), 0);
    resp.clear(); char b[4096]; int n;
    while ((n = recv(s, b, sizeof(b), 0)) > 0 && resp.size() < 200000) resp.append(b, size_t(n));
    closesocket(s); return !resp.empty();
}
bool SplitUrl(const std::string& u, std::string& host, int& port, std::string& path) {
    if (u.rfind("http://", 0) != 0) return false;
    size_t a = 7, b = u.find('/', a); std::string hp = u.substr(a, b == std::string::npos ? std::string::npos : b - a);
    path = b == std::string::npos ? "/" : u.substr(b);
    size_t c = hp.find(':'); host = hp.substr(0, c); port = c == std::string::npos ? 80 : std::atoi(hp.c_str() + c + 1);
    return !host.empty();
}
std::string Between(const std::string& s, const std::string& a, const std::string& b, size_t from = 0, size_t* endp = nullptr) {
    size_t i = s.find(a, from); if (i == std::string::npos) return ""; i += a.size(); size_t j = s.find(b, i); if (j == std::string::npos) return "";
    if (endp) *endp = j + b.size(); return s.substr(i, j - i);
}
bool IgdFind() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); if (s == INVALID_SOCKET) return false;
    DWORD tmo = 600; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
    sockaddr_in to{}; to.sin_family = AF_INET; to.sin_port = htons(1900); inet_pton(AF_INET, "239.255.255.250", &to.sin_addr);
    const char* sts[2] = {"urn:schemas-upnp-org:device:InternetGatewayDevice:1", "upnp:rootdevice"};
    std::string loc;
    for (int t = 0; t < 3 && loc.empty(); t++) for (const char* st : sts) {
        std::string m = std::string("M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\nST: ") + st + "\r\n\r\n";
        sendto(s, m.data(), int(m.size()), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
        for (int k = 0; k < 4; k++) {
            char b[2048]; int n = recv(s, b, sizeof(b) - 1, 0); if (n <= 0) break; b[n] = 0;
            std::string r = b; size_t p = r.find("LOCATION:"); if (p == std::string::npos) p = r.find("Location:"); if (p == std::string::npos) continue;
            size_t e = r.find("\r\n", p); std::string l = r.substr(p + 9, e - p - 9); while (!l.empty() && l[0] == ' ') l.erase(0, 1);
            std::string h, pa; int po; if (SplitUrl(l, h, po, pa)) { loc = l; break; }
        }
        if (!loc.empty()) break;
    }
    closesocket(s);
    LOGR("nat: SSDP gateway %s", loc.empty() ? "not found" : loc.c_str());
    if (loc.empty()) return false;
    std::string h, pa; int po; SplitUrl(loc, h, po, pa);
    std::string xml;
    if (!HttpReq(h, po, "GET " + pa + " HTTP/1.0\r\nHost: " + h + ":" + std::to_string(po) + "\r\n\r\n", xml)) { LOGR("nat: could not fetch the gateway description"); return false; }
    for (size_t at = 0;;) {
        size_t e = 0; std::string svc = Between(xml, "<serviceType>", "</serviceType>", at, &e); if (svc.empty()) return false;
        std::string ctl = Between(xml, "<controlURL>", "</controlURL>", e);
        at = e;
        if ((svc.find("WANIPConnection") != std::string::npos || svc.find("WANPPPConnection") != std::string::npos) && !ctl.empty()) {
            g_igd.host = h; g_igd.port = po; g_igd.svc = svc;
            if (ctl.rfind("http://", 0) == 0) { std::string hh, pp; int pt; if (SplitUrl(ctl, hh, pt, pp)) { g_igd.host = hh; g_igd.port = pt; g_igd.path = pp; } }
            else g_igd.path = ctl[0] == '/' ? ctl : "/" + ctl;
            LOGR("nat: IGD control %s:%d%s", g_igd.host.c_str(), g_igd.port, g_igd.path.c_str());
            g_igd.ok = true; return true;
        }
    }
}
bool IgdSoap(const std::string& action, const std::string& args, std::string& resp) {
    std::string body = "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:" + action + " xmlns:u=\"" + g_igd.svc + "\">" + args + "</u:" + action + "></s:Body></s:Envelope>";
    std::string req = "POST " + g_igd.path + " HTTP/1.0\r\nHost: " + g_igd.host + ":" + std::to_string(g_igd.port) + "\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nSOAPAction: \"" + g_igd.svc + "#" + action + "\"\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    if (!HttpReq(g_igd.host, g_igd.port, req, resp)) return false;
    return resp.find(" 200 ") != std::string::npos && resp.find(" 200 ") < 20;
}
bool RawUpnpAdd(uint16_t port, const std::string& lan, std::string& ext, uint32_t& lifetime) {
    if ((!lifetime || !g_igd.ok) && !IgdFind()) return false;   // renew on the same gateway
    std::string r;
    bool mapped = false;
    for (uint32_t lease : {0u, 7200u}) {
        if (lifetime && !lease) continue;
        std::string a = "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + std::to_string(port) + "</NewExternalPort><NewProtocol>UDP</NewProtocol><NewInternalPort>" + std::to_string(port) + "</NewInternalPort><NewInternalClient>" + lan +
                        "</NewInternalClient><NewEnabled>1</NewEnabled><NewPortMappingDescription>RDR-Online</NewPortMappingDescription><NewLeaseDuration>" + std::to_string(lease) + "</NewLeaseDuration>";
        if (IgdSoap("AddPortMapping", a, r)) { lifetime = lease; mapped = true; break; }
        LOGR("nat: AddPortMapping failed (lease %u)", unsigned(lease));
    }
    // A manual forward can still use the address when automatic setup was refused.
    if (IgdSoap("GetExternalIPAddress", "", r)) ext = Between(r, "<NewExternalIPAddress>", "</NewExternalIPAddress>");
    if (lifetime && !mapped) g_igd.ok = false;   // a router that restarted can answer on another port: look for it again next time
    return mapped;
}
void RawUpnpRemove(uint16_t port) {
    if (!g_igd.ok && !IgdFind()) return;
    std::string r; IgdSoap("DeletePortMapping", "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + std::to_string(port) + "</NewExternalPort><NewProtocol>UDP</NewProtocol>", r);
}
bool GatewayOf(const std::string& lan, std::string& gw) {
    ULONG sz = 0; GetAdaptersInfo(nullptr, &sz); std::vector<uint8_t> buf(sz ? sz : 1);
    if (GetAdaptersInfo(reinterpret_cast<IP_ADAPTER_INFO*>(buf.data()), &sz) != NO_ERROR) return false;
    for (auto* a = reinterpret_cast<IP_ADAPTER_INFO*>(buf.data()); a; a = a->Next)
        for (auto* ip = &a->IpAddressList; ip; ip = ip->Next) if (lan == ip->IpAddress.String && a->GatewayList.IpAddress.String[0] && std::strcmp(a->GatewayList.IpAddress.String, "0.0.0.0")) { gw = a->GatewayList.IpAddress.String; return true; }
    return false;
}
bool PmpAdd(uint16_t port, const std::string& lan, std::string& ext, uint32_t& lifetime) {
    std::string gw; if (!GatewayOf(lan, gw)) return false;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); if (s == INVALID_SOCKET) return false;
    DWORD tmo = 900; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
    sockaddr_in to{}; to.sin_family = AF_INET; to.sin_port = htons(5351); inet_pton(AF_INET, gw.c_str(), &to.sin_addr);
    bool ok = false;
    uint8_t q0[2] = {0, 0}, rsp[32];
    for (int t = 0; t < 2 && !ok; t++) {
        sendto(s, reinterpret_cast<char*>(q0), 2, 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
        int n = recv(s, reinterpret_cast<char*>(rsp), sizeof(rsp), 0);
        if (n >= 12 && rsp[1] == 128 && rsp[2] == 0 && rsp[3] == 0) { char b[32]; std::snprintf(b, sizeof(b), "%u.%u.%u.%u", rsp[8], rsp[9], rsp[10], rsp[11]); ext = b; ok = true; }
    }
    if (ok) {
        uint8_t q1[12] = {0, 1, 0, 0, uint8_t(port >> 8), uint8_t(port & 255), uint8_t(port >> 8), uint8_t(port & 255), 0, 0, 0x1C, 0x20};   // UDP map, 2 h
        ok = false;
        for (int t = 0; t < 2 && !ok; t++) {
            sendto(s, reinterpret_cast<char*>(q1), 12, 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
            int n = recv(s, reinterpret_cast<char*>(rsp), sizeof(rsp), 0);
            if (n >= 16 && rsp[1] == 129 && rsp[2] == 0 && rsp[3] == 0) {
                uint32_t seconds = (uint32_t(rsp[12]) << 24) | (uint32_t(rsp[13]) << 16) | (uint32_t(rsp[14]) << 8) | rsp[15];
                if (((rsp[10] << 8) | rsp[11]) != port) {   // another PC at home has this port, the router offers a different one: the join code would lead to that PC. Give it back, say it failed
                    LOGR("nat: the router gave another port than UDP %u: not used", unsigned(port));
                    uint8_t q2[12] = {0, 1, 0, 0, uint8_t(port >> 8), uint8_t(port & 255), 0, 0, 0, 0, 0, 0};
                    sendto(s, reinterpret_cast<char*>(q2), 12, 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
                    break;
                }
                if (seconds) { lifetime = seconds; ok = true; }   // the gateway may grant less than we asked for
            }
        }
    }
    closesocket(s); return ok;
}
void PmpRemove(uint16_t port, const std::string& lan) {
    std::string gw; if (!GatewayOf(lan, gw)) return;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); if (s == INVALID_SOCKET) return;
    sockaddr_in to{}; to.sin_family = AF_INET; to.sin_port = htons(5351); inet_pton(AF_INET, gw.c_str(), &to.sin_addr);
    uint8_t q1[12] = {0, 1, 0, 0, uint8_t(port >> 8), uint8_t(port & 255), 0, 0, 0, 0, 0, 0};   // lifetime 0 = delete
    sendto(s, reinterpret_cast<char*>(q1), 12, 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
    closesocket(s);
}
}  // namespace

// ---- public API ----
bool LocalRelayStart() {
    if (g_run) return true;
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    int port = 0;
    for (int p : {27050, 27060, 27061, 27062, 27063, 27064, 27065, 27066, 27067, 27068, 27069}) { g_sock = BindUdp(uint16_t(p), false); if (g_sock != INVALID_SOCKET) { port = p; break; } }
    if (g_sock == INVALID_SOCKET) { LOGR("local relay: no free UDP port"); return false; }
    g_lan = BindUdp(27051, true);
    { std::lock_guard lk(g_mu); g_peers.clear(); g_room = Room{}; }
    g_port = port; g_run = true; g_serve_done = false;
    g_thr = std::thread(Serve);
    LOGR("local relay: listening on UDP %d (LAN discovery %s)", port, g_lan != INVALID_SOCKET ? "on" : "off");
    return true;
}
void LocalRelayStop() {
    if (!g_run) return;
    g_run = false;
    // never wait forever (11/30 leave freeze): the serve loop ends within one 100 ms select; give it 2 s, close the sockets
    // under it if it is still stuck (that fails any blocked call), give it 2 s more, then detach and go on with the leave
    auto wait_done = [](uint32_t ms) { uint32_t t0 = NowMs(); while (!g_serve_done && NowMs() - t0 < ms) Sleep(10); return g_serve_done.load(); };
    bool done = wait_done(2000);
    SOCKET s1 = g_sock, s2 = g_lan;
    bool closed = false;
    if (!done) {
        closed = true;
        LOGR("local relay: serve thread did not stop in 2 s, closing its sockets");
        if (s1 != INVALID_SOCKET) closesocket(s1);
        if (s2 != INVALID_SOCKET) closesocket(s2);
        done = wait_done(2000);
    }
    if (g_thr.joinable()) { if (done) g_thr.join(); else { LOGR("local relay: serve thread still stuck, detached (leave goes on)"); g_thr.detach(); } }
    if (!closed) { if (s1 != INVALID_SOCKET) closesocket(s1); if (s2 != INVALID_SOCKET) closesocket(s2); }
    g_sock = INVALID_SOCKET; g_lan = INVALID_SOCKET;
    g_port = 0;
    LOGR("local relay: stopped");
}
bool LocalRelayRunning() { return g_run; }
int LocalRelayPort() { return g_port; }
int LocalRelayHumans() { std::lock_guard lk(g_mu); return Humans(); }
// the host changed the room's rules between two matches (a server that alternates game modes): keep them for the next joiner and tell
// every member now (type 17 = the relay protocol's RULES push, the clients know it). Not to the host's own seat: it made them.
void LocalRelaySetRules(const std::string& rules, const std::string& meta) {
    std::lock_guard lk(g_mu);
    if (!g_room.open) return;
    g_room.rules = rules;
    if (!meta.empty()) g_room.meta = meta;
    std::string f = Frame(17, 0, "{\"rules\":" + rules + "}");
    for (auto& p : g_peers) if (p.member && p.slot != g_room.host) SendTo(p.a, f);   // (a dedicated server is slot 8: seat 1's player gets the rules too)
}

// every open has a number and a close makes it stale, so a worker that finishes late takes its own mapping out again: a leave while the router was
// still being asked left the port open on it. Router calls have their own lock: closing a room never waits for the gateway.
std::atomic<uint32_t> g_nat_gen{0};
std::mutex g_nat_work_mu;
std::condition_variable g_nat_wake;
static void RemoveMapping(uint16_t port, const std::string& how, const std::string& lan) {
    if (how == "UPnP") { UpnpRemove(port); RawUpnpRemove(port); }
    else PmpRemove(port, lan);
}
void NatOpen(int port) {
    uint32_t gen;
    {
        std::lock_guard l(g_nat_mu);
        if (g_nat_open) return;
        g_nat_open = true; gen = ++g_nat_gen;
        g_nat_msg = "setting up the router port..."; g_pub_ip.clear();
    }
    std::thread([p = uint16_t(port), gen] {
        std::unique_lock work(g_nat_work_mu);
        if (gen != g_nat_gen) return;
        std::string lan = LanIp(), ext, how;
        uint32_t lifetime = 0;
        if (UpnpAdd(p, lan, ext) || RawUpnpAdd(p, lan, ext, lifetime)) how = "UPnP";
        else {
            std::string pmp;
            if (PmpAdd(p, lan, pmp, lifetime)) how = "NAT-PMP";
            if (join_code::PublicIPv4(pmp)) ext = pmp;
        }
        std::unique_lock l(g_nat_mu);
        if (gen != g_nat_gen) {
            l.unlock();
            if (!how.empty()) RemoveMapping(p, how, lan);   // closed before NatClose could see the mapping
            return;
        }
        g_lan_ip = lan;
        g_pub_ip = join_code::PublicIPv4(ext) ? ext : "";
        if (!how.empty()) {
            g_mapped = p; g_nat_how = how;
            g_nat_msg = MappedStatus();
        } else g_nat_msg = "Your router blocked auto-setup: forward UDP " + std::to_string(p) + " on your router, or use a relay server";
        LOGR("nat: %s (lan %s public %s)", g_nat_msg.c_str(), lan.c_str(), g_pub_ip.empty() ? "?" : "set");
        bool renewed = true;
        while (lifetime) {
            work.unlock();
            auto delay = std::chrono::milliseconds(500LL * lifetime);
            if (!renewed) delay = std::min(delay, std::chrono::milliseconds(60000));
            if (g_nat_wake.wait_for(l, delay, [gen] { return gen != g_nat_gen; })) return;
            l.unlock();
            work.lock();
            if (gen != g_nat_gen) return;
            ext.clear();
            renewed = how == "UPnP" ? RawUpnpAdd(p, lan, ext, lifetime) : PmpAdd(p, lan, ext, lifetime);
            l.lock();
            if (gen != g_nat_gen) return;   // NatClose already queued this port for removal
            if (!ext.empty()) g_pub_ip = join_code::PublicIPv4(ext) ? ext : "";
            g_nat_msg = renewed ? MappedStatus() : "Could not renew the router port. Trying again...";
            LOGR("nat: UDP %u renewal %s", unsigned(p), renewed ? "succeeded" : "failed");
        }
    }).detach();
}
void NatClose() {
    uint16_t p; std::string how, lan;
    {
        std::lock_guard l(g_nat_mu);
        ++g_nat_gen; g_nat_open = false;
        p = g_mapped; how = g_nat_how; lan = g_lan_ip;
        g_mapped = 0; g_nat_how.clear(); g_pub_ip.clear(); g_nat_msg = "not tried";
    }
    g_nat_wake.notify_all();
    if (!p) return;
    std::thread([p, how, lan] {
        std::lock_guard work(g_nat_work_mu);
        { std::lock_guard l(g_nat_mu); if (g_mapped == p) return; }   // a newer room already mapped this port
        RemoveMapping(p, how, lan);
        LOGR("nat: mapping on UDP %u removed", unsigned(p));
    }).detach();
}
std::string NatStatus() { std::lock_guard l(g_nat_mu); return g_nat_msg; }

// ---- join code: 11 bytes (public ip, lan ip, port, check) in 32 symbols = 18 characters ----
using join_code::kAl;
void NatSetPublicAddr(const std::string& ipv4) {
    std::lock_guard l(g_nat_mu);
    g_user_ip = join_code::PublicIPv4(ipv4) ? ipv4 : "";
    if (g_mapped) g_nat_msg = MappedStatus();
}
bool JoinCodeHasPublic() {
    std::lock_guard l(g_nat_mu);
    return !g_user_ip.empty() || !g_pub_ip.empty();
}
std::string JoinCode(int port) {
    std::string pub, lan;
    { std::lock_guard l(g_nat_mu); pub = !g_user_ip.empty() && !(g_mapped && !g_pub_ip.empty()) ? g_user_ip : g_pub_ip;   // the address the router gave with a working mapping is the true one, a typed one may be out of date
      lan = g_lan_ip; }
    return join_code::Encode(pub, lan.empty() ? LanIp() : lan, port);
}
// the join code of a room on a relay SERVER: that server's address + port and nothing of this PC (the LAN field stays 0, so a joiner tries the
// server only). Same 18 characters, read by every build since v17. "" unless the address is a plain IPv4 "a.b.c.d[:port]".
std::string JoinCodeForAddr(const std::string& addr) {
    std::string ip = addr; int port = 27050;
    size_t c = ip.find(':'); if (c != std::string::npos) { port = std::atoi(ip.c_str() + c + 1); ip.erase(c); }
    in_addr a; if (inet_pton(AF_INET, ip.c_str(), &a) != 1 || port < 1024 || port > 65535) return "";
    uint8_t b[11] = {}; std::memcpy(b, &a, 4);
    b[8] = uint8_t(port >> 8); b[9] = uint8_t(port & 255);
    uint8_t ck = 0x5A; for (int i = 0; i < 10; i++) ck = uint8_t(ck * 31 + b[i] + 7);
    b[10] = ck;
    std::string o; uint32_t acc = 0; int bits = 0;
    for (int i = 0; i < 11; i++) { acc = (acc << 8) | b[i]; bits += 8; while (bits >= 5) { o += kAl[(acc >> (bits - 5)) & 31]; bits -= 5; } }
    if (bits) o += kAl[(acc << (5 - bits)) & 31];
    std::string g; for (size_t i = 0; i < o.size(); i++) { if (i && i % 6 == 0) g += '-'; g += o[i]; }
    return g;
}
bool DecodeJoinCode(const std::string& code, std::vector<std::string>& out) {
    return join_code::Decode(code, out);
}
std::string LocalLanIp() { std::lock_guard l(g_nat_mu); return g_lan_ip.empty() ? LanIp() : g_lan_ip; }
}  // namespace net
