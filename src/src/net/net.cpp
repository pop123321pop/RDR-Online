// RDR-Online netplay core: online.txt beside the exe turns it on.
//   role=host|client     host owns guest pad port 0 (player 1), client port 1 (player 2)
//   bind=27015           local UDP port
//   peer=127.0.0.1:27016 the other instance
//   bot=0|1              1: this instance's local pad is a scripted test pattern while in play (unattended proof)
#include "net/net.h"
#include "net/match_rules.h"
#include "net/join_code.h"
#include "net/puppet.h"

#define NOMINMAX
#include "kernel/kernel.h"
#include "cpu/x86_context.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <filesystem>
#include <map>
#include <cctype>
#include <fstream>
#include <functional>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <imgui.h>

#include "app/app.h"
#include "app/game_settings.h"
#include "app/menu.h"
#include "core/log.h"
#include "xdk/hle.h"

namespace input { uint32_t MenuPadBits(); uint32_t MenuPadPoll(uint32_t* pressed); bool StartPromptNow(); bool RigOn(); void MenuText(bool want); std::string TakeMenuTyped(); }  // input.cpp (declared here, not in input.h, to keep the rebuild small)

namespace kernel { void SetPackRoots(const std::vector<std::string>& roots); }
namespace net {
namespace {

// a string shared between the net threads and the draw thread
class SafeStr {
    mutable std::mutex m_; std::string s_;
public:
    SafeStr() = default;
    SafeStr(const char* c) : s_(c) {}
    SafeStr& operator=(const std::string& v) { std::lock_guard<std::mutex> l(m_); s_ = v; return *this; }
    SafeStr& operator=(const char* v) { std::lock_guard<std::mutex> l(m_); s_ = v; return *this; }
    operator std::string() const { std::lock_guard<std::mutex> l(m_); return s_; }
    std::string get() const { return *this; }
    bool empty() const { std::lock_guard<std::mutex> l(m_); return s_.empty(); }
    void clear() { std::lock_guard<std::mutex> l(m_); s_.clear(); }
    bool operator==(const char* c) const { std::lock_guard<std::mutex> l(m_); return s_ == c; }
    bool operator!=(const char* c) const { return !(*this == c); }
    size_t find(const char* c) const { std::lock_guard<std::mutex> l(m_); return s_.find(c); }
    const char* c_str() const { thread_local std::string ring[6]; thread_local int i = 0; i = (i + 1) % 6; ring[i] = get(); return ring[i].c_str(); }
};
inline std::string operator+(const std::string& a, const SafeStr& b) { return a + b.get(); }
inline std::string operator+(const SafeStr& a, const std::string& b) { return a.get() + b; }
inline std::string operator+(const char* a, const SafeStr& b) { return std::string(a) + b.get(); }
inline std::string operator+(const SafeStr& a, const char* b) { return a.get() + b; }

constexpr uint32_t kMagic = 0x4E4F4452;  // "RDON"
#define RDRO_VERSION "0.9.0-rc1"
constexpr uint32_t kVersion = 12;  // bump on any packet change: mixed builds must not talk   (12 = G8 one mover: every pad Sample carries its owner's place (float p[3]), the pad packet is 148 bytes, was 100. 11 = R9.6 / a dedicated server sends as id 8 (kHouse), not as seat 0; a v47 PC would take seat 0 for the server. 10 = sync-gaps G2 / G6 / G7 / G9: hits on seat 1-4 people are the shooter's to send, GamePacket cmd 9 = the host's match clock + end, RDW1 arms packet, shot count in STATE pad_[0]. 9 = v46: since v44 bit 1 of a BOTS entry's alive byte is a flag and two spare bytes carry target + shots; a v43 PC on a v44 / v45 host read every dead bot as alive. 8 = v35)
constexpr int kNativeHumans = 4;   // the engine's own human pad ports / session records (a fact of the game, not the room size)
constexpr int kMaxSlots = 8;     // the framework's one slot constant: the FIGHTER seats of a match (4 human ports + extras 4..7)
// R9.6: a dedicated server is not a player. Its own id on the wire is kHouse, one past the seats: it is the room's owner (g_host_slot) and the sender of
// the host's packets, but it is never a seat: no seat mask, roster row, scoreboard row, kill or body anywhere has it (every seat loop runs to kMaxSlots).
// Per-id storage is kIds long so the server's own id (g_local == kHouse) indexes nothing past an array. A person hosting keeps id 0 and plays (unchanged).
constexpr int kHouse = kMaxSlots, kIds = kMaxSlots + 1;

#pragma pack(push, 1)
// one game-frame pad sample of the sender's own port
struct Sample {
    uint16_t buttons;
    uint8_t analog[8];
    int16_t lx, ly, rx, ry;
    float p[3];   // G8 (wire 12): the owner's place (controller +0x4C) as its look hook last saw it when this sample was polled = where it stood after the
                  // frame of the sample BEFORE this one. 0,0,0 = unknown. The copy's place is checked against this timeline, not against the newest STATE
};
// v2: every game-thread poll of the sender's port is one numbered sample; each packet repeats the last four, the peer
// plays them back one per poll of that port, in order, so no press or turn pulse is lost or doubled
constexpr int kRedundant = 4;
struct Packet {
    uint32_t magic;
    uint32_t version;
    uint32_t seq;      // number of the newest sample
    uint32_t send_ms;  // sender clock
    uint32_t echo_ms;  // last send_ms seen from the peer, for the round trip
    uint8_t slot;      // guest port these samples drive
    uint8_t count;
    uint16_t cam;      // the sender's follow camera bearing with the newest sample (CamPack), 0 = none; older builds send 0 and do not read it, so the size and the version stay
    uint32_t sid;      // session id: random per StartNet; a new one from a slot resets its queues
    Sample samples[kRedundant];  // oldest first, the newest last
};
static_assert(sizeof(Sample) == 30 && sizeof(Packet) == 148, "the pad packet changed size: bump kVersion (D78)");
// the owner's own player each game frame: its controller transform (3x4 at +0x28) and look
constexpr uint32_t kStateMagic = 0x33534452;  // "RDS3" (state packet v3: heading matrix + health)
struct StatePacket {
    uint32_t magic;
    uint32_t seq;
    uint8_t slot;
    uint8_t pad_[3];   // [0] = last attacker + 1; [1..2] = the sender's clock when the state was read (low 16 bits of its ms: the interpolation's time base)
    uint32_t sid;
    float m[12];     // controller +0x28: right, up, forward rows, position
    float body_heading, look_heading, look_yaw, look_pitch;
    float heading[9];   // the aim/body heading matrix (controller +0x8EC, 3x3 by rows): shots fly along it
    float hp, hp_max;   // owner-authoritative health (health component at controller +0x18: +0x10 current, +0x14 max)
};
constexpr uint32_t kChatMagic = 0x31434452;  // "RDC1": in-game text chat (additive; version unchanged)
constexpr int kChatName = 16, kChatText = 100;
struct ChatPacket {
    uint32_t magic;
    uint8_t slot, pad_[3];
    char name[kChatName];
    char text[kChatText];
};
constexpr uint32_t kKillMagic = 0x314B4452;  // "RDK1": a death event (additive)
struct KillPacket {
    uint32_t magic;
    uint8_t victim, killer, src, pad_;  // killer 255 = nobody; src = sender slot (only the host's counts)
    uint32_t id;
};
constexpr uint32_t kPickMagic = 0x31504452;  // "RDP1": host-owned pickups (additive): cmd 1 SPAWN (host -> all), 2 TAKE_REQ (client -> host), 3 TAKEN (host -> all)
struct PickPacket {
    uint32_t magic;
    uint8_t cmd, slot, src, rank;   // slot: who takes (cmd 2/3); rank = poker card rank
    uint8_t suit, hasvel;
    uint16_t id, recycled;          // dynamic id 0x8000+n, static id = index in the level array; recycled = the older id whose node the spawn replaced (0 = none)
    uint32_t type;
    float pos[3], a3, a4;
    uint32_t a5;
    float e0, e1;                   // +0xE0 / +0xE4 of the node (amount, second index)
    float vel[3];                   // the launch vector the host's drop code gave the node (sub_00150BB0), when hasvel
    float wpos[3], rot[9];          // the node's world position (+0x3C) and rotation rows (+0x18..+0x38) as the host's node has them when announced
};
constexpr uint32_t kPokerMagic = 0x314F4452;  // "RDO1" (it shared RDK1 with the kill packet and was told apart by size only; own magic since wire version 7): host-owned poker state (additive): the board (community hand), every player's two hole cards, the pot; host -> all, repeated
struct PokerPacket {
    uint32_t magic, seq, lvl;
    uint8_t src, ncomm, hmask, winmask;   // hmask: bit s = slot s's hole cards are valid
    uint32_t round;
    int8_t comm[5][2];
    int8_t hole[kMaxSlots][2][2];
    float pot;
};
constexpr uint32_t kBotMagic = 0x31424452;  // "RDB1": the host's computer players (slot, transform, hp), 20 Hz (additive)
struct BotEntry { uint8_t slot, alive, pad_[2]; float hp, hp_max; float m[12]; };
struct BotPacket { uint32_t magic, seq; uint8_t src, count; uint16_t ms; BotEntry e[kMaxSlots]; };   // ms = the host's clock when the bots were read (low 16 bits); same size as before
BotPacket g_bot_rx{}; uint32_t g_bot_rx_ms = 0, g_bot_seq = 0;
constexpr uint32_t kHitMagic = 0x31494452;  // "RDI1": a hit, reported to the PC that owns the victim's health. Three uses: (1) a hit on a human puppet (seats 5-8), by the shooter's PC to
// the owner; (2) the HOST's bot hit a joined player (any seat): host -> that player (a client's own bot copies deal no damage); (3) a joined player hit a bot on
// their screen: client -> host, a REQUEST (the host checks it and takes the health off its bot; the client's copy loses none). Sent twice, the id drops the second.
struct HitPacket { uint32_t magic; uint8_t src, victim, pad_[2]; float dmg; uint32_t id; };
constexpr uint32_t kMenuMagic = 0x314D4452;  // "RDM1": which screen/state this instance is on (additive), so the host's menu presses wait for everyone
struct MenuPacket {
    uint32_t magic;
    uint8_t slot, screen, pad_[2];
    uint32_t state;
};
constexpr uint32_t kBusyMagic = 0x31424452;   // "RDB1" (additive: an older build drops it by its size): "my game thread is busy, I am not gone". Sent once a second by the
// freeze-guard thread while the game thread has not stepped for over 1.5 s in a session (a map load sends no pad packets, and the pad packets are a PC's presence).
// The Saloon on a slow laptop 12/13: a load took 52 s, every joined PC called the host gone after 20 s.
struct BusyPacket {
    uint32_t magic;
    uint8_t slot, pad_[3];
    uint32_t sid;
    uint32_t stuck_ms;   // how long the sender's game thread has not stepped
};
static_assert(sizeof(BusyPacket) == 16, "BusyPacket size");
constexpr uint32_t kHelloMagic = 0x31484452;  // "RDH1": name + build, once a second (additive)
struct HelloPacket {
    uint32_t magic;
    uint8_t slot, pad_[3];
    uint32_t sid;
    uint32_t version;
    uint32_t data;     // P11: short hash of the game data files (swat.dat + front.dat sizes): different data = different weapon stats / menus
    char name[kChatName];
};
constexpr uint32_t kGameMagic = 0x31474452;  // "RDG1": lobby command from the host (16 B, additive): cmd 1 = START the match, 2 = lobby closed
struct GamePacket {
    uint32_t magic;
    uint8_t slot, cmd, pad_[2];
    uint32_t a, b;
};
constexpr uint32_t kArmsMagic = 0x31574452;  // "RDW1" (G6, sync-gaps): the weapon types a seat 1-4 person owns (bit per type) + the one in hand; its own PC, 1/s and on change
struct ArmsPacket {
    uint32_t magic;
    uint8_t slot, cur, n, pad_;   // cur = the type in hand (255 = none), n = the types the inventory has room for
    uint32_t lo, hi;              // owned types 0-31 / 32-63
    uint32_t seq;
};
constexpr uint32_t kPoseMagic = 0x31514452;  // "RDQ1" (v60, point 12): a person's crouch + roll / dive, from its own PC on change (3 copies) and 1/s in play; the AI-class copies
struct PosePacket {                            // on the other PCs crouch / roll with the engine's own calls. Older builds drop it (no packet of this magic + size there), relays pass it
    uint32_t magic;
    uint8_t slot, flags, roll_seq, roll_kind;  // flags bit0 = crouched ([ctrl+0xDB]); roll_kind 9..16 = roll mode (roll slot +0x1A0), 0x80|k = dive kind k (mover +0x2C), new roll_seq = a new one
    uint32_t seq;
    uint32_t pad_;
};
constexpr uint32_t kAdminMagic = 0x31414452;  // "RDA1": host admin powers (additive): cmd 1 = STATE (flags per slot, repeated 1/s), 2 = HEAL, 3 = KILL
struct AdminPacket {
    uint32_t magic;
    uint8_t src, cmd, target, pad_;   // target 0..3 or 255 = everybody
    uint32_t id;
    uint32_t flags[kMaxSlots];                // per slot: bit0 god mode (game cheat 6), bit1 infinite dead eye (cheat 10)
};
#pragma pack(pop)
static_assert(kMaxSlots == kRuleSeats, "match_rules.h counts the same seats");
uint32_t g_adm_flags[kIds] = {};          // host: what each slot has; clients: copy of the last STATE
std::atomic<uint32_t> g_adm_local{0};  // flags applied to THIS instance's player
// admin powers belong to ONE room. Left on, they came back in the next room's match: No clip teleported the new cowboy to the old match's spot
// in its first frame and the game crashed (v32 gate 12/02, reproduced by suite_ui UIN). Every leave and every new room starts with all of them off.
void AdminReset(const char* why) {
    uint32_t any = g_adm_local.load();
    for (int i = 0; i < kMaxSlots; i++) { any |= g_adm_flags[i]; g_adm_flags[i] = 0; }
    g_adm_local = 0;
    if (any) LOGR("admin: all powers off (%s)", why);
}
std::atomic<int> g_adm_action{0};      // pending local action (2 heal, 3 kill)
std::atomic<int> g_give_weapon{-1};    // pending: give this weapon type id to the local player (needs a game call: done in the state machine hook)
std::atomic<int> g_add_ammo{0};        // pending: rounds to add to the current weapon's reserve (shop)
int g_test_spawn = 0;   // ini testspawn=1|2 (dev)
int g_pktest = 0;   // ini pktest=N: the host drops a pickup on every remote human every N seconds (suite: the client-take path)
int g_test_de = 0; bool g_de_native = false;   // ini testdeadeye=1 (suite: enter + leave the native Dead Eye state), deadeye_native=1 (diagnostic: let the native slow-mo run)
int g_test_ammo = 0, g_test_lo = -1, g_test_hi = -1, g_test_god = 0, g_test_slow = 0, g_test_eye = 0, g_test_maxhp = 0;
int g_pu_match = -1;   // Power ups as frozen at the last level load
int g_rule_ff = -1, g_rule_share = -1, g_rule_powerups = 1, g_rule_teams = 0;   // ff= / sharehealth= / powerups= (-1 = the game's own), teams=2 teams alternate: slots 0+2 against 1+3
int g_adm_weapon = 1;                  // admin menu: weapon type id to give
// The offline CHEATS screen is a Playtest-slot tool, NOT part of the Online release. It is compiled in only with
// -DRDR_PLAYTEST_CHEATS=1 (the Playtest / World build); the Online release builds with 0: no screen, no verbs, no offline flags.
#ifndef RDR_PLAYTEST_CHEATS
#define RDR_PLAYTEST_CHEATS 0
#endif
// PLAYTEST CHEATS: the same cheat flags for the LOCAL player in offline single player / story (no room, no packets).
// g_off_on = the offline cheats screen was used; run speed / game speed are offline-only (a speed change online would desync the copies).
std::atomic<bool> g_off_on{false};
std::atomic<int> g_run_idx{0};    // 0 1x, 1 1.5x, 2 2x, 3 3x
std::atomic<int> g_gspd_idx{1};   // 0 50%, 1 100%, 2 150%
constexpr float kRunMult[4] = {1.f, 1.5f, 2.f, 3.f};
constexpr float kGameSpd[3] = {0.5f, 1.f, 1.5f};
std::atomic<bool> g_gspd_dirty{false};   // the cheat wrote the game's time scale: an online session puts 1.0 back (D58b)
int g_wid_scattergun = 3, g_wid_repeater = 5, g_wid_dynamite = -1;   // shop ids -> weapon types (rdr-online.ini wid_*=N), found by the sweep
uint32_t g_adm_last_id = 0, g_adm_ms = 0;
char g_names[kIds][kChatName] = {};
uint32_t g_my_sid = 1;
uint32_t g_peer_sid[kIds] = {};
sockaddr_in g_slot_addr[kIds]{};
bool g_slot_addr_set[kIds] = {};
std::atomic<int> g_room_ready{1};   // relay rooms: no RDRR traffic until the lobby says 'in room'
std::atomic<int> g_game_cmd_slot{-1};
std::atomic<uint32_t> g_game_arg{0};
std::atomic<uint32_t> g_game_id{0}, g_last_rematch_id{0}, g_game_mask{0};
std::atomic<bool> g_game_keep{false}, g_keep_scores{false};   // cmd 6 = a rematch of the SAME map that keeps the scores (a player joined the running match)
// POWERS-RE 4: every player picks the character they play in the NEXT match (3-letter code, same list for everyone; hello carries it, every PC builds the same session)
const char* const kCharCodes[] = {"srd","ctn","jck","ggl","bty","kng","mrk","sev","dad","hdh","mdg","kti","bkt","elt","ntl","mrd","ani","bra","bwi","dgo","msk","bfs","mom"};
constexpr int kNumBuiltinChars = int(sizeof(kCharCodes) / sizeof(kCharCodes[0]));
// the effective character list: the 23 built-in codes first (fixed order = the wire index), then any extra rows of data\characters.txt (append-only)
std::vector<std::string> g_char_codes, g_char_names;
void CharsBuild() {
    g_char_codes.clear(); g_char_names.clear();
    for (int i = 0; i < kNumBuiltinChars; i++) { g_char_codes.push_back(kCharCodes[i]); int f = ContentFind(0, kCharCodes[i]); const char* n = f >= 0 ? ContentName(0, f) : nullptr; g_char_names.push_back(n ? n : kCharCodes[i]); }
    for (int i = 0; i < ContentCount(0); i++) { std::string id = ContentId(0, i); if (id.size() != 3 || std::find(g_char_codes.begin(), g_char_codes.end(), id) != g_char_codes.end()) continue; g_char_codes.push_back(id); g_char_names.push_back(ContentName(0, i)); }
}
int NumChars() { if (g_char_codes.empty()) CharsBuild(); return int(g_char_codes.size()); }
const char* CharCode(int i) { NumChars(); return i >= 0 && i < int(g_char_codes.size()) ? g_char_codes[size_t(i)].c_str() : nullptr; }
const char* CharName(int i) { NumChars(); return i >= 0 && i < int(g_char_names.size()) ? g_char_names[size_t(i)].c_str() : "default"; }
int g_cfg_char = -1; int8_t g_peer_char[kIds] = {-1, -1, -1, -1, -1, -1, -1, -1, -1};   // -1 = the slot's default (Red / Annie)
// v34: Mr. Black (blk) is off the roster. His Coffin Gun special crashed the Deck client (12/02 19:28,
// read guest 00000004 right after the /"no kind-8 anim entry" lines on his own anim bank = the unguarded aim sister 0x25A380 family).
// His row stays in the list (wire index order unchanged) but is never picked: the picker skips it, ini character=blk and a peer's blk mean default.
bool CharOff(int i) { return i >= 0 && i < NumChars() && g_char_codes[size_t(i)] == "blk"; }
int CharStep(int cur, int d) { int n = NumChars() + 1; for (int k = 0; k < n; k++) { cur = ((cur + 1 + d + n) % n) - 1; if (!CharOff(cur)) return cur; } return -1; }
int CharIndex(const char* c3) { for (int i = 0; i < NumChars(); i++) if (c3[0] == g_char_codes[size_t(i)][0] && c3[1] == g_char_codes[size_t(i)][1] && c3[2] == g_char_codes[size_t(i)][2]) return CharOff(i) ? -1 : i; return -1; }
bool g_snap_ms_reset = false;
constexpr bool g_cfg_migrate = false;   // HOST MIGRATION RETIRED: host leaves = clean "host left" back to the online menu. Code kept dormant; branch wip-host-migration. (was: ini migrate=1, first cut): when the host leaves a running match the relay's new host takes over and the match goes on; off = everybody returns to the menu
bool g_cfg_botdrop = true;  // ini botdrop=0 (dev, control run): no drop from a bot a joined player killed (v35-v43)
uint32_t g_botdrop_asked = 0;
bool g_cfg_botfire = true, g_cfg_bottarget = true;   // dev switches (0 = v35-v43)
int g_test_blast = 0;   // testblast=1 logs explosion / fire hits
int g_test_hitch = 0;
// R9.6 probes (dev only, default off = nothing changes): actors9=1 the actor table holds 9 (sharehealth moved to the host, coop.cpp), srvpark=1 a dedicated
// server's own body is moved off its spawn point and put down once at play start, testgoto=x,y,z (a joined test PC) moves its own player there after 12 s of play
bool g_actors9 = false, g_srvpark = false, g_testgoto = false;
float g_srvpark_d[2] = {6.f, 0.f}, g_testgoto_p[3] = {};   // testhitch=N (dev): uneven frame times, the stand-in for a busy PC (SYNC-AUDIT G11)
std::atomic<uint32_t> g_test_sw_at{0};   // test (testblast + testsweep): the autopilot steps to the next weapon 2 s after one was given (D-pad right)
bool g_cfg_refill = true;   // ini refill=0: a seat a player left stays empty until the next map (v35-v43); default: the same map reloads and a bot takes it (R9.7, v44)
bool g_cfg_jip = true;   // ini jip=0: a player who joins a running match waits for the next map instead of an immediate same-map reload
std::atomic<uint32_t> g_direct_mask{0}, g_direct_bots{0}, g_game_bots{0};   // players (bit per slot) of a menu-less match start, taken by the state machine hook
bool g_direct_ok = true;                  // rdr-online.ini direct=0 falls back to the scripted menu walk   // RDG1 field b: the host's per-request id (the 6 repeats of one request must act once)
std::atomic<uint32_t> g_rematch_mask{0}, g_rematch_bots{0};   // the players (bit per slot) and bots of the NEXT match: a rematch rebuilds the session with them, so somebody who joined the room mid-match is in the next map
std::atomic<int> g_rematch{0};      // host asked for a fresh match on map index+1 (taken by the game thread in the state machine hook)
std::atomic<int> g_level_sel{0};   // Showdown map for this match (index + 1, 0 = the game's default), from the host's START
// ---- content packs: packs\<name>\pack.ini + packs\<name>\files\<same paths as the game folder> (see docs/CONTENT-PACKS.md) ----
std::string Trim(std::string s);
struct PackInfo { std::string name, folder, ver, hash, desc; };
std::vector<PackInfo> g_packs;               // what is installed
std::vector<std::string> g_packs_on;         // ini packs=a,b : the packs I play with (host: the room's packs)
std::mutex g_pack_lock;
std::string g_pack_block;                    // set when the room needs a pack I do not have: the menu leaves the room and shows it
bool g_packs_scanned = false;
// ---- game modes: the stock four + any modes\*.ini a host drops in (rules only, no scripting) ----
struct ModeDef { std::string name, desc; int kills = -1, time = -1, teams = 0, lives = 0, ff = -1, hp = -1, dmg = -1, bots = -1, maxp = -1, pu = -1; };
std::vector<ModeDef> g_modes;
int g_mode_idx = 0;           // host: index into g_modes
std::string g_mode_name = "Deathmatch";   // the mode of the room (host picks, clients read it from the rules)
int g_rule_lives = 0;         // Last Man Standing style: a player with this many deaths is out; 0 = off
void ScanPacks() {
    g_packs.clear();
    std::error_code ec;
    for (auto& e : std::filesystem::directory_iterator(app::ExeDir() / "packs", ec)) {
        if (!e.is_directory()) continue;
        std::ifstream f(e.path() / "pack.ini");
        PackInfo p; p.folder = e.path().filename().string(); p.name = p.folder;
        std::string l;
        while (std::getline(f, l)) {
            while (!l.empty() && (l.back() == '\r' || l.back() == '\n')) l.pop_back();
            size_t q = l.find('='); if (q == std::string::npos || l[0] == ';' || l[0] == '#') continue;
            std::string k = Trim(l.substr(0, q)), v = Trim(l.substr(q + 1));
            if (k == "name") p.name = v.substr(0, 32); else if (k == "version") p.ver = v.substr(0, 16); else if (k == "description") p.desc = v.substr(0, 90);
        }
        // hash = FNV-1a over every file's relative path + size under files\ (sorted); same files = same hash on every PC
        std::vector<std::string> items;
        auto root = e.path() / "files";
        for (auto& fe : std::filesystem::recursive_directory_iterator(root, ec)) {
            if (!fe.is_regular_file(ec)) continue;
            std::string rel = std::filesystem::relative(fe.path(), root, ec).generic_string();
            for (auto& c : rel) c = char(std::tolower(uint8_t(c)));
            items.push_back(rel + ":" + std::to_string(fe.file_size(ec)));
        }
        std::sort(items.begin(), items.end());
        uint64_t h = 1469598103934665603ull;
        for (auto& s : items) for (char c : s) { h ^= uint8_t(c); h *= 1099511628211ull; }
        char hb[24]; std::snprintf(hb, sizeof(hb), "%08x", unsigned(h ^ (h >> 32)));
        p.hash = hb;
        if (!items.empty() && g_packs.size() < 16) g_packs.push_back(p);
    }
    g_packs_scanned = true;
    for (auto& p : g_packs) LOGR("packs: found %s %s hash %s", p.name.c_str(), p.ver.c_str(), p.hash.c_str());
}
const PackInfo* FindPack(const std::string& name) { for (auto& p : g_packs) if (p.name == name) return &p; return nullptr; }
void ApplyPackRoots(const std::vector<std::string>& names) {
    std::vector<std::string> roots;
    for (auto& nm : names) if (auto* p = FindPack(nm)) roots.push_back((app::ExeDir() / "packs" / p->folder / "files").string());
    ::kernel::SetPackRoots(roots);
    LOGR("packs: %d active (%s)", int(roots.size()), roots.empty() ? "none" : "see packs\\");
}
std::string PacksRuleJson() {   // "Name:hash,Name:hash" of the packs this room plays with
    std::string o;
    for (auto& nm : g_packs_on) if (auto* p = FindPack(nm)) o += (o.empty() ? "" : ",") + p->name + ":" + p->hash;
    return o;
}
// a joiner: take the room's pack list; a missing or different pack blocks the join with a clear message
void ApplyRoomPacks(const std::string& list) {
    std::vector<std::string> names, bad;
    size_t a = 0;
    while (a < list.size()) {
        size_t b2 = list.find(',', a); if (b2 == std::string::npos) b2 = list.size();
        std::string it = list.substr(a, b2 - a), nm = it, hh;
        size_t c = it.rfind(':'); if (c != std::string::npos) { nm = it.substr(0, c); hh = it.substr(c + 1); }
        if (!nm.empty()) {
            auto* p = FindPack(nm);
            if (!p) bad.push_back("MISSING PACK: " + nm);
            else if (!hh.empty() && p->hash != hh) bad.push_back("PACK DIFFERS: " + nm + " (other version)");
            else names.push_back(nm);
        }
        a = b2 + 1;
    }
    std::lock_guard<std::mutex> lk(g_pack_lock);
    if (!bad.empty()) { g_pack_block = bad[0] + " - get it from the host, put it in your packs folder"; ApplyPackRoots({}); }
    else { g_pack_block.clear(); ApplyPackRoots(names); }
}
// DEDICATED SERVER (ini dedicated=1): this copy of the game opens a room by itself, starts the match, fills the seats with bots, plays match after
// match (map rotation) and alternates the game modes of server_modes=. Nobody sits at it: its own seat (seat 1) stays empty for the whole match.
bool g_dedicated = false;
bool g_srv_bots = true;                   // a vote can switch the server's bots off / on (from the next match)
int g_srv_idle_s = 300;                   // v52: a server with nobody in the room ends a match with no kill for this long (dev srvidle=)
int g_vote_cool_s = 120;                  // ini vote_cooldown=: seconds between two votes
struct VoteIn { int slot; std::string text; };
std::mutex g_vote_lock;
std::deque<VoteIn> g_vote_in;             // chat lines starting with '!' on a server: receive thread -> menu thread
std::vector<std::string> g_srv_modes;
int g_srv_mode_at = 0;
std::atomic<bool> g_srv_seat{false};      // a joiner: the room's rules say the host is a dedicated server ("server":1: votes menu); "house":1 = it owns no seat (g_srv_house)
void DedicatedNextMode();
void DedicatedPushRules();
std::vector<int> g_rotation; bool g_rot_auto = true; int g_rot_idx = 0; uint32_t g_winner_ms = 0;   // map rotation (host): maps played in order, looping
int g_map_pick = 0;          // Showdown map index on the poster list (0 Twin Rocks ... 11 Mansion Grounds); the host's macro presses RIGHT that many times
uint32_t g_charpage_ms = 0, g_char_left_ms = 0;   // when the character page was last up / first gone
bool g_story_dev = false;
bool g_ammoscan = false;
bool g_keep_conn[kIds] = {};   // after LEAVE MATCH the arena still wants its players' pads: keep those ports 'connected' (idle) so the game does not stop on the reconnect-the-controller screen
uint32_t g_ctrl_for_scan[2] = {};   // rdr-online.ini ammoscan=1: dev tool, finds ammo counters (ints that fall while the bot shoots)   // rdr-online.ini story=1: dev-only story co-op menu (other levels crash on a direct start)
struct KillEv { int victim, killer; uint32_t id; };
std::mutex g_killq_lock;
std::deque<KillEv> g_killq;   // kills decided on the net/game threads, applied on the UI thread
uint32_t g_chat_last_ms[kIds] = {}; int g_chat_burst[kIds] = {};
uint32_t g_peer_ver[kIds] = {};
uint32_t g_peer_data[kIds] = {};
bool g_test_data = false;   // ini testdata=1 (dev)
uint32_t DataHash() {   // sizes of the two data files every match depends on (not mtimes: copies differ), computed once
    static uint32_t h = 0; static std::once_flag once;
    std::call_once(once, [] { std::error_code ec;
    uint64_t a = std::filesystem::file_size(app::ExeDir() / "assets" / "swat.dat", ec); if (ec) a = 0;
    uint64_t b = std::filesystem::file_size(app::ExeDir() / "assets" / "front.dat", ec); if (ec) b = 0;
    if (a || b) { h = uint32_t(a * 2654435761u) ^ uint32_t(b * 40503u) ^ uint32_t(a >> 32) ^ 0x5bd1e995u; if (!h) h = 1; }
    if (g_test_data) h ^= 0xA5A5u;   // ini testdata=1 (dev): pretend our game files differ, to see the DATA MISMATCH banner on the other side
    LOGR("data check: swat.dat %llu front.dat %llu -> hash %08X", (unsigned long long)a, (unsigned long long)b, h);
    });
    return h;
}
uint32_t g_hello_ms[kIds] = {};
float g_local_hp = -1.f, g_local_hpmax = -1.f;
float g_local_pos[3] = {};
uint32_t g_cam = 0;        // the local viewport's camera object (3x4 matrix rows right/up/back at +0x04, +0x10, +0x1C, position +0x28, fov +0x38)
float g_tag_hfix = 1.f, g_tag_vfix = 1.f, g_tag_dy = 1.9f;  // tag projection tuning (online.txt tagh / tagv / tagy)

std::once_flag g_once;
std::atomic<int> g_gen{0};          // bumped on every session start/stop: old threads see it change and exit
std::atomic<int> g_game_cmd{0};     // last RDG1 command received (1 = start)
std::atomic<uint32_t> g_game_cmd_ms{0};
std::atomic<int> g_join_slot{-1};   // slot the relay lobby put us in (from JOINED.players)
std::string g_join_code;            // JOIN by invite code / room id (menu), instead of by name
uint64_t g_join_id = 0;
extern int g_conn;   // (online_menu.inc) host setup: 0 this PC, 1 a relay server, 2 direct
std::string g_relay_key;   // (ini relay_key, host only): the word a room relay on a rented server wants before it opens a room; never logged, never saved, never shipped
std::string g_relay_addr, g_direct_ip;   // optional custom room-list server (blank by default: rooms run on the host's own PC)   // menu settings (rdr-online.ini)
int g_direct_port = 27015, g_cfg_maxp = 8;
bool g_cfg_chat = true, g_menu_auto = true, g_menu_on = false, g_cfg_loaded = false;
bool g_enabled = false;
bool g_host = true;
int g_host_slot = 0;   // the relay slot of the room's host (0 until a host migration hands the room to another player; kHouse in a dedicated server's room)
inline bool IdOk(int s) { return (s >= 0 && s < kMaxSlots) || (s == kHouse && g_host_slot == kHouse); }   // a sender id: a seat, or the dedicated server (the room's house id)
bool g_cfg_house = true;   // dev house=0: a dedicated server sits in seat 1 as before (the control of suite_sv9's take-out is not in this build, so its cowboy stands)
std::atomic<bool> g_srv_house{false};   // a joiner: the room's rules say "house":1
inline bool HouseHere() { return g_dedicated && g_host && g_cfg_house; }
// in a dedicated server's room EVERY PC uses the "own body is record 0" layout (the one seats 5-8 always used, PLAYERS-RE s11 step 4): the server's record 0 is
// the house (dead, parked), a joined PC's record 0 is its own player; every other seat is an AI-class actor (bot, or a person's copy). So a joined PC holds
// itself + the 7 other fighters = 8 actors (no engine change), and only the server holds 9 (the house + 8 fighters: coop.cpp ShareHealth hooks).
inline bool HouseRoom() { return HouseHere() || (!g_host && g_srv_house.load()); }
bool g_bot = false;
float g_amb_dist = 3.f, g_amb_side = 0.f;  // online.txt ambushdist / ambushside (m)
int g_ambush = 0;          // online.txt ambush=1|2|3: test option on the VICTIM: keep the local player 3 m in front of the other player along heading row 2|0|1
bool g_stand = false;      // online.txt stand=1: the bot just stands, aims and fires
int g_duel = 0;            // online.txt duel=1|-1: test bot faces the other player, walks up, aims and fires (sign = turn direction)
float g_duel_err = 0.f, g_duel_dist = 99.f, g_duel_dx = 0.f, g_duel_dz = 0.f, g_duel_bh = 0.f, g_duel_fx = 0.f, g_duel_fz = 1.f;
bool g_duel_face = false;  // the duel bot sets the heading matrix itself (set by BotPad, applied in OnPlayerLook)
bool g_duel_bot = false;   // online.txt duelbot=1 (dev): the duel autopilot targets the nearest bot copy
int g_duel_conv = 1;       // online.txt duelconv=1: heading h faces (sin h, cos h); 2: (cos h, sin h); 3: (-sin h, cos h)
std::atomic<bool> g_duel_valid{false};
int g_local = 0, g_remote = 1;  // g_remote: the default (always-joined) remote port; others join when their first packet arrives
inline bool OwnRec0() { return g_local >= 4 || HouseRoom(); }
inline uint32_t MyBit() { return g_local >= 0 && g_local < kMaxSlots ? 1u << g_local : 0u; }   // my seat in a seat mask (none for the house)
inline uint32_t HouseBit() { return HouseHere() ? 1u << kHouse : 0u; }   // a pending START / rematch mask of the house: never 0 (0 = nothing pending), no seat bit
bool OfflineCheats() { return RDR_PLAYTEST_CHEATS && !g_enabled && g_off_on.load(); }
// D58b: nothing from the offline CHEATS screen may reach an online session: every session start (host, join by browser / code / address)
// turns the flags, run speed and game speed off; the time scale itself is put back by CheatsStep on the game thread
void OfflineCheatsEnd() {
#if RDR_PLAYTEST_CHEATS
    if (!g_off_on.load() && g_run_idx.load() == 0 && g_gspd_idx.load() == 1) return;
    g_off_on = false; g_run_idx = 0; g_gspd_idx = 1;
    AdminReset("an online session starts: offline cheats end");
    LOGR("cheats (offline): all off, an online session starts");
#endif
}   // playtest cheats: no online session, the cheats screen was used
#if RDR_PLAYTEST_CHEATS
void OfflineSetFlag(uint32_t bit, bool on) {
    if (on) g_adm_flags[g_local] |= (1u << bit); else g_adm_flags[g_local] &= ~(1u << bit);
    g_adm_local = g_adm_flags[g_local] & 0x3FFu; g_off_on = true;
    LOGR("cheats (offline): bit %u %s -> flags %X", bit, on ? "ON" : "OFF", g_adm_local.load());
}
#endif
bool g_seen[kIds] = {};
SOCKET g_sock = INVALID_SOCKET;
sockaddr_in g_peer{};
std::mutex g_lock;
input::Pad g_remote_pads[kIds];
std::deque<Sample> g_queues[kIds];  // remote samples not yet played, per slot
// The left stick walks a body relative to its own camera. The mouse and gyro turn the owner's camera by an angle, which no stick value carries exactly, so the
// pad packet also names the owner's camera bearing and the copy's camera takes it (CopyBearing). Per seat a ring by sample number; g_lock.
struct CamAt { uint32_t seq = 0; uint16_t cam = 0; };
CamAt g_cam_ring[kIds][64];
std::atomic<uint16_t> g_cam_play[kNativeHumans];     // the bearing the copy's camera has to end this frame at, 0 = none
std::atomic<uint32_t> g_cam_word_ms[kIds];   // when a seat last named its camera: only builds that take mine do
std::atomic<uint16_t> g_cam_own{0};      // my follow camera's bearing after its last tick
constexpr float kTau = 6.28318531f;
uint16_t CamPack(float a) { if (!std::isfinite(a)) return 0; float t = a / kTau; t -= std::floor(t); return uint16_t(1 + int(t * 65534.f) % 65534); }
float CamUnpack(uint16_t c) { return float(c - 1) / 65534.f * kTau; }
// what of my mouse and gyro turn the right stick in the sent pad still has to carry (radians, right positive): peers without the bearing turn the copy's camera with it
std::mutex g_wire_lock; float g_wire_x = 0.f, g_wire_full = 0.f;
bool g_cfg_mouselook = true;             // dev mouselook=0: the mouse as a right stick for the local player too (v58), the control run
bool g_turnlog = false;                  // dev turnlog=1: the bearings and headings of every player, 10 times a second
// G8 (one mover): what the pad replay played last for a port (game thread, under g_lock): the place carried by the sample played (cur), the one before it
// (prev), the next one waiting (next, = the owner's place after the frame of the sample played), when, and how many in a row (0 = none yet)
float g_play_cur[kNativeHumans][3], g_play_prev[kNativeHumans][3], g_play_next[kNativeHumans][3];
bool g_play_next_ok[kNativeHumans] = {};
uint32_t g_play_ms[kNativeHumans] = {}, g_play_n[kNativeHumans] = {};
float g_look_pos[3] = {};   // my own place as my look hook last saw it (G8: rides every pad sample)
uint32_t g_next_seqs[kIds] = {};
Sample g_history[kRedundant] = {};
uint32_t g_local_seq = 0;
std::atomic<uint32_t> g_queue_len{0}, g_dropped{0};
std::atomic<uint32_t> g_last_rx_msv[kIds] = {};
std::atomic<uint32_t> g_last_rx_ms{0}, g_rx{0}, g_tx{0}, g_seq{0}, g_echo{0}, g_rtt{0}, g_bad{0};
std::atomic<uint16_t> g_remote_buttons{0};
std::atomic<uint32_t> g_state_msv[kIds] = {};
std::atomic<uint32_t> g_last_tx_ms{0};
StatePacket g_remote_states[kIds]{};
std::atomic<uint32_t> g_state_rx{0}, g_state_ms{0};
std::atomic<float> g_drift{0.0f}, g_drift_max{0.0f};
bool g_sync = true;        // online.txt sync=0: no state correction (input only, to measure drift)
bool g_fullview = true;    // online.txt fullview=0: keep the game's split screen
bool g_hudfix = true;      // online.txt hudfix=0: leave the HUD laid out for the split screen (taller than wide on a full view)
bool g_hptest = false;     // online.txt hptest=1: the local player loses 20 hp every 6 s (proves health sync)
bool g_debug = false;      // online.txt debug=1: the long technical status line (always on for the test options)
bool g_tags = true;        // online.txt tags=0 / F2: name tags over heads
// HUD options (SETTINGS > HUD OPTIONS, rdr-online.ini hud_* / tag_*): what the online layer draws over the game. The defaults draw it as build 61 did.
// MATCH OVER, the version / data mismatch warnings, the "waiting for" banner, the F1 help and the menus are never hidden, dimmed or resized.
struct HudCfg {
    bool status = true, roster = true, timer = true, teamscore = true, toasts = true, lobby = true, chat = true, feed = true, scoreboard = true;
    int scale = 100, alpha = 100;                  // text size / opacity of the pieces above, percent
    int tag_size = 100, tag_alpha = 100, tag_dist = 0;   // name tags: text size %, opacity %, farthest player tagged in metres (0 = any)
    bool tag_hp = true, tag_aim = false;           // health number on the tag; tags only near the screen centre (the crosshair)
};
HudCfg g_hud;
float HudS() { return float(g_hud.scale) / 100.f; }
ImU32 HudA(ImU32 c, int pct) { unsigned a = (c >> IM_COL32_A_SHIFT) & 0xFF; a = a * unsigned(std::max(0, std::min(100, pct))) / 100u; return (c & ~IM_COL32_A_MASK) | (ImU32(a) << IM_COL32_A_SHIFT); }
ImU32 HudA(ImU32 c) { return HudA(c, g_hud.alpha); }
ImVec2 HSize(const char* t, float s) { ImVec2 z = ImGui::CalcTextSize(t); return ImVec2(z.x * s, z.y * s); }
void HText(ImDrawList* dl, ImVec2 p, ImU32 c, const char* t, float s, int pct) { dl->AddText(ImGui::GetFont(), ImGui::GetFontSize() * s, p, HudA(c, pct), t); }
bool g_help = false;
bool g_sfx = true;         // online.txt sfx=0: no beeps on kills / deaths / chat
std::string g_quick[4] = {"Good game!", "Nice shot!", "Rematch?", "Good luck!"};  // F5-F8 quick chat; online.txt quick1..quick4
std::mutex g_prof_lock;
std::atomic<int> g_scan_epoch{0};
uint32_t g_look_ms[kIds] = {};      // last time OnPlayerLook ran for each port (a DEAD player's controller stops being looked at)
uint32_t g_state_seq_g = 0;
StatePacket g_last_local_state{};
std::mutex g_roster_lock;
std::string g_roster[kIds];   // relay ROSTER: name per slot (+ \x01 suffix = host)
std::string g_profile_line;  // from the relay's PROFILE (xp, level, record)
void Sfx(int kind) {
    if (!g_sfx) return;
    static std::atomic<bool> busy{false};
    if (busy.exchange(true)) return;
    std::thread([kind] {
        if (kind == 1) { Beep(1100, 70); Beep(1500, 90); }       // you killed someone
        else if (kind == 2) { Beep(300, 260); }                   // you died
        else if (kind == 3) { Beep(1000, 35); }                   // chat from someone else
        busy = false;
    }).detach();
}       // F1: help overlay
bool g_coop = false;
bool g_probe_actors = false;
bool g_puppet = false;   // online.txt coop=2: story co-op with a puppet actor (the ambient ped NPA made Red-type) driven by the remote player's state
bool g_coop_move = true;
std::atomic<bool> g_hook_alive{false};   // set by the first state-machine hook call: proves RDR.dll was linked against OUR compiler\RDR.lib (a stock RDR.lib has no hook exports and the netplay hooks never run)
bool g_test_mount = false;
struct TpReq { std::atomic<uint32_t> ctrl{0}; float pos[3] = {0, 0, 0}; float vel[3] = {0, 0, 0}; bool soft = false, copy = false, rel = false; uint32_t vel_act = 0; };   // rel (G8): pos is a STEP, added to the creature's place when the state hook takes it (the pad's motion since the look hook is kept)   // copy = set by BotSmooth (a bot / puppet copy: moves it the engine's way)   // soft = a per-frame step of a copy, vel = its drawn speed (m/s)
TpReq g_tp[kIds];
bool g_setpos = true;   // default ON since run 15: in a walking test (drift sampled every 2 s) the engine set-position gave median 0.13 m / p90 0.40 m vs the RAM scan 0.26 m / 1.17 m (max 10.8 m); setpos=0 brings the scan back
// G8 (SYNC-AUDIT, branch sync-gaps): a copy of a seat 1-4 person was put back on its owner's place by the engine's set-position (0x1EB490: writes the place and
// RESETS the body: the speed its walk / run animation reads) up to 16 times a second whenever it was 0.1 m off: the copy stuttered. moved bots and
// puppets to the engine's own "translate this creature" (MoveCreature, 0x879C0: every position the creature keeps, the body's speed untouched); now the
// copies of people take the same path, a third of the error each frame (the whole of it over 3 m). dev hummove=0 = the old way (control).
bool g_cfg_hummove = true;    // v49: G8 ON. One mover (the replayed pad owns the copy's place, small corrections toward the place of the sample being played): rig 12/07, 150 s x2: 0 set-position snaps, 0.0-0.28 jumps per 1000 moving frames, worst moving step 0.24-0.32 m; hummove=0 (v35-v48) on the same exe: 761 snaps, 37.8 jumps per 1000. dev hummove=0 = the control
uint32_t g_hum_move_n = 0, g_hum_set_n = 0;   // game thread (G8 numbers)
int g_cfg_g8target = 1, g_cfg_g8align = 1;
int g_cfg_g8tau = 0;    // G8 correction time constant in ms (run 30, dev only, default 0 = v49: the whole excess in one frame; NOT proven better on the rig, see ): over 0 the part over the deadband closes as 1 - exp(-dt / tau) a frame
                        // at the deadband's edge (drift out for a few frames, one step back): against a wall / another body that step is a visible zig-zag (hmove4, 33 per 1000)   // G8 one mover: dev g8target=0 = correct toward the newest STATE (the cause, proof only); g8align=0 = the sample played, not the next
constexpr float kG8Deadband = 0.05f;   // G8: under 5 cm off its owner's timeline a copy is left to its pad
float g_setpos_thr = 0.1f;   // ini setpos_thr=metres: errors above this are snapped through the engine (at most every 60 ms), below it the small blend runs   // ini setpos=1: corrections over 0.75 m call the engine set-position instead of the RAM scan
int g_coopskip = 7;   // online.txt coopskip=mask: which per-frame updates are skipped for the co-op second controller (1 = 0x13EB30, 2 = 0x14A0B0, 4 = 0x13B810)
int g_coopvp = 0;   // online.txt coopvp=0|1|2: which of the two story viewports is hidden (2 = split both, debug)
bool g_coop_one = false;   // online.txt coopview=1: set the player count back to 1 after the story factory (crashes); the default keeps the game's 2-view layout
       // online.txt coop=1: a story start commits two players (campaign co-op experiment)
bool g_probe = false;      // online.txt probe=1: log controller field changes once a second
bool g_relay = false;      // online.txt relay=1: peer is a relay server; every datagram carries an 8-byte room header
std::atomic<uint32_t> g_room{0};
int g_slot_cfg = -1;  // online.txt slot=0..3: which player this instance is (default host 0, client 1)
int LocalPort() { return (g_puppet || OwnRec0()) ? 0 : g_local; }   // a human in slot >= 4 plays on native record 0 (PLAYERS-RE s11 step 4)  // co-op story: the one local actor is always on pad port 0
bool IsRemote(int port) { return !g_puppet && !OwnRec0() && port != g_local && port >= 0 && port <= 3 && (g_seen[port] || port == g_remote); }
bool g_auto_peer = false;  // host, peer=auto: answer whoever joins
const std::chrono::steady_clock::time_point g_t0 = std::chrono::steady_clock::now();

uint32_t Ms() {
    return uint32_t(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_t0).count()) + 1;
}
// How long a slot has been silent. The receive thread can stamp a packet AFTER the caller read its clock: the plain "now - last" then wraps to
// 4 billion ms and a live player was marked "left the match" for one tick (its cowboy taken out; v21 gate 12/01, "silent 4294967294 ms").
// The stamp is read first and a stamp newer than the clock counts as 0.
// Elapsed ms since a stamp another thread writes: a stamp newer than the caller's clock reading counts as 0 (never 4 billion).
static inline uint32_t Since(uint32_t now, uint32_t stamp) { int32_t d = int32_t(now - stamp); return d < 0 ? 0u : uint32_t(d); }
static inline uint32_t QuietMs(int slot, uint32_t now) { uint32_t rx = g_last_rx_msv[slot].load(); int32_t d = int32_t(now - rx); return d < 0 ? 0u : uint32_t(d); }
std::atomic<uint32_t> g_busy_msv[kIds] = {};   // when a seat last said "busy" (0 = never)
extern bool g_cfg_busyword;
static inline bool BusyNow(int slot, uint32_t now) { uint32_t t = g_busy_msv[slot].load(); return g_cfg_busyword && t && int32_t(now - t) < 3000; }   // signed. The word is stamped by the receive thread, "now" is read earlier by the caller: a word that came in between (or in the same ms: the stamp is t | 1) gave now - t = 4 billion = "not busy" for that one look, and one look is enough to call the host gone   // (3 s = two lost words in a row are forgiven)
void TxBusy(uint32_t stuck_ms);
std::atomic<uint32_t> g_busy_rx[kIds] = {}, g_busy_tx{0};   // busy words heard from each seat / said by this PC (in the log lines of the two rules, for reading a run)
std::atomic<int> g_busy_tx_rc{0};
static inline uint32_t QuietMs(int slot) { uint32_t rx = g_last_rx_msv[slot].load(); int32_t d = int32_t(Ms() - rx); return d < 0 ? 0u : uint32_t(d); }

std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == ' ' || s.back() == '\n')) s.pop_back();
    while (!s.empty() && s.front() == ' ') s.erase(s.begin());
    return s;
}

// chat
struct ChatLine { std::string name, text; uint32_t ms; bool sys; };
std::deque<ChatLine> g_chat;
std::mutex g_chat_lock;
std::string g_name;                 // online.txt name=
std::atomic<bool> g_typing{false};
std::string g_typebuf;
std::atomic<uint32_t> g_chat_block_until{0};
int g_chat_rx = 0, g_chat_tx = 0;
// rules (rdr-online.ini / online.txt): each instance applies them to ITS OWN player, so all agree through the owner-authoritative health
float g_rule_hp = 0.f;        // hp=N: max health (0 = game default)
float g_rule_dmg = 1.f;       // dmg=X: damage taken multiplier
int g_cfg_extras = 0;      // THIS match's extra computer actors in actor slots 4..7 (second factory pass, PLAYERS-RE 4.1): host = FillCounts(), clients = the START packet
int g_cfg_bots = 0;           // THIS match's computer players in empty native slots 1..3 (host = FillCounts())
// ONE host setting "Fill empty seats with bots" (fill=1): bots take every empty seat up to Max players (native slots first,
// then extra actors 4..7, never more than 8 actors); a joining human takes a bot's seat at the next (re)load.
// 0 = off, 1 = on, 2 = legacy ini (bots=N / extras=N without a fill= key: exactly those counts, as before v16)
int g_cfg_fill = 0, g_leg_bots = 0, g_leg_extras = 0;
int g_base_maxp = -1, g_base_fill = -1;   // the host's own Max players / bots setting while a mode caps them (online_menu.inc ModeSeats)
int g_rule_kills = 0;         // kills_to_win=N (0 = off)
int g_rule_time = 0;          // time_limit=MINUTES (0 = off)
uint32_t g_match_start = 0;   // Ms() when the local player's health first showed in a match
int g_kills[kIds] = {}, g_deaths[kIds] = {};
uint32_t g_bot_mask = 0;      // slots that are computer players in this match (every peer knows it from the START)
int g_rule_botdiff = 1;       // botdiff=0|1|2: easy / normal / hard (bot health x0.5 / x1 / x1.5, set by the host)
inline bool BotSlot(int i) { return i >= 0 && i < kMaxSlots && ((g_bot_mask >> i) & 1u); }
uint32_t g_pup_mask = 0;      // HUMAN players in slots 4..7 of this match: the same extra actor on every PC, driven by the owner's state packets (PLAYERS-RE s11 step 3)
int g_extras_eff = 0;         // the host: extras needed to seat the human puppets (>= the Extra bots setting)
inline bool PupSlot(int i) { return i >= 0 && i < kMaxSlots && ((g_pup_mask >> i) & 1u); }
std::atomic<float> g_own_dmg{0.f};   // damage queued for my player's native TakeDamage (TakeOwnDamage, look hook)
std::atomic<float> g_hit_in{0.f}; std::atomic<int> g_hit_src{-1};   // damage other PCs report against MY player (puppet hits), applied by the game thread
float g_bot_base[kIds] = {}, g_bot_prev_hp[kIds] = {};
uint32_t g_bot_gone_ms[kIds] = {};
bool g_kill_fallback_nearest = false;   // killfallback=1: guess the nearest player when no attacker was seen (old behaviour)
uint32_t g_bot_act[kIds] = {};
// (v35): the HOST owns every bot's health and death. On a client a hit on its copy of a bot takes no health (the host's hp is written
// every 50 ms anyway), so the copy can no longer die here while the host's bot lives; when the host says a bot is dead, the engine's own
// death runs on the copy (native TakeDamage from the state hook, like the admin KILL). dev botauth=0 = the old way (fail-before).
bool g_cfg_botauth = true;
bool InG(uint32_t p);
// v42 (the Dead Eye meter did not fill online): the game fills the Dead Eye meter from its own kill credit, which the dying creature gives to the
// controller of its attacker (death code 0x892D6: attacker->vtable[0xD4](victim) = sub_00146450 -> sub_00138850: kill counters, then stat event 3 ->
// sub_0005B2A0: Kill / BackShot / Quick Kill / Stealth Kill bonus into the meter). Online a kill is decided on ONE PC (the host for bots, the victim's own
// PC for a person) and every other PC only runs the death on its copy through TakeDamage with NO attacker: the killer's own PC never ran the credit, so a
// joined player's meter stayed at the one tank of its spawn (since also for bots; on a dedicated server for everybody). Now the PC of the player the
// host names as the killer gives the kill to the engine's own credit function, once, unless the game already did (a kill its own shot finished here).
// dev dekill=0 = the old way (the control run of suite DE).
// (v43; SYNC-AUDIT G3, v42 gate DS8): the OWNER of a bot / seat 5-8 player decides when and where its copies come back to life. The engine's respawn
// service (sub_0006D000, every step) respawns a computer member 3 s after ITS death on this PC, at a spawn point picked on this PC (sub_0013A810 ->
// sub_00137680). A copy so came back before or after its owner and somewhere else, then had to be set 2-77 m over (and a fresh copy did not always
// take that set: it stood at its own spawn point, shot from there on the host). Now: a copy that is down stays down while its owner is down (its
// respawn timer is held at 0) and comes back in the frame the owner is seen alive (timer put past the delay), and the spawn point the engine picks
// for it is replaced by the owner's place. dev botlife=0 = the old way (control run).
bool g_cfg_botlife = true;
struct OwnLife { uint32_t ms; bool alive; float pos[3]; };
OwnLife g_own_life[kIds] = {};   // game thread: what the owner of each copy said last (alive, place)
uint32_t g_life_forced[kIds] = {}, g_life_down[kIds] = {};
int g_life_n_back = 0, g_life_n_place = 0;
bool g_dekill = true; int g_test_meter = 0, g_test_credit = 0;   // testcredit=N (host, suite DE): every N s one bot dies by the admin KILL way and the kill is given to the first joined player
void MeterTick();
std::atomic<bool> g_de_press{false};   // test: the autopilot holds the Dead Eye button (right thumb)
std::atomic<uint32_t> g_kc_mask{0};          // victim slots of kills credited to my player, waiting for the game thread
struct KcNative { uint32_t ctrl, victim, ms; };
KcNative g_kc_native[8] = {}; int g_kc_native_i = 0;   // game thread: the engine's own credits of the last seconds (the hook on sub_00138850)
bool g_kc_ours = false; float g_kc_before = -1.f; int g_kc_given = 0, g_kc_skipped = 0;
std::atomic<uint32_t> g_bot_hostkill{0};      // client: bot slots whose death on the host is to be run here
std::atomic<uint32_t> g_bot_hostkill_hc{0};   // the health that kill is passing through TakeDamage right now (DamageScale lets it through)
std::atomic<uint32_t> g_bot_nohit{0};         // client: hits on bot copies that took no health here (log)
// (v35): a client's copy of a bot (and a seat 5-8 puppet on every PC) is put where its owner has it by snapshot interpolation, EVERY FRAME
// (BotSmooth below + net/puppet.h), instead of being left to its own AI and snapped back 0.3 m+ ten times a second ("characters move around
// jumpy", seen on a LAN server). dev botsmooth=0 = the old snaps (fail-before). testmotion=1 logs the numbers.
bool g_cfg_botsmooth = true; bool g_test_motion = false;
bool g_cfg_watchpos = false;
int g_cfg_botmove = 1;   // (v41): 1 = a copy is moved by the engine's own "translate this creature" (0x879C0: bones, body, ground tracker, animation mover, all its position copies), 0 = v40 (SoftSet for a step, set-position 0x1EB490 for a hard set: the mover kept the old place and put a standing copy back there)
std::atomic<uint32_t> g_move_calls{0}, g_move_refused{0};
// G11 (12/07, the same-frame mover; engine ATLAS creatures "Where the Online hooks run in a frame"): a frame is GameTimer -> pad poll -> world update
// (each creature's body step 0xD1D60 moves it by its OWN AI's speed x GameDt) -> camera -> render -> state hook. Until v49 a copy was moved in the state
// hook (after the render), so the next picture showed our place + its own AI's step of the next frame: two movers on two clocks = a twitch on uneven frames.
// botframe=1: BotSmooth and the copy's move run at the frame's first viewport projection (fov.cpp, sub_ViewportProjection: a name every player's config
// has; it runs after every creature's body step and the camera, before the first draw list is drawn): nothing of the engine's own step reaches the picture.
// The legs keep the AI's throttle speeds (B+0xDC/E0, not touched). A frame with no render: the old place (the state hook). botframe=0 = v49 exactly.
int g_cfg_botframe = 1;
struct FrDrawn { uint32_t act = 0, frame = 0; float p[3] = {}; };
FrDrawn g_fr_drawn[kIds];      // where each followed copy was when the picture was drawn (after our move), the frame it was
uint32_t g_fr_frame = 1, g_fr_pre = 0;   // frame number (the state hook counts), the last frame the pre-render pass ran in
bool g_fr_in_pre = false;      // BotSmooth is running in the pre-render pass now
uint32_t g_fr_mask = 0, g_fr_seen = 0, g_fr_watch = 0;   // slots BotSmooth queued a move for / read / follows (not in a quiet window): this pass
std::atomic<uint32_t> g_fr_pre_n{0}, g_fr_late_n{0}, g_fr_hold_n{0};
std::thread::id g_fr_tid;      // the game thread (the state hook's): the pre-render pass runs only there
double g_fr_eng_sum = 0; uint32_t g_fr_eng_n = 0; float g_fr_eng_max = 0.f;   // testmotion: how far the engine had moved a followed copy since it was drawn (taken back)
int g_cfg_botvel = 2; bool g_test_loco = false;   // 0 = the engine's set-position every frame (v35-v39), 1 = the body is moved, not reset, 2 = and holds its owner's speed
bool SoftSet(uint32_t a, const float pos[3], const float vel[3]); void VelSet(uint32_t a, const float vel[3]); void LocoDiag();
// v53 (bots seemed to run in place): the LEGS of a followed copy are its owner's. botlegs=1: while a copy is followed its body's
// leg speeds (B+0xDC forward, B+0xE0 side: what BodyStep 0xD1D60 builds the velocity B+0xE4 from, and the gait is picked from) come from the owner's drawn velocity
// through the body's own switch byte B+0x138 (BodyStep 0xD27FF: when set, DC / E0 are taken from B+0x12C / B+0x134 instead of the AI's throttle B+0xBC / B+0xC0;
// STATIC 12/12: the byte is read only there and written only by the body reset 0xCE140 (0), the two floats likewise). Until v52 the legs were the copy's OWN AI's:
// measured on The Saloon, a copy whose owner stood still walked or ran on the spot 57 % of that time (26 s of every bot-minute). botlegs=0 = v52.
int g_cfg_botlegs = 1;
// v54 (bots seemed to jump around): the FACING of a followed copy is its owner's, in the body. Until v53 the host's 3x3 was written into the
// creature's matrix (creature+0x28) at each packet (20 Hz); BodyStep 0xD1D60 starts every step by copying the BODY's own matrix B+0x68 over the creature's
// (0xD2A95 -> 0x46090, STATIC bodystep_branches.md) and turns B+0x68 itself by the copy's own AI (turn throttle B+0xC4 -> turn speed B+0x10C -> 0x4B320 at
// 0xD2973), so our write lasted until the next step: measured v53, a copy faced 47.6 degrees off its owner at the picture and snapped over 15 degrees 237 times
// in a one-minute run of 6 bots. botface=1: every frame (with the legs, VelSet) the body's matrix B+0x68 AND the creature's are turned toward the owner's newest
// facing, at most kFaceRate a second (no snap), and the copy's own turn speed B+0x10C is zeroed. botface=0 = v53 (the 20 Hz write into the creature's matrix).
// v60 (copies of other players often faced the wrong way): ON again, for the
// copies of PEOPLE too (an AI-class puppet: every other person in a house room such as the Saloon, seats 5-8 elsewhere; until v59 their facing was only the
// 20 Hz write into the creature's matrix that BodyStep throws away, i.e. their copy's own AI's), at kFaceRate (dev facerate, degrees a second), and the facing is
// written once more in the pre-render pass for every followed copy (after every body step of the frame, right before the picture). botface=0 = v59.
int g_cfg_botface = 1;   // v54-v59: 0
int g_cfg_facerate = 1080;   // degrees a second (had 540)
uint32_t g_face_follow = 0;   // slots BotSmooth followed (alive, set) in this frame's pass: the pre-render facing write is for these only (never a body that lies)
void FaceWrite(uint32_t a, uint32_t M);
struct FaceTgt { uint32_t act = 0, ms = 0, last = 0; float r[9] = {}; };
FaceTgt g_face_tgt[kIds];
std::atomic<uint32_t> g_face_sets{0}, g_face_steps{0};
void LegsOff(uint32_t a); void LegsSweep(bool all);
float g_leg_v[kIds][2] = {}; uint32_t g_leg_act[kIds] = {};   // the owner's drawn speed (x, z) the copy's legs were given for the frame now ending
uint32_t g_fr_still_n = 0, g_fr_spot_n = 0, g_fr_move_n = 0, g_fr_glide_n = 0;   // testmotion: the engine's OWN step of a copy against its owner's speed (legs)
double g_face_sum = 0; uint32_t g_face_n = 0, g_face_big = 0; float g_face_max = 0.f;
double g_pface_sum = 0, g_pface_pup_sum = 0; uint32_t g_pface_n = 0, g_pface_big = 0, g_pface_180 = 0, g_pface_pup_n = 0, g_pface_writes = 0; float g_pface_max = 0.f;   // testmotion: facing as it goes into the picture (BotFrameDrawn)
double g_dface_sum = 0; uint32_t g_dface_n = 0, g_dface_big = 0, g_dface_flick = 0;   // testmotion: the copy's facing AT THE PICTURE against the host's newest, and its turn since the last picture   // testmotion: how far the copy's facing was from the host's at each write
// (v35), hits: the HOST's bots are the only bots that hurt anybody, and a joined player's hit on a bot is the host's to count.
//  - a client's copy of a bot deals no damage (TakeHit hook, HitDropped); the host reports its bot's hit on a joined player to that player (HitPacket use 2),
//    whose own PC takes the health off through the native TakeDamage (as the seat 5-8 puppet hits always did). Rides on botauth.
//  - bothit: a joined player's hit on a bot copy is sent to the host (use 3); the host takes the health off ITS bot (native TakeDamage in the state hook, the
//    room's dmg rule applies there) and no longer counts the same shot again from the shooter's replayed copy. dev bothit=0 = the old way (the replay decides).
bool g_cfg_bothit = true;
// (v35), seats 5-8: a human PUPPET's copy is its owner's the same way a bot copy is the host's. A hit on the copy takes no health here (the owner's PC
// takes it off: the HitPacket that always existed), the copy dies by the engine's own death when its owner reports hp 0 (it was an hp 0 write: no fall) and is
// never given health or moved while it is down (it was stood up by the owner's next hp). puppet.h LifeStep, as for bots. dev pupauth=0 = the old way.
bool g_cfg_pupauth = true;
std::atomic<uint32_t> g_pup_nohit{0};
// G9 (SYNC-AUDIT, sync-gaps): the same for a PERSON's puppet (seats 5-8, and every other seat on a seat 5-8 player's own PC: an AI-class copy): it fired by
// its own AI at whoever its brain picked, its owner's real shots were invisible. Every PC counts its own player's shots (Discharge with gun+0x14 = my
// controller) and sends the count (4 bits that wrap) in the high half of its STATE's pad_[0] (the low half = last attacker + 1, 0-8); a puppet's own
// pulls are refused, its owner's shots are pulled here (TakeBotShot), at the actor nearest the owner's aim line (20 degrees, 80 m) or along its gun.
// dev pupfire=0 = the old way (control).
bool g_cfg_pupfire = true;
constexpr uint32_t kShotBits = 0xFu, kShotGap = 0x8u;   // G9: the 4-bit shot count of a STATE (a jump of kShotGap or more = lost packets, not shots)
uint32_t g_my_shots = 0;                                // game thread: shots my own player fired (rides my STATE)
uint32_t g_pf_said = 0, g_pf_fired = 0, g_pf_own = 0, g_pf_refused = 0, g_pf_tgt = 0;   // puppets: owners' shots heard, pulled here, by the copies' own AI, refused, aimed at a target
// SYNC-AUDIT G2 (branch sync-gaps): people in seats 1-4 on the same rules. Their copy on another PC is a player-class body driven by the owner's replayed pad;
// until now the VICTIM's PC decided every person-on-person hit from its replay of the shooter (the shot that hit on the shooter's screen counted only if the
// replay hit too), the shooter's PC took health off the copy too, and an owner's death reached the copy as an hp 0 write (no engine death: it stood frozen).
// Now: a copy of a seat 1-4 person takes no health here; MY hit on it goes to its owner (the hit packet the puppets use) whose own TakeDamage counts it; a hit
// the copy lands here is dropped (its owner's PC sends it); when its owner reports hp 0 the copy dies by the engine's own death, once (puppet.h LifeStep);
// it is never given health while down; when its owner is up again and the copy still lies here, the respawn button the game waits for is held on the copy's
// replayed pad (the owner's own press can land in the copy's first 3 s down: the game ignores it there). The owner's look yaw / pitch are written too.
// dev humauth=0 = the old way (control run of suite SY pvp).
bool g_cfg_humauth = true;
bool g_cfg_bighit = true;   // G10: see the hit packet's receiver
std::atomic<uint32_t> g_hum_nohit{0}, g_hum_tx{0}, g_hum_drop{0};
std::atomic<uint32_t> g_hum_kill{0};   // slots of seat 1-4 people whose death on their own PC is to be run on their copy here (TakeBotKill)
std::atomic<uint32_t> g_hum_wake{0};   // native ports whose copy lies here while its owner is up: the respawn button is held on the replayed pad
// G6 (SYNC-AUDIT, sync-gaps): a copy of a seat 1-4 person picks its gun from ITS OWN inventory when the replayed pad switches: a weapon its owner picked up
// or was given (admin, shop, drop) was missing there, and the copy ran dry on its own count: it held another gun or stopped firing on everybody else's
// screen. Now its owner sends what it owns (ArmsPacket); each PC gives the copy every type its owner owns that it lacks (the creature's own give call,
// vtable +0x104, the admin give), and the copy's guns never run out (reserve -1, as the infinite-ammo power: the owner's PC counts the real ammo).
// dev humarms=0 = the old way (control).
bool g_cfg_humarms = true;
// v60 point 12 : crouch / roll of a person on its AI-class copies (house rooms, seats 5-8). posesync=0 = v59 (nothing sent, nothing applied).
int g_cfg_posesync = 0; int g_test_pose = 0;   // OFF in v60 (copies on house-room clients applied nothing, the testpose owner crashed at the next match): posesync=1 to test
std::atomic<uint32_t> g_pose_ms[kIds], g_pose_word[kIds];   // receive: when + (flags | roll_seq << 8 | roll_kind << 16)
uint8_t g_pose_rseq_done[kIds] = {}; uint32_t g_pose_roll_kind[kIds] = {}, g_pose_roll_ms[kIds] = {}, g_pose_try_ms[kIds] = {}; bool g_pose_mine[kIds] = {}; uint32_t g_pose_ctrl[kIds] = {}, g_pose_quiet[kIds] = {};
uint32_t g_pose_tx = 0, g_pose_rx = 0, g_pose_cr_ok = 0, g_pose_cr_no = 0, g_pose_st_ok = 0, g_pose_st_no = 0, g_pose_roll_ask = 0, g_pose_roll_ok = 0, g_pose_roll_no = 0, g_pose_roll_late = 0;
uint32_t g_pose_frames = 0, g_pose_match = 0, g_pose_own_cr = 0, g_pose_own_roll = 0;
std::atomic<uint32_t> g_arm_lo[kIds] = {}, g_arm_hi[kIds] = {}, g_arm_ms[kIds] = {};   // net thread: what each person's own PC said it owns
std::atomic<int> g_copy_give_slot{-1}, g_copy_give_type{-1};   // game thread: one give at a time for a copy (the state hook runs it)
struct HitCtx { int vs = -1, as = -1; };   // the TakeHit that is running now (game thread; LogHit pushes, HitDone pops, DeathWatch empties it once a frame)
HitCtx g_hitctx[8]; int g_hitdepth = 0;
std::atomic<float> g_bot_hit_in[kIds] = {};   // host: health joined players asked to take off each bot (net thread adds, state hook takes)
std::atomic<int> g_bot_hit_src[kIds] = {};
std::atomic<uint32_t> g_hit_req_tx{0}, g_hit_req_rx{0}, g_hit_bot_tx{0}, g_hit_replay_drop{0}, g_hit_copy_drop{0};   // counters for the log
bool HitSeen(int src, uint32_t id) {   // net thread only: the last 8 hit ids of each sender (a hit is sent twice against loss)
    static uint32_t ring[kIds][8] = {}; static uint8_t at[kIds] = {};
    if (src < 0 || src >= kMaxSlots) return true;
    for (uint32_t v : ring[src]) if (v == id) return true;
    ring[src][at[src]++ & 7] = id;
    return false;
}
int g_last_attacker[kIds] = {-1, -1, -1, -1, -1, -1, -1, -1, -1};   // P3: who hit this player last (TakeHit's a7 resolved to a slot)
uint32_t g_last_attacker_ms[kIds] = {};
uint32_t g_kill_seen[kIds] = {};
// ---- match authority (docs/GAME-MP-TEARDOWN.md): what the game's state machine is doing, seen from its hook ----
std::atomic<bool> g_gs_frontend{true}, g_gs_loading{false};
std::atomic<bool> g_exit_any{false};        // dev autotest 'storyquit': the quit request below also from single player (suite_oc)
std::atomic<int> g_exit_menu{0};            // leave the arena through the game's own quit request (state machine hook); holds Ms()|1 of the request
std::atomic<uint32_t> g_game_work_ms{0};    // last GameThreadProgress (the game thread is loading, not frozen)
std::atomic<uint32_t> g_game_step_ms{0};    // last GameStep (game thread alive)
std::atomic<uint32_t> g_leave_arena_ms{0};  // a leave asked the arena to close at this time; MenuFrame watches that it does
std::atomic<int> g_leave_arena_tries{0};
std::atomic<uint32_t> g_menu_frame_ms{0};   // MenuFrame ran at this time (the draw thread's heartbeat, for the leave guard)
bool g_sound_fix = true;   // ini soundfix=0 (dev): the old behaviour, for the before/after proof of the rematch freeze (suite_ui UIR2)
bool g_crashmem = false;   // ini crashmem=1 (dev, rig): an unhandled exception first writes the guest memory to logs\\crash_guest.bin
bool g_mover_guard = true;   // ini moverguard=0 (dev) = the old blind mover writes, for the before/after proof
int g_test_noaim = 0;   // ini testnoaim=1|2 (dev): the aim helper's kind-8 anim entry counts as missing (1 = guarded path, 2 = the game's own code, crashes); 3|4 = the same for the aim update 0x25A1E0
int g_test_fall_sec = 0;   // ini testfall=<sec> (dev): <sec> s into every match my own player is put 15 m under its ground (the fall net must bring it back)
int g_test_copydie_slot = -1, g_test_copydie_sec = 15;   // ini testcopydie=<slot>[:<sec>] (dev, any PC): <sec> s into every match the engine's own death runs for the COPY of that remote human here while its owner stays alive (the 12/01 rejoined-client crash, forced)
int g_test_poker_slot = -1, g_test_poker_sec = 8, g_test_poker_every = 0;   // ini testpoker=<slot>[:<sec>] (dev, host): <sec> s into every match the native "completed hand" (sub_00139A40) runs for that slot's actor with a Straight flush (suite_ui UIR2)
int g_test_slowload = 0;   // dev testslowload=<s>: a map load made slow on purpose (proof)
bool g_test_oldhostrule = false;   // dev oldhostrule=1: HOST LEFT by silence only for a host already heard in this match (the v54 rule control)
bool g_test_unseen = false;   // dev testunseen=1: the host's packets do not mark it heard while this PC is not in play (makes the race happen every time)
bool g_cfg_busyword = true;   // dev busyword=0: no busy word sent, none honoured (the v54 behaviour control)
int g_test_hang = 0;   // ini testhang=1..4 (dev): 1 = the session teardown never returns, 2 = the arena never closes, 3 = QUIT's window never closes, 4 = the draw thread stops during a leave. Each must end in a watchdog exit (suite_ui UIW)
std::atomic<bool> g_rematch_transit{false}; // a rematch is on its way through the front end
int g_rematch_gen = 0;   // game thread: the session (g_gen) the running rematch belongs to
std::atomic<uint32_t> g_rematch_busy{0};    // a rematch / next map is loading since this time (0 = no): the front end in between is not "the player backed out"
std::atomic<bool> g_left[kIds] = {};           // a human slot that went silent in a match (its cowboy is taken out, the match goes on)
std::atomic<int> g_test_start{0};           // autotest "natpause": frames of a native Start press on the local pad
std::atomic<uint32_t> g_play_since{0};      // when this instance last entered play (0 = not in play)
std::atomic<uint32_t> g_multi_since{0};     // when the game's state machine last entered Multi (the Showdown match itself, after the intro pages); 0 = not in it
void FeedLine_(const std::string& t);
bool g_rematch_rebuild = true;   // ini rematch_rebuild=0: a rematch keeps the session of the last START (A/B switch)
bool g_authority = true;   // rdr-online.ini authority=0: leave the native rules and pause alone (a switch for A/B tests)
uint8_t g_last_mask = 0, g_last_bots = 0;   // host: the players mask and bot count of the running match (a returning player gets the same START)
uint32_t g_last_map = 0;
struct FeedLine { std::string text; uint32_t ms; };
std::deque<FeedLine> g_feed;
std::mutex g_feed_lock;
KillPacket g_last_kill{};
std::mutex g_pk_lock; std::deque<PickPacket> g_pkq;
PokerPacket g_pok_rx{}; bool g_pok_new = false;   // latest host poker state (guarded by g_pk_lock)   // pickup events from the net thread, applied on the game thread
uint32_t g_last_kill_ms = 0;
KillPacket g_kill_ring[4] = {}; uint32_t g_kill_ring_ms[4] = {}; uint32_t g_kill_ring_at = 0;   // v37: the last FOUR deaths are resent (only the last one was: with 7 bots two deaths inside 2.5 s are common, and a lost first packet lost that kill-feed line, DS gate 12/05)
int g_winner = -1;   // -1 none yet, -2 draw, -3 ended by the host (NEW MATCH: MATCH OVER + countdown first)
// G7 (SYNC-AUDIT, branch sync-gaps): the HOST decides when a match ends and who won; every PC used to run its own clock (from when ITS player first
// showed: a joiner in a running match started from the full time) and its own kill-limit / time / last-man tests, so a lost kill packet or a later
// clock ended the match at another moment or with another winner. The host sends GamePacket cmd 9 once a second in a match and 3 times when it ends:
// a = ms the host's match has run, b = the host's winner (-1 = still running). A joined PC sets its clock from it and takes the host's winner; it no
// longer ends a match itself. dev hostend=0 = the old way (control).
bool g_cfg_hostend = true;
std::atomic<uint32_t> g_clk_host_ms{0}, g_clk_rx_ms{0};   // net thread -> game thread: the host's match time and when it arrived
std::atomic<int> g_host_winner{-1}; std::atomic<bool> g_clk_have{false};
inline bool ClientEnds() { return !g_cfg_hostend || g_local == g_host_slot; }   // may THIS PC end a match by its own tally
// team deathmatch (teams=2): team = slot parity (P1 P3 P5 P7 = RED, P2 P4 P6 P8 = BLUE), the same split the kill limit counts (Deck 11/30: make teams visible)
inline bool TeamsOn() { return g_rule_teams == 2; }
inline int TeamOf(int slot) { return slot & 1; }
inline const char* TeamName(int t) { return t ? "BLUE" : "RED"; }
// free-for-all player colours: one per slot (P5-P8 had P1-P4's colours)
inline uint32_t SlotCol(int slot) { static const uint32_t c[kIds] = {IM_COL32(255, 110, 110, 255), IM_COL32(120, 170, 255, 255), IM_COL32(120, 255, 120, 255), IM_COL32(255, 230, 100, 255), IM_COL32(255, 160, 80, 255), IM_COL32(200, 140, 255, 255), IM_COL32(100, 235, 225, 255), IM_COL32(255, 150, 210, 255)}; return c[slot >= 0 && slot < kMaxSlots ? slot : 0]; }
inline uint32_t TeamCol(int t) { return t ? IM_COL32(110, 160, 255, 255) : IM_COL32(255, 95, 95, 255); }
int TeamKills(int t) { int s = 0; for (int i = 0; i < kMaxSlots; i++) if (TeamOf(i) == t) s += g_kills[i]; return s; }

std::string NameOf(int slot);
void EvPush(const std::string& obj);
void FeedLine_(const std::string& t) {
    std::lock_guard lock(g_feed_lock);
    g_feed.push_back({t, Ms()});
    while (g_feed.size() > 8) g_feed.pop_front();
}
// last man standing (rule lives): out after `lives` deaths. Asked at every death and once a second (MatchEndTick): a player who leaves makes no death.
std::atomic<uint32_t> g_line_since{0};   // since when this PC's line to the relay stands (MatchEndTick), 0 = away
void LmsCheck() {
    if (g_rule_lives <= 0 || g_winner != -1 || !ClientEnds()) return;
    uint32_t now = Ms(), ps = g_play_since.load(), mask = g_last_mask, members = 0, gone = 0;
    const bool judge = ps && LineSteady(g_line_since, now);   // nobody is counted out while this PC loads or its own line is away
    for (int i = 0; i < kMaxSlots; i++) {   // (the house of a dedicated server is id 8: never counted)
        // A13: the START's players and the bots. "Heard" also counted somebody who waits in the lobby, and the match never ended. No mask = the old menu start.
        if (!(BotSlot(i) || (mask || HouseHere() ? ((mask >> i) & 1u) != 0 : i == g_local || g_seen[i]))) continue;
        members |= 1u << i;
        if (i == g_local || BotSlot(i) || BusyNow(i, now)) continue;
        uint32_t st = g_state_msv[i].load();   // (state packets come from a player in play only; pads come from the lobby too)
        if (judge && SeatGone(st && int32_t(st - ps) > 0, g_left[i].load(), QuietMs(i, now), Since(now, ps))) gone |= 1u << i;   // O5
    }
    int w = LastStanding(g_deaths, members, gone, g_rule_lives);
    if (w == -1) return;
    g_winner = w;
    LOGR("match: last man standing, winner %d (seats %X, gone %X)", w, members, gone);
}
void HandleKill(int victim, int killer, uint32_t id) {
    if (victim < 0 || victim >= kMaxSlots || id == g_kill_seen[victim]) return;
    if (g_left[victim].load()) { g_kill_seen[victim] = id; return; }   // a player who left: taking its cowboy out is not a kill
    g_kill_seen[victim] = id;
    g_deaths[victim]++;
    std::string v = NameOf(victim), t;
    if (killer >= 0 && killer < kMaxSlots && killer != victim) { g_kills[killer]++; t = NameOf(killer) + " shot " + v; }
    else t = v + " died";
    {
        std::lock_guard lock(g_feed_lock);
        g_feed.push_back({t, Ms()});
        while (g_feed.size() > 8) g_feed.pop_front();
    }
    if (killer == g_local && victim != g_local) { Sfx(1); if (g_dekill) g_kc_mask |= 1u << victim; }   // the game thread gives this kill to the engine's credit
    else if (victim == g_local) Sfx(2);
    LOGR("kill: %s (kills %d/%d/%d/%d deaths %d/%d/%d/%d)%s", t.c_str(), g_kills[0], g_kills[1], g_kills[2], g_kills[3], g_deaths[0], g_deaths[1], g_deaths[2], g_deaths[3], (g_bot_mask >> 4) ? (" x" + std::to_string(g_kills[4]) + "/" + std::to_string(g_kills[5]) + "/" + std::to_string(g_kills[6]) + "/" + std::to_string(g_kills[7]) + " d" + std::to_string(g_deaths[4]) + "/" + std::to_string(g_deaths[5]) + "/" + std::to_string(g_deaths[6]) + "/" + std::to_string(g_deaths[7])).c_str() : "");
    if (g_local == g_host_slot && g_host && killer >= 0 && killer < kMaxSlots && killer != victim && !BotSlot(killer) && !BotSlot(victim))
        EvPush("{\"t\":\"pvp_kill\",\"who\":" + std::to_string(killer) + ",\"target\":" + std::to_string(victim) + "}");
    if (g_rule_kills > 0 && killer >= 0 && killer < kMaxSlots && g_winner == -1 && ClientEnds()) {
        int sc = g_kills[killer];
        if (TeamsOn()) sc = TeamKills(TeamOf(killer));   // team deathmatch: the team total counts
        if (sc >= g_rule_kills) { g_winner = killer; if (TeamsOn()) LOGR("match: kill limit %d reached, winner team %s (%d - %d)", g_rule_kills, TeamName(TeamOf(killer)), TeamKills(0), TeamKills(1)); else LOGR("match: kill limit %d reached, winner %d (%s)", g_rule_kills, killer, NameOf(killer).c_str()); }
    }
    LmsCheck();
}
uint8_t g_peer_screen[kIds] = {};
uint32_t g_peer_state[kIds] = {}, g_peer_menu_ms[kIds] = {};
bool g_menu_gate = true;          // online.txt menugate=0 turns the host's menu wait off
std::atomic<bool> g_gate_blocking{false};
std::string g_gate_who;           // names the host is waiting for (UI thread reads, game thread writes: only a hint)
std::string JEsc(const std::string& s) {
    std::string o;
    for (char c : s) { if (c == '"' || c == '\\') o += '\\'; if (uint8_t(c) >= 32 && uint8_t(c) < 127) o += c; }
    return o;
}
bool JStr(const std::string& j, const char* key, std::string& out) {
    std::string k = std::string("\"") + key + "\"";
    size_t p = 0;
    for (;;) {   // the KEY "name": (v48 review: the first "name" anywhere also matched a VALUE, e.g. a player or mode called "house")
        p = j.find(k, p); if (p == std::string::npos) return false;
        size_t q = p + k.size(); while (q < j.size() && j[q] == ' ') q++;
        if (q < j.size() && j[q] == ':') { p = q; break; }
        p += k.size();
    }
    p++;
    while (p < j.size() && (j[p] == ' ' || j[p] == '\t')) p++;
    if (p >= j.size() || j[p] != '"') return false;   // null / number / object: not a string value (never run on into the next key)
    out.clear();
    for (size_t i = p + 1; i < j.size() && j[i] != '"'; i++) { if (j[i] == '\\' && i + 1 < j.size()) i++; out += j[i]; }
    return true;
}
bool JNum(const std::string& j, const char* key, double& out) {
    std::string k = std::string("\"") + key + "\"";
    size_t p = 0;
    for (;;) {   // the KEY "name": (v48 review: the first "name" anywhere also matched a VALUE, e.g. a player or mode called "house")
        p = j.find(k, p); if (p == std::string::npos) return false;
        size_t q = p + k.size(); while (q < j.size() && j[q] == ' ') q++;
        if (q < j.size() && j[q] == ':') { p = q; break; }
        p += k.size();
    }
    p++;
    while (p < j.size() && (j[p] == ' ')) p++;
    if (p >= j.size() || !(std::isdigit(uint8_t(j[p])) || j[p] == '-')) return false;
    out = std::atof(j.c_str() + p);
    return true;
}
std::atomic<uint32_t> g_lobby_rtt{0}, g_lobby_pong_ms{0};
struct LobbyMsg { uint8_t type; uint16_t seq; std::string body; };
std::deque<LobbyMsg> g_lobby_in;
std::mutex g_lobby_lock;
int g_simloss = 0, g_simlag = 0, g_simjitter = 0;   // online.txt simloss=PERCENT simlag=MS simjitter=MS: drop / delay (+- jitter, reordered like netem) every outgoing datagram (test the link)
struct DelayedTx { uint32_t due; std::string data; };
std::mutex g_dq_lock;
std::deque<DelayedTx> g_dq;
int TxNow(const void* data, int len);
void DelayThread() {
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        for (;;) {
            DelayedTx d;
            {
                std::lock_guard lk(g_dq_lock);
                if (g_dq.empty() || int32_t(Ms() - g_dq.front().due) < 0) break;
                d = std::move(g_dq.front());
                g_dq.pop_front();
            }
            TxNow(d.data.data(), int(d.data.size()));
        }
    }
}
int Tx(const void* data, int len) {
    if (g_simloss > 0 && (std::rand() % 100) < g_simloss) return len;
    if (g_simlag > 0 || g_simjitter > 0) {
        std::lock_guard lk(g_dq_lock);
        int j = g_simjitter > 0 ? (std::rand() % (2 * g_simjitter + 1)) - g_simjitter : 0;
        uint32_t due = Ms() + uint32_t(std::max(0, g_simlag + j));
        auto it = g_dq.end(); while (it != g_dq.begin() && int32_t(std::prev(it)->due - due) > 0) --it;   // kept in due order
        g_dq.insert(it, {due, std::string(static_cast<const char*>(data), size_t(len))});
        return len;
    }
    return TxNow(data, len);
}
int TxNow(const void* data, int len) {
    if (len <= 0 || len > 560) return -1;
    if (g_relay && !g_room_ready.load()) return len;   // no RDRR before the lobby says 'in room'
    if (!g_relay) return sendto(g_sock, static_cast<const char*>(data), len, 0, reinterpret_cast<const sockaddr*>(&g_peer), sizeof(g_peer));
    char out[600];
    std::memcpy(out, "RDRR", 4);
    uint32_t room_id = g_room;
    std::memcpy(out + 4, &room_id, 4);
    std::memcpy(out + 8, data, len);
    return sendto(g_sock, out, len + 8, 0, reinterpret_cast<const sockaddr*>(&g_peer), sizeof(g_peer));
}

std::string ChatClean(const char* in, size_t max) {
    std::string o;
    for (; *in && o.size() < max; in++) {
        unsigned char c = uint8_t(*in);
        if (c >= 32 && c < 127) o += char(c);
    }
    return o;
}
// ---- RPG client (PROTOCOL.md section 3): character card, toasts, events, jobs for the lobby thread ----
struct CharCard { bool valid = false; int level = 0, pid = 0, kills = 0, deaths = 0; double xp = 0, next = 0, money = 0; std::string name; };
std::mutex g_char_lock;
CharCard g_my_char, g_cards[kIds];     // g_cards: the other players by slot (public cards)
struct Toast { std::string text; uint32_t ms; bool big; };
std::deque<Toast> g_toasts;
std::mutex g_toast_lock;
void ToastAdd(const std::string& t, bool big) { std::lock_guard l(g_toast_lock); g_toasts.push_back({t, Ms(), big}); while (g_toasts.size() > 6) g_toasts.pop_front(); }
std::string LvSuffix(int slot) {
    std::lock_guard l(g_char_lock);
    const CharCard& c = slot == g_local ? g_my_char : g_cards[slot >= 0 && slot < kMaxSlots ? slot : 0];
    return c.valid && c.level > 0 ? " Lv " + std::to_string(c.level) : "";
}
std::mutex g_ev_lock;
std::vector<std::string> g_evq;     // host: EVENT objects waiting for the lobby thread
void EvPush(const std::string& obj) { std::lock_guard l(g_ev_lock); if (g_evq.size() < 64) g_evq.push_back(obj); }
struct LobbyJob { uint8_t type; std::string inner; std::function<void(const std::string&, uint8_t)> done; };
std::mutex g_job_lock;
std::deque<LobbyJob> g_jobs;        // shop / quests requests from the menu, run by the lobby thread
void JobPush(uint8_t type, const std::string& inner, std::function<void(const std::string&, uint8_t)> done) { std::lock_guard l(g_job_lock); if (g_jobs.size() < 16) g_jobs.push_back({type, inner, std::move(done)}); }
std::string NameOf(int slot) {
    if (BotSlot(slot)) { static const char* kB[kIds] = {"Bot", "Dusty", "Slim", "Rowdy", "Gus", "Pearl", "Hank", "Ruby"}; return std::string("[BOT] ") + kB[slot]; }
    std::string n; { std::lock_guard nl(g_roster_lock); n = slot == g_local ? (g_name.empty() ? "" : ChatClean(g_name.c_str(), kChatName - 1)) : std::string(g_names[slot]); }
    if (n.empty() && slot != g_local) { std::lock_guard rl(g_roster_lock); n = g_roster[slot]; while (!n.empty() && n.back() == '\x01') n.pop_back(); }
    return n.empty() ? "P" + std::to_string(slot + 1) : n;
}
void ChatAdd(const char* name, const char* text, bool sys) {
    std::string n = ChatClean(name, kChatName - 1), t = ChatClean(text, kChatText - 1);
    if (t.empty()) return;
    std::lock_guard lock(g_chat_lock);
    g_chat.push_back({n, t, Ms(), sys});
    while (g_chat.size() > 20) g_chat.pop_front();
    LOGR("chat: <%s> %s", n.c_str(), t.c_str());
}
void ChatSend(const std::string& text) {
    std::string t = ChatClean(text.c_str(), kChatText - 1);
    if (t.empty()) return;
    std::string nm = g_name.empty() ? "P" + std::to_string(g_local + 1) : g_name;
    nm = ChatClean(nm.c_str(), kChatName - 1);
    ChatPacket cp{};
    cp.magic = kChatMagic;
    cp.slot = uint8_t(g_local);
    std::memcpy(cp.name, nm.c_str(), nm.size());
    std::memcpy(cp.text, t.c_str(), t.size());
    Tx(&cp, sizeof(cp));
    g_chat_tx++;
    ChatAdd(nm.c_str(), t.c_str(), false);
}
// keyboard polling on the UI thread each frame: T opens, Enter sends, Esc cancels
void ChatPoll() {
    static bool prev[256] = {};
    bool fg = input::FgOurs();
    bool now[256] = {};
    if (fg) for (int k = 8; k < 256; k++) now[k] = input::AsyncDown(k);
    auto pressed = [&](int k) { return now[k] && !prev[k]; };
    bool play = input::GetScreen() == input::Screen::Play;
    if (fg && !g_typing) {
        if (pressed(VK_F1)) g_help = !g_help;
        if (pressed(VK_F2)) g_tags = !g_tags;
        if (input::GetScreen() == input::Screen::Play && Ms() > g_chat_block_until) for (int q = 0; q < 4; q++) if (pressed(VK_F5 + q)) ChatSend(g_quick[q]);
    }
    if (!g_typing) {
        if (fg && play && g_cfg_chat && pressed('T') && Ms() > g_chat_block_until) { g_typing = true; g_typebuf.clear(); }
    } else if (!fg || !play) {
        g_typing = false;
    } else {
        bool shift = now[VK_SHIFT];
        auto add = [&](char c) { if (g_typebuf.size() < size_t(kChatText - 1)) g_typebuf += c; };
        for (int k = 'A'; k <= 'Z'; k++) if (pressed(k) && !(k == 'T' && g_typebuf.empty() && false)) add(char(shift ? k : k + 32));
        for (int k = '0'; k <= '9'; k++) if (pressed(k)) add(shift ? ")!@#$%^&*("[k - '0'] : char(k));
        if (pressed(VK_SPACE)) add(' ');
        if (pressed(VK_OEM_PERIOD)) add(shift ? '>' : '.');
        if (pressed(VK_OEM_COMMA)) add(shift ? '<' : ',');
        if (pressed(VK_OEM_MINUS)) add(shift ? '_' : '-');
        if (pressed(VK_OEM_2)) add(shift ? '?' : '/');
        if (pressed(VK_OEM_7)) add(shift ? '"' : '\'');
        if (pressed(VK_BACK) && !g_typebuf.empty()) g_typebuf.pop_back();
        if (pressed(VK_RETURN)) {
            ChatSend(g_typebuf);
            g_typing = false;
            g_chat_block_until = Ms() + 300;
        }
        if (pressed(VK_ESCAPE)) { g_typing = false; g_chat_block_until = Ms() + 300; }
    }
    std::memcpy(prev, now, sizeof(prev));
}
void ChatDraw() {
    ChatPoll();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImVec2 disp = ImGui::GetIO().DisplaySize;
    const float S = HudS();
    float lh = ImGui::GetTextLineHeight() * S + 3;
    uint32_t now = Ms();
    // v54 (the kill feed overlapped the score line at the top; it moves to where chat appears
    // show too"): ONE stack bottom left, chat lines and kill lines in the order they came, newest at the bottom, 7 rows at most. A kill line keeps its red
    // plate and its 8 s; nothing of the feed is drawn at the top of the screen any more.
    struct Row { std::string txt; uint32_t ms; int kind; };   // kind 0 = chat, 1 = system line, 2 = kill feed
    std::vector<Row> lines;
    {
        std::lock_guard lock(g_chat_lock);
        if (g_hud.chat) for (auto& l : g_chat) if (g_typing || now - l.ms < 9000) lines.push_back({l.sys ? l.text : "<" + l.name + "> " + l.text, l.ms, l.sys ? 1 : 0});
    }
    int n_kill = 0;
    {
        std::lock_guard lock(g_feed_lock);
        if (g_hud.feed) for (auto& l : g_feed) if (now - l.ms <= 8000) { lines.push_back({l.text, l.ms, 2}); n_kill++; }
    }
    if (n_kill) std::stable_sort(lines.begin(), lines.end(), [now](const Row& a, const Row& b) { return now - a.ms > now - b.ms; });   // oldest first (age, wrap-safe)
    if (lines.size() > 7) lines.erase(lines.begin(), lines.end() - 7);
    // v54 test picture (1280x800): anchored 70 px over the bottom edge, a stack of 4+ rows grew up INTO the game's own ammo counter (it sits at 0.80-0.85 of the
    // picture's height, bottom left). The stack now ENDS just above the counter (0.74 of the height, whatever the window's size) and grows up into the empty
    // left side; the "Say:" line sits under it, still above the counter. (0.79 was tried first: read off a window shot WITH its title bar, the last row
    // still lay on the digits. Measured in the picture itself: the digits start at 0.76 of the height.)
    float y = disp.y * 0.74f - (g_typing ? lh + 8 : 0) - lh * float(lines.size());
    {   // the proof line of the UI test: where the stack is drawn (only when its make-up changes, at most once a second)
        static uint32_t lg_ms = 0; static int lg_k = -1, lg_n = -1; int k = 0; for (auto& l : lines) k += l.kind == 2;
        if ((k != lg_k || int(lines.size()) != lg_n) && now - lg_ms > 1000 && k) { lg_ms = now; lg_k = k; lg_n = int(lines.size());
            LOGR("hud: kill feed in the chat stack: %d kill line(s) + %d chat line(s) bottom left, rows y %.0f to %.0f of a %.0f x %.0f picture", k, lg_n - k, double(y), double(y + lh * float(lines.size())), double(disp.x), double(disp.y)); }
        if (!k) { lg_k = 0; lg_n = int(lines.size()); }
    }
    for (auto& l : lines) {
        float age = float(now - l.ms) / 1000.f;
        float a = l.kind == 2 ? 1.f : (g_typing || age < 6.f ? 1.f : std::max(0.f, 1.f - (age - 6.f) / 3.f));
        ImVec2 sz = HSize(l.txt.c_str(), S);
        dl->AddRectFilled(ImVec2(16, y - 1), ImVec2(24 + sz.x, y + lh - 2), HudA(l.kind == 2 ? IM_COL32(120, 0, 0, 190) : IM_COL32(0, 0, 0, int(140 * a))), 3);
        HText(dl, ImVec2(20, y), l.kind == 1 ? IM_COL32(255, 220, 120, int(255 * a)) : IM_COL32(255, 255, 255, int(255 * a)), l.txt.c_str(), S, g_hud.alpha);
        y += lh;
    }
    if (g_typing) {
        std::string t = "Say: " + g_typebuf + ((now / 400) % 2 ? "_" : " ");
        ImVec2 sz = HSize(t.c_str(), S);   // the box being typed in follows the text size, never the opacity
        float w = std::max(sz.x, 300.f);
        dl->AddRectFilled(ImVec2(16, y + 2), ImVec2(28 + w, y + lh + 4), IM_COL32(20, 20, 20, 220), 3);
        dl->AddRect(ImVec2(16, y + 2), ImVec2(28 + w, y + lh + 4), IM_COL32(255, 220, 120, 255), 3);
        HText(dl, ImVec2(22, y + 3), IM_COL32(255, 255, 255, 255), t.c_str(), S, 100);
    } else if (!lines.empty() || true) {
        // hint
    }
}

// who may speak for a slot. Relay mode: only the relay (checked in RecvLoop). Direct mode: the first address that speaks
// for a slot owns it; a different address takes it over only after 5 s of silence. A direct client only hears its host.
bool SrcOk(int slot, const sockaddr_in& from) {
    if (g_relay) return true;
    std::lock_guard lock(g_lock);
    if (!g_auto_peer) {   // client (or fixed peer): only the configured peer
        return from.sin_addr.s_addr == g_peer.sin_addr.s_addr && from.sin_port == g_peer.sin_port;
    }
    uint32_t last = g_last_rx_msv[slot];
    bool same = g_slot_addr_set[slot] && g_slot_addr[slot].sin_addr.s_addr == from.sin_addr.s_addr && g_slot_addr[slot].sin_port == from.sin_port;
    if (!same) {
        if (g_slot_addr_set[slot] && last && Ms() - last < 5000) { g_bad++; return false; }
        bool first = !g_slot_addr_set[slot];
        g_slot_addr[slot] = from; g_slot_addr_set[slot] = true;
        g_peer = from;   // the host answers the newest joined client
        char ip[64] = {};
        inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
        LOGR("net: slot %d %s from %s:%d", slot, first ? "joined" : "re-pointed after 5 s silence", ip, int(ntohs(from.sin_port)));
    }
    return true;
}
// a new session id from a slot means that player restarted: drop its queue and sequence state
void SessionSeen(int slot, uint32_t sid) {
    if (!IdOk(slot) || sid == 0) return;
    if (g_peer_sid[slot] == sid) return;
    std::lock_guard lock(g_lock);
    if (g_peer_sid[slot] && g_peer_sid[slot] != sid) {
        LOGR("net: slot %d restarted (session %08X -> %08X): queues reset", slot, g_peer_sid[slot], sid);
        g_queues[slot].clear(); for (CamAt& a : g_cam_ring[slot]) a = CamAt{}; if (slot < kNativeHumans) g_play_n[slot] = 0; g_next_seqs[slot] = 0; g_remote_states[slot].seq = 0; g_remote_states[slot].hp = g_remote_states[slot].hp_max = 0.f;
    }
    g_peer_sid[slot] = sid;
}

std::atomic<uint32_t> g_claim_first{0}, g_claim_last{0};   // A10: another PC's packets under MY seat (receive thread -> MenuFrame)
void SeatClaim(int slot, uint32_t sid) {
    if (slot != g_local || !sid || sid == g_my_sid) return;
    uint32_t now = Ms() | 1u;
    g_claim_first = ClaimFirst(g_claim_first, g_claim_last, now); g_claim_last = now;
}
void RecvLoop(int gen) {
    SOCKET rs = g_sock;
    for (;;) {
        if (gen != g_gen) return;
        alignas(8) char buf[2048];
        sockaddr_in from{};
        int fl = sizeof(from);
        int n = recvfrom(rs, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &fl);
        if (n == SOCKET_ERROR) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        char* pb = buf;
        if (g_relay) {   // relay mode: only the relay may talk to us
            if (from.sin_addr.s_addr != g_peer.sin_addr.s_addr || from.sin_port != g_peer.sin_port) { g_bad++; continue; }
        }
        if (g_relay && n >= 8 && !std::memcmp(buf, "RDRL", 4)) {
            LobbyMsg lm{uint8_t(buf[5]), uint16_t(uint8_t(buf[6]) | (uint8_t(buf[7]) << 8)), std::string(buf + 8, size_t(n - 8))};
            if (lm.type == 10) { double t0 = 0; if (JNum(lm.body, "t", t0)) g_lobby_rtt = Ms() - uint32_t(t0); g_lobby_pong_ms = Ms(); continue; }
            std::lock_guard lk(g_lobby_lock);
            g_lobby_in.push_back(std::move(lm));
            if (g_lobby_in.size() > 64) g_lobby_in.pop_front();
            continue;
        }
        if (g_relay) {
            uint32_t room;
            if (n <= 8 || std::memcmp(buf, "RDRR", 4)) { g_bad++; continue; }
            std::memcpy(&room, buf + 4, 4);
            if (room != g_room.load()) { g_bad++; continue; }
            pb = buf + 8;
            n -= 8;
        }
        if (n == int(sizeof(ChatPacket)) && reinterpret_cast<ChatPacket*>(pb)->magic == kChatMagic) {
            ChatPacket cp;
            std::memcpy(&cp, pb, sizeof(cp));
            if (!IdOk(cp.slot) || cp.slot == g_local || !SrcOk(cp.slot, from)) continue;
            cp.name[kChatName - 1] = 0;
            cp.text[kChatText - 1] = 0;
            {   // at most 4 lines in a burst, then one per 400 ms
                uint32_t nowm = Ms();
                if (nowm - g_chat_last_ms[cp.slot] > 3000) g_chat_burst[cp.slot] = 0;
                if (g_chat_burst[cp.slot] >= 4 && nowm - g_chat_last_ms[cp.slot] < 400) continue;
                g_chat_burst[cp.slot]++;
                g_chat_last_ms[cp.slot] = nowm;
            }
            ChatAdd(NameOf(cp.slot).c_str(), cp.text, false);
            if (g_dedicated && g_host && cp.text[0] == '!') { std::lock_guard vl(g_vote_lock); if (g_vote_in.size() < 32) g_vote_in.push_back({int(cp.slot), ChatClean(cp.text, 40)}); }
            Sfx(3);
            g_chat_rx++;
            continue;
        }
        if (n == int(sizeof(GamePacket)) && reinterpret_cast<GamePacket*>(pb)->magic == kGameMagic) {
            GamePacket gp;
            std::memcpy(&gp, pb, sizeof(gp));
            if (gp.slot == g_host_slot && g_local != g_host_slot && (gp.cmd == 5 || gp.cmd == 8) && SrcOk(g_host_slot, from)) {   // SCORE snapshot from the host (every few seconds): the host's tally is the scoreboard
                std::lock_guard lock(g_lock);
                bool diff = false;
                const int base = gp.cmd == 8 ? 4 : 0;   // cmd 5 = slots 0-3, cmd 8 = slots 4-7
                for (int j = 0; j < 4; j++) { int i = base + j; int k = int((gp.a >> (8 * j)) & 0xFF), d = int((gp.b >> (8 * j)) & 0xFF); if (g_kills[i] != k || g_deaths[i] != d) diff = true; g_kills[i] = k; g_deaths[i] = d; }
                if (diff) LOGR("score: host snapshot applied (kills %d/%d/%d/%d deaths %d/%d/%d/%d) extras k %d/%d/%d/%d d %d/%d/%d/%d", g_kills[0], g_kills[1], g_kills[2], g_kills[3], g_deaths[0], g_deaths[1], g_deaths[2], g_deaths[3], g_kills[4], g_kills[5], g_kills[6], g_kills[7], g_deaths[4], g_deaths[5], g_deaths[6], g_deaths[7]);
                continue;
            }
            if (gp.cmd == 9) {   // G7: the host's match clock + winner (never a lobby command)
                bool fresh_start = g_game_cmd_ms.load() && Ms() - g_game_cmd_ms.load() < 3000;   // (a lobby command - START, rematch - just came: an "over" in flight is the last match's)
                int32_t hw = int32_t(gp.b);   // the winner indexes g_kills / g_names: only -3 (ended by the host), -2 (draw), -1 (none), 0..7 are taken
                if (gp.slot == g_host_slot && g_local != g_host_slot && SrcOk(g_host_slot, from) && !fresh_start && hw >= -3 && hw < kMaxSlots) { g_clk_host_ms = gp.a; g_host_winner = hw; g_clk_rx_ms = Ms() | 1u; g_clk_have = true; }
                continue;
            }
            // v51 (UI8-6 on v50, 12/11): (1) the host says a new match (cmd 4 / 6) again for 6 s: a repeat of the one already acted on changes nothing here (not even the 3 s "fresh start" window of the clock);
            // (2) THE CAUSE of the stuck client: the host's "START sent again" (cmd 1, for a player waiting in the room lobby) left in the same frame as the new-match word, and on a client that drew no frame
            // between the two the START overwrote the new-match word before the menu thread took it (a client in a match has no use for a START). A START never replaces a new-match word under 2 s old.
            if ((gp.cmd == 4 || gp.cmd == 6) && gp.b == g_last_rematch_id.load() && gp.slot == g_host_slot && g_local != g_host_slot) {
                static uint32_t rep_id = 0; if (rep_id != gp.b) { rep_id = gp.b; LOGR("rematch: the host said the new match again (id %08X, already acted on here): ignored", gp.b); }
                continue;
            }
            if (gp.cmd == 1 && g_game_cmd.load() == 4 && Ms() - g_game_cmd_ms.load() < 2000 && gp.slot == g_host_slot && g_local != g_host_slot) {
                LOGR("rematch: a START from the host came on top of its new-match word: the new-match word stays");
                continue;
            }
            if (gp.slot == g_host_slot && g_local != g_host_slot && SrcOk(g_host_slot, from)) { g_game_cmd_slot = 0; g_game_arg = gp.a; g_game_id = gp.b; g_game_mask = gp.pad_[0]; g_game_bots = gp.pad_[1] & 15; if (gp.cmd == 1 || gp.cmd == 4 || gp.cmd == 6) g_cfg_extras = gp.pad_[1] >> 4; g_game_keep = gp.cmd == 6; g_game_cmd = gp.cmd == 6 ? 4 : gp.cmd; if (gp.cmd == 1 || gp.cmd == 4 || gp.cmd == 6) { g_last_mask = gp.pad_[0]; g_last_bots = gp.pad_[1]; g_last_map = gp.a; } g_game_cmd_ms = Ms(); }   // only the host (slot 0) can start a match
            continue;
        }
        if (n == int(sizeof(AdminPacket)) && reinterpret_cast<AdminPacket*>(pb)->magic == kAdminMagic) {
            AdminPacket ap;
            std::memcpy(&ap, pb, sizeof(ap));
            if (g_local == g_host_slot || ap.src != g_host_slot || !SrcOk(g_host_slot, from)) { g_bad++; continue; }   // only the host (slot 0) is the admin
            if (ap.cmd == 1) {
                std::memcpy(g_adm_flags, ap.flags, sizeof(ap.flags));
                uint32_t nf = ap.flags[g_local] & 0x3FFu;
                if (nf != g_adm_local.load()) { LOGR("admin: powers for this player now %u (god %u, dead eye %u)", nf, nf & 1u, (nf >> 1) & 1u); g_adm_local = nf; }
            } else if (ap.cmd == 5 && (ap.target == g_local || ap.target == 255) && ap.id != g_adm_last_id) {   // BRING: move my player to the host
                g_adm_last_id = ap.id;
                std::memcpy(g_bring_pos, &ap.flags[0], 12);
                if (std::isfinite(g_bring_pos[0]) && std::isfinite(g_bring_pos[1]) && std::isfinite(g_bring_pos[2]) && std::fabs(g_bring_pos[0]) < 20000.f && std::fabs(g_bring_pos[1]) < 20000.f && std::fabs(g_bring_pos[2]) < 20000.f) { g_bring_pending = 1; LOGR("admin: host brings this player to %.2f %.2f %.2f", double(g_bring_pos[0]), double(g_bring_pos[1]), double(g_bring_pos[2])); }
            } else if (ap.cmd == 4 && (ap.target == g_local || ap.target == 255) && ap.id != g_adm_last_id) {
                g_adm_last_id = ap.id;
                g_give_weapon = int(ap.flags[0] & 0xFF);
                LOGR("admin: host gives weapon type %u", ap.flags[0] & 0xFFu);
            } else if ((ap.cmd == 2 || ap.cmd == 3) && (ap.target == g_local || ap.target == 255) && ap.id != g_adm_last_id) {
                g_adm_last_id = ap.id;
                g_adm_action = ap.cmd;
                LOGR("admin: host sent %s", ap.cmd == 2 ? "HEAL" : "KILL");
            }
            continue;
        }
        if (n == int(sizeof(BotPacket)) && reinterpret_cast<BotPacket*>(pb)->magic == kBotMagic) {
            BotPacket bp;
            std::memcpy(&bp, pb, sizeof(bp));
            if (g_local != g_host_slot && bp.src == g_host_slot && bp.count <= kMaxSlots && SrcOk(g_host_slot, from)) {
                bool ok = true;
                for (int i = 0; i < bp.count; i++) {
                    if (bp.e[i].slot >= kMaxSlots) ok = false;
                    for (int k = 0; k < 12; k++) if (!std::isfinite(bp.e[i].m[k]) || std::fabs(bp.e[i].m[k]) > 5000.f) ok = false;
                    if (!std::isfinite(bp.e[i].hp) || !std::isfinite(bp.e[i].hp_max) || bp.e[i].hp_max > 5000.f) ok = false;
                }
                if (ok) {   // only a newer packet (jitter reorders them); an older one is taken after 1 s of silence or a far lower number (new host / new game)
                    std::lock_guard lk(g_lock);
                    if (!g_bot_rx_ms || Ms() - g_bot_rx_ms > 1000 || int32_t(bp.seq - g_bot_rx.seq) > 0 || int32_t(g_bot_rx.seq - bp.seq) > 1000) { g_bot_rx = bp; g_bot_rx_ms = Ms(); }
                }
            }
            continue;
        }
        if (n == int(sizeof(PokerPacket)) && reinterpret_cast<PokerPacket*>(pb)->magic == kPokerMagic) {
            PokerPacket kp; std::memcpy(&kp, pb, sizeof(kp));
            if (g_local != g_host_slot && kp.src == g_host_slot && SrcOk(g_host_slot, from) && kp.ncomm <= 5 && std::isfinite(kp.pot) && std::fabs(kp.pot) < 1e8f) {
                std::lock_guard lk(g_pk_lock);
                if (!g_pok_new || int32_t(kp.seq - g_pok_rx.seq) > 0) { g_pok_rx = kp; g_pok_new = true; }
            }
            continue;
        }
        if (n == int(sizeof(PickPacket)) && reinterpret_cast<PickPacket*>(pb)->magic == kPickMagic) {
            PickPacket pp;
            std::memcpy(&pp, pb, sizeof(pp));
            bool fin = true;
            for (int i = 0; i < 3; i++) if (!std::isfinite(pp.pos[i]) || std::fabs(pp.pos[i]) > 1e5f || !std::isfinite(pp.vel[i]) || std::fabs(pp.vel[i]) > 1e3f || !std::isfinite(pp.wpos[i]) || std::fabs(pp.wpos[i]) > 1e5f) fin = false;
            for (int i = 0; i < 9; i++) if (!std::isfinite(pp.rot[i]) || std::fabs(pp.rot[i]) > 10.f) fin = false;
            if (!std::isfinite(pp.e0) || !std::isfinite(pp.e1) || !std::isfinite(pp.a3) || !std::isfinite(pp.a4)) fin = false;
            if (fin && pp.type < 64) {
                bool mine = g_local == g_host_slot ? (pp.cmd == 2 && pp.src < kMaxSlots && pp.src != g_local && SrcOk(pp.src, from))
                                                   : ((pp.cmd == 1 || pp.cmd == 3 || pp.cmd == 4) && pp.src == g_host_slot && SrcOk(g_host_slot, from));
                if (mine) { std::lock_guard lk(g_pk_lock); if (g_pkq.size() < 128) g_pkq.push_back(pp); }
            }
            continue;
        }
        if (n == int(sizeof(HitPacket)) && reinterpret_cast<HitPacket*>(pb)->magic == kHitMagic) {
            HitPacket hp; std::memcpy(&hp, pb, sizeof(hp));
            if (hp.src >= kMaxSlots || hp.victim >= kMaxSlots || hp.src == g_local || !std::isfinite(hp.dmg) || hp.dmg <= 0.f) continue;
            // G10 (sync-gaps): a hit of more than 2000 only from a shooter the admin gave one-hit kills (the to_bot rule below); until now every one-hit kill
            // sent as a hit packet (a person in seats 5-8, and since G2 any person) was thrown away by its victim. dev bighit=0 = the old way (control).
            bool big_ok = g_cfg_bighit && (g_adm_flags[hp.src] & (1u << 6)) && hp.dmg <= 100000.f;
            bool to_me = hp.victim == g_local && (hp.dmg < 2000.f || big_ok) && (BotSlot(hp.src) ? (g_local != g_host_slot && SrcOk(g_host_slot, from)) : SrcOk(hp.src, from));   // a bot's hit is the host's to report
            if (to_me && !BotSlot(hp.src) && TeamsOn() && g_rule_ff == 0 && TeamOf(hp.src) == TeamOf(g_local)) to_me = false;   // G2: friendly fire OFF is the room's rule whatever the shooter's game says
            // a joined player's hit on a bot, asked of the host. Checked as far as the host can: a real seat, not frozen by the admin, and more than 2000 in one hit
            // only from a player the admin gave one-hit kills (the request carries the shooter's own number: a modified client could ask for anything else).
            bool to_bot = g_cfg_bothit && g_local == g_host_slot && BotSlot(hp.victim) && !PupSlot(hp.victim) && !BotSlot(hp.src) && !(g_adm_flags[hp.src] & (1u << 9))
                          && (hp.dmg <= 2000.f || ((g_adm_flags[hp.src] & (1u << 6)) && hp.dmg <= 100000.f)) && SrcOk(hp.src, from)
                          && !(TeamsOn() && g_rule_ff == 0 && TeamOf(hp.src) == TeamOf(hp.victim));   // v37: friendly fire OFF is the host's rule, whatever the asking game says
            if (!to_me && !to_bot) {
                if (hp.victim == g_local && hp.dmg >= 2000.f) { static uint32_t lg = 0; if (Ms() - lg > 1000) { lg = Ms(); LOGR("pup: a hit of %.0f from slot %d is thrown away (over 2000 and that shooter has no one-hit kills here)", double(hp.dmg), int(hp.src)); } }
                continue;
            }
            if (HitSeen(hp.src, hp.id)) continue;   // every hit is sent twice
            if (to_me) {
                float cur = g_hit_in.load(); while (!g_hit_in.compare_exchange_weak(cur, cur + hp.dmg)) {}
                g_hit_src = hp.src;
            } else {
                g_bot_hit_src[hp.victim] = hp.src;   // before the damage: the game thread takes the sum with this shooter
                float cur = g_bot_hit_in[hp.victim].load(); while (!g_bot_hit_in[hp.victim].compare_exchange_weak(cur, std::min(cur + hp.dmg, 200000.f))) {}
            }
            continue;
        }
        if (n == int(sizeof(ArmsPacket)) && reinterpret_cast<ArmsPacket*>(pb)->magic == kArmsMagic) {   // G6: what a person owns
            ArmsPacket ap; std::memcpy(&ap, pb, sizeof(ap));
            if (ap.slot < kMaxSlots && ap.slot != g_local && SrcOk(ap.slot, from)) { g_arm_lo[ap.slot] = ap.lo; g_arm_hi[ap.slot] = ap.hi; g_arm_ms[ap.slot] = Ms() | 1u; }
            continue;
        }
        if (n == int(sizeof(PosePacket)) && reinterpret_cast<PosePacket*>(pb)->magic == kPoseMagic) {   // v60 point 12: a person's crouch / roll
            PosePacket pp; std::memcpy(&pp, pb, sizeof(pp));
            if (pp.slot < kMaxSlots && int(pp.slot) != g_local && SrcOk(pp.slot, from)) {
                g_pose_word[pp.slot] = uint32_t(pp.flags) | uint32_t(pp.roll_seq) << 8 | uint32_t(pp.roll_kind) << 16; g_pose_ms[pp.slot] = Ms() | 1u; ++g_pose_rx;
            }
            continue;
        }
        if (n == int(sizeof(KillPacket)) && reinterpret_cast<KillPacket*>(pb)->magic == kKillMagic) {
            KillPacket kp;
            std::memcpy(&kp, pb, sizeof(kp));
            if (g_local != g_host_slot && kp.src == g_host_slot && kp.victim < kMaxSlots && SrcOk(g_host_slot, from)) {   // the host decides kills
                std::lock_guard lk(g_killq_lock);
                if (g_killq.size() < 32) g_killq.push_back({kp.victim, kp.killer == 255 || kp.killer >= kMaxSlots ? -1 : int(kp.killer), kp.id});
            }
            continue;
        }
        if (n == int(sizeof(MenuPacket)) && reinterpret_cast<MenuPacket*>(pb)->magic == kMenuMagic) {
            MenuPacket mp;
            std::memcpy(&mp, pb, sizeof(mp));
            if (IdOk(mp.slot) && mp.slot != g_local && SrcOk(mp.slot, from)) {   // (the house's screen too: "match in progress")
                g_peer_screen[mp.slot] = mp.screen;
                g_peer_char[mp.slot] = int8_t(mp.pad_[0] >= 1 && mp.pad_[0] <= NumChars() ? mp.pad_[0] - 1 : -1);
                g_peer_state[mp.slot] = mp.state;
                g_peer_menu_ms[mp.slot] = Ms();
            }
            continue;
        }
        if (n == int(sizeof(BusyPacket)) && reinterpret_cast<BusyPacket*>(pb)->magic == kBusyMagic) {
            BusyPacket bp;
            std::memcpy(&bp, pb, sizeof(bp));
            if (IdOk(bp.slot) && bp.slot != g_local && SrcOk(bp.slot, from) && bp.stuck_ms < 200000u) {
                uint32_t t = Ms();
                if (!BusyNow(bp.slot, t)) LOGR("net: slot %d says its game is busy (%u ms without a step, a map load): it is not called gone while it says so", int(bp.slot), unsigned(bp.stuck_ms));
                g_busy_rx[bp.slot].fetch_add(1);
                g_busy_msv[bp.slot] = t | 1u;
            }
            continue;
        }
        if (n == int(sizeof(HelloPacket)) && reinterpret_cast<HelloPacket*>(pb)->magic == kHelloMagic) {
            HelloPacket hp;
            std::memcpy(&hp, pb, sizeof(hp));
            SeatClaim(hp.slot, hp.sid);
            if (!IdOk(hp.slot) || hp.slot == g_local || !SrcOk(hp.slot, from)) continue;   // (the house's name + build too: its chat lines carry its name)
            SessionSeen(hp.slot, hp.sid);
            hp.name[kChatName - 1] = 0;
            std::string nm = ChatClean(hp.name, kChatName - 1);
            { std::lock_guard rl(g_roster_lock); std::memset(g_names[hp.slot], 0, kChatName); std::memcpy(g_names[hp.slot], nm.c_str(), nm.size()); }
            g_peer_ver[hp.slot] = hp.version;
            g_peer_data[hp.slot] = hp.data;
            g_hello_ms[hp.slot] = Ms();
            continue;
        }
        if (n == int(sizeof(StatePacket)) && reinterpret_cast<StatePacket*>(pb)->magic == kStateMagic) {
            StatePacket st;
            std::memcpy(&st, pb, sizeof(st));
            SeatClaim(st.slot, st.sid);
            if (st.slot >= kMaxSlots || st.slot == g_local || !SrcOk(st.slot, from)) continue;
            {   // sane numbers only: no NaN, nothing absurd, health inside 0..max (or -1/-1 = unknown)
                bool ok = true;
                for (int i = 0; i < 12; i++) if (!std::isfinite(st.m[i]) || std::fabs(st.m[i]) > 1e5f) ok = false;
                for (int i = 0; i < 9; i++) if (!std::isfinite(st.heading[i]) || std::fabs(st.heading[i]) > 1e3f) ok = false;
                if (!std::isfinite(st.body_heading) || !std::isfinite(st.look_heading) || !std::isfinite(st.look_yaw) || !std::isfinite(st.look_pitch)) ok = false;
                bool unk = st.hp == -1.f && st.hp_max == -1.f;
                if (!unk && !(std::isfinite(st.hp) && std::isfinite(st.hp_max) && st.hp_max >= 0.f && st.hp_max <= 5000.f && st.hp >= 0.f && st.hp <= st.hp_max + 0.01f)) ok = false;
                if (!ok) { g_bad++; continue; }
            }
            SessionSeen(st.slot, st.sid);
            {
                std::lock_guard lock(g_lock);
                StatePacket& cur = g_remote_states[st.slot];
                if (st.seq > cur.seq || st.seq + 1000 < cur.seq) cur = st;
            }
            g_state_msv[st.slot] = Ms();
            if (st.slot >= 4) { g_seen[st.slot] = true; g_last_rx_msv[st.slot] = Ms(); }   // a human in slots 4..7 has no pad stream: its state packets are its presence
            g_state_ms = Ms();
            g_state_rx++;
            continue;
        }
        Packet pk;
        if (n != int(sizeof(pk))) { g_bad++; continue; }
        std::memcpy(&pk, pb, sizeof(pk));
        if (pk.magic == kMagic && pk.version == kVersion) SeatClaim(pk.slot, pk.sid);
        if (pk.magic != kMagic || pk.version != kVersion || !IdOk(pk.slot) || pk.slot == g_local) {   // (the house's pad packets carry no play: they are its presence)
            g_bad++;
            continue;
        }
        if (!SrcOk(pk.slot, from)) continue;
        SessionSeen(pk.slot, pk.sid);
        if (pk.count > kRedundant) pk.count = kRedundant;
        uint32_t now = Ms();
        {
            std::lock_guard lock(g_lock);
            int count = pk.count;
            for (int i = 0; i < count; i++) {
                uint32_t seq = pk.seq - uint32_t(count - 1 - i);
                if (g_next_seqs[pk.slot] && int32_t(seq - g_next_seqs[pk.slot]) < 0) continue;  // already queued
                if (pk.slot < 4 && !OwnRec0()) g_queues[pk.slot].push_back(pk.samples[i]);   // slots >= 4 and everyone seen from a slot >= 4 are puppets: no pad replay
                g_next_seqs[pk.slot] = seq + 1;
            }
            if (pk.cam) g_cam_word_ms[pk.slot] = Ms() | 1u;
            if (pk.cam) g_cam_ring[pk.slot][pk.seq & 63] = CamAt{pk.seq, pk.cam};
            g_queue_len = uint32_t(g_queues[pk.slot].size());
            if (!(g_test_unseen && pk.slot == g_host_slot)) g_seen[pk.slot] = true;   // (dev testunseen: the host is never marked heard on this PC)
        }
        g_remote_buttons = pk.samples[pk.count ? pk.count - 1 : 0].buttons;   // count clamped above
        if (pk.slot == g_remote) g_echo = pk.send_ms;
        if (pk.echo_ms && now - pk.echo_ms < 5000 && pk.slot == g_remote) g_rtt = now - pk.echo_ms;
        g_last_rx_ms = now;
        g_last_rx_msv[pk.slot] = now;
        uint32_t rx = ++g_rx;
        if (rx == 1) LOGR("net: first packet from the peer (slot %d)", int(pk.slot));
    }
}

void TxBusy(uint32_t stuck_ms) {   // guard thread (Tx is used from several threads already)
    if (!g_cfg_busyword) return;
    BusyPacket bp{};
    bp.magic = kBusyMagic; bp.slot = uint8_t(g_local); bp.sid = g_my_sid; bp.stuck_ms = stuck_ms;
    g_busy_tx_rc = Tx(&bp, sizeof(bp)); g_busy_tx.fetch_add(1);
}

void Send(const input::Pad& p) {
    Sample now{};
    now.buttons = p.buttons;
    std::memcpy(now.analog, p.analog, 8);
    now.lx = p.lx;
    now.ly = p.ly;
    now.rx = p.rx;
    now.ry = p.ry;
    std::memcpy(now.p, g_look_pos, sizeof(now.p));   // G8: where I stood after my last frame (the look hook runs once a frame, the poll once a frame)
    std::memmove(g_history, g_history + 1, sizeof(Sample) * (kRedundant - 1));
    g_history[kRedundant - 1] = now;
    g_local_seq++;
    Packet pk{};
    pk.magic = kMagic;
    pk.version = kVersion;
    pk.seq = g_local_seq;
    pk.send_ms = Ms();
    pk.echo_ms = g_echo;
    pk.slot = uint8_t(g_local);
    pk.sid = g_my_sid;
    pk.cam = g_cfg_mouselook ? g_cam_own.load() : uint16_t(0);
    pk.count = uint8_t(g_local_seq < uint32_t(kRedundant) ? g_local_seq : kRedundant);
    std::memcpy(pk.samples, g_history + (kRedundant - pk.count), sizeof(Sample) * pk.count);
    Tx(&pk, sizeof(pk));
    uint32_t tx = ++g_tx;
    if (tx % 2000 == 0)
        LOGR("net: tx %u rx %u rtt %u ms bad %u queue %u dropped %u", tx, g_rx.load(), g_rtt.load(), g_bad.load(),
             g_queue_len.load(), g_dropped.load());
}

// a test pattern for an unattended instance: run, turn, aim and shoot on an 8 s cycle
std::atomic<bool> g_bp_dead{false};   // DeathWatch: the local player is down
void BotPad(input::Pad& p) {
    p.connected = true;
    if (g_bp_dead && !g_stand) {   // down: the game waits for a button before the next life, like it does for a person. A far, off-aim target gave no button = this test player stayed down for the rest of a run (DS6, 12/05)
        p.lx = p.ly = p.rx = p.ry = 0;
        p.buttons = 0;
        std::memset(p.analog, 0, 8);
        p.analog[6] = 255;
        if ((Ms() / 150) % 2) p.analog[7] = 255;
        return;
    }
    if (g_stand) {
        p.lx = p.ly = p.rx = p.ry = 0;
        p.buttons = 0;
        std::memset(p.analog, 0, 8);
        p.analog[6] = 255;
        if ((Ms() / 200) % 2) p.analog[7] = 255;
        return;
    }
    if (g_duel && g_duel_valid) {
        p.lx = p.ly = p.rx = p.ry = 0;
        p.buttons = 0;
        std::memset(p.analog, 0, 8);
        float e = g_duel_err * float(g_duel);
        if (g_duel_dist < 7.0f) {
            // close: stand and aim; turn until the body heading (which follows the camera while aiming) points at the target
            float want = std::atan2(g_duel_dx, g_duel_dz);
            // facing = the heading matrix (controller +0x8EC, 3x3 by rows); signed angle from its row-2 xz to the target
            float fxx = g_duel_conv == 2 ? g_duel_fx : g_duel_fx, fzz = g_duel_fz;
            float eh = std::atan2(fxx * g_duel_dz - fzz * g_duel_dx, fxx * g_duel_dx + fzz * g_duel_dz);
            while (eh > 3.14159f) eh -= 6.28318f;
            while (eh < -3.14159f) eh += 6.28318f;
            if (std::fabs(eh) > 2.5f) eh = 2.8f;   // behind the target: pick one turn direction, do not dither at +-pi
            static float s = 1.f, last_abs = 9.f; static uint32_t t_chk = 0;
            if (Ms() - t_chk > 400) {
                if (std::fabs(eh) > last_abs + 0.15f) s = -s;
                last_abs = std::fabs(eh); t_chk = Ms();
                LOGR("net duel aim: want %.2f body %.2f err %.2f dir %.0f", want, g_duel_bh, eh, s);
            }
            p.analog[6] = 255;
            g_duel_face = true;
            if (false && std::fabs(eh) > 0.08f) p.rx = int16_t(std::fmax(-20000.f, std::fmin(20000.f, eh * s * 12000.f)));
            if ((std::fabs(eh) < 0.25f || g_duel_bot) && (Ms() / 150) % 2) p.analog[7] = 255;   // duelbot: the aim button's lock-on picks the bot, the body heading does not follow it
            return;
        }
        if (std::fabs(e) > 0.04f) p.rx = int16_t(std::fmax(-22000.f, std::fmin(22000.f, e * 14000.f)));
        if (g_duel_dist > 3.0f) p.ly = g_duel_dist > 9.0f ? 24000 : 16000;
        if (std::fabs(g_duel_err) < 0.25f && g_duel_dist < 16.f) {
            p.analog[6] = 255;
            if ((Ms() / 150) % 2) p.analog[7] = 255;
        }
        return;
    }
    uint32_t t = Ms() % 8000;
    p.lx = p.ly = p.rx = p.ry = 0;
    p.buttons = 0;
    std::memset(p.analog, 0, 8);
    if (t < 3000) {
        p.ly = 32767;
        p.rx = 9000;
    } else if (t < 4000) {
        p.analog[6] = 255;
        if ((t / 150) % 2) p.analog[7] = 255;
    } else if (t < 7000) {
        p.lx = 32767;
        p.ly = 12000;
    } else {
        p.analog[6] = 255;
        if ((t / 150) % 2) p.analog[7] = 255;
    }
}

// ---- relay lobby (RDRL, see docs/PROTOCOL.md): HELLO -> CREATE/JOIN a named room -> the room id replaces the legacy name hash ----
bool g_lobby = true;               // online.txt lobby=0: legacy named-room hash only
std::string g_room_name, g_room_password;   // g_room_password: MY room's (host page, saved in the ini)
std::atomic<int> g_pw_ask{0};      // A8: 1 = the room wants a password (lobby thread), 2 = the text field is up (MenuFrame), 0 = answered / nothing asked
SafeStr g_join_password;           // A8: the password of the room I join: never saved, gone at the leave (it overwrote my own room's password in the ini)
bool g_room_public = true;
SafeStr g_lobby_state{"off"}, g_lobby_code; std::string g_lobby_token;  // state/code are shown by the overlay (hints only, no lock)
bool g_reported = false;
void LobbySend(uint8_t type, uint16_t seq, const std::string& body) {
    std::string pk = "RDRL";
    pk += char(1); pk += char(type); pk += char(seq & 255); pk += char(seq >> 8);
    pk += body;
    sendto(g_sock, pk.data(), int(pk.size()), 0, reinterpret_cast<const sockaddr*>(&g_peer), sizeof(g_peer));
}
// a host whose room is on a relay SERVER (not this PC's own relay) tells it the room's rules the way the in-process call did (LocalRelaySetRules):
// the relay keeps them for the next joiner and sends type 17 to every member. No answer is waited for: the caller repeats it (net.cpp, every 600 ms
// in the 10 s before a server's next match), so one lost packet costs nothing.
void LobbyPushRules(const std::string& rules, const std::string& meta) {
    if (g_lobby_token.empty() || g_sock == INVALID_SOCKET) return;
    LobbySend(17, 0, "{\"token\":\"" + g_lobby_token + "\",\"rules\":" + rules + (meta.empty() ? "" : ",\"meta\":" + meta) + "}");
}
// one request: retry 3x for a reply with the same seq (other pushes are handled as they come)
thread_local int t_lobby_gen = -1;   // A14: the session this lobby thread works for (every LobbyRequest is made in a LobbyThread)
inline bool LobbyOver() { return t_lobby_gen != g_gen.load(); }   // that session is over: send nothing more on the shared socket, write no global
bool LobbyRequest(uint8_t type, const std::string& body, LobbyMsg& reply) {
    static uint16_t seq = 100;
    uint16_t my = ++seq;
    for (int tries = 0; tries < 3; tries++) {
        if (LobbyOver()) return false;
        LobbySend(type, my, body);
        uint32_t until = Ms() + 700;
        while (int32_t(Ms() - until) < 0) {
            if (LobbyOver()) return false;
            {
                std::lock_guard lk(g_lobby_lock);
                for (auto it = g_lobby_in.begin(); it != g_lobby_in.end(); ++it)
                    if (it->seq == my) { reply = *it; g_lobby_in.erase(it); return true; }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    }
    return false;
}
// the room's rules (from the host, JOINED.rules / RULESMSG): score_limit, time_limit (seconds), health (% of the default 150), damage (x)
// Host config vs room rules: while this PC sits in somebody else's room the g_rule_* globals hold the HOST's rules. Its own presets wait here and are what IniSave writes; LeaveSession puts them back.
struct OwnRules { bool saved = false; int kills, time, teams, lives, ff, pu; float hp, dmg; std::string mode; } g_own;
void SaveOwnRules() { if (g_own.saved || g_host) return; g_own = OwnRules{true, g_rule_kills, g_rule_time, g_rule_teams, g_rule_lives, g_rule_ff, g_rule_powerups, g_rule_hp, g_rule_dmg, g_mode_name}; }
void RestoreOwnRules() { if (!g_own.saved) return; g_own.saved = false; g_rule_kills = g_own.kills; g_rule_time = g_own.time; g_rule_teams = g_own.teams; g_rule_lives = g_own.lives; g_rule_ff = g_own.ff; g_rule_powerups = g_own.pu; g_rule_hp = g_own.hp; g_rule_dmg = g_own.dmg; g_mode_name = g_own.mode; LOGR("rules: left the room, my own host presets are back (kills_to_win=%d hp=%.0f)", g_rule_kills, double(g_rule_hp)); }
void ApplyServerRules(const std::string& body) {
    size_t p = body.find("\"rules\"");
    std::string r = p == std::string::npos ? body : body.substr(p);
    double v;
    SaveOwnRules();   // a joiner keeps its own host presets aside: the room's rules never reach its ini
    // every rule is assigned on every message: a rule the host did not send is the default, never this PC's own ini value (host owns shared state)
    g_srv_seat = JNum(r, "server", v) && v > 0;
    g_srv_house = JNum(r, "house", v) && v > 0;
    if (!g_host) { int hs = g_srv_house ? kHouse : (g_host_slot == kHouse ? 0 : g_host_slot); if (hs != g_host_slot) LOGR("session: the room's host is %s (id %d)", hs == kHouse ? "a dedicated server: no seat, no body, no row" : "a player", hs); g_host_slot = hs; }   // 
    g_rule_kills = JNum(r, "score_limit", v) ? std::max(0, int(v)) : 0;
    g_rule_time = JNum(r, "time_limit", v) && v > 0 ? int((v + 59) / 60) : 0;
    g_rule_hp = JNum(r, "health", v) && v > 0 && int(v + 0.5) != 100 ? float(150.0 * v / 100.0) : 0.f;
    g_rule_dmg = JNum(r, "damage", v) && v > 0 ? float(v) : 1.f;
    { std::string ms; size_t q = r.find("\"mode\""); if (q != std::string::npos && JStr(r.substr(q), "mode", ms) && !ms.empty()) g_mode_name = ms.substr(0, 32); }
    g_rule_teams = (JNum(r, "teams", v) && int(v) == 2) ? 2 : 0;
    g_rule_lives = JNum(r, "lives", v) ? std::max(0, std::min(9, int(v))) : 0;
    if (JNum(r, "ff", v)) g_rule_ff = int(v) ? 1 : 0; else g_rule_ff = -1;
    { int np = JNum(r, "powerups", v) ? std::max(0, std::min(2, int(v))) : 1; if (g_pu_match >= 0 && np != g_pu_match && g_enabled) LOGR("rules: change held for the next match (Power ups %d -> %d)", g_pu_match, np); g_rule_powerups = np; }
    { std::string pk; size_t q = r.find("\"packs\""); if (q != std::string::npos) JStr(r.substr(q), "packs", pk); ApplyRoomPacks(pk); }
    LOGR("lobby: mode '%s' teams=%d lives=%d ff=%d", g_mode_name.c_str(), g_rule_teams, g_rule_lives, g_rule_ff);
    LOGR("lobby: rules applied: kills_to_win=%d time_limit=%d min hp=%.0f dmg=%.2f", g_rule_kills, g_rule_time, double(g_rule_hp), double(g_rule_dmg));
}
void PowersReadout();   // net.cpp (autotest verb 'powers')
std::string MapNameForMeta();   // online_menu.inc: the picked Showdown map
std::string JEsc(const std::string& s);
std::string MyRulesJson() {
    std::string o;
    auto add = [&](const std::string& kv) { o += (o.empty() ? "" : ",") + kv; };
    add("\"score_limit\":" + std::to_string(std::max(0, g_rule_kills)));
    add("\"time_limit\":" + std::to_string(std::max(0, g_rule_time) * 60));
    add("\"health\":" + std::to_string(g_rule_hp > 0 ? int(g_rule_hp / 150.f * 100.f + 0.5f) : 100));
    if (g_cfg_bots > 0) add("\"bots\":" + std::to_string(g_cfg_bots));
    { char b[32]; std::snprintf(b, sizeof(b), "%.2f", double(g_rule_dmg)); add(std::string("\"damage\":") + b); }
    add("\"mode\":\"" + JEsc(g_mode_name) + "\"");
    if (g_rule_teams == 2) add("\"teams\":2");
    { std::string pk = PacksRuleJson(); if (!pk.empty()) add("\"packs\":\"" + JEsc(pk) + "\""); }
    if (g_rule_lives > 0) add("\"lives\":" + std::to_string(g_rule_lives));
    if (g_rule_ff >= 0) add(std::string("\"ff\":") + (g_rule_ff ? "1" : "0") + ",\"friendly_fire\":" + (g_rule_ff ? "true" : "false"));
    add("\"powerups\":" + std::to_string(g_rule_powerups));
    if (g_dedicated) add("\"server\":1");
    if (HouseHere()) add("\"house\":1");   // the host sends as kHouse and owns no seat
    return "{" + o + "}";
}
std::string LoadKey() {   // rdr-online.key: 32 random hex chars, made on first use; never logged, never in the ini
    auto path = app::ExeDir() / "rdr-online.key";
    { std::ifstream f(path); std::string k; if (f && std::getline(f, k)) { k = Trim(k); if (k.size() >= 32) return k; } }
    std::random_device rd; std::string k; const char* hx = "0123456789abcdef";
    for (int i = 0; i < 32; i++) k += hx[rd() & 15];
    std::ofstream o(path, std::ios::trunc); o << k << "\n";
    return k;
}
void ParseCard(const std::string& body, CharCard& c) {
    double v;
    c.valid = true;
    if (JNum(body, "pid", v)) c.pid = int(v);
    if (JNum(body, "level", v)) c.level = int(v);
    if (JNum(body, "xp", v)) c.xp = v;
    if (JNum(body, "next", v)) c.next = v;
    if (JNum(body, "money", v)) c.money = v;
    if (JNum(body, "kills", v)) c.kills = int(v);
    if (JNum(body, "deaths", v)) c.deaths = int(v);
    std::string nm; if (JStr(body, "name", nm)) c.name = nm;
}
// the objects of a JSON array, by brace depth ("items":[{...},{...}])
std::vector<std::string> SplitObjects(const std::string& j, const char* key) {
    std::vector<std::string> out;
    size_t p = j.find(std::string("\"") + key + "\"");
    if (p == std::string::npos) return out;
    p = j.find('[', p);
    if (p == std::string::npos) return out;
    int depth = 0; size_t st = 0; bool instr = false;
    for (size_t i = p + 1; i < j.size(); i++) {
        char c = j[i];
        if (instr) { if (c == '\\') i++; else if (c == '"') instr = false; continue; }
        if (c == '"') { instr = true; continue; }
        if (c == '{') { if (depth++ == 0) st = i; }
        else if (c == '}') { if (--depth == 0) out.push_back(j.substr(st, i - st + 1)); }
        else if (c == ']' && depth == 0) break;
    }
    return out;
}
// The framework build has no Shop/Quests (RPG layer). Flip to true to bring them back.
constexpr bool kRpgMenus = false;
extern int g_sess;   // online_menu.inc (included below)
void LobbyThread(int gen) {
    t_lobby_gen = gen;
    std::string nm = ChatClean(g_name.empty() ? ("P" + std::to_string(g_local + 1)).c_str() : g_name.c_str(), kChatName - 1);
    bool reconnecting = false;
    for (;;) {  // (re)connect loop
        if (gen != g_gen) return;
        if (reconnecting && !g_host && !g_room_name.empty()) { g_join_id = 0; g_join_code.clear(); }   // room id / code changed with the restart: find the room by name
        g_lobby_state = "contacting relay";
        LobbyMsg m;
        bool welcome = LobbyRequest(1, "{\"client\":\"rdr-online/" RDRO_VERSION "\",\"player\":\"" + JEsc(nm) + "\"}", m) && m.type == 2;
        if (LobbyOver()) return;
        if (!welcome) {
            if (g_host && g_conn == 1) {   // a room hosted on a relay SERVER exists only there. No answer = no room yet: ask again (a server PC started before
                // the relay, a relay restart). Never the "legacy room" below: the host would play alone, unseen, until somebody restarted it.
                static uint32_t said = 0; if (!said || Ms() - said > 60000) { said = Ms() | 1u; LOGR("lobby: the relay server does not answer: no room is open (asking again every 3 s; nothing is opened on this PC instead)"); }
                g_lobby_state = "relay server not answering"; std::this_thread::sleep_for(std::chrono::seconds(3)); reconnecting = true; continue;
            }
            if (!g_host) {   // O9: one lost answer must not end the join for good (and "ready" without a room sent this PC's packets to nobody). The old named room is lobby=0, which never gets here.
                static uint32_t said = 0; if (!said || Ms() - said > 60000) { said = Ms() | 1u; LOGR("lobby: the room does not answer, asking again every 3 s"); }
                g_lobby_state = "the room does not answer, trying again..."; std::this_thread::sleep_for(std::chrono::seconds(3)); continue;   // (g_room_ready stays as it is: 0 in a first join; a match whose relay is only silent goes on)
            }
            g_lobby_state = "legacy room (relay has no lobby)"; g_room_ready = 1;
            LOGR("lobby: no WELCOME from the relay, keeping the legacy room id");
            return;
        }
        if (!JStr(m.body, "token", g_lobby_token)) {   // O9: a welcome without a token is no answer either
            LOGR("lobby: the relay's WELCOME has no token, asking again in 3 s");
            g_lobby_state = "the room does not answer, trying again..."; std::this_thread::sleep_for(std::chrono::seconds(3)); continue;
        }
        if (kRpgMenus) {   // A5: no characters in this build: no key file, no key sent to a relay, no wait for the answer   // character login (before JOIN so the roster carries our pid and a re-join gets the old slot back)
            LobbyMsg am;
            std::string key = LoadKey();
            if (LobbyRequest(20, "{\"token\":\"" + g_lobby_token + "\",\"key\":\"" + key + "\",\"name\":\"" + JEsc(nm) + "\"}", am) && am.type == 20 && am.body.find("\"ok\":false") == std::string::npos) {
                std::lock_guard cl(g_char_lock);
                ParseCard(am.body, g_my_char);
                LOGR("rpg: logged in as '%s' level %d xp %.0f money %.0f%s", nm.c_str(), g_my_char.level, g_my_char.xp, g_my_char.money, am.body.find("\"new\":true") != std::string::npos ? " (new character)" : "");
            } else {
                std::string code; if (am.type == 127) JStr(am.body, "code", code);
                LOGR("rpg: no character (%s)", code.empty() ? "relay has no characters" : code.c_str());
            }
        }
        bool joined = false;
        bool tried_create = false;
        int dup_n = 1; const std::string base_room = g_room_name;
        while (!joined) {
            if (gen != g_gen) return;
            std::string room = JEsc(g_room_name), who = JEsc(nm);
            const std::string rpw = g_host ? g_room_password : g_join_password.get();   // (read again at every try: the player may have typed another one)
            const std::string pw = rpw.empty() ? "" : ",\"password\":\"" + JEsc(rpw) + "\"";
            std::string body;
            uint8_t t;
            if (g_host && !tried_create) {
                body = "{\"token\":\"" + g_lobby_token + "\",\"room\":\"" + room + "\",\"player\":\"" + who + "\",\"slots\":" + std::to_string(kMaxSlots) + (HouseHere() ? ",\"house\":1" : "") + (g_relay_key.empty() ? "" : ",\"hostkey\":\"" + JEsc(g_relay_key) + "\"") + ",\"max\":" + std::to_string(g_cfg_maxp) + ",\"public\":" + (g_room_public ? "true" : "false") + pw +
                       ",\"meta\":{\"mode\":\"" + JEsc(g_mode_name) + "\",\"v\":" + std::to_string(kVersion) + ",\"map\":\"" + JEsc(MapNameForMeta()) + "\"},\"rules\":" + MyRulesJson() + "}";
                t = 5;
            } else {
                std::string target = !g_join_code.empty() ? "\"code\":\"" + JEsc(g_join_code) + "\"" : g_join_id ? "\"id\":" + std::to_string(g_join_id) : "\"room\":\"" + room + "\"";
                body = "{\"token\":\"" + g_lobby_token + "\"," + target + ",\"player\":\"" + who + "\",\"slots\":" + std::to_string(kMaxSlots) + pw;
                if (!g_host && g_join_slot >= 0) body += ",\"seat\":" + std::to_string(g_sess == 2 ? g_local : g_join_slot.load());   // A10: a JOIN after a reconnect asks for the seat it had (a relay that does not know the word gives the lowest free one)
                body += "}";
                t = 6;
            }
            g_lobby_state = g_host ? "creating room" : "joining room (waiting for the host)";
            bool answered = LobbyRequest(t, body, m);
            if (LobbyOver()) return;   // A14: the old session's answer must not put its room, code or seat into the new one
            if (!answered) { g_lobby_state = "relay not answering"; std::this_thread::sleep_for(std::chrono::seconds(2)); if (!g_host || g_conn == 1) break; continue; }   // back to HELLO: a relay that dropped or forgot this PC answers nothing else (a host on his own PC's relay stays here: an unanswered HELLO would end in the legacy room)
            if (m.type == 7) {
                double id = 0;
                if (JNum(m.body, "id", id)) g_room = uint32_t(uint64_t(id));
                { std::string cd; if (JStr(m.body, "code", cd)) g_lobby_code = cd; }
                std::string jhead = m.body.substr(0, m.body.find("\"players\"") == std::string::npos ? m.body.size() : m.body.find("\"players\""));  // the room's own "host" flag, not the players list's
                bool server_host = jhead.find("\"host\":true") != std::string::npos || jhead.find("\"host\": true") != std::string::npos;
                if (!g_host || !server_host) ApplyServerRules(m.body);  // joiners (and a host who found the room already there) take the room's rules
                {
                    size_t pp = m.body.find("\"players\"");
                    int cnt = 0;
                    if (pp != std::string::npos) for (size_t q = pp; (q = m.body.find("\"name\"", q)) != std::string::npos; q += 6) cnt++;
                    std::string head = m.body; size_t p0 = head.find("\"players\"");
                    if (p0 != std::string::npos) { size_t p1 = head.find(']', p0); head.erase(p0, p1 == std::string::npos ? std::string::npos : p1 - p0 + 1); }
                    double sl = -1;
                    if (JNum(head, "slot", sl) && sl >= 0 && sl < kMaxSlots) g_join_slot = int(sl);   // the slot the relay gave us
                    else g_join_slot = (!g_host && !server_host) ? std::max(1, std::min(3, cnt - 1)) : 0;   // old relay: count
                    LOGR("lobby: relay slot %d (players listed %d)", g_join_slot.load(), cnt);
                    std::string rn; if (JStr(m.body, "room", rn)) g_room_name = rn;
                }
                g_lobby_state = "in room";
                g_room_ready = 1;
                LOGR("lobby: joined room '%s' id %08X code %s%s", g_room_name.c_str(), g_room.load(), g_lobby_code.c_str(), server_host ? " (host)" : "");
                joined = true;
            } else if (m.type == 127) {
                std::string code; JStr(m.body, "code", code);
                LOGR("lobby: error %s: %s", code.c_str(), m.body.c_str());
                if (code == "exists") {
                    if (g_host && dup_n < 9) { dup_n++; g_room_name = base_room + " " + std::to_string(dup_n); LOGR("lobby: name taken, retrying as '%s'", g_room_name.c_str()); continue; }
                    tried_create = true; continue; }
                if (code == "noroom") { g_lobby_state = "waiting for the host to open the room"; std::this_thread::sleep_for(std::chrono::seconds(3)); continue; }
                if (code == "password" && !g_host && g_sess == 1) {   // A8: (in a match nobody can be asked: the 15 s wait below) ask the player (a join by code knew no password and could never get in); the answer comes from MenuFrame
                    LOGR("lobby: the room asks for a password (%s)", rpw.empty() ? "none given yet" : "the one given is wrong");
                    g_lobby_state = "this room needs a password"; g_pw_ask = 1;
                    for (uint32_t pinged = Ms(); gen == g_gen && g_pw_ask.load(); std::this_thread::sleep_for(std::chrono::milliseconds(50)))
                        if (Ms() - pinged > 5000) { pinged = Ms(); LobbySend(9, 0, "{\"t\":" + std::to_string(Ms()) + ",\"rtt\":" + std::to_string(g_rtt.load()) + "}"); }   // the relays drop a peer that is silent for 20 s
                    continue;
                }
                if (code == "password") { g_lobby_state = "WRONG ROOM PASSWORD"; std::this_thread::sleep_for(std::chrono::seconds(15)); continue; }
                if (code == "full") { g_lobby_state = "ROOM FULL"; std::this_thread::sleep_for(std::chrono::seconds(10)); continue; }
                if (code == "token") break;  // start over
                g_lobby_state = "relay says: " + code; std::this_thread::sleep_for(std::chrono::seconds(5));
            }
        }
        if (!joined) continue;
        if (kRpgMenus) {   // A5: the profile line belongs to the characters too
            LobbyMsg pr;
            if (LobbyRequest(14, "{\"token\":\"" + g_lobby_token + "\",\"name\":\"" + JEsc(nm) + "\"}", pr) && pr.type == 14) {
                double lv = 0, xp = 0, mt = 0, wn = 0, kl = 0, dt = 0;
                JNum(pr.body, "level", lv); JNum(pr.body, "xp", xp); JNum(pr.body, "matches", mt); JNum(pr.body, "wins", wn); JNum(pr.body, "kills", kl); JNum(pr.body, "deaths", dt);
                char b[160];
                std::snprintf(b, sizeof(b), "Your record: level %.0f, %.0f xp, %.0f matches, %.0f wins, %.0f kills / %.0f deaths", lv, xp, mt, wn, kl, dt);
                std::lock_guard lk(g_prof_lock);
                g_profile_line = b;
            }
        }
        // steady state: pushes, pings, match report; a silent relay sends us back to the top
        g_lobby_pong_ms = 0;   // O9: the pong from before a reconnect is over 20 s old: it threw every silent-relay reconnect straight into the next one
        uint32_t last_ping = 0, last_pong = Ms(), last_ev = 0, last_roster_req = Ms();
        int last_bots = -1; uint32_t last_try = 0;   // BOTS (47): per connection, so a new room declares its bots again
        bool need_reconnect = false;
        for (;;) {
            std::vector<std::pair<int, int>> fetch;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            if (gen != g_gen) return;
            {
                std::lock_guard lk(g_lobby_lock);
                while (!g_lobby_in.empty()) {
                    LobbyMsg x = g_lobby_in.front(); g_lobby_in.pop_front();
                    if (x.type == 17) ApplyServerRules(x.body);
                    else if (x.type == 23) {   // GRANT: xp / money earned
                        double dxp = 0, dm = 0, lvl = 0, xp = 0;
                        JNum(x.body, "dxp", dxp); JNum(x.body, "dmoney", dm); JNum(x.body, "level", lvl); JNum(x.body, "xp", xp);
                        int old_level;
                        { std::lock_guard cl(g_char_lock); old_level = g_my_char.level; g_my_char.valid = true; g_my_char.xp = xp; if (lvl > 0) g_my_char.level = int(lvl); JNum(x.body, "money", g_my_char.money); }
                        char t[64];
                        if (dxp > 0) { std::snprintf(t, sizeof(t), "+%.0f XP%s", dxp, dm > 0 ? ("   +$" + std::to_string(int(dm))).c_str() : ""); ToastAdd(t, false); }
                        if (lvl > old_level && old_level > 0) { std::snprintf(t, sizeof(t), "LEVEL UP!  Level %d", int(lvl)); ToastAdd(t, true); }
                        if (false /* no quests in framework build */ && x.body.find("\"done\":[") != std::string::npos && x.body.find("\"done\":[]") == std::string::npos) ToastAdd("Quest complete!", false);
                        LOGR("rpg: grant %s", x.body.c_str());
                    }
                    else if (x.type == 19) {   // ROSTER: names + who is host, by relay slot
                        { std::lock_guard cl(g_char_lock); for (auto& c : g_cards) c.valid = false; }
                        for (size_t q = x.body.find("\"slot\""); q != std::string::npos; q = x.body.find("\"slot\"", q + 6)) {
                            size_t e = x.body.find('}', q);
                            std::string one = x.body.substr(q, e == std::string::npos ? std::string::npos : e - q);
                            double sl = -1, pid = 0;
                            if (JNum(one, "slot", sl) && JNum(one, "pid", pid) && sl >= 0 && sl < kMaxSlots && pid > 0 && int(sl) != g_local) fetch.push_back({int(sl), int(pid)});
                        }
                        std::lock_guard rl(g_roster_lock);
                        for (auto& r : g_roster) r.clear();
                        size_t q = x.body.find("\"players\"");
                        while (q != std::string::npos && (q = x.body.find("\"slot\"", q)) != std::string::npos) {
                            size_t e = x.body.find('}', q);
                            std::string one = x.body.substr(q - 1, e == std::string::npos ? std::string::npos : e - q + 1);
                            double sl = -1; std::string nm;
                            if (JNum(one, "slot", sl) && sl >= 0 && sl < kIds) {   // (slot 8 = a dedicated server, the house: its name for its chat lines; no seat loop reads it)
                                JStr(one, "name", nm);
                                g_roster[int(sl)] = ChatClean(nm.c_str(), kChatName - 1) + (one.find("\"host\":true") != std::string::npos ? "\x01" : "");
                            }
                            q += 6;
                        }
                        std::string log;
                        for (int i = 0; i < kIds; i++) if (!g_roster[i].empty()) log += " " + std::to_string(i) + "=" + g_roster[i];
                        static std::string last_roster_log;
                        if (log != last_roster_log) { last_roster_log = log; LOGR("lobby: roster:%s", log.c_str()); }
                    }
                    else if (x.type == 12 && x.body.find("\"sys\":true") != std::string::npos) { std::string f, tx; if (JStr(x.body, "text", tx)) ChatAdd("", tx.c_str(), true); }
                    else if (x.type == 127) { std::string code; JStr(x.body, "code", code); if (code == "token") need_reconnect = true; }
                }
            }
            for (auto& f : fetch) {   // public cards of the other logged-in players
                LobbyMsg cm;
                if (LobbyRequest(21, "{\"token\":\"" + g_lobby_token + "\",\"pid\":" + std::to_string(f.second) + "}", cm) && cm.type == 21) {
                    std::lock_guard cl(g_char_lock); ParseCard(cm.body, g_cards[f.first]);
                }
            }
            {   // one menu request (shop / quests) per pass
                LobbyJob job; bool have = false;
                { std::lock_guard jl(g_job_lock); if (!g_jobs.empty()) { job = std::move(g_jobs.front()); g_jobs.pop_front(); have = true; } }
                if (have) {
                    LobbyMsg jm;
                    bool ok = LobbyRequest(job.type, "{\"token\":\"" + g_lobby_token + "\"" + (job.inner.empty() ? "" : "," + job.inner) + "}", jm);
                    if (job.done) job.done(ok ? jm.body : std::string("{\"error\":\"no answer\"}"), ok ? jm.type : uint8_t(127));
                }
            }
            if (g_host && g_local == g_host_slot) {   // the bot list for the server browser (BOTS 47, relays >= 1.8)
                if (g_cfg_bots != last_bots && Ms() - last_try > 3000) {
                    last_try = Ms();
                    last_bots = g_cfg_bots;   // one try per change (an older relay answers an error or nothing: do not block the lobby thread again)
                    std::string bl;
                    static const char* bn[3] = {"Dusty", "Slim", "Rowdy"};
                    static const char* sk[3] = {"easy", "normal", "hard"};
                    for (int i = 0; i < g_cfg_bots && i < 3; i++) bl += std::string(bl.empty() ? "" : ",") + "{\"name\":\"[BOT] " + bn[i] + "\",\"slot\":" + std::to_string(10 + i) + ",\"level\":1,\"skill\":\"" + sk[std::max(0, std::min(2, g_rule_botdiff))] + "\"}";
                    LobbyMsg bm;
                    if (LobbyRequest(47, "{\"token\":\"" + g_lobby_token + "\",\"bots\":[" + bl + "]}", bm) && bm.type == 47) { LOGR("lobby: declared %d bot(s) to the browser", g_cfg_bots); }
                }
            }
            if (g_host && g_local == g_host_slot && Ms() - last_ev > 600) {   // the host reports final kills (the server prices them)
                std::vector<std::string> ev;
                { std::lock_guard el(g_ev_lock); size_t n = std::min<size_t>(g_evq.size(), 32); ev.assign(g_evq.begin(), g_evq.begin() + n); g_evq.erase(g_evq.begin(), g_evq.begin() + n); }
                if (!ev.empty()) {
                    last_ev = Ms();
                    std::string arr;
                    for (auto& e : ev) arr += (arr.empty() ? "" : ",") + e;
                    LobbyMsg em;
                    bool ok = LobbyRequest(22, "{\"token\":\"" + g_lobby_token + "\",\"events\":[" + arr + "]}", em);
                    LOGR("rpg: %zu event(s) sent %s", ev.size(), ok ? em.body.c_str() : "(no answer)");
                }
            }
            if (Ms() - last_roster_req > 8000) {   // a token check: after a relay restart our token is unknown and the room is gone -> reconnect
                last_roster_req = Ms();
                LobbySend(19, 0, "{\"token\":\"" + g_lobby_token + "\"}");
            }
            if (LobbyOver()) return;   // A14: (the requests above can take seconds)
            if (need_reconnect) { LOGR("lobby: relay forgot our token (restarted?), reconnecting"); g_lobby_state = "reconnecting"; g_room_ready = 0; reconnecting = true; break; }
            if (Ms() - last_ping > 5000) {
                last_ping = Ms();
                LobbySend(9, 0, "{\"t\":" + std::to_string(Ms()) + ",\"rtt\":" + std::to_string(g_rtt.load()) + "}");
            }
            if (g_host && g_winner != -1 && !g_reported && g_match_start) {
                g_reported = true;
                std::string pl;
                for (int i = 0; i < kMaxSlots; i++) {
                    if (i != g_local && !g_seen[i]) continue;
                    bool win = i == g_winner;
                    char b[200];
                    std::snprintf(b, sizeof(b), "%s{\"name\":\"%s\",\"kills\":%d,\"deaths\":%d,\"win\":%s}", pl.empty() ? "" : ",", JEsc(NameOf(i)).c_str(), g_kills[i], g_deaths[i], win ? "true" : "false");
                    if (g_local == g_host_slot) { EvPush("{\"t\":\"match_played\",\"who\":" + std::to_string(i) + "}"); if (win) EvPush("{\"t\":\"match_win\",\"who\":" + std::to_string(i) + "}"); }
                    pl += b;
                }
                LobbyMsg r;
                bool ok = LobbyRequest(13, "{\"token\":\"" + g_lobby_token + "\",\"mode\":\"deathmatch\",\"map\":\"Showdown\",\"duration\":" + std::to_string((Ms() - g_match_start) / 1000) + ",\"players\":[" + pl + "]}", r);
                LOGR("lobby: match report %s: %s", ok ? "sent" : "NOT ACKED", ok ? r.body.c_str() : "");
            }
            if (LobbyOver()) return;
            if (g_lobby_pong_ms) last_pong = g_lobby_pong_ms;
            if (Ms() - last_pong > 20000) { LOGR("lobby: relay silent, reconnecting"); g_lobby_state = "reconnecting"; reconnecting = true; break; }
        }
    }
}

// ---- host admin powers: the host's game commands everybody's player (each instance applies them to its own player) ----
void AdminSendState() {
    AdminPacket ap{};
    ap.magic = kAdminMagic; ap.src = uint8_t(g_host_slot); ap.cmd = 1; ap.target = 255;
    std::memcpy(ap.flags, g_adm_flags, sizeof(ap.flags));
    Tx(&ap, sizeof(ap));
}
void AdminSetFlag(int target, uint32_t bit, bool on) {   // target 0..kMaxSlots-1 (incl. slot 5-8 humans), 255 = all
    if (g_local != g_host_slot) return;
    if (bit == 3) target = 255;   // slow-mo is one global clock: every peer must run it or the copies drift
    for (int i = 0; i < kMaxSlots; i++) if (target == 255 || target == i) { if (on) g_adm_flags[i] |= (1u << bit); else g_adm_flags[i] &= ~(1u << bit); }
    g_adm_local = g_adm_flags[g_host_slot] & 0x3FFu;
    for (int k = 0; k < 4; k++) AdminSendState();
    LOGR("admin: flags %u %u %u %u %u %u %u %u (target %d)", g_adm_flags[0], g_adm_flags[1], g_adm_flags[2], g_adm_flags[3], g_adm_flags[4], g_adm_flags[5], g_adm_flags[6], g_adm_flags[7], target);
}
void AdminAction(int target, int cmd) {   // 2 heal, 3 kill
    if (g_local != g_host_slot) return;
    static uint32_t aid = 100;
    aid++;
    if (target == 255 || target == g_host_slot) g_adm_action = cmd;
    AdminBotAction(target, cmd);   // bot seats: the host applies it itself
    AdminPacket ap{};
    ap.magic = kAdminMagic; ap.src = uint8_t(g_host_slot); ap.cmd = uint8_t(cmd); ap.target = uint8_t(target); ap.id = aid;
    for (int k = 0; k < 6; k++) Tx(&ap, sizeof(ap));
    LOGR("admin: %s -> %s", cmd == 2 ? "HEAL" : "KILL", target == 255 ? "everybody" : NameOf(target).c_str());
}
void AdminGiveWeapon(int target, int type) {   // host: give weapon type to a player / everybody (the host's own copy applies it too)
    if (g_local != g_host_slot) return;
    static uint32_t aid = 5000;
    aid++;
    if (target == 255 || target == g_host_slot) g_give_weapon = type;
    AdminPacket ap{};
    ap.magic = kAdminMagic; ap.src = uint8_t(g_host_slot); ap.cmd = 4; ap.target = uint8_t(target); ap.id = aid; ap.flags[0] = uint32_t(type);
    for (int k = 0; k < 6; k++) Tx(&ap, sizeof(ap));
    LOGR("admin: give weapon %d -> %s", type, target == 255 ? "everybody" : NameOf(target).c_str());
}
int g_adm_target = 255;   // menu: who the admin rows act on (255 = all)


// ---- out-of-date check. One GET of the site's latest-release file per game start, on its own thread, nothing about the
// player in the request, silent on any failure, never downloads anything. Off with update_check=0 or while no address is set. ----
constexpr int kBuild = 62;                                  // release build number (the zip's vNN); make_zip_pi.sh checks the marker below against it
const char kBuildMarker[] = "RDR-ONLINE-BUILD-62";
const char kUpdateUrlDefault[] = "";                        // set when the site has its address; until then only an ini update_url= turns the check on
std::string g_upd_url = kUpdateUrlDefault;
bool g_upd_on = true;
std::mutex g_upd_lock;
std::string g_upd_line1, g_upd_line2;                       // the main menu's banner rows (empty = up to date / unknown)
std::string UpdField(const std::string& body, const char* key) {
    std::string k = key;
    size_t first = body.find_first_not_of(" \t\r\n");
    if (first != std::string::npos && body[first] == '{') {   // latest.json: the "rdr-online" product
        size_t p = body.find("\"rdr-online\"");
        if (p == std::string::npos) return {};
        size_t end = body.find('}', p);
        size_t q = body.find("\"" + k + "\"", p);
        if (q == std::string::npos || (end != std::string::npos && q > end)) return {};
        q = body.find(':', q);
        if (q == std::string::npos) return {};
        q++;
        while (q < body.size() && (body[q] == ' ' || body[q] == '\t')) q++;
        if (q < body.size() && body[q] == '"') { size_t e = body.find('"', q + 1); return e == std::string::npos ? std::string() : body.substr(q + 1, e - q - 1); }
        size_t e = body.find_first_of(",}\r\n", q);
        return Trim(body.substr(q, e == std::string::npos ? std::string::npos : e - q));
    }
    size_t at = 0;                                          // latest-rdr-online.txt: key=value lines
    while (at < body.size()) {
        size_t nl = body.find('\n', at);
        std::string l = body.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
        at = nl == std::string::npos ? body.size() : nl + 1;
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        if (l.rfind(k + "=", 0) == 0) return l.substr(k.size() + 1);
    }
    return {};
}
// what comes from the network is shown to the player: only plain characters, short
std::string UpdClean(const std::string& v, size_t max, bool url) {
    std::string o;
    for (char c : v) {
        bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || (url && (c == '/' || c == ':' || c == '_'));
        if (!ok) return {};
        o += c;
    }
    if (o.empty() || o.size() > max) return {};
    if (url && o.rfind("https://", 0) != 0) return {};
    return o;
}
int UpdInt(const std::string& v) { if (v.empty() || v.size() > 9) return -1; for (char c : v) if (c < '0' || c > '9') return -1; return std::atoi(v.c_str()); }
void UpdateCheckApply(const std::string& body) {
    int latest = UpdInt(UpdField(body, "build")), minb = UpdInt(UpdField(body, "min_build"));
    std::string ver = UpdClean(UpdField(body, "version"), 16, false), page = UpdClean(UpdField(body, "page"), 90, true);
    if (latest < 0) { LOGR("update: the answer has no build number, ignored"); return; }
    std::string l1, l2;
    if (minb > kBuild) { l1 = "This version can no longer join current servers."; l2 = page.empty() ? "Get the new release." : "Get the new release at " + page; }
    else if (latest > kBuild) { l1 = "A newer RDR Online release is out" + (ver.empty() ? std::string(".") : " (" + ver + ")."); l2 = page; }
    LOGR("update: own build %d, latest %d, minimum %d: %s", kBuild, latest, minb, l1.empty() ? "up to date" : l1.c_str());
    std::lock_guard lk(g_upd_lock);
    g_upd_line1 = l1; g_upd_line2 = l2;
}
void UpdateCheckThread(std::string url) {
    std::wstring wurl(url.begin(), url.end());
    URL_COMPONENTS uc{}; uc.dwStructSize = sizeof(uc);
    wchar_t host[128] = {}, path[256] = {};
    uc.lpszHostName = host; uc.dwHostNameLength = 127; uc.lpszUrlPath = path; uc.dwUrlPathLength = 255;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) { LOGR("update: the address is not a web address, no check"); return; }
    std::string body; DWORD status = 0;
    HINTERNET ses = WinHttpOpen(L"RDR-Online", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET con = nullptr, req = nullptr;
    if (ses) { WinHttpSetTimeouts(ses, 3000, 3000, 3000, 3000); con = WinHttpConnect(ses, host, uc.nPort, 0); }
    if (con) req = WinHttpOpenRequest(con, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (req && WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr)) {
        DWORD sz = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        char buf[1024]; DWORD got = 0;
        while (status == 200 && body.size() < 8192 && WinHttpReadData(req, buf, sizeof(buf), &got) && got) body.append(buf, got);
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);
    if (status != 200 || body.empty()) { LOGR("update: no answer (the check is skipped, nothing is shown)"); return; }
    UpdateCheckApply(body);
}
void UpdateCheckStart() {
    static bool once = false;
    if (once) return;
    once = true;
    LOGR("build %d (%s)", kBuild, kBuildMarker);
    if (!g_upd_on) { LOGR("update: check is off (update_check=0)"); return; }
    if (g_upd_url.empty()) return;
    std::thread(UpdateCheckThread, g_upd_url).detach();
}

#include "net/online_menu.inc"

void ResetSessionState();
// opens the socket and the threads for one session (a second call replaces the first)
bool StartNet(int bind_port, std::string bind_ip, std::string peer) {
    g_enabled = false;
    g_gen++;
    { std::random_device rd; g_my_sid = (uint32_t(rd()) ^ uint32_t(Ms() * 2654435761u)) | 1u; }
    std::memset(g_peer_sid, 0, sizeof(g_peer_sid)); std::memset(g_slot_addr_set, 0, sizeof(g_slot_addr_set));
    g_room_ready = (g_relay && g_lobby && !g_room_name.empty()) ? 0 : 1;
    if (g_sock != INVALID_SOCKET) { closesocket(g_sock); g_sock = INVALID_SOCKET; }
    ResetSessionState();
    OfflineCheatsEnd();
    std::memset(g_keep_conn, 0, sizeof(g_keep_conn));
    if (g_bot || g_ambush || g_probe || g_hptest || g_duel || g_stand) g_debug = true;
    g_local = g_slot_cfg >= 0 && g_slot_cfg < kMaxSlots ? g_slot_cfg : HouseHere() ? kHouse : (g_host ? 0 : 1);
    g_remote = g_local == g_host_slot ? 1 : 0;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) {
        LOGE("net: WSAStartup failed");
        return false;
    }
    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in me{};
    me.sin_family = AF_INET;
    me.sin_port = htons(uint16_t(bind_port));
    inet_pton(AF_INET, bind_ip.c_str(), &me.sin_addr);
    if (bind(g_sock, reinterpret_cast<sockaddr*>(&me), sizeof(me))) {
        LOGE("net: bind to UDP %d failed (%d)", bind_port, WSAGetLastError());
        return false;
    }
    if (peer == "auto" && !g_relay) {
        // the host waits for a client: it answers the first packet's sender (sends go nowhere until then)
        g_auto_peer = true;
        peer = "127.0.0.1:1";
    }
    size_t colon = peer.rfind(':');
    std::string host = peer.substr(0, colon);
    int port = colon == std::string::npos ? (g_relay ? 27050 : 27016) :   // A7: a relay address without a port is the relay port, as in the room list and the join codes
               std::atoi(peer.c_str() + colon + 1);
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) || !res) {
        LOGE("net: cannot resolve %s", host.c_str());
        return false;
    }
    g_peer = *reinterpret_cast<sockaddr_in*>(res->ai_addr);
    g_peer.sin_port = htons(uint16_t(port));
    freeaddrinfo(res);
    g_enabled = true;
    int gen = g_gen;
    std::thread(RecvLoop, gen).detach();
    if (g_relay && g_lobby && !g_room_name.empty()) std::thread(LobbyThread, gen).detach();
    if (g_simlag > 0) std::thread(DelayThread).detach();
    LOGR("net: %s, local pad port %d, remote port %d, UDP %d -> %s:%d%s", g_host ? "HOST" : "CLIENT", g_local,
         g_remote, bind_port, host.c_str(), port, g_bot ? ", test-pattern bot pad" : "");
    return true;
}

void DoInit() {
    std::ifstream f(app::ExeDir() / "online.txt");
    bool have_online = bool(f);
    bool fill_key = false;   // rdr-online.ini has fill= (else bots=/extras= are the legacy counts)
    std::string line, peer = "127.0.0.1:27016";
    int bind_port = 27015;
    std::string bind_ip = "0.0.0.0";
    std::ifstream f2(app::ExeDir() / "rdr-online.ini");
    // Test and cheat keys (scripted pads, god mode, packet loss, the suite's menu script ...) only count when the same file says dev=1.
    // A player's ini never has it, so nobody gets god mode or a bot pad by editing a text file; the test rig writes dev=1 (tools/rig/rig.py).
    bool dev = false; int dev_ignored = 0;
    for (const char* fn : {"online.txt", "rdr-online.ini"}) { std::ifstream d(app::ExeDir() / fn); std::string l; while (std::getline(d, l)) if (Trim(l) == "dev=1") dev = true; }
    auto dev_key = [](const std::string& k) {
        static const char* const kDev[] = {"bot", "duel", "duelbot", "duelconv", "stand", "testmount", "testdata", "testgod", "testslow", "testeye", "testdeadeye", "testmaxhp", "testammo", "testsweep",
            "deadeye_native", "dekill", "testmeter", "testcredit", "botlife", "botdrop", "testblast", "testhitch", "botfire", "bottarget", "hptest", "pktest", "testspawn", "testhang", "testslowload", "busyword", "oldhostrule", "testunseen", "ambush", "ambushdist", "ambushside", "simloss", "simlag", "simjitter", "autotest", "authority", "killfallback", "rematch_rebuild", "setpos", "setpos_thr",
            "botauth", "botsmooth", "bothit", "testloco", "botvel", "botmove", "botframe", "botlegs", "botface", "facerate", "watchpos", "pupauth", "humauth", "bighit", "hostend", "hummove", "g8target", "g8align", "g8tau", "humarms", "pupfire", "testmotion", "ammoscan", "probe", "coopprobe", "testcopydie", "testfall", "testnoaim", "moverguard", "crashmem", "wid_scattergun", "wid_repeater", "wid_dynamite", "actors9", "srvpark", "srvpark_d", "testgoto", "house", "srvidle", "mouselook", "turnlog", "posesync", "testpose"};
        for (const char* d : kDev) if (k == d) return true;
        return false;
    };
    for (int pass = 0; pass < 2; pass++) {
      std::ifstream& in = pass == 0 ? f : f2;
      while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';' || line[0] == '[') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = Trim(line.substr(0, eq)), v = Trim(line.substr(eq + 1));
        if (!dev && dev_key(k)) { dev_ignored++; continue; }
        if (k == "role") g_host = v != "client";
        else if (k == "slot") g_slot_cfg = std::atoi(v.c_str());
        else if (k == "bind") bind_port = std::atoi(v.c_str());
        else if (k == "peer") peer = v;
        else if (k == "bot") g_bot = v == "1";
        else if (k == "duelconv") g_duel_conv = std::atoi(v.c_str());
        else if (k == "duel") { g_duel = std::atoi(v.c_str()); g_bot = g_duel != 0; }
        else if (k == "duelbot") g_duel_bot = v == "1";
        else if (k == "bind_ip") bind_ip = v;
        else if (k == "sync") g_sync = v != "0";
        else if (k == "fullview") g_fullview = v != "0";
        else if (k == "hudfix") g_hudfix = v != "0";
        else if (k == "coop") { g_coop = v == "1"; g_puppet = v == "2"; }
        else if (k == "debug") g_debug = v == "1";
        else if (k == "sfx") g_sfx = v != "0";
        else if (k.size() == 6 && k.compare(0, 5, "quick") == 0 && k[5] >= '1' && k[5] <= '4') g_quick[k[5] - '1'] = ChatClean(v.c_str(), kChatText - 1);
        else if (k == "tags") g_tags = v != "0";
        else if (HudIniKey(k, v)) {}
        else if (k == "health_display") {}   // retired key (the room's Health rule is the one health setting): old inis may still hold it
        else if (k == "menugate") g_menu_gate = v != "0";
        else if (k == "coopview") g_coop_one = v == "1";
        else if (k == "coopvp") g_coopvp = std::atoi(v.c_str());
        else if (k == "coopskip") g_coopskip = std::atoi(v.c_str());
        else if (k == "testmount") g_test_mount = v == "1";
        else if (k == "testdata") g_test_data = v == "1";
        else if (k == "setpos") g_setpos = v == "1";
        else if (k == "setpos_thr") g_setpos_thr = std::max(0.05f, std::min(3.0f, float(std::atof(v.c_str()))));
        else if (k == "puppet") CoopSetPuppetName(v.c_str());
        else if (k == "story") g_story_dev = v == "1";
        else if (k == "ammoscan") g_ammoscan = v == "1";
        else if (k == "direct") g_direct_ok = v != "0";
        else if (k == "ff") g_rule_ff = std::atoi(v.c_str());
        else if (k == "sharehealth") g_rule_share = std::atoi(v.c_str());
        else if (k == "powerups") g_rule_powerups = std::max(0, std::min(2, std::atoi(v.c_str())));
        else if (k == "teams") g_rule_teams = std::atoi(v.c_str()) == 2 ? 2 : 0;
        else if (k == "testgod") g_test_god = std::atoi(v.c_str());
        else if (k == "testslow") g_test_slow = std::atoi(v.c_str());
        else if (k == "testeye") g_test_eye = std::atoi(v.c_str());
        else if (k == "testdeadeye") g_test_de = std::atoi(v.c_str());
        else if (k == "deadeye_native") g_de_native = v == "1";
        else if (k == "dekill") g_dekill = v != "0";
        else if (k == "botlife") { g_cfg_botlife = v != "0"; LOGR("test: botlife %d", int(g_cfg_botlife)); }
        else if (k == "testmeter") g_test_meter = std::atoi(v.c_str());
        else if (k == "testcredit") g_test_credit = std::atoi(v.c_str());
        else if (k == "testmaxhp") g_test_maxhp = std::atoi(v.c_str());
        else if (k == "testammo") g_test_ammo = std::atoi(v.c_str());
        else if (k == "testsweep") { int lo = -1, hi = -1; if (std::sscanf(v.c_str(), "%d-%d", &lo, &hi) == 2) { g_test_lo = lo; g_test_hi = hi; } }
        else if (k == "wid_scattergun") g_wid_scattergun = std::atoi(v.c_str());
        else if (k == "wid_repeater") g_wid_repeater = std::atoi(v.c_str());
        else if (k == "wid_dynamite") g_wid_dynamite = std::atoi(v.c_str());
        else if (k == "killfallback") g_kill_fallback_nearest = v != "0";
        else if (k == "botauth") { g_cfg_botauth = v != "0"; LOGR("test: botauth %d", int(g_cfg_botauth)); }
        else if (k == "botsmooth") { g_cfg_botsmooth = v != "0"; LOGR("test: botsmooth %d", int(g_cfg_botsmooth)); }
        else if (k == "bothit") { g_cfg_bothit = v != "0"; LOGR("test: bothit %d", int(g_cfg_bothit)); }
        else if (k == "pupauth") { g_cfg_pupauth = v != "0"; LOGR("test: pupauth %d", int(g_cfg_pupauth)); }
        else if (k == "mouselook") { g_cfg_mouselook = v != "0"; LOGR("test: mouselook %d", int(g_cfg_mouselook)); }
        else if (k == "turnlog") g_turnlog = v != "0";
        else if (k == "humauth") { g_cfg_humauth = v != "0"; LOGR("test: humauth %d", int(g_cfg_humauth)); }
        else if (k == "bighit") { g_cfg_bighit = v != "0"; LOGR("test: bighit %d", int(g_cfg_bighit)); }
        else if (k == "hostend") { g_cfg_hostend = v != "0"; LOGR("test: hostend %d", int(g_cfg_hostend)); }
        else if (k == "hummove") { g_cfg_hummove = v != "0"; LOGR("test: hummove %d", int(g_cfg_hummove)); }
        else if (k == "g8target") { g_cfg_g8target = std::atoi(v.c_str()); LOGR("test: g8target %d (%s)", g_cfg_g8target, g_cfg_g8target == 2 ? "v48 hummove=1 (old)" : g_cfg_g8target ? "the played sample" : "the newest state"); }
        else if (k == "g8tau") { g_cfg_g8tau = std::max(0, std::min(1000, std::atoi(v.c_str()))); LOGR("test: g8tau %d ms (%s)", g_cfg_g8tau, g_cfg_g8tau ? "the correction closes smoothly" : "v49: the whole excess in one frame"); }
        else if (k == "g8align") { g_cfg_g8align = std::atoi(v.c_str()); LOGR("test: g8align %d", g_cfg_g8align); }
        else if (k == "humarms") { g_cfg_humarms = v != "0"; LOGR("test: humarms %d", int(g_cfg_humarms)); }
        else if (k == "pupfire") { g_cfg_pupfire = v != "0"; LOGR("test: pupfire %d", int(g_cfg_pupfire)); }
        else if (k == "testmotion") g_test_motion = v == "1";
        else if (k == "testloco") g_test_loco = v == "1";
        else if (k == "watchpos") { g_cfg_watchpos = v == "1"; LOGR("test: watchpos %d", int(g_cfg_watchpos)); }
        else if (k == "botface") { g_cfg_botface = std::atoi(v.c_str()); LOGR("test: botface %d", g_cfg_botface); }
        else if (k == "posesync") { g_cfg_posesync = std::atoi(v.c_str()); LOGR("test: posesync %d", g_cfg_posesync); }
        else if (k == "testpose") { g_test_pose = std::atoi(v.c_str()); LOGR("test: testpose %d (own crouch every 3 s, own roll every 5 s)", g_test_pose); }
        else if (k == "facerate") { g_cfg_facerate = std::max(90, std::min(7200, std::atoi(v.c_str()))); LOGR("test: facerate %d degrees a second", g_cfg_facerate); }
        else if (k == "botlegs") { g_cfg_botlegs = std::atoi(v.c_str()); LOGR("test: botlegs %d", g_cfg_botlegs); }
        else if (k == "botframe") { g_cfg_botframe = std::atoi(v.c_str()); LOGR("test: botframe %d", g_cfg_botframe); }
        else if (k == "botmove") { g_cfg_botmove = std::atoi(v.c_str()); LOGR("test: botmove %d", g_cfg_botmove); }
        else if (k == "botvel") { g_cfg_botvel = std::atoi(v.c_str()); LOGR("test: botvel %d", g_cfg_botvel); }
        else if (k == "botdiff") g_rule_botdiff = std::max(0, std::min(2, std::atoi(v.c_str())));
        else if (k == "extras") g_leg_extras = std::max(0, std::min(4, std::atoi(v.c_str())));
        else if (k == "bots") g_leg_bots = std::max(0, std::min(3, std::atoi(v.c_str())));
        else if (k == "fill") { if (v != "legacy") { fill_key = true; g_cfg_fill = v != "0" ? 1 : 0; } }
        else if (k == "rotation") { g_rotation.clear(); size_t p = 0; while (p < v.size() && g_rotation.size() < 32) { size_t q = v.find(',', p); if (q == std::string::npos) q = v.size(); std::string t = Trim(v.substr(p, q - p)); if (!t.empty()) g_rotation.push_back(std::max(0, std::min(13, std::atoi(t.c_str())))); p = q + 1; } }
        else if (k == "packs") { g_packs_on.clear(); size_t a = 0; while (a <= v.size()) { size_t q = v.find(',', a); if (q == std::string::npos) q = v.size(); std::string t = Trim(v.substr(a, q - a)); if (!t.empty()) g_packs_on.push_back(t); a = q + 1; } }
        else if (k == "devtools") devtools::Enable(v != "0");
        else if (k == "authority") g_authority = v != "0";
        else if (k == "rematch_rebuild") g_rematch_rebuild = v != "0";
        else if (k == "mode") g_mode_name = v.substr(0, 32);
        else if (k == "lives") g_rule_lives = std::max(0, std::min(9, std::atoi(v.c_str())));
        else if (k == "rotate_auto") g_rot_auto = v != "0";
        else if (k == "jip") g_cfg_jip = v != "0";
        else if (k == "refill") g_cfg_refill = v != "0";
        else if (k == "botdrop") g_cfg_botdrop = v != "0";
        else if (k == "testblast") g_test_blast = std::atoi(v.c_str());
        else if (k == "actors9") { g_actors9 = v == "1"; LOGR("probe: actors9 %d", int(g_actors9)); }
        else if (k == "house") { g_cfg_house = v != "0"; LOGR("test: house %d (0 = a dedicated server sits in seat 1, the old way)", int(g_cfg_house)); }
        else if (k == "srvpark") { g_srvpark = v == "1"; LOGR("probe: srvpark %d", int(g_srvpark)); }
        else if (k == "srvpark_d") std::sscanf(v.c_str(), "%f,%f", &g_srvpark_d[0], &g_srvpark_d[1]);
        else if (k == "testgoto") g_testgoto = std::sscanf(v.c_str(), "%f,%f,%f", &g_testgoto_p[0], &g_testgoto_p[1], &g_testgoto_p[2]) == 3;
        else if (k == "testhitch") g_test_hitch = std::max(0, std::min(200, std::atoi(v.c_str())));
        else if (k == "botfire") { g_cfg_botfire = v != "0"; LOGR("test: botfire %d", int(g_cfg_botfire)); }
        else if (k == "bottarget") { g_cfg_bottarget = v != "0"; LOGR("test: bottarget %d", int(g_cfg_bottarget)); }
        else if (k == "character") g_cfg_char = v.size() >= 3 ? CharIndex(v.c_str()) : -1;
        else if (k == "map") g_map_pick = std::max(0, std::min(13, std::atoi(v.c_str())));
        else if (k == "coopprobe") g_probe_actors = v == "1";
        else if (k == "coopmove") g_coop_move = v == "1";
        else if (k == "probe") g_probe = v == "1";
        else if (k == "hptest") g_hptest = v == "1";
        else if (k == "ambush") g_ambush = std::atoi(v.c_str());
        else if (k == "ambushdist") g_amb_dist = float(std::atof(v.c_str()));
        else if (k == "ambushside") g_amb_side = float(std::atof(v.c_str()));
        else if (k == "pktest") g_pktest = std::atoi(v.c_str());
        else if (k == "testspawn") g_test_spawn = std::atoi(v.c_str());
        else if (k == "testhang") g_test_hang = std::atoi(v.c_str());
        else if (k == "testslowload") { g_test_slowload = std::atoi(v.c_str()); LOGR("test: testslowload %d (every map load in a session takes up to that many seconds longer: 1 s on each texture lock)", g_test_slowload); }
        else if (k == "busyword") { g_cfg_busyword = v != "0"; LOGR("test: busyword %d (0 = v54: a PC in a long load says nothing and is not waited for; the control of D115)", int(g_cfg_busyword)); }
        else if (k == "oldhostrule") { g_test_oldhostrule = v == "1"; LOGR("test: oldhostrule %d (1 = v54: a host not heard in this match is never called gone; the control of D120)", int(g_test_oldhostrule)); }
        else if (k == "testunseen") { g_test_unseen = v == "1"; LOGR("test: testunseen %d (the host is not marked heard while this PC is not in play)", int(g_test_unseen)); }
        else if (k == "soundfix") g_sound_fix = v != "0";
        else if (k == "moverguard") g_mover_guard = v != "0";
        else if (k == "crashmem") g_crashmem = v == "1";
        else if (k == "testnoaim") { g_test_noaim = std::atoi(v.c_str()); LOGR("test: testnoaim %d", g_test_noaim); }
        else if (k == "testfall") { g_test_fall_sec = std::atoi(v.c_str()); LOGR("test: testfall at %d s", g_test_fall_sec); }
        else if (k == "testcopydie") { g_test_copydie_slot = std::atoi(v.c_str()); size_t c = v.find(':'); if (c != std::string::npos) g_test_copydie_sec = std::max(3, std::atoi(v.c_str() + c + 1)); LOGR("test: testcopydie slot %d at %d s", g_test_copydie_slot, g_test_copydie_sec); }
        else if (k == "testpoker") { g_test_poker_slot = std::atoi(v.c_str()); size_t c = v.find(':'); if (c != std::string::npos) { g_test_poker_sec = std::atoi(v.c_str() + c + 1); size_t c2 = v.find(':', c + 1); if (c2 != std::string::npos) g_test_poker_every = std::atoi(v.c_str() + c2 + 1); } }
        else if (k == "stand") { g_stand = v == "1"; if (g_stand) g_bot = true; }
        else if (k == "relay") g_relay = v == "1";
        else if (k == "name") g_name = v;
        else if (k == "simloss") g_simloss = std::atoi(v.c_str());
        else if (k == "simlag") g_simlag = std::atoi(v.c_str());
        else if (k == "simjitter") g_simjitter = std::max(0, std::min(200, std::atoi(v.c_str())));
        else if (k == "tagh") g_tag_hfix = float(std::atof(v.c_str()));
        else if (k == "tagv") g_tag_vfix = float(std::atof(v.c_str()));
        else if (k == "tagy") g_tag_dy = float(std::atof(v.c_str()));
        else if (k == "hp") g_rule_hp = float(std::atof(v.c_str()));
        else if (k == "dmg") g_rule_dmg = float(std::atof(v.c_str()));
        else if (k == "time_limit") g_rule_time = std::atoi(v.c_str());
        else if (k == "kills_to_win") g_rule_kills = std::atoi(v.c_str());
        else if (k == "password") g_room_password = v;
        else if (k == "public") g_room_public = v != "0";
        else if (k == "lobby") g_lobby = v != "0";
        else if (k == "relay_addr") g_relay_addr = v;
        else if (k == "relay_key") g_relay_key = v;
        else if (k == "public_addr") { g_public_addr = v; NatSetPublicAddr(v); if (!v.empty() && !join_code::PublicIPv4(v)) LOGR("ini: public_addr is not a public internet address: it is not used in the join code"); }
        else if (k == "join_code") g_ini_joincode = v;
        else if (k == "nat") g_cfg_nat = v != "0";
        else if (k == "host_mode") g_conn = v == "server" ? 1 : v == "direct" ? 2 : 0;
        else if (k == "direct_ip") g_direct_ip = v;
        else if (k == "direct_port") g_direct_port = std::atoi(v.c_str());
        else if (k == "maxp") g_cfg_maxp = std::max(2, std::min(kMaxSlots, std::atoi(v.c_str())));
        else if (k == "chat") g_cfg_chat = v != "0";
        else if (k == "menu") g_menu_auto = v != "0";
        else if (k == "update_check") g_upd_on = v != "0";
        else if (k == "dedicated") g_dedicated = v == "1";
        else if (k == "srvidle") { g_srv_idle_s = std::max(20, std::min(86400, std::atoi(v.c_str()))); LOGR("test: srvidle %d s", g_srv_idle_s); }
        else if (k == "vote_cooldown") g_vote_cool_s = std::max(10, std::min(3600, std::atoi(v.c_str())));
        else if (k == "server_modes") { g_srv_modes.clear(); size_t a = 0; while (a <= v.size()) { size_t b = v.find(',', a); if (b == std::string::npos) b = v.size(); std::string m = Trim(v.substr(a, b - a)); if (!m.empty() && g_srv_modes.size() < 8) g_srv_modes.push_back(m.substr(0, 32)); a = b + 1; } }
        else if (k == "update_url") g_upd_url = v;
        else if (k == "autotest") g_autotest = v;
        else if (k == "macro") g_macro_off = v == "0";
        else if (k == "room") { g_room_name = v; g_room = 2166136261u; for (char c : v) g_room = (g_room ^ uint8_t(c)) * 16777619u; }
      }
    }
    if (!fill_key) g_cfg_fill = (g_leg_bots > 0 || g_leg_extras > 0) ? 2 : 0;   // an old ini: bots=/extras= keep their exact counts
    LOGR("net build %s %s (protocol v%u)", __DATE__, __TIME__, unsigned(kVersion));
    UpdateCheckStart();
    LOGR("bots: fill empty seats %s (max players %d%s)", g_cfg_fill == 1 ? "ON" : g_cfg_fill == 2 ? "LEGACY" : "OFF", g_cfg_maxp, g_cfg_fill == 2 ? (", bots=" + std::to_string(g_leg_bots) + " extras=" + std::to_string(g_leg_extras)).c_str() : "");
    ScanPacks(); ApplyPackRoots(g_packs_on);
    LOGR("rules: hp=%.0f dmg=%.2f kills_to_win=%d time_limit=%d", double(g_rule_hp), double(g_rule_dmg), g_rule_kills, g_rule_time);
    if (dev) LOGR("ini: dev=1: test keys are active (test rig)"); else if (dev_ignored) LOGR("ini: %d test key(s) ignored (they only count with dev=1, test rigs)", dev_ignored);
    // (the old relay.txt fallback is gone: a left-over file from a 2025 test build silently became the "Custom room-list server", DECISIONS )
    g_cfg_loaded = true;
    if (!have_online) { g_menu_on = true; return; }
    if (!g_host) g_join_password = g_room_password;   // online.txt start (test rig): the ini's password= is the room's
    StartNet(bind_port, bind_ip, peer);
}

}  // namespace

void Init() { std::call_once(g_once, DoInit); }
bool Enabled() { return g_enabled; }
int g_rec_slot[4] = {0, 1, 2, 3}, g_ext_slot[5] = {4, 5, 6, 7, -1}, g_rec_n = 4, g_ext_n = 0;   // (a 5th extra only in the house's layout: 9 actors)   // which SLOT each native record / extra actor plays on THIS pc (identity unless my human is in slot >= 4)
int ExtraAI() { if (!g_enabled) return 0; if (OwnRec0()) return g_ext_n; return std::max(g_cfg_extras, g_extras_eff); }
bool BigLocal() { return g_enabled && OwnRec0(); }
bool Actors9() { return g_enabled && (g_actors9 || HouseHere()); }   // a dedicated server holds 9 actors (the house + 8 fighters) when its game code has the ShareHealth hooks
int RecSlot(int r) { return r >= 0 && r < 4 ? g_rec_slot[r] : -1; }
int ExtSlot(int j) { return j >= 0 && j < 5 ? g_ext_slot[j] : -1; }
int RecCount() { return g_rec_n; }
// the actor layout of a match for the local human in slot L >= 4: it plays record 0, every other seat (human or computer) is an AI-class puppet in records 1..3 then the extra actors
// (max 8 actors). Seats = the START mask's humans + the computer players the host's rule puts in empty low slots + the extras range 4..4+k-1. Returns the seat mask.
uint32_t PlanSession(uint32_t mask, uint32_t bots) {
    for (int i = 0; i < 4; i++) { g_rec_slot[i] = i; g_ext_slot[i] = 4 + i; } g_ext_slot[4] = -1;
    g_rec_n = 4; g_ext_n = 0;
    if (!OwnRec0()) return mask;
    bool in[kIds] = {}; int b = int(bots);
    for (int i = 0; i < 4; i++) if ((mask >> i) & 1u) in[i] = true;
    for (int i = 0; i < 4 && b > 0; i++) if (!in[i]) { in[i] = true; b--; }
    const int ne = HouseHere() ? std::max(g_cfg_extras, g_extras_eff) : g_cfg_extras;   // the server: the extras its START told everybody (ExtrasFor), a joined PC: the START's count
    for (int j = 0; j < ne && j < 4; j++) in[4 + j] = true;
    for (int i = 4; i < kMaxSlots; i++) if ((mask >> i) & 1u) in[i] = true;
    in[g_local] = true;   // (the house: index kHouse, outside the seats)
    int O[kIds], m = 0; O[m++] = g_local; for (int i = 0; i < kMaxSlots; i++) if (in[i] && i != g_local) O[m++] = i;
    if (m > 9 || (m > 8 && !HouseHere())) { LOGR("error: session plan has %d actors, more than this PC's table holds: the last seats get no body", m); m = HouseHere() ? 9 : 8; }
    g_rec_n = std::min(4, m); g_ext_n = m - g_rec_n;
    for (int r = 0; r < 4; r++) g_rec_slot[r] = r < g_rec_n ? O[r] : -1;
    for (int j = 0; j < 5; j++) g_ext_slot[j] = j < g_ext_n ? O[g_rec_n + j] : -1;
    uint32_t seats = 0; for (int i = 0; i < kMaxSlots; i++) if (in[i]) seats |= 1u << i;
    LOGR("session plan (my %s %d): %d records + %d extras, records -> slots %d %d %d %d, extras -> %d %d %d %d %d", g_local == kHouse ? "house id" : "slot", g_local, g_rec_n, g_ext_n, g_rec_slot[0], g_rec_slot[1], g_rec_slot[2], g_rec_slot[3], g_ext_slot[0], g_ext_slot[1], g_ext_slot[2], g_ext_slot[3], g_ext_slot[4]);
    return seats;
}
int ExtrasFor(uint32_t mask) { int need = 0; for (int i = 4; i < kMaxSlots; i++) if ((mask >> i) & 1u) need = i - 3; g_extras_eff = need; return std::max(g_cfg_extras, need); }
// the host's seat rule: how many computer players a match with these humans gets (native slots 1..3, extra actors 4..7)
void FillCounts(uint32_t mask, int* bots, int* extras) {
    int b = 0, e = 0;
    if (g_cfg_fill == 1) {
        int seats = std::max(2, std::min(kMaxSlots, g_cfg_maxp)), nat = std::min(4, seats), hum = 0;
        for (int i = 0; i < 4; i++) if ((mask >> i) & 1u) hum++;
        b = std::max(0, std::min(HouseHere() ? 4 : 3, nat - hum));   // (a dedicated server's seat 1 is a fighter seat too)
        e = std::max(0, std::min(4, seats - 4));
    } else if (g_cfg_fill == 2) { b = g_leg_bots; e = g_leg_extras; }
    *bots = b; *extras = e;
}
// host: set this match's bots + extras for the humans in mask, the START byte (bots | extras << 4)
uint8_t FillByte(uint32_t mask) {
    int b, e; FillCounts(mask, &b, &e);
    g_cfg_bots = b; g_cfg_extras = e;
    int ex = ExtrasFor(mask);
    LOGR("bots: seats for humans %X: %d bot(s) in native slots + %d extra actor(s) (fill %d, max players %d) = %d actors", mask, b, ex, g_cfg_fill, g_cfg_maxp, std::min(4, [&] { int h = 0; for (int i = 0; i < 4; i++) h += (mask >> i) & 1u; return h; }() + b) + ex);
    return uint8_t(b | (ex << 4));
}
bool CoopWanted() { return g_enabled && g_coop; }
bool CoopKeepOneView() { return g_coop_one; }
int CoopSkip() { return g_coopskip; }

namespace { void DeathWatch(int port); }
bool MenuHasInput() { return g_menu_blocked || app::MenuOpen(); }
// The view keeps still: a chat line is typed, a menu of ours has the input, or this is a dedicated server. FilterPad drops the counts meanwhile.
bool LookHeld() { return g_typing || Ms() < g_chat_block_until || MenuHasInput() || (g_dedicated && g_host); }
bool MouseLook() { return !g_enabled || g_cfg_mouselook; }
int LookPort() { return g_enabled ? LocalPort() : input::LookPort(); }
bool TurnLog() { return g_turnlog; }
void SentTurn(float x) {
    if (!g_enabled) return;
    std::lock_guard lock(g_wire_lock);
    g_wire_x = std::remainder(g_wire_x + x, kTau);   // the short way round ends at the same bearing
}
// `full` = radians my follow camera turns this frame for a stick the game's curve makes 1 of
void OwnBearing(float bearing, float full) {
    if (!g_enabled) return;
    g_cam_own = CamPack(bearing);
    if (std::isfinite(full)) { std::lock_guard lock(g_wire_lock); g_wire_full = std::fabs(full); }
}
// what the game's own curve makes of a right stick (read from its camera update, the same every frame): under 12000 the dead zone, from 32300 the fast turn.
// Only these values are sent, so the turn the others' copy of me makes is known exactly.
constexpr struct { int16_t stick; float turn; } kStickTurn[] = {{12000, 0.06747f}, {13000, 0.08781f}, {14000, 0.1091f}, {15000, 0.13144f}, {16000, 0.15493f}, {18000, 0.20589f}, {20000, 0.26329f},
    {24000, 0.39545f}, {26000, 0.48561f}, {28000, 0.59815f}, {29000, 0.66693f}, {30000, 0.74799f}, {31000, 0.84669f}, {32000, 0.97289f}, {32767, 2.3f}};
// The pad the others replay: my yaw as the right stick that makes it, the rest waits for the next frames. While I aim it waits too: the heading and the pitch
// come from my STATE then, and a stick would turn the copy at the aim's own rate. A stick held on the controller goes first, unchanged.
void WireTurn(input::Pad& p) {
    std::lock_guard lock(g_wire_lock);
    if (input::GetScreen() != input::Screen::Play) { g_wire_x = 0.f; return; }
    if (input::Aiming()) return;
    if (std::abs(int(p.rx)) >= 8000) return;
    float full = g_wire_full > 0.0001f ? g_wire_full : 1.25f / 60.f, want = std::fabs(g_wire_x) / full;
    for (size_t i = std::size(kStickTurn); i-- > 0;) if (kStickTurn[i].turn <= want) {
        p.rx = g_wire_x < 0.f ? int16_t(-kStickTurn[i].stick) : kStickTurn[i].stick;
        g_wire_x -= std::copysign(kStickTurn[i].turn * full, g_wire_x);
        return;
    }
}
// Somebody in this match replays my pad and does not name a camera: a build before this one. It takes my facing only while its copy of me stands 2 cm or more off
// my STATE's place, and moves the copy only from 5 cm on: 3 cm lets it take every facing and moves nothing.
bool OldPeer() {
    if (OwnRec0()) return false;
    for (int i = 0; i < kNativeHumans; i++) if (IsRemote(i) && !BotSlot(i) && g_last_rx_msv[i] && Ms() - g_last_rx_msv[i] < 1500 && (!g_cam_word_ms[i] || Ms() - g_cam_word_ms[i] > 5000)) return true;
    return false;
}
// the bearing another player's camera ends this frame at; false = its owner names none (an older build, or its follow camera does not run)
bool CopyBearing(int port, float* bearing) {
    if (!g_enabled || !g_cfg_mouselook || port < 0 || port >= kNativeHumans || !IsRemote(port)) return false;
    uint16_t c = g_cam_play[port].load();
    if (!c || Ms() - g_last_rx_msv[port] > 1500) return false;
    *bearing = CamUnpack(c);
    return true;
}
void FilterPad(int port, input::Pad& p) {
    Init();
    if (!g_enabled && port > 0 && port < 4 && g_keep_conn[port]) p.connected = true;
    if (port == 0 && kernel::Current() != nullptr) {   // title/profile/desk states (autoboot + test rig)
        static uint32_t bs = 0xFFFFFFFF;
        uint32_t st = kernel::R32(SYM(CurrentState));
        if (st != bs) { bs = st; LOGR("boot state: %08X screen %d", st, int(input::GetScreen())); }
    }
    if (!g_enabled) { if (port == 0 && kernel::Current() != nullptr && OfflineCheats()) CheatPad(p); return; }   // playtest cheats offline
    bool game_thread = kernel::Current() != nullptr;  // the 250 ms port poller is no game update
    // one sample per game frame each way: the game's frame counter (0x65AA98), not the poll count, which differs
    // between ports and instances
    if (port == LocalPort() && g_dedicated && g_host && g_sess == 2 && input::GetScreen() == input::Screen::Play) {   // no player at a server, whatever is plugged in
        p.buttons = 0; std::memset(p.analog, 0, sizeof(p.analog)); p.lx = p.ly = p.rx = p.ry = 0;
    }
    uint32_t frame = kernel::R32(0x65AA98);
    static uint32_t sent_frame = 0xFFFFFFFF, played_frames[4] = {0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF};
    if (port == LocalPort()) {
        if (g_typing || Ms() < g_chat_block_until) {  // typing a chat line: the game gets no input
            p.buttons = 0;
            std::memset(p.analog, 0, sizeof(p.analog));
            p.lx = p.ly = p.rx = p.ry = 0;
            float ax, ay;
            input::TakeMouse(ax, ay);
        }
        if (g_bot) {
            static uint32_t bl = 0;
            DumpActors();
            if (Ms() - bl > 3000) { bl = Ms(); LOGR("net bot: screen %d duel_valid %d err %.2f dist %.1f frame %u", int(input::GetScreen()), int(g_duel_valid.load()), g_duel_err, g_duel_dist, frame); }
        }
        if (g_bot && input::GetScreen() == input::Screen::Play) BotPad(p);
        if (uint32_t sw = g_test_sw_at.load(); sw && input::GetScreen() == input::Screen::Play && Ms() >= sw) { if (Ms() - sw < 250) p.buttons |= 0x08; else { g_test_sw_at = 0; LOGR("test: NEXT WEAPON pressed (D-pad right)"); } }
        if (g_de_press && input::GetScreen() == input::Screen::Play) p.buttons |= 0x80;   // test (testdeadeye=2): the Dead Eye button = right thumb
        MacroInject(p, game_thread);
        if (game_thread) CheatPad(p);   // admin cheats: freeze / no clip / super jump read + own pad parts
        if (game_thread && g_test_start.load() > 0) { g_test_start--; p.buttons |= uint16_t(1u << 4); }   // autotest natpause: the game's own Start (pause) button
        if (game_thread) {
            // tell the others which screen/state we are on (once a second, also in menus)
            static uint32_t menu_ms = 0;
            uint8_t my_screen = uint8_t(input::GetScreen());
            uint32_t my_state = kernel::R32(SYM(CurrentState));
            if (Ms() - menu_ms > 700) {
                menu_ms = Ms();
                MenuPacket mp{};
                mp.magic = kMenuMagic; mp.slot = uint8_t(g_local); mp.screen = my_screen; mp.state = my_state; mp.pad_[0] = uint8_t(g_cfg_char + 1);
                Tx(&mp, sizeof(mp));
            }
            // the host's menu presses wait until every other player is on the same screen, and a press settles for a moment
            if (g_menu_gate && g_host && my_screen != uint8_t(input::Screen::Play)) {
                static uint32_t last_edge = 0;
                bool ok = true; std::string who;
                for (int i = 0; i < kNativeHumans; i++) {   // native menu lockstep: only the pad-replayed seats take part
                    if (i == g_local || !g_seen[i]) continue;
                    {   // a player who is gone (quit / crashed / left: silent for 12 s, the same rule as "left the match") is never waited for: the host's
                        // load screen waited for it for good when a client quit in the MATCH OVER countdown (the rule that marks it "left" runs on a thread
                        // that the load screen holds up) (gate 12/01 UIE11)
                        uint32_t quiet = QuietMs(i);
                        if (g_left[i].load() || quiet > 12000) {
                            static uint32_t told[kIds] = {}; if (Ms() - told[i] > 30000) { told[i] = Ms(); LOGR("net gate: not waiting for slot %d (%s): gone (silent %u ms)", i, NameOf(i).c_str(), quiet); }
                            continue;
                        }
                    }
                    bool fresh = Ms() - g_peer_menu_ms[i] < 3000;
                    if (fresh && g_peer_screen[i] == uint8_t(input::Screen::Play)) continue;   // already in the match: it cannot wait for us, we catch up
                    if (!fresh || g_peer_screen[i] != my_screen || g_peer_state[i] != my_state) { ok = false; who += (who.empty() ? "" : ", ") + NameOf(i); }
                }
                bool fg_ours = input::FgOurs();
                bool override_ = (fg_ours && input::AsyncDown(VK_LSHIFT)) || g_mp_active;
                bool settling = !(g_macro_on && g_macro_role == 1) && Ms() - last_edge < 900;
                bool blocked = !override_ && (!ok || settling);
                { static bool lb = false; bool nb = !override_ && !ok; if (nb != lb) { lb = nb; LOGR("net gate: %s%s (screen %d state %08X)", nb ? "WAITING for " : "released", nb ? who.c_str() : "", int(my_screen), my_state); } }
                g_gate_blocking = !override_ && !ok;
                g_gate_who = who;
                if (blocked) {
                    MacroUndo();
                    p.buttons = 0;
                    std::memset(p.analog, 0, sizeof(p.analog));
                    p.lx = p.ly = p.rx = p.ry = 0;
                } else if (p.buttons != 0) {
                    last_edge = Ms();
                }
            } else {
                g_gate_blocking = false;
            }
        }
        // the control run only: the mouse turns the local player through the right stick (mouse.cpp skips it)
        float mdx, mdy;
        if (!g_cfg_mouselook && game_thread && input::GetScreen() == input::Screen::Play && input::TakeMouse(mdx, mdy)) {
            auto clamp16 = [](float v) { return int16_t(v > 32767.f ? 32767 : v < -32767.f ? -32767 : v); };
            p.rx = clamp16(float(p.rx) + mdx * 700.f);
            p.ry = clamp16(float(p.ry) - mdy * 700.f);
        }
        if (game_thread && frame != sent_frame) {
            sent_frame = frame;
            input::Pad out = p;
            WireTurn(out);
            Send(out);
            DeathWatch(port);
        }
    } else if (IsRemote(port)) {
        std::lock_guard lock(g_lock);
        auto& g_queue = g_queues[port];
        auto& g_remote_pad = g_remote_pads[port];
        uint32_t& played_frame = played_frames[port];
        if (game_thread && frame != played_frame && !g_queue.empty()) {
            played_frame = frame;
            // far behind (a stall): skip ahead, keeping a couple of samples of slack
            // the skipped samples fold into the next one so no press (buttons, triggers = a shot) or turn is lost
            while (g_queue.size() > 8) {
                Sample d = g_queue.front();
                g_queue.pop_front();
                g_dropped++;
                Sample& n = g_queue.front();
                n.buttons |= d.buttons;
                for (int i = 0; i < 8; i++) if (d.analog[i] > n.analog[i]) n.analog[i] = d.analog[i];
                auto add16 = [](int16_t a, int16_t b) { int v = int(a) + int(b); return int16_t(v > 32767 ? 32767 : v < -32767 ? -32767 : v); };
                n.rx = add16(n.rx, d.rx);
                n.ry = add16(n.ry, d.ry);
            }
            {   // the packet of a sample carries the bearing of the frame before it: the next sample's is this frame's
                uint32_t seq = g_next_seqs[port] - uint32_t(g_queue.size()); uint16_t cam = 0;
                for (uint32_t k : {1u, 0u, 2u}) if (const CamAt& a = g_cam_ring[port][(seq + k) & 63]; a.cam && a.seq == seq + k) { cam = a.cam; break; }
                g_cam_play[port] = cam;
            }
            const Sample& s = g_queue.front();
            g_remote_pad.buttons = s.buttons;
            std::memcpy(g_remote_pad.analog, s.analog, 8);
            g_remote_pad.lx = s.lx;
            g_remote_pad.ly = s.ly;
            g_remote_pad.rx = s.rx;
            g_remote_pad.ry = s.ry;
            if (port < kNativeHumans) {   // G8: the timeline the pad replay plays (the place each sample carries)
                float jx = s.p[0] - g_play_cur[port][0], jy = s.p[1] - g_play_cur[port][1], jz = s.p[2] - g_play_cur[port][2];
                bool jumped = jx * jx + jy * jy + jz * jz > 25.f;   // the owner's place moved over 5 m in a frame (a new life / teleport): the timeline starts again
                std::memcpy(g_play_prev[port], g_play_cur[port], 12); std::memcpy(g_play_cur[port], s.p, 12);
                g_play_ms[port] = Ms(); g_play_n[port] = (s.p[0] == 0.f && s.p[1] == 0.f && s.p[2] == 0.f) ? 0 : jumped ? 1 : g_play_n[port] + 1;
            }
            MacroObserve(port, g_remote_pad);
            g_queue.pop_front();
            g_queue_len = uint32_t(g_queue.size());
            if (port < kNativeHumans) { g_play_next_ok[port] = !g_queue.empty(); if (!g_queue.empty()) std::memcpy(g_play_next[port], g_queue.front().p, 12); }
        }
        uint32_t last = g_last_rx_msv[port];
        p = (last && Ms() - last < 1500) ? g_remote_pad : input::Pad{};
        if ((g_hum_wake.load() >> port) & 1u) { p.analog[6] = 255; if ((Ms() / 150) % 2) p.analog[7] = 255; }   // G2: its owner is up and this copy still lies here: the button the game's respawn waits for
        if (g_sess == 1 && !g_macro_on && !DirectStartPending()) {   // in the room lobby (no match here yet) another player's pad is nobody's business: the host's presses walked a waiting player's own front end under the lobby (v32 gate O3: into the story's first chapter)
            bool any = p.buttons != 0; for (int i = 0; i < 8; i++) any = any || p.analog[i] > 128;
            static uint32_t told = 0;
            if (any && (!told || Ms() - told > 60000)) { told = Ms() | 1u; LOGR("net: a press from another player (port %d) is not passed to this game's menus while it waits in the room lobby", port); }
            p = input::Pad{};
        }
        p.connected = true;  // the network player keeps its port joined
    }
}

// match end (time limit) + the host's next-match countdown. Runs every frame BEFORE the menu can take the screen:
// it used to sit in the overlay drawing (skipped while a menu is open) and it only advanced with a map rotation,
// so with an empty rotation (the default: "the same map every match") a won match never ended (Deck 11/30).
bool RematchPending();
void MatchEndTick() {
    if (!ClientEnds() && g_match_start && g_clk_have.load()) {   // G7: a joined PC's match clock and its end are the host's
        uint32_t rx = g_clk_rx_ms.load(), hm = g_clk_host_ms.load(), now = Ms();
        if (rx && now - rx < 5000 && now - g_match_start > 2000) {   // (not in the first 2 s here: the word may be the last match's)
            if (hm) {   // 0 = the host has no clock (its own player never showed)
                uint32_t want = now - (hm + (now - rx));   // the host's start on this PC's clock
                int32_t off = int32_t(want - g_match_start);
                if (off > 1500 || off < -1500) LOGR("match: clock from the host: %u s into the match (this PC said %u s)", (hm + (now - rx)) / 1000u, (now - g_match_start) / 1000u);
                if (off > 250 || off < -250) g_match_start = want;
            }
            int w = g_host_winner.load();
            if (w != -1 && g_winner == -1) {
                g_winner = w;
                if (w >= 0 && w < kMaxSlots) { if (TeamsOn()) LOGR("match: the host ends the match, winner team %s (%d - %d)", TeamName(TeamOf(w)), TeamKills(0), TeamKills(1)); else LOGR("match: the host ends the match, winner %d (%s)", w, NameOf(w).c_str()); }
                else LOGR("match: the host ends the match, %s", w == -2 ? "a draw" : "ended by the host");
            }
        }
    }
    // v52: a 24/7 server with nobody in the room whose bots stopped fighting. Seen on the laptop server (v50): the last kill 5 minutes into a
    // Team Deathmatch, then no kill for 3 hours; the built-in modes have no time limit, so the room sat on that map for good. With no person in the room and no kill for 5 minutes
    // (dev srvidle=: seconds, for the test) the server ends the match the way a passed "next map" vote does (MATCH OVER, 12 s, the next map of the rotation).
    // Never while a person is in the room or its lobby. WHY the bots stop is not known (engine side); this is the server looking after itself.
    if (g_dedicated && g_host && g_sess == 2 && g_match_start && g_winner == -1) {
        uint32_t now = Ms(); bool person = false;
        for (int i = 0; i < kMaxSlots; i++) if (i != g_local && !BotSlot(i) && g_seen[i] && (QuietMs(i, now) < 20000 || BusyNow(i, now))) person = true;
        uint32_t idle = now - g_match_start;
        if (g_last_kill_ms && now - g_last_kill_ms < idle) idle = now - g_last_kill_ms;
        if (!person && idle > uint32_t(g_srv_idle_s) * 1000u) {
            if (!g_rotation.empty()) { g_rot_idx = (g_rot_idx + 1) % int(g_rotation.size()); g_map_pick = g_rotation[size_t(g_rot_idx)]; }
            g_winner = -3;
            LOGR("server: no kill for %u s and nobody in the room: this match is ended, next map %d", idle / 1000u, g_map_pick);
        }
    }
    if (g_rule_time > 0 && g_match_start && g_winner == -1 && ClientEnds()) {
        uint32_t el = Ms() - g_match_start;
        if (el >= uint32_t(g_rule_time) * 60000u) {
            uint32_t seats = 0;
            for (int i = 0; i < kMaxSlots; i++) if (i == g_local || g_seen[i] || BotSlot(i)) seats |= 1u << i;
            g_winner = TimeLimitWinner(g_kills, seats, TeamsOn());   // A4: teams: the team totals decide, not the best single player
            if (TeamsOn()) LOGR("match: time limit reached, winner %d (RED %d - BLUE %d)", g_winner, TeamKills(0), TeamKills(1));
            else LOGR("match: time limit reached, winner %d", g_winner);
        }
    }
    { static uint32_t lms_ms = 0; uint32_t t = Ms(); if (t - lms_ms > 1000) { lms_ms = t;
        const bool lobby = g_relay && g_join_slot >= 0; uint32_t pong = g_lobby_pong_ms;   // (pings go out every 5 s: 12 s = two of them lost)
        g_line_since = LineSince(g_line_since, !lobby || (g_room_ready && pong && Since(t, pong) < 12000), t);
        if (g_rule_lives > 0 && g_sess == 2 && g_match_start) LmsCheck(); } }   // O5: the last opponent can leave instead of dying
    { static int rot_prev_winner = -1; if (g_winner != rot_prev_winner) { rot_prev_winner = g_winner; g_winner_ms = 0; } }   // the 12 s run from the moment THIS match got its winner
    if (g_winner == -1) { g_winner_ms = 0; return; }
    if (!(g_host && g_local == g_host_slot && g_sess == 2 && (g_rot_auto || g_winner == -3))) return;
    if (RematchPending()) return;
    static bool srv_mode_done = false;
    if (!g_winner_ms) srv_mode_done = false;
    if (g_dedicated && g_winner_ms && Ms() - g_winner_ms >= 9000u && !srv_mode_done) { srv_mode_done = true; DedicatedNextMode(); }   // the next match's mode, told to everybody 3 s before it starts
    if (g_dedicated && g_winner_ms && Ms() - g_winner_ms >= 10000u) { static uint32_t rp = 0; if (Ms() - rp > 600) { rp = Ms(); DedicatedPushRules(); } }   // (one lost packet must not leave a player on the old rules)
    if (!g_winner_ms) { g_winner_ms = Ms(); LOGR("match over: next match in 12 s (%s)", g_winner == -3 ? "ended by the host" : g_rotation.empty() ? "same map, no rotation" : "map rotation"); }
    uint32_t el = Ms() - g_winner_ms;
    int nxt = (g_rotation.empty() || g_winner == -3) ? g_map_pick : g_rotation[size_t((g_rot_idx + 1) % int(g_rotation.size()))];
    if (el >= 12000u) {
        g_winner_ms = 0;
        if (g_winner == -3) LOGR("rematch: host-ended match, next match on the picked map %d", g_map_pick);
        else if (!g_rotation.empty()) {
            g_rot_idx = (g_rot_idx + 1) % int(g_rotation.size());
            g_map_pick = g_rotation[size_t(g_rot_idx)];
            LOGR("rotation: next map %d (index %d of %d)", g_map_pick, g_rot_idx, int(g_rotation.size()));
        } else LOGR("rotation: next match on the same map %d (no rotation)", g_map_pick);
        HostRematch();
    } else {
        char nb[96]; std::snprintf(nb, sizeof(nb), "Next match in %u s: %s", (12000u - el) / 1000u + 1, MapName(nxt));
        g_status = nb;
    }
}

void AmmoScanTick();
void DrawOverlay() {
    Init();
    CrashMemArm();
    if (g_ammoscan) AmmoScanTick();
    { static bool was_play = false; bool p = input::GetScreen() == input::Screen::Play; if (was_play && !p) g_scan_epoch++; was_play = p; }
    {   // kills decided elsewhere are applied here, on the UI thread (the one that reads the scores)
        std::deque<KillEv> q;
        { std::lock_guard lk(g_killq_lock); q.swap(g_killq); }
        for (auto& k : q) HandleKill(k.victim, k.killer, k.id);
    }
    MatchEndTick();
    MenuFrame();
    devtools::Draw();
    if (!g_enabled) return;
    if (g_scr != Scr::Closed && g_scr != Scr::Pause) return;  // the menu has the screen
    ChatDraw();
    const float S = HudS();
    if (g_hud.toasts) {   // toasts (+XP, level up): top centre
        std::lock_guard tl(g_toast_lock);
        ImDrawList* td = ImGui::GetForegroundDrawList();
        ImVec2 dsp = ImGui::GetIO().DisplaySize;
        uint32_t nowt = Ms();
        while (!g_toasts.empty() && nowt - g_toasts.front().ms > 6000) g_toasts.pop_front();
        float ty = dsp.y * 0.14f;
        for (auto& t : g_toasts) {
            float age = float(nowt - t.ms) / 1000.f, a = age < 4.5f ? 1.f : std::max(0.f, 1.f - (age - 4.5f) / 1.5f);
            float sc = (t.big ? 1.8f : 1.2f) * S;
            ImFont* fo = ImGui::GetFont();
            ImVec2 sz = ImGui::CalcTextSize(t.text.c_str()); sz.x *= sc; sz.y *= sc;
            ImVec2 p((dsp.x - sz.x) / 2, ty);
            td->AddRectFilled(ImVec2(p.x - 10, p.y - 4), ImVec2(p.x + sz.x + 10, p.y + sz.y + 4), HudA(IM_COL32(0, 0, 0, int(170 * a))), 6);
            td->AddText(fo, ImGui::GetFontSize() * sc, p, HudA(t.big ? IM_COL32(255, 215, 90, int(255 * a)) : IM_COL32(150, 255, 150, int(255 * a))), t.text.c_str());
            ty += sz.y + 12;
        }
    }
    uint32_t last = g_last_rx_ms;
    bool live = last && Ms() - last < 1500;
    char peers[96] = "";
    for (int i = 0; i < kMaxSlots; i++) {
        uint32_t l = g_last_rx_msv[i];
        if (i != g_local && g_seen[i]) {
            char t[16];
            std::snprintf(t, sizeof(t), " P%d%s", i + 1, Ms() - l < 1500 ? "+" : "-");
            std::strcat(peers, t);
        }
    }
    char text[400];
    std::snprintf(text, sizeof(text),
                  "RDR-Online %s | you = P%d, net = P%d%s | peer %s | rtt %u ms | tx %u rx %u | P%d pad %04X | state rx %u, P%d drift %.2f m (max %.2f)%s%s",
                  g_host ? "HOST" : "CLIENT", g_local + 1, g_remote + 1, peers, live ? "CONNECTED" : "waiting",
                  g_rtt.load(), g_tx.load(), g_rx.load(), g_remote + 1, unsigned(g_remote_buttons.load()),
                  g_state_rx.load(), g_remote + 1, double(g_drift.load()), double(g_drift_max.load()),
                  g_sync ? " | SYNC ON" : " | SYNC OFF", g_bot ? " | BOT PAD" : "");
    if (!g_debug) {
        std::snprintf(text, sizeof(text), "RDR-Online | %s (P%d) | %s | ping %u ms | %s%s | F1 help", NameOf(g_local).c_str(), g_local + 1, live ? "CONNECTED" : "waiting for the other player",
                      g_rtt.load(), g_lobby_code.empty() ? "room " : "room code ", g_lobby_code.empty() ? g_room_name.c_str() : g_lobby_code.c_str(), g_sync ? "" : " | SYNC OFF");
    }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImVec2 at(12, 12);
    // the rows under the status line move down with its text size (at 100% they sit where they always did)
    const float top_dy = g_hud.status ? ImGui::GetTextLineHeight() * (S - 1.f) : 0.f;
    if (g_hud.status || g_debug) {
        ImVec2 size = HSize(text, S);
        dl->AddRectFilled(ImVec2(at.x - 6, at.y - 4), ImVec2(at.x + size.x + 6, at.y + size.y + 4), HudA(IM_COL32(0, 0, 0, 170)), 4);
        HText(dl, at, live ? IM_COL32(120, 255, 120, 255) : IM_COL32(255, 200, 80, 255), text, S, g_hud.alpha);
    }
    // player list (top right): name, health, link state
    ImVec2 disp = ImGui::GetIO().DisplaySize;
    float lh = ImGui::GetTextLineHeight() + 2, y = 44 + top_dy;
    std::string rows_now; int rows_n = 0;   // what the roster shows, for the log (the rows are seats 0..7 only: a dedicated server, id kHouse, has none)
    for (int i = 0; i < kMaxSlots && g_hud.roster; i++) {
        if (i != g_local && !g_seen[i] && !BotSlot(i)) continue;
        char row[96];
        const char* nm = g_names[i][0] ? g_names[i] : "";
        float hp = -1.f, hm = -1.f;
        if (i == g_local) { hp = g_local_hp; hm = g_local_hpmax; }
        else if (BotSlot(i)) { uint32_t hc = g_bot_act[i] ? kernel::R32(g_bot_act[i] + 0x18) : 0; if (hc >= 0x80000000u && hc < 0x87FFFF00u) { hp = kernel::G<float>(hc + 0x10); hm = kernel::G<float>(hc + 0x14); } }
        else { std::lock_guard lock(g_lock); hp = g_remote_states[i].hp; hm = g_remote_states[i].hp_max; }
        bool up = i == g_local || BotSlot(i) || QuietMs(i) < 1500;
        bool gone = i != g_local && !BotSlot(i) && g_left[i].load();
        std::string nmv = BotSlot(i) ? NameOf(i) : (i == g_local ? (g_name.empty() ? "" : ChatClean(g_name.c_str(), kChatName - 1)) : std::string(nm)) + LvSuffix(i);
        if (hp >= 0) std::snprintf(row, sizeof(row), "P%d %-15s %3.0f/%.0f %s", i + 1, nmv.c_str(), double(hp), double(hm), gone ? "(left)" : up ? "" : "(lost)");
        else std::snprintf(row, sizeof(row), "P%d %-15s %s", i + 1, nmv.c_str(), gone ? "(left)" : up ? "" : "(lost)");
        ImVec2 sz = HSize(row, S);
        float x = disp.x - sz.x - 18;
        dl->AddRectFilled(ImVec2(x - 5, y - 1), ImVec2(x + sz.x + 5, y + sz.y + 1), HudA(IM_COL32(0, 0, 0, 150)), 3);
        HText(dl, ImVec2(x, y), up ? (TeamsOn() ? TeamCol(TeamOf(i)) : SlotCol(i)) : IM_COL32(150, 150, 150, 255), row, S, g_hud.alpha);
        y += (lh - 2) * S + 4;
        rows_now += (rows_n++ ? " | P" : "P") + std::to_string(i + 1) + " " + nmv;
    }
    { static std::string rows_said; static uint32_t rows_ms = 0;
      if (g_sess == 2 && (rows_now != rows_said || Ms() - rows_ms > 30000)) { rows_said = rows_now; rows_ms = Ms(); LOGR("roster: %d rows: %s%s", rows_n, rows_now.c_str(), g_host_slot == kHouse ? " (the room's host is a dedicated server: no row)" : ""); } }
    std::string tags_now;
    // name tags over the other players' heads: project through the local camera object
    if (g_tags && g_cam >= 0x80000000u && g_cam < 0x87FFFF00u && !g_typing) {
        const float* c = &kernel::G<float>(g_cam);  // c[1..3] right, c[4..6] up, c[7..9] back, c[10..12] position, c[14] fov
        float fov = c[14];
        if (fov > 0.2f && fov < 2.5f) {
            float t = std::tan(fov * 0.5f);
            for (int i = 0; i < kMaxSlots; i++) {
                if (i == g_local || (!g_seen[i] && !BotSlot(i)) || (!BotSlot(i) && QuietMs(i) > 3000)) continue;
                StatePacket st;
                if (BotSlot(i)) {
                    uint32_t ba = g_bot_act[i], hc = ba ? kernel::R32(ba + 0x18) : 0;
                    if (!ba) continue;
                    st = StatePacket{};
                    std::memcpy(st.m, kernel::HostPtr(ba + 0x28), 48);
                    st.hp = (hc >= 0x80000000u && hc < 0x87FFFF00u) ? kernel::G<float>(hc + 0x10) : -1.f;
                } else { std::lock_guard lock(g_lock); st = g_remote_states[i]; }
                float d[3] = {st.m[9] - c[10], st.m[10] + g_tag_dy - c[11], st.m[11] - c[12]};
                if (g_hud.tag_dist > 0 && d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > float(g_hud.tag_dist) * float(g_hud.tag_dist)) continue;
                float x = d[0] * c[1] + d[1] * c[2] + d[2] * c[3];
                float y = d[0] * c[4] + d[1] * c[5] + d[2] * c[6];
                float z = -(d[0] * c[7] + d[1] * c[8] + d[2] * c[9]);
                if (z < 0.6f) continue;
                float sx = 0.5f + 0.5f * (x / (z * t)) / (disp.x / disp.y) * g_tag_hfix;  // the camera's fov is the vertical angle
                float sy = 0.5f - 0.5f * (y / (z * t)) * g_tag_vfix;
                if (sx < -0.1f || sx > 1.1f || sy < -0.1f || sy > 1.1f) continue;
                if (g_hud.tag_aim && (std::fabs(sx - 0.5f) > 0.09f || std::fabs(sy - 0.5f) > 0.16f)) continue;   // the tag point (over the head) near the crosshair
                char tag[48];
                const char* tp = !TeamsOn() ? "" : TeamOf(i) == TeamOf(g_local) ? "[ALLY] " : "[ENEMY] ";
                if (st.hp >= 0 && g_hud.tag_hp) std::snprintf(tag, sizeof(tag), "%s%s%s  %.0f", tp, NameOf(i).c_str(), LvSuffix(i).c_str(), double(st.hp));
                else std::snprintf(tag, sizeof(tag), "%s%s%s", tp, NameOf(i).c_str(), LvSuffix(i).c_str());
                const float ts = float(g_hud.tag_size) / 100.f;
                ImVec2 sz = HSize(tag, ts);
                ImVec2 p(sx * disp.x - sz.x / 2, sy * disp.y - sz.y - 4);
                dl->AddRectFilled(ImVec2(p.x - 4, p.y - 1), ImVec2(p.x + sz.x + 4, p.y + sz.y + 1), HudA(IM_COL32(0, 0, 0, 150), g_hud.tag_alpha), 3);
                if (TeamsOn()) dl->AddRect(ImVec2(p.x - 4, p.y - 1), ImVec2(p.x + sz.x + 4, p.y + sz.y + 1), HudA(TeamCol(TeamOf(i)), g_hud.tag_alpha), 3, 0, 2.f);
                HText(dl, p, st.hp == 0.f ? IM_COL32(160, 160, 160, 255) : TeamsOn() ? TeamCol(TeamOf(i)) : SlotCol(i), tag, ts, g_hud.tag_alpha);
                tags_now += (tags_now.empty() ? "" : ", ") + std::to_string(i + 1) + " " + NameOf(i);
            }
        }
    }
    { static uint32_t tags_ms = 0; if (g_sess == 2 && g_tags && Ms() - tags_ms > 10000) { tags_ms = Ms(); LOGR("tags: drawn over seats [%s]", tags_now.c_str()); } }
    if (g_hud.lobby && g_relay && g_lobby && !g_room_name.empty()) {
        std::string ls = "Lobby: " + g_lobby_state + (g_lobby_code.empty() ? "" : "   room code " + g_lobby_code) + (g_lobby_rtt ? "   relay ping " + std::to_string(g_lobby_rtt.load()) + " ms" : "");
        ImVec2 sz = HSize(ls.c_str(), S);
        const float by = disp.y - 6 - std::max(20.f, sz.y + 4);
        dl->AddRectFilled(ImVec2(disp.x - sz.x - 22, by), ImVec2(disp.x - 8, disp.y - 6), HudA(IM_COL32(0, 0, 0, 140)), 3);
        HText(dl, ImVec2(disp.x - sz.x - 15, by + 2), g_lobby_state == "in room" ? IM_COL32(140, 230, 140, 255) : IM_COL32(255, 200, 100, 255), ls.c_str(), S, g_hud.alpha);
    }
    if (g_help) {
        const char* lines[] = {
            "RDR-Online help (F1 closes)",
            "",
            "T          type a chat message, Enter sends, Esc cancels",
            "Tab        hold for the scoreboard",
            "F1         this help        F2   name tags on/off        F5-F8  quick chat",
            "HUD        SETTINGS > HUD OPTIONS (main menu or pause menu): hide, resize or dim each piece",
            "Shift      (host, in menus) go on without waiting for the others",
            "Fire = LMB or K    Aim/draw = RMB or L    (everything else is the game's own)",
            "",
            "Rules (host's): see rdr-online.ini next to RDR.exe",
        };
        float w = 600, h = 20 + float(sizeof(lines) / sizeof(lines[0])) * lh + 80;
        ImVec2 p((disp.x - w) / 2, disp.y * 0.18f);
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), IM_COL32(0, 0, 0, 215), 6);
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), IM_COL32(255, 220, 120, 255), 6);
        float ty = p.y + 10;
        for (const char* l : lines) { dl->AddText(ImVec2(p.x + 14, ty), l == lines[0] ? IM_COL32(255, 220, 120, 255) : IM_COL32(235, 235, 235, 255), l); ty += lh; }
        char r[200];
        std::snprintf(r, sizeof(r), "Now: first to %d kills, time limit %d min, max health %.0f, damage x%.2f", g_rule_kills, g_rule_time, g_rule_hp > 0 ? double(g_rule_hp) : 150.0, double(g_rule_dmg));
        dl->AddText(ImVec2(p.x + 14, ty), IM_COL32(180, 230, 255, 255), r); ty += lh;
        std::snprintf(r, sizeof(r), "Room: %s   code %s   you are P%d (%s)", g_room_name.c_str(), g_lobby_code.empty() ? "-" : g_lobby_code.c_str(), g_local + 1, g_host ? "host" : "joined");
        dl->AddText(ImVec2(p.x + 14, ty), IM_COL32(180, 230, 255, 255), r); ty += lh;
        {
            std::lock_guard lk(g_prof_lock);
            if (!g_profile_line.empty()) dl->AddText(ImVec2(p.x + 14, ty), IM_COL32(255, 220, 140, 255), g_profile_line.c_str());
        }
    }
    if (g_gate_blocking) {
        std::string m = "Waiting for " + g_gate_who + " to reach the same screen (hold Left Shift to go anyway)";
        ImVec2 sz = ImGui::CalcTextSize(m.c_str());
        ImVec2 p((disp.x - sz.x) / 2, disp.y - 60);
        dl->AddRectFilled(ImVec2(p.x - 10, p.y - 6), ImVec2(p.x + sz.x + 10, p.y + sz.y + 6), IM_COL32(120, 70, 0, 225), 6);
        dl->AddText(p, IM_COL32(255, 255, 255, 255), m.c_str());
    }
    // scoreboard (Tab held), winner banner. The kill feed is drawn with the chat (ChatDraw).
    {
        bool tab = g_force_sb || (input::RigOn() ? input::AsyncDown(VK_TAB) : (GetForegroundWindow() && (GetAsyncKeyState(VK_TAB) & 0x8000)));
        const bool timer_on = g_hud.timer && g_rule_time > 0 && g_match_start && g_winner == -1;
        float ty0 = 42 + top_dy;
        if (timer_on) {
            uint32_t left = uint32_t(g_rule_time) * 60 - (Ms() - g_match_start) / 1000;
            char tt[24]; std::snprintf(tt, sizeof(tt), "TIME %u:%02u", left / 60, left % 60);
            ImVec2 sz = HSize(tt, S);
            dl->AddRectFilled(ImVec2((disp.x - sz.x) / 2 - 6, ty0), ImVec2((disp.x + sz.x) / 2 + 6, ty0 + 2 + sz.y), HudA(IM_COL32(0, 0, 0, 160)), 3);
            HText(dl, ImVec2((disp.x - sz.x) / 2, ty0 + 1), left < 30 ? IM_COL32(255, 120, 120, 255) : IM_COL32(255, 255, 255, 255), tt, S, g_hud.alpha);
            ty0 += 2 + sz.y + 6;
        }
        if (g_hud.teamscore && TeamsOn() && g_match_start) {   // team deathmatch: the team score is always on screen
            char ts[64]; std::snprintf(ts, sizeof(ts), "RED %d  -  %d BLUE", TeamKills(0), TeamKills(1));
            char tl[48]; std::snprintf(tl, sizeof(tl), "You are on team %s", TeamName(TeamOf(g_local)));
            ImVec2 sz = HSize(ts, S), sl = HSize(tl, S);
            float ty = ty0;
            float tx = (disp.x - sz.x) / 2;
            dl->AddRectFilled(ImVec2(tx - 8, ty), ImVec2(tx + sz.x + 8, ty + sz.y + sl.y + 4), HudA(IM_COL32(0, 0, 0, 170)), 3);
            char r1[16], b1[16]; std::snprintf(r1, sizeof(r1), "RED %d", TeamKills(0)); std::snprintf(b1, sizeof(b1), "%d BLUE", TeamKills(1));
            HText(dl, ImVec2(tx, ty + 1), TeamCol(0), r1, S, g_hud.alpha);
            HText(dl, ImVec2(tx + sz.x - HSize(b1, S).x, ty + 1), TeamCol(1), b1, S, g_hud.alpha);
            HText(dl, ImVec2((disp.x - HSize("-", S).x) / 2, ty + 1), IM_COL32(255, 255, 255, 255), "-", S, g_hud.alpha);
            HText(dl, ImVec2((disp.x - sl.x) / 2, ty + sz.y + 2), TeamCol(TeamOf(g_local)), tl, S, g_hud.alpha);
            static int lg_r = -1, lg_b = -1;
            if (TeamKills(0) != lg_r || TeamKills(1) != lg_b) { lg_r = TeamKills(0); lg_b = TeamKills(1); LOGR("teams: score RED %d - %d BLUE (I am %s)", lg_r, lg_b, TeamName(TeamOf(g_local))); }
        }
        if ((tab && g_hud.scoreboard) || g_winner != -1) {   // MATCH OVER always shows
            int rows = 1;
            for (int i = 0; i < kMaxSlots; i++) if (i == g_local || g_seen[i] || BotSlot(i)) rows++;
            { static uint32_t sb_ms = 0; if (g_winner != -1 && Ms() - sb_ms > 15000) { sb_ms = Ms(); std::string nm; for (int i = 0; i < kMaxSlots; i++) if (i == g_local || g_seen[i] || BotSlot(i)) nm += (nm.empty() ? "" : " | ") + NameOf(i) + " " + std::to_string(g_kills[i]) + "/" + std::to_string(g_deaths[i]);
              LOGR("scoreboard: match over, %d fighter rows: %s", rows - 1, nm.c_str()); } }   // the rows are seats 0..7 only (a dedicated server has none)
            if (TeamsOn()) rows += 2;   // one header row per team
            if (g_winner != -1) rows++;   // 'Next match in N s'
            float w = 360, h = 30 + rows * lh + 8;
            ImVec2 p((disp.x - w) / 2, disp.y * 0.25f);
            dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), IM_COL32(0, 0, 0, 200), 6);
            dl->AddRect(p, ImVec2(p.x + w, p.y + h), IM_COL32(255, 220, 120, 255), 6);
            float ry = p.y + 6;
            char hd[96];
            if (g_winner == -3) std::snprintf(hd, sizeof(hd), "MATCH OVER - ended by the host");
            else if (g_winner >= 0 && TeamsOn()) std::snprintf(hd, sizeof(hd), "MATCH OVER - %s TEAM WINS %d - %d", TeamName(TeamOf(g_winner)), TeamKills(TeamOf(g_winner)), TeamKills(1 - TeamOf(g_winner)));
            else if (g_winner == -2) std::snprintf(hd, sizeof(hd), "MATCH OVER - DRAW (time up)");
            else if (g_winner >= 0 && g_rule_time > 0 && (g_rule_kills <= 0 || g_kills[g_winner] < g_rule_kills)) std::snprintf(hd, sizeof(hd), "MATCH OVER - %s WINS (time up)", NameOf(g_winner).c_str());
            else if (g_winner >= 0) std::snprintf(hd, sizeof(hd), "MATCH OVER - %s WINS (first to %d)", NameOf(g_winner).c_str(), g_rule_kills);
            else if (g_rule_kills > 0) std::snprintf(hd, sizeof(hd), "SCOREBOARD (first to %d)", g_rule_kills);
            else std::snprintf(hd, sizeof(hd), "SCOREBOARD");
            dl->AddText(ImVec2(p.x + 12, ry), IM_COL32(255, 220, 120, 255), hd);
            {   // the next-match countdown on the MATCH OVER screen itself (host: its real timer; clients: from when they saw the match end)
                static uint32_t seen_end = 0; static int seen_w = -1;
                if (g_winner != seen_w) { seen_w = g_winner; seen_end = g_winner != -1 ? Ms() : 0; }
                uint32_t t0 = (g_host && g_local == g_host_slot && g_winner_ms) ? g_winner_ms : seen_end;
                if (g_winner != -1 && t0 && g_sess == 2 && Ms() - t0 < 12000u) {
                    char cd[48]; std::snprintf(cd, sizeof(cd), "Next match in %u s", (12000u - (Ms() - t0)) / 1000u + 1);
                    ImVec2 cs = ImGui::CalcTextSize(cd);
                    (void)cs; ry += lh; dl->AddText(ImVec2(p.x + 12, ry), IM_COL32(255, 255, 255, 255), cd);
                    static uint32_t lg = 0; uint32_t sec = (Ms() - t0) / 1000u; if (sec != lg) { lg = sec; if (sec == 0 || sec % 4 == 0) LOGR("hud: %s on the MATCH OVER screen", cd); }
                }
            }
            ry += lh + 4;
            dl->AddText(ImVec2(p.x + 12, ry), IM_COL32(180, 180, 180, 255), "Player");
            dl->AddText(ImVec2(p.x + 220, ry), IM_COL32(180, 180, 180, 255), "Kills");
            dl->AddText(ImVec2(p.x + 290, ry), IM_COL32(180, 180, 180, 255), "Deaths");
            ry += lh;
            int order[kMaxSlots + 2], no = 0;   // teams: RED header, red rows, BLUE header, blue rows (-1/-2 = team header)
            if (TeamsOn()) { for (int t = 0; t < 2; t++) { order[no++] = -1 - t; for (int i = 0; i < kMaxSlots; i++) if (TeamOf(i) == t) order[no++] = i; } }
            else for (int i = 0; i < kMaxSlots; i++) order[no++] = i;
            for (int oi = 0; oi < no; oi++) {
                int i = order[oi];
                if (i < 0) {
                    int t = -1 - i; char th[64];
                    std::snprintf(th, sizeof(th), "%s TEAM  %d kills%s", TeamName(t), TeamKills(t), g_rule_kills > 0 ? "" : "");
                    dl->AddText(ImVec2(p.x + 12, ry), TeamCol(t), th);
                    ry += lh;
                    continue;
                }
                if (i != g_local && !g_seen[i] && !BotSlot(i)) continue;
                char a[64], b[16], c[16];
                std::snprintf(a, sizeof(a), "P%d %s%s", i + 1, NameOf(i).c_str(), LvSuffix(i).c_str());
                std::snprintf(b, sizeof(b), "%d", g_kills[i]);
                std::snprintf(c, sizeof(c), "%d", g_deaths[i]);
                ImU32 rc = TeamsOn() ? TeamCol(TeamOf(i)) : SlotCol(i);
                dl->AddText(ImVec2(p.x + (TeamsOn() ? 24 : 12), ry), rc, a);
                dl->AddText(ImVec2(p.x + 220, ry), rc, b);
                dl->AddText(ImVec2(p.x + 290, ry), rc, c);
                ry += lh;
            }
        }
    }
    // build mismatch: a peer reports another net version, or datagrams arrive but every one is rejected
    static uint32_t bad_seen = 0;
    bool mismatch = false;
    for (int i = 0; i < kIds; i++) if (i != g_local && g_peer_ver[i] && g_peer_ver[i] != kVersion) mismatch = true;
    if (!live && g_bad.load() > bad_seen + 30) mismatch = true;
    if (live) bad_seen = g_bad.load();
    bool data_bad = false;
    for (int i = 0; i < kIds; i++) if (i != g_local && g_peer_ver[i] == kVersion && g_peer_data[i] && DataHash() && g_peer_data[i] != DataHash()) data_bad = true;
    if (data_bad && !mismatch) {
        const char* m = "DATA MISMATCH: the other player's game files (swat.dat / front.dat) differ from yours. Weapon stats and menus may not match.";
        ImVec2 sz = ImGui::CalcTextSize(m);
        ImVec2 p((disp.x - sz.x) / 2, disp.y * 0.4f);
        dl->AddRectFilled(ImVec2(p.x - 10, p.y - 8), ImVec2(p.x + sz.x + 10, p.y + sz.y + 8), IM_COL32(140, 90, 0, 220), 6);
        dl->AddText(p, IM_COL32(255, 255, 255, 255), m);
    }
    if (mismatch) {
        const char* m = "BUILD MISMATCH: the other player runs a different RDR-Online version. Both need the same release.";
        ImVec2 sz = ImGui::CalcTextSize(m);
        ImVec2 p((disp.x - sz.x) / 2, disp.y * 0.4f);
        dl->AddRectFilled(ImVec2(p.x - 10, p.y - 8), ImVec2(p.x + sz.x + 10, p.y + sz.y + 8), IM_COL32(120, 0, 0, 220), 6);
        dl->AddText(p, IM_COL32(255, 255, 255, 255), m);
    }
}

}  // namespace net

// ---- game side: the player controllers, from the PlayerLook hook (mouse.cpp) ----
namespace net {
namespace {
constexpr uint32_t kPlayerPad = 0x894, kPadPort = 0x4, kPlayerParts = 0xC, kPartsMover = 0x74;
uint32_t g_ctrl[4] = {};   // indexed by NATIVE port (record), never by slot directly: use CtrlOfSlot / SlotOfNative (PLAYERS-RE s11 step 1; identity until the per-PC permutation exists)
inline int NativeOfSlot(int slot) { if (OwnRec0()) return slot == g_local ? 0 : -1; return slot >= 0 && slot < kNativeHumans ? slot : -1; }
inline int SlotOfNative(int port) { if (OwnRec0()) return port == 0 ? g_local : -1; return port >= 0 && port < kNativeHumans ? port : -1; }
inline uint32_t CtrlOfSlot(int slot) { int n = NativeOfSlot(slot); return n >= 0 ? g_ctrl[n] : PupSlot(slot) ? g_bot_act[slot] : 0; }
struct Snap { uint32_t addr = 0; uint8_t bytes[0x1000]; };
Snap g_snap[4][16];
uint32_t g_probe_ms = 0;
void ProbeDiff(int port, int which, uint32_t addr, uint32_t len) {
    Snap& s = g_snap[port][which];
    uint8_t now[0x1000];
    std::memcpy(now, kernel::HostPtr(addr), len);
    if (s.addr == addr) {
        std::string out;
        int n = 0;
        for (uint32_t o = 0; o + 4 <= len && n < 24; o += 4) {
            float a, b;
            std::memcpy(&a, s.bytes + o, 4);
            std::memcpy(&b, now + o, 4);
            {   // integer view too (ammo counters): small non-negative ints that changed by a little
                int32_t ia, ib; std::memcpy(&ia, s.bytes + o, 4); std::memcpy(&ib, now + o, 4);
                if (ia != ib && ia >= 0 && ia < 3000 && ib >= 0 && ib < 3000 && ia - ib <= 12 && ib - ia <= 12 && n < 24) {
                    char t[64]; std::snprintf(t, sizeof(t), " i+%X:%d>%d", o, ia, ib); out += t; n++;
                    continue;
                }
            }
            if (!(std::fabs(a) < 20000.f && std::fabs(b) < 20000.f) || std::fabs(a - b) < 0.05f) continue;
            char t[64];
            std::snprintf(t, sizeof(t), " +%X:%.2f>%.2f", o, a, b);
            out += t;
            n++;
        }
        if (n) LOGR("net probe port %d %s %08X:%s", port, which ? "mover" : "ctrl", addr, out.c_str());
    }
    s.addr = addr;
    std::memcpy(s.bytes, now, len);
}
}  // namespace
namespace {
// Deaths. A killed player's controller is no longer looked at (OnPlayerLook stops), so its hp never reaches our state packets there.
// Called once per game frame from the local pad poll: (1) the local player's dead controller keeps reporting hp 0 to the others;
// (2) the HOST turns "a player's reported hp reached 0" into the one authoritative kill event.
std::atomic<uint32_t> g_pk_dropmask{0};   // host: remote humans that just died: their cowboy drops like any other (the game thread calls the native kill drop)
void SendKill(int victim, int killer) {
    if (g_enabled && g_local == g_host_slot && g_rule_powerups > 0 && victim >= 0 && victim < kMaxSlots && victim != g_local && !BotSlot(victim)) g_pk_dropmask |= 1u << victim;
    // (SYNC-AUDIT G5): a bot killed by a JOINED player died through the bare TakeDamage of that player's request (TakeBotHit), not through the game's
    // TakeHit, so the game's own kill drop (called inside TakeHit) never ran: no power-up from any kill of a joined player (on a dedicated server: of anybody).
    // The host rolls the same native drop for that bot here (the pump calls 0x138E20 on its controller; its one-drop-per-death guard stops a second one).
    if (g_enabled && g_cfg_botdrop && g_local == g_host_slot && g_rule_powerups > 0 && BotSlot(victim) && !PupSlot(victim) && killer >= 0 && killer < kMaxSlots && killer != g_local && !BotSlot(killer)) {
        g_pk_dropmask |= 1u << victim; ++g_botdrop_asked;
        LOGR("kill drop: bot %d was killed by joined player %d: the host asks the game's drop for it (#%u)", victim, killer, g_botdrop_asked);
    }
    KillPacket kp{};
    kp.magic = kKillMagic; kp.src = uint8_t(g_host_slot); kp.victim = uint8_t(victim); kp.killer = killer < 0 ? 255 : uint8_t(killer);
    static uint32_t kid = 0; kp.id = (Ms() & 0xFFFFFF) * 8 + (++kid & 7) + 1;
    g_last_kill = kp; g_last_kill_ms = Ms();
    { uint32_t k = g_kill_ring_at++ & 3; g_kill_ring[k] = kp; g_kill_ring_ms[k] = Ms(); }
    { std::lock_guard lk(g_killq_lock); g_killq.push_back({victim, killer, kp.id}); }
    Tx(&kp, sizeof(kp));
}
}  // namespace (the block below holds functions other files call)
// v43: a bot's SHOTS are its owner's too. Until v43 the BOTS packet carried place and health only,
// so every copy of a bot ran its own AI trigger: it fired at whoever its own brain picked, whenever it liked (harmless here), while the host's real shots
// arrived as bare numbers: tracers and muzzle flashes that matched no damage. Read in the game (engine ATLAS "Guns: who fires"): every shot of every gun goes
// through Gun::PullTrigger sub_0015CF70 (thiscall gun, FireParams*; ret 4; the request) and then Gun::Discharge sub_0015C890 (thiscall gun; one call = one
// shot: sound, bullets, callbacks). gun+0x14 = the controller that holds it. An AI's enemy is [brain+0x1A0] (brain = [ctrl+0x158]) = that actor + 0x5C.
//   host:   counts the Discharges of each bot (a byte that wraps) and reads its brain's target; both ride the two spare bytes of the bot's BOTS entry,
//           and bit 1 of `alive` says "this host sends them" (an older host sends 0 there: its copies keep their own trigger).
//   client: a copy's own PullTrigger is refused; for every shot the host counted, this PC pulls the copy's trigger itself, aimed at the place of the
//           target the host named (TakeBotShot, game thread), and the copy's brain is given the same target so its body aims there too.
// dev botfire=0 / bottarget=0 = the old way (control runs of suite SY).
uint8_t g_bf_host[kIds] = {};                      // host: shots each bot fired (wraps)
uint32_t g_bf_host_n = 0;                               // host: all of them (log)
bool g_bf_hostsends = true;                             // client: the host's packets carry shots + targets. TRUE from the start (v48): every host this build can talk to sends them (wire version 9+), and waiting for the first packet let the copies fire by their own AI for the seconds a server reloads after a join (v48 gate SF2: 16 such shots)
bool g_bf_have[kIds] = {}; uint8_t g_bf_seen[kIds] = {}, g_bf_tgt[kIds] = {};
int g_bf_due[kIds] = {}; uint32_t g_bf_due_ms[kIds] = {};
bool g_bf_forced = false;                               // game thread: the pull that runs now is ours
struct BfTpl { bool have = false; uint8_t p[0x38]; }; BfTpl g_bf_tpl[kIds];   // the fire parameters the copy's own AI last asked with (damage class etc. are the game's)
uint32_t g_bf_let = 0, g_bf_pulled = 0;
uint32_t g_bf_gun[kIds] = {};   // client: the gun each bot copy last pulled / fired (class table 0x3DC91C, gun + 0x14 = its controller)
uint32_t g_bf_said = 0, g_bf_fired = 0, g_bf_blocked = 0, g_bf_lost = 0, g_bf_own = 0, g_bf_tset = 0, g_bf_tsame = 0, g_bf_tdiff = 0;
static bool BfLive(uint32_t a) {   // in the level's actor table
    if (a < 0x80000000u || a >= 0x87FFF000u) return false;
    uint32_t n = kernel::R32(0x67592C);
    for (uint32_t i = 0; i < n && i < 16; i++) if (kernel::R32(0x675930 + 4 * i) == a) return true;
    return false;
}
static uint32_t ActorOfSlot(int s) {   // the body of slot s on this PC (the reverse of SlotOfPtr)
    if (s < 0 || s >= kMaxSlots) return 0;
    if (s == g_local) return LocalController();
    if ((BotSlot(s) || PupSlot(s)) && g_bot_act[s]) return g_bot_act[s];
    return CtrlOfSlot(s);
}
static uint32_t BrainOf(uint32_t ctrl) {   // an AI controller's brain (class tables 0x3D4590 / 0x3D4370), 0 = none
    uint32_t b = InG(ctrl) ? kernel::R32(ctrl + 0x158) : 0;
    uint32_t vt = InG(b) ? kernel::R32(b) : 0;
    return (vt == 0x3D4590u || vt == 0x3D4370u) ? b : 0;
}
static int BotCopySlot(uint32_t ctrl) {   // client: the bot whose copy this controller is, -1 = not one
    if (!g_enabled || g_local == g_host_slot || !g_bot_mask || !ctrl) return -1;
    for (int i = 0; i < kMaxSlots; i++) if (BotSlot(i) && !PupSlot(i) && g_bot_act[i] == ctrl) return i;
    return -1;
}
static int PupFireSlot(uint32_t ctrl) {   // G9: the person whose puppet this controller is, -1 = not one
    if (!g_enabled || !g_cfg_pupfire || !g_cfg_pupauth || !g_pup_mask || !ctrl) return -1;
    for (int i = 0; i < kMaxSlots; i++) if (PupSlot(i) && i != g_local && g_bot_act[i] == ctrl) return i;
    return -1;
}
// hook on Gun::Discharge (one shot leaves a gun)
void GunDischarge(uint32_t gun) {
    if (!g_enabled || g_sess != 2 || !InG(gun)) return;
    uint32_t own = kernel::R32(gun + 0x14);
    if (own && own == LocalController()) { ++g_my_shots; return; }   // G9: my own shot (my STATE carries the count)
    if (int p = PupFireSlot(own); p >= 0) {   // G9: a person's puppet fired here
        if (g_bf_forced || g_bf_due[p] > 0) { ++g_pf_fired; if (g_bf_due[p] > 0) { --g_bf_due[p]; g_bf_due_ms[p] = Ms(); } }
        else ++g_pf_own;
        return;
    }
    if (!g_bot_mask) return;
    if (g_local == g_host_slot) {
        for (int i = 0; i < kMaxSlots; i++) if (BotSlot(i) && !PupSlot(i) && g_bot_act[i] == own) { ++g_bf_host[i]; ++g_bf_host_n; return; }
        return;
    }
    int s = BotCopySlot(own);
    if (s < 0) return;
    if (g_bf_forced || (g_bf_hostsends && g_cfg_botfire)) { ++g_bf_fired; if (g_bf_due[s] > 0) { --g_bf_due[s]; g_bf_due_ms[s] = Ms(); } }
    else ++g_bf_own;   // the copy's own AI fired (old way)
}
// hook on Gun::PullTrigger: true = refused here (a bot copy's own trigger; the host's count pulls it)
bool GunPullBlocked(uint32_t gun, uint32_t params) {
    if (g_bf_forced || !InG(gun)) return false;
    uint32_t own = kernel::R32(gun + 0x14);
    int s = g_cfg_botfire && g_bf_hostsends ? BotCopySlot(own) : -1;
    bool pup = false;
    if (s < 0) { s = PupFireSlot(own); pup = s >= 0; }   // G9: a person's puppet: the same rule with its owner's shot count
    if (s < 0) return false;
    if (pup && g_bf_due[s] <= 0) { ++g_pf_refused; g_bf_gun[s] = gun; if (InG(params)) { std::memcpy(g_bf_tpl[s].p, kernel::HostPtr(params), 0x38); g_bf_tpl[s].have = true; } return true; }
    g_bf_gun[s] = gun;
    if (InG(params)) { std::memcpy(g_bf_tpl[s].p, kernel::HostPtr(params), 0x38); g_bf_tpl[s].have = true; }
    if (g_bf_due[s] > 0) { ++g_bf_let; return false; }   // the host's bot has fired a shot this copy has not: its own pull (its own aim at the target the host named) is that shot
    ++g_bf_blocked;
    return true;
}
// game thread (state hook): the next shot the host's bot fired and its copy here has not: the copy's controller, FireParams to pull with, the aim point
bool TakeBotShot(int* from, uint32_t* ctrl, uint32_t* gun, uint8_t* params, float* aim, uint32_t* victim) {
    bool bots_ok = g_local != g_host_slot && g_cfg_botfire && g_bf_hostsends, pups_ok = g_cfg_pupfire && g_cfg_pupauth && g_pup_mask;   // G9: puppets on every PC
    if (!g_enabled || g_sess != 2 || (!bots_ok && !pups_ok)) return false;
    for (int s = *from; s < kMaxSlots; s++) {
        if (g_bf_due[s] <= 0) continue;
        bool pup = PupSlot(s) && s != g_local;
        if (pup ? !pups_ok : (!bots_ok || !BotSlot(s))) continue;
        uint32_t a = pup || (BotSlot(s) && !PupSlot(s)) ? g_bot_act[s] : 0, h = BfLive(a) ? kernel::R32(a + 0x18) : 0;
        bool up = InG(h) && kernel::G<float>(h + 0x10) > 0.01f;
        if (!up || Ms() - g_bf_due_ms[s] > 1500) { g_bf_lost += uint32_t(g_bf_due[s]); g_bf_due[s] = 0; continue; }   // its copy is down, or the gun would not fire for 1.5 s: given up, counted
        if (Ms() - g_bf_due_ms[s] < 200) continue;   // first its own AI's pull (GunPullBlocked lets it through); ours only when that did not come
        uint32_t g = g_bf_gun[s];
        if (!InG(g) || kernel::R32(g) != 0x3DC91Cu || kernel::R32(g + 0x14) != a || !InG(kernel::R32(g + 0xD0))) continue;   // no gun known for this life yet: its AI has not pulled one
        *from = s + 1; *ctrl = a; *gun = g; ++g_bf_pulled;
        if (g_bf_tpl[s].have) std::memcpy(params, g_bf_tpl[s].p, 0x38); else { std::memset(params, 0, 0x38); float f = 20.f; std::memcpy(params + 0x34, &f, 4); }
        params[0] = 0;   // no draw delay: the host's bot has fired already
        int t = int(g_bf_tgt[s]) - 1; uint32_t ta = t >= 0 && t != s ? ActorOfSlot(t) : 0;
        *victim = 0; aim[0] = aim[1] = aim[2] = 0.f;
        if (BfLive(ta)) { *victim = ta; aim[0] = kernel::G<float>(ta + 0x4C); aim[1] = kernel::G<float>(ta + 0x50) + 1.2f; aim[2] = kernel::G<float>(ta + 0x54); }
        return true;
    }
    return false;
}
void BotShotBegin() { g_bf_forced = true; }
void BotShotEnd() { g_bf_forced = false; }
// host, BotTick: the target of a bot's brain as a seat (+1; 0 = none / not a seat)
static uint8_t BotTargetOf(uint32_t a, int self) {
    uint32_t b = BrainOf(a), t = b ? kernel::R32(b + 0x1A0) : 0;
    if (!InG(t) || t < 0x5Cu + 0x80000000u) return 0;
    uint32_t ta = t - 0x5C;
    for (int i = 0; i < kMaxSlots; i++) if (i != self && ActorOfSlot(i) == ta) return uint8_t(i + 1);
    return 0;
}
// client, BotTick: what the host's packet says of a bot's shots + target (e = its entry, the copy is up and followed)
static void BotFireRx(int s, uint32_t a, uint8_t fc, uint8_t tgt) {
    if (!g_bf_have[s]) { g_bf_have[s] = true; g_bf_seen[s] = fc; }
    else if (uint8_t d = uint8_t(fc - g_bf_seen[s]); d) {
        g_bf_seen[s] = fc;
        if (d < 60) { g_bf_said += d; if (g_bf_due[s] <= 0) g_bf_due_ms[s] = Ms(); g_bf_due[s] = std::min(g_bf_due[s] + int(d), 6); }   // 60+: a gap in the packets, not shots to replay
    }
    g_bf_tgt[s] = tgt;
    if (!g_cfg_bottarget || !tgt) return;
    int t = int(tgt) - 1; uint32_t ta = t != s ? ActorOfSlot(t) : 0, b = BrainOf(a);
    if (!b || !BfLive(ta)) return;
    uint32_t th = kernel::R32(ta + 0x18);
    if (!InG(th) || kernel::G<float>(th + 0x10) <= 0.01f) return;   // a dead target is not given: the brain's own "still valid?" test would drop it and pick again
    uint32_t cur = kernel::R32(b + 0x1A0);
    if (cur == ta + 0x5C) { ++g_bf_tsame; return; }
    ++g_bf_tdiff;
    kernel::W32(b + 0x1A0, ta + 0x5C); ++g_bf_tset;
}
// G9, BotTick (every PC): a person's puppet: the owner's shot count (4 bits) from its STATE, and its target = the actor nearest the owner's aim line
static void PupFireRx(int s, uint32_t a, const StatePacket& rs) {
    uint8_t fc = uint8_t(rs.pad_[0] >> 4);
    if (!g_bf_have[s]) { g_bf_have[s] = true; g_bf_seen[s] = fc; }
    else if (uint8_t d = uint8_t((fc - g_bf_seen[s]) & kShotBits); d) {
        g_bf_seen[s] = fc;
        if (d < kShotGap) { g_pf_said += d; if (g_bf_due[s] <= 0) g_bf_due_ms[s] = Ms(); g_bf_due[s] = std::min(g_bf_due[s] + int(d), 6); }   // 8+: a gap in the packets, not shots to replay
    }
    const float* fw = rs.m + 6;   // the owner's forward row (transform rows: right, up, forward)
    float fx = fw[0], fz = fw[2], fl = std::sqrt(fx * fx + fz * fz);
    uint8_t tgt = 0;
    if (fl > 0.1f) {
        fx /= fl; fz /= fl; float best = 80.f;
        for (int i = 0; i < kMaxSlots; i++) {
            if (i == s) continue;
            uint32_t ta = ActorOfSlot(i), th = BfLive(ta) ? kernel::R32(ta + 0x18) : 0;
            if (!InG(th) || kernel::G<float>(th + 0x10) <= 0.01f) continue;
            float dx = kernel::G<float>(ta + 0x4C) - rs.m[9], dz = kernel::G<float>(ta + 0x54) - rs.m[11], dl = std::sqrt(dx * dx + dz * dz);
            if (!(dl > 0.5f) || dl >= best || (dx * fx + dz * fz) / dl < 0.94f) continue;   // inside 20 degrees of the aim line
            best = dl; tgt = uint8_t(i + 1);
        }
    }
    g_bf_tgt[s] = tgt;
    { static uint32_t lg = 0; if (Ms() - lg > 10000) { lg = Ms(); LOGR("pup: shots: the owners fired %u, their puppets here fired %u for them, %u pull(s) of the puppets' own AI refused, %u shot(s) by the puppets' own AI (old way); a target on the owner's aim line %u time(s)", g_pf_said, g_pf_fired, g_pf_refused, g_pf_own, g_pf_tgt); } }
    if (!tgt) return;
    ++g_pf_tgt;
    uint32_t ta = ActorOfSlot(int(tgt) - 1), b = BrainOf(a);
    if (b && BfLive(ta) && kernel::R32(b + 0x1A0) != ta + 0x5C) kernel::W32(b + 0x1A0, ta + 0x5C);   // its body aims there too
}
namespace {
// the AI actors of this match by slot: the actor pool (count 0x67592C, array 0x675930); AI actors have their own class (vtable 0x3D9C30, humans 0x3D9FA8),
// and +0x5D8 points at the slot info struct (0x652EE8 + 0x114 * slot)
void BotActors() {
    for (int i = 0; i < kMaxSlots; i++) g_bot_act[i] = 0;
    if (!g_bot_mask && !g_pup_mask) return;
    uint32_t cnt = kernel::R32(0x67592C);
    for (uint32_t k = 0; k < cnt && k < 16; k++) {
        uint32_t a = kernel::R32(0x675930 + 4 * k);
        if (a < 0x80000000u || a >= 0x87FFF000u || kernel::R32(a) == 0x3D9FA8) continue;
        uint32_t si = kernel::R32(a + 0x5D8);
        if (si < 0x652EE8u || (si - 0x652EE8u) % 0x114u) continue;
        uint32_t rec = (si - 0x652EE8u) / 0x114u;
        int slot = RecSlot(int(rec));
        if (slot >= 0 && slot < kMaxSlots && (BotSlot(slot) || PupSlot(slot))) g_bot_act[slot] = a;
    }
    for (int j = 0; j < 5; j++) {   // extras (slots 4..7; on a dedicated server a 5th): made by the second factory pass with their own copied slot info, found by actor index
        int xs = ExtSlot(j);
        if (xs < 0 || (!BotSlot(xs) && !PupSlot(xs))) continue;
        uint32_t a = CoopExtraActor(j);
        if (a < 0x80000000u || a >= 0x87FFF000u) continue;
        for (uint32_t k = 0; k < cnt && k < 16; k++) if (kernel::R32(0x675930 + 4 * k) == a) { g_bot_act[xs] = a; break; }
    }
}
// the real killer: the last attacker TakeHit saw for this victim (a remote human's is reported by its own instance in the state packet)
int KillerOf(int victim, float vx, float vz) {
    int k = -1;
    if (victim == g_local || BotSlot(victim)) { if (Ms() - g_last_attacker_ms[victim] < 20000) k = g_last_attacker[victim]; }
    else { std::lock_guard lock(g_lock); int pa = int(g_remote_states[victim].pad_[0] & kShotBits) - 1; if (pa >= 0 && pa < kMaxSlots && pa != victim) k = pa; }
    if (k < 0 && g_kill_fallback_nearest) { int n = -1; float best = 1e9f; for (int o = 0; o < kMaxSlots; o++) { if (o == victim) continue; float ox, oz; if (o == g_local) { ox = g_local_pos[0]; oz = g_local_pos[2]; } else if (IsRemote(o)) { ox = g_remote_states[o].m[9]; oz = g_remote_states[o].m[11]; } else continue; float dx = ox - vx, dz = oz - vz, d = dx * dx + dz * dz; if (d < best) { best = d; n = o; } } k = n; }
    LOGR("kill credit: victim %d killer %d (attacker log %d, %u ms ago)", victim, k, g_last_attacker[victim], Ms() - g_last_attacker_ms[victim]);
    return k;
}
int NearestOther(int victim, float vx, float vz) {
    int killer = -1; float best = 1e9f;
    std::lock_guard lock(g_lock);
    for (int o = 0; o < kMaxSlots; o++) {
        if (o == victim) continue;
        float ox, oz;
        if (o == g_local) { ox = g_local_pos[0]; oz = g_local_pos[2]; }
        else if (IsRemote(o)) { ox = g_remote_states[o].m[9]; oz = g_remote_states[o].m[11]; }
        else if (BotSlot(o) && g_bot_act[o]) { ox = kernel::G<float>(g_bot_act[o] + 0x4C); oz = kernel::G<float>(g_bot_act[o] + 0x54); }
        else continue;
        float dx = ox - vx, dz = oz - vz, d = dx * dx + dz * dz;
        if (d < best) { best = d; killer = o; }
    }
    return killer;
}
// The host's computer players: every 50 ms the host sends each bot's transform + hp (it owns the bots; the AI also runs on the clients, which snap it
// to these values, so a bot is where the host says); a bot whose hp reaches 0 is a kill event the host sends. Difficulty = bot health multiplier.
// P4 (R2): ammo. inv = [ctrl+0x80]: +0x00 item pointer array by weapon type id, +0x08 owned bytes, +0x0C u16 type count; item+0/+4 = the two guns;
// gun +0x24 = rounds loaded, [gun+0x28]+0x08 = reserve (negative = the game's own "unlimited"). Infinite ammo = reserve -1 and the clip kept full.
void AmmoTick(uint32_t player) {
    static std::map<uint32_t, int32_t> orig_reserve;
    static std::map<uint32_t, int32_t> max_loaded;
    static bool was_inf = false;
    uint32_t f = g_adm_local.load();
    bool inf = (f & 4u) != 0;
    int add = g_add_ammo.exchange(0);
    auto in = [](uint32_t p) { return p >= 0x80000000u && p < 0x87FFF000u; };
    if (!inf && !was_inf && add <= 0) return;
    uint32_t inv = kernel::R32(player + 0x80);
    if (!in(inv)) return;
    uint32_t arr = kernel::R32(inv), own = kernel::R32(inv + 8);
    unsigned n = kernel::G<uint16_t>(inv + 0x0C);
    if (!in(arr) || !in(own) || n == 0 || n > 64) return;
    uint32_t parts = kernel::R32(player + 0xC), cur_type = 0xFFFF;
    if (in(parts)) { uint32_t b = kernel::R32(parts + 0x80); if (in(b)) cur_type = kernel::R32(b + 0x48); }
    for (unsigned t = 0; t < n; t++) {
        if (!kernel::G<uint8_t>(own + t)) continue;
        uint32_t item = kernel::R32(arr + 4 * t);
        if (!in(item)) continue;
        for (int g = 0; g < 2; g++) {
            uint32_t gun = kernel::R32(item + 4 * g);
            if (!in(gun)) continue;
            uint32_t rsv = kernel::R32(gun + 0x28);
            if (!in(rsv)) continue;
            int32_t& res = kernel::G<int32_t>(rsv + 8);
            int32_t& loaded = kernel::G<int32_t>(gun + 0x24);
            if (inf) {
                if (!orig_reserve.count(gun)) { orig_reserve[gun] = res; max_loaded[gun] = loaded; LOGR("ammo: infinite on for type %u gun %u (reserve %d loaded %d)", t, g, res, loaded); }
                if (loaded > max_loaded[gun]) max_loaded[gun] = loaded;
                if (res >= 0) res = -1;
                if (loaded >= 0 && loaded < max_loaded[gun]) { static uint32_t shots = 0, lg = 0; shots++; loaded = max_loaded[gun]; if (Ms() - lg > 4000) { lg = Ms(); LOGR("ammo: infinite: %u rounds restored so far, reserve %d clip %d", shots, res, loaded); } }
            } else if (orig_reserve.count(gun)) {
                res = orig_reserve[gun] < 0 ? 0 : orig_reserve[gun];
            }
            if (add > 0 && !inf && res >= 0 && (t == cur_type || cur_type == 0xFFFF)) { res += add; LOGR("ammo: +%d rounds to type %u gun %u (reserve now %d)", add, t, g, res); }
        }
    }
    if (!inf) { orig_reserve.clear(); max_loaded.clear(); }
    was_inf = inf;
}
void PowersReadout() {
    uint32_t pl = g_ctrl[LocalPort()], hc = pl ? kernel::R32(pl + 0x18) : 0, a = pl ? kernel::R32(pl + 0x354) : 0;
    uint32_t m = a >= 0x80000000u ? a + 0x4C8 : 0, tt = m >= 0x80000000u ? kernel::R32(m + 4) : 0;
    float cur = tt >= 0x80000000u ? kernel::G<float>(tt) : -1.f, mx = tt >= 0x80000000u ? kernel::G<float>(tt + 4) : -1.f;
    LOGR("autotest: powers timescale %.3f hpmax %.1f hp %.1f eye %.2f/%.2f", double(kernel::G<float>(0x406528)), hc >= 0x80000000u ? double(kernel::G<float>(hc + 0x14)) : -1.0, hc >= 0x80000000u ? double(kernel::G<float>(hc + 0x10)) : -1.0, double(cur), double(mx));
}
// POWERS-RE 1-3: slow-mo (bit 3: global time scale float 0x406528 = 0.25, re-asserted every tick because a Dead Eye end resets it to 1.0),
// dead eye fill (bit 1: meter {cur,max} at [[ctrl+0x354]+0x4C8]+4, topped up while on), max health (bit 4: [health+0x14] = 200 and hp raised with it).
void PowersTick(uint32_t player, uint32_t hc, float& hcur, float& hmax, float& prev_hp) {
    static bool slow_was = false, hp_was = false; static float base_max = 0.f; static uint32_t lg = 0;
    uint32_t f = g_adm_local.load();
    auto in = [](uint32_t p) { return p >= 0x80000000u && p < 0x87FFF000u; };
    bool slow = false;   // Dead Eye in Showdown has no slow-down and no PC changes 0x406528 online: the old admin slow-mo power is retired
    (void)f;
    if (slow) { kernel::G<float>(0x406528) = 0.25f; if (!slow_was) LOGR("powers: slow-mo ON (time scale 0.25)"); }
    else if (slow_was) { kernel::G<float>(0x406528) = 1.0f; LOGR("powers: slow-mo OFF"); }
    slow_was = slow;
    if (f & 2u) {
        uint32_t a = kernel::R32(player + 0x354);
        uint32_t m = in(a) ? a + 0x4C8 : 0;
        uint32_t t = in(m) ? kernel::R32(m + 4) : 0;
        if (in(t)) {
            float& cur = kernel::G<float>(t); float mx = kernel::G<float>(t + 4);
            if (mx > 0.f && cur < mx - 0.001f) { cur = mx; if (Ms() - lg > 3000) { lg = Ms(); LOGR("powers: dead eye meter filled to %.2f", double(mx)); } }
        } else if (Ms() - lg > 5000) { lg = Ms(); LOGR("powers: dead eye meter not found (+0x354 chain %08X %08X %08X)", a, m, t); }
    }
    bool mh = (f & 16u) != 0;
    if (mh && hmax > 0.f && hmax < 199.f) {
        base_max = hmax; hmax = 200.f; hcur = hcur >= base_max - 0.01f ? 200.f : hcur; prev_hp = hcur;
        LOGR("powers: max health %.0f -> 200", double(base_max)); hp_was = true;
    } else if (!mh && hp_was && base_max > 0.f) {
        hmax = base_max; if (hcur > hmax) hcur = hmax; prev_hp = hcur; hp_was = false; LOGR("powers: max health back to %.0f", double(base_max));
    }
    (void)hc;
}
#if RDR_PLAYTEST_CHEATS
// playtest cheats offline (story / single player): god, dead eye, max health, ammo, heal on the local player (the online path runs these in the state packet build)
void OfflineTick(uint32_t player) {
    uint32_t hc = kernel::R32(player + 0x18);
    if (!(hc >= 0x80000000u && hc < 0x87FFFF00u)) return;
    float& hcur = kernel::G<float>(hc + 0x10); float& hmax = kernel::G<float>(hc + 0x14);
    static float prev_hp = -1.f; static bool god_was = false;
    AmmoTick(player);
    PowersTick(player, hc, hcur, hmax, prev_hp);
    bool god = (g_adm_local.load() & 1u) != 0;
    if (god) kernel::G<uint8_t>(hc + 0x18) = 1; else if (god_was) kernel::G<uint8_t>(hc + 0x18) = 0;
    god_was = god;
    int act = g_adm_action.exchange(0);
    if (act == 2 && hmax > 0.f) { hcur = hmax; LOGR("cheats (offline): healed to %.0f", double(hcur)); }
}
#endif
// dev test hooks (rdr-online.ini): testammo=1 turns infinite ammo on 15 s into a match, testsweep=LO-HI gives weapon types one every 6 s (the game names each pickup on screen)
void TestHooks() {
    static uint32_t t0 = 0, last = 0;
    if (input::GetScreen() != input::Screen::Play) { t0 = 0; return; }
    if (!t0) t0 = Ms();
    if (Ms() - t0 < 15000) return;
    { static bool lg = false; if (!lg) { lg = true; float sc; std::memcpy(&sc, kernel::HostPtr(0x676204), 4); LOGR("teams: friendlyfire byte %u, sharehealth byte %u, ff damage scale %.2f; pool counts %u %u %u %u", unsigned(kernel::G<uint8_t>(0x676014)), unsigned(kernel::G<uint8_t>(0x675950)), double(sc), kernel::R32(0x675968 + 0x14), kernel::R32(0x675968 + 0x148 + 0x14), kernel::R32(0x675968 + 2 * 0x148 + 0x14), kernel::R32(0x675968 + 3 * 0x148 + 0x14)); } }
    if (g_test_god && !HouseHere() && !(g_adm_local.load() & 1u)) { g_adm_local |= 1u; LOGR("test: god mode on"); }   // (never the house: v53 gate ID2, the test god made the server's own body refuse its park 10 times)

    if (g_test_eye && !(g_adm_local.load() & 2u)) { g_adm_local |= 2u; LOGR("test: dead eye fill on"); }
    if (g_test_maxhp && !(g_adm_local.load() & 16u)) { g_adm_local |= 16u; LOGR("test: max health on"); }
    if (g_test_ammo && !(g_adm_local.load() & 4u)) { g_adm_local |= 4u; LOGR("test: infinite ammo on"); }
    if (g_test_lo >= 0 && Ms() - last > 6000) {
        static int cur = -1;
        if (cur < 0) cur = g_test_lo;
        last = Ms();
        if (cur <= g_test_hi) { g_give_weapon = cur; LOGR("test: giving weapon type %d", cur); cur++; if (g_test_blast) g_test_sw_at = Ms() + 2000; }
    }
    if (g_test_blast && g_test_lo >= 0) {   // suite_sy blast: the thrower must really HOLD the given weapon: the one NEXT WEAPON press 2 s after the give was missed now and then (v48 gate: SB1 failed on a player who kept his revolver), so it is pressed again every 3 s until the weapon is in hand
        static uint32_t wl = 0;
        if (Ms() - wl > 3000) {
            wl = Ms(); std::string w = OwnedWeapons(LocalController());
            bool held = w.find("current " + std::to_string(g_test_lo)) != std::string::npos && w.size() >= 8 && w.compare(w.size() - std::to_string(g_test_lo).size(), std::string::npos, std::to_string(g_test_lo)) == 0;
            bool owned = w.find("," + std::to_string(g_test_lo) + "]") != std::string::npos || w.find("[" + std::to_string(g_test_lo) + "]") != std::string::npos || w.find("," + std::to_string(g_test_lo) + ",") != std::string::npos || w.find("[" + std::to_string(g_test_lo) + ",") != std::string::npos;
            LOGR("test: my weapons: %s; my shots %u%s", w.c_str(), unsigned(g_my_shots), owned && !held && !g_test_sw_at.load() ? ": not in hand, NEXT WEAPON again" : "");
            if (owned && !held && !g_test_sw_at.load()) g_test_sw_at = Ms() + 200;
        }
    }   // suite_sy blast: which weapon the thrower really holds
}
// hits other PCs report on my player (bots' hits from the host, puppets' and - G2 - seat 1-4 people's from their shooters): my own health is the truth
static void TakeReportedHits() {
    if (g_hit_in.load() > 0.f) {   // other PCs report hits their shooters landed on my puppet: my own health is the truth
        // applied through the game's own TakeDamage from the player's look hook (TakeOwnDamage): writing hp 0 here skipped the native Die (frozen, no death anim)
        float d = g_hit_in.exchange(0.f);
        int hs = g_hit_src.load();
        uint32_t me = LocalController(), mh = InG(me) ? kernel::R32(me + 0x18) : 0;
        bool src_down = false;   // the bot that hit me lies dead on MY screen (the host's is already up again, this PC's copy not yet): nobody is shot by a corpse
        if (g_cfg_botauth && hs >= 0 && hs < kMaxSlots && BotSlot(hs) && !PupSlot(hs) && g_local != g_host_slot) { uint32_t b = g_bot_act[hs], bh = InG(b) ? kernel::R32(b + 0x18) : 0; src_down = InG(bh) && kernel::G<float>(bh + 0x10) <= 0.01f; }
        if (!InG(mh) || kernel::G<float>(mh + 0x10) <= 0.01f) {   // I am dead (or between lives): a hit that was on its way is not kept for my next life
            g_own_dmg = 0.f;
            LOGR("pup: hit dropped: %.1f dmg from slot %d (my player is dead)", double(d), hs);
        } else if (src_down) {
            LOGR("pup: hit dropped: %.1f dmg from slot %d (that bot is down on this screen)", double(d), hs);
        } else {
            float cur = g_own_dmg.load(); while (!g_own_dmg.compare_exchange_weak(cur, cur + d)) {}
            if (hs >= 0 && hs < kMaxSlots) { g_last_attacker[g_local] = hs; g_last_attacker_ms[g_local] = Ms(); }
            LOGR("pup: hit report from slot %d: %.1f dmg (native TakeDamage next frame)", hs, double(d));
        }
    }
}
void BotTick() {
    TestHooks();
    // 8 actors in FFA: extras 4..7 share a native team with slots 0..3 (team = slot % 4), so teammate hits would be scaled by the native
    // friendly-fire factor (0.5). FFA means everyone is an enemy: full damage (PLAYERS-RE H5).
    if (g_enabled && g_cfg_extras > 0 && g_rule_teams == 0 && input::GetScreen() == input::Screen::Play) {
        uint32_t one = 0x3F800000u; uint32_t cur; std::memcpy(&cur, kernel::HostPtr(0x676204), 4);
        if (cur != one) { kernel::W32(0x676204, one); LOGR("teams: FFA with extras, friendly-fire damage scale %.2f -> 1.00", double(*reinterpret_cast<float*>(&cur))); }
    }
    if (!g_bot_mask && !g_pup_mask) {   // G2: no bots and no puppets (two or more people in seats 1-4): their hits on me still arrive as reports
        uint32_t ps = g_multi_since.load();
        if (g_cfg_humauth && g_hit_in.load() > 0.f && ps && Ms() - ps >= 1000) TakeReportedHits();
        return;
    }
    {   // only while this PC's state machine is in Multi: during the level load and the intro pages the bot actors exist but are not
        // in their match state, and a puppet update written into one (transform + mover offsets) corrupted it: with 3 humans + 1 bot
        // (longer intro) every client crashed at the start
        uint32_t ps = g_multi_since.load();   // Multi only: in the load and in LevelIntro the bot's mover object is another type
        if (!ps || Ms() - ps < 1000) return;
    }
    static uint32_t last = 0;
    if (Ms() - last < 50) return;
    last = Ms();
    BotActors();
    TakeReportedHits();
    if (g_pup_mask) {   // human puppets (slots 4..7): the owner's own state, applied to the extra actor on EVERY pc (host included)
        for (int s = 0; s < kMaxSlots; s++) {
            if (!PupSlot(s) || s == g_local) continue;
            uint32_t a = g_bot_act[s]; if (!a) continue;
            StatePacket rs; uint32_t rms;
            { std::lock_guard lk(g_lock); rs = g_remote_states[s]; rms = g_state_msv[s]; }
            static bool gone[kIds] = {};
            if (rms && Ms() - rms > 6000) {   // its owner left or hung: the puppet falls (no kill is credited), and it stays down until packets resume
                if (!gone[s]) { gone[s] = true; uint32_t hc = kernel::R32(a + 0x18); if (hc >= 0x80000000u && hc < 0x87FFFF00u) { kernel::G<float>(hc + 0x10) = 0.f; LOGR("pup: slot %d silent for 6 s: its puppet is taken out", s); } }
                continue;
            }
            if (!rms || Ms() - rms > 1500) continue;
            gone[s] = false;
            { uint32_t n = kernel::R32(0x67592C); bool live = false; for (uint32_t k = 0; k < n && k < 16; k++) if (kernel::R32(0x675930 + 4 * k) == a) live = true; if (!live) continue; }
            { static uint32_t lg[kIds] = {}; if (Ms() - lg[s] > 5000) { lg[s] = Ms(); LOGR("pup: slot %d actor %08X at (%.1f %.1f %.1f) hp %.0f/%.0f, here %.2f m from that", s, a, double(rs.m[9]), double(rs.m[10]), double(rs.m[11]), double(rs.hp), double(rs.hp_max), double(std::sqrt((kernel::G<float>(a + 0x4C) - rs.m[9]) * (kernel::G<float>(a + 0x4C) - rs.m[9]) + (kernel::G<float>(a + 0x50) - rs.m[10]) * (kernel::G<float>(a + 0x50) - rs.m[10]) + (kernel::G<float>(a + 0x54) - rs.m[11]) * (kernel::G<float>(a + 0x54) - rs.m[11])))); } }
            bool pup_follow_hp0 = true;   // may the owner's hp 0 be written (pupauth=0 only)
            {   // a puppet whose owner reports hp 0 is a corpse: no transform / set-position into its ragdoll (it flew around).
                // (pupauth): its death is the engine's own, once per death of the owner; a copy that is down gets no health and no transform (puppet.h LifeStep)
                uint32_t lhc = kernel::R32(a + 0x18);
                bool owner_dead = rs.hp_max > 0.f && rs.hp <= 0.01f;
                bool here_dead = lhc >= 0x80000000u && lhc < 0x87FFFF00u && kernel::G<float>(lhc + 0x10) <= 0.01f;
                if (rs.hp_max > 0.f) { OwnLife& o = g_own_life[s]; o.ms = Ms() | 1u; o.alive = !owner_dead; if (o.alive) std::memcpy(o.pos, rs.m + 9, 12); }   // 
                if (owner_dead && g_local == g_host_slot) {
                    static uint32_t at0[kIds] = {};
                    if (g_bot_prev_hp[s] > 0.01f && Ms() - at0[s] > 1500) { at0[s] = Ms(); LOGR("pup: slot %d reported hp 0: kill", s); SendKill(s, KillerOf(s, rs.m[9], rs.m[11])); }
                    g_bot_prev_hp[s] = 0.f;
                } else if (g_local == g_host_slot && rs.hp_max > 0.f) g_bot_prev_hp[s] = rs.hp;   // v37: the owner lives again while its copy here still lies dead (the 'continue's below skipped this): a second death inside that window was never scored
                if (g_cfg_pupauth) {
                    static puppet::Life plife[kIds]; static uint32_t plog[kIds] = {};
                    puppet::Do what = puppet::LifeStep(plife[s], Ms(), a, here_dead, !owner_dead, true);
                    if (what == puppet::Do::Fallback) { if (Ms() - plog[s] > 3000) { plog[s] = Ms(); LOGR("pup: slot %d dead here 10 s while its owner is alive: following the owner again", s); } }
                    else if (what != puppet::Do::Follow) {
                        if (what == puppet::Do::AskKill) g_bot_hostkill |= 1u << s;
                        continue;
                    }
                    pup_follow_hp0 = false;
                } else if (owner_dead) {
                    if (lhc >= 0x80000000u && lhc < 0x87FFFF00u) kernel::G<float>(lhc + 0x10) = 0.f;
                    continue;
                }
            }
            if (g_cfg_pupfire && g_cfg_pupauth) PupFireRx(s, a, rs);   // G9
            float cp[3]; std::memcpy(cp, kernel::HostPtr(a + 0x4C), 12);
            float dx = cp[0] - rs.m[9], dy = cp[1] - rs.m[10], dz = cp[2] - rs.m[11];
            if (!(g_cfg_botface > 0 && g_cfg_botsmooth && g_cfg_botvel >= 2)) std::memcpy(kernel::HostPtr(a + 0x28), rs.m, 36);   // with botface the facing is turned every frame (BotSmooth -> FaceTgt -> FaceWrite)
            static uint32_t pup_snap[kIds] = {};   // with botsmooth BotSmooth() sets the position every frame
            if (!g_cfg_botsmooth && dx * dx + dy * dy + dz * dz > 0.3f * 0.3f && Ms() - pup_snap[s] >= 100) { pup_snap[s] = Ms(); std::memcpy(g_tp[s].pos, rs.m + 9, 12); g_tp[s].ctrl = a; }
            uint32_t hc = kernel::R32(a + 0x18);
            if (hc >= 0x80000000u && hc < 0x87FFFF00u && rs.hp_max > 0.f) { float& cur = kernel::G<float>(hc + 0x10); kernel::G<float>(hc + 0x14) = rs.hp_max; if (std::fabs(cur - rs.hp) > 0.01f && (pup_follow_hp0 || rs.hp > 0.01f)) cur = rs.hp; }
            if (g_local == g_host_slot) {   // the host: the owner's reported hp reaching 0 is the kill
                static uint32_t at[kIds] = {};
                if (rs.hp_max > 0.f && g_bot_prev_hp[s] > 0.01f && rs.hp <= 0.01f && Ms() - at[s] > 1500) { at[s] = Ms(); LOGR("pup: slot %d reported hp 0: kill", s); SendKill(s, KillerOf(s, rs.m[9], rs.m[11])); }
                g_bot_prev_hp[s] = rs.hp_max > 0.f ? rs.hp : 0.f;
            }
        }
    }
    if (g_local == g_host_slot) {
        BotPacket bp{};
        bp.magic = kBotMagic; bp.src = uint8_t(g_host_slot); bp.seq = ++g_bot_seq; bp.ms = uint16_t(Ms());
        for (int s = 0; s < kMaxSlots; s++) {
            uint32_t a = g_bot_act[s];
            if (PupSlot(s)) continue;
            if (!a) {
                if (g_bot_prev_hp[s] > 0.01f) {   // a bot actor that vanished while alive: it died and the game removed it
                    if (!g_bot_gone_ms[s]) g_bot_gone_ms[s] = Ms();
                    else if (Ms() - g_bot_gone_ms[s] > 400) { LOGR("bots: bot %d actor gone (was alive): kill", s); SendKill(s, KillerOf(s, 0.f, 0.f)); g_bot_prev_hp[s] = 0.f; g_bot_gone_ms[s] = 0; }
                }
                continue;
            }
            g_bot_gone_ms[s] = 0;
            uint32_t hc = kernel::R32(a + 0x18);
            if (hc < 0x80000000u || hc >= 0x87FFFF00u || bp.count >= kMaxSlots) continue;
            float& cur = kernel::G<float>(hc + 0x10); float& mx = kernel::G<float>(hc + 0x14);
            if (g_bot_base[s] <= 0.f && mx > 0.f) g_bot_base[s] = mx;   // the game's own max (first life)
            if (mx > 0.f && cur > 0.01f) {   // room hp rule like the humans (every life: a respawn resets the native max), times the bot difficulty
                float mult = g_rule_botdiff == 0 ? 0.5f : g_rule_botdiff == 2 ? 1.5f : 1.f;
                float want = (g_rule_hp > 0.f ? g_rule_hp : g_bot_base[s]) * mult;
                if (std::fabs(mx - want) > 0.01f) {
                    bool full = cur >= mx - 0.01f;
                    mx = want; if (full || cur > mx) cur = mx;
                    LOGR("bots: bot %d actor %08X max hp %.0f (rule hp %.0f, base %.0f, difficulty %d)", s, a, double(mx), double(g_rule_hp), double(g_bot_base[s]), g_rule_botdiff);
                }
            }
            float pos[3] = {kernel::G<float>(a + 0x4C), kernel::G<float>(a + 0x50), kernel::G<float>(a + 0x54)};
            if (g_bot_prev_hp[s] > 0.01f && cur <= 0.01f) { LOGR("bots: bot %d hp reached 0: kill", s); SendKill(s, KillerOf(s, pos[0], pos[2])); }
            g_bot_prev_hp[s] = cur;
            BotEntry& e = bp.e[bp.count++];
            e.slot = uint8_t(s); e.alive = cur > 0.01f; e.hp = cur; e.hp_max = mx;
            e.alive |= 2; e.pad_[0] = cur > 0.01f ? BotTargetOf(a, s) : 0; e.pad_[1] = g_bf_host[s];   // this host sends its bots' targets and shots
            std::memcpy(e.m, kernel::HostPtr(a + 0x28), 48);
        }
        if (bp.count) Tx(&bp, sizeof(bp));
        static uint32_t hrep = 0;
        if (Ms() - hrep > 5000) {
            hrep = Ms();
            uint32_t rx = g_hit_req_rx.exchange(0), bt = g_hit_bot_tx.exchange(0), rd = g_hit_replay_drop.exchange(0);
            if (rx || bt || rd) LOGR("bots: hits: %u hit(s) on bots taken from joined players' requests, %u replayed hit(s) on bots not counted twice, %u bot hit(s) reported to joined players", rx, rd, bt);
            { static uint32_t last = 0; if (g_bf_host_n != last) { LOGR("bots: shots: the bots here fired %u shot(s) so far (%u in the last 5 s); sent to the joined players with each bot's target", g_bf_host_n, g_bf_host_n - last); last = g_bf_host_n; } }
        }
    } else {
        BotPacket bp;
        uint32_t rx_ms;
        { std::lock_guard lk(g_lock); bp = g_bot_rx; rx_ms = g_bot_rx_ms; }
        if (!rx_ms || Ms() - rx_ms > 1000) return;
        int applied = 0; float worst = 0.f;
        static uint32_t rep_ms = 0;
        bool report = Ms() - rep_ms > 5000;
        const BotEntry* ent[kIds] = {};
        for (int i = 0; i < bp.count && i < kMaxSlots; i++) if (bp.e[i].slot < kMaxSlots) ent[bp.e[i].slot] = &bp.e[i];
        static uint32_t miss_since[kIds] = {};
        for (int bs = 0; bs < kMaxSlots; bs++) {
            if (!BotSlot(bs) || PupSlot(bs)) continue;
            // The host leaves a bot out of its packet while that bot has no actor (it died and the game took it away). 0.5 s of that = dead on the host:
            // a copy that only the host can kill must not live on as nobody's.
            BotEntry gone{}; gone.slot = uint8_t(bs);
            if (ent[bs]) miss_since[bs] = 0;
            else { if (!miss_since[bs]) miss_since[bs] = Ms() | 1u; if (Ms() - miss_since[bs] < 500) continue; }
            const BotEntry& e = ent[bs] ? *ent[bs] : gone;
            uint32_t a = g_bot_act[e.slot];
            if (e.slot < kMaxSlots) { OwnLife& o = g_own_life[e.slot]; o.ms = Ms() | 1u; o.alive = (e.alive & 1) != 0; if (o.alive) std::memcpy(o.pos, e.m + 9, 12); }   // (bit 0 = alive; bit 1 = flag)
            if (ent[bs] && (e.alive & 2)) g_bf_hostsends = true;   // 
            if (!a) continue;
            // A bot is an AI actor (0x5E4 bytes, its own class): only the base creature fields are ours to write. The human "mover"
            // offsets that used to be written here ([[a+0xC]+0x74] + 0x150/0x160/0x1EC) are not a bot's: with 3 humans + 1 bot they
            // hit a live pointer and every client crashed on the first update. Position goes through the engine's own
            // set-position (queued for the state machine hook, which also moves the physics body); the facing is the 3x3 at +0x28.
            {
                uint32_t n = kernel::R32(0x67592C); bool live = false;
                for (uint32_t k = 0; k < n && k < 16; k++) if (kernel::R32(0x675930 + 4 * k) == a) live = true;
                if (!live || e.slot >= kMaxSlots) continue;
            }
            // (fix for dead bodies that flew around and came back to shoot): a dead body is
            // left alone. Host says dead -> no transform / set-position into the ragdoll (only the hp write below, as before).
            // This copy is dead but the host's bot is alive (it died here first, or the host's respawned before ours) -> no hp
            // write either: writing hp > 0 into a natively-dead actor stood the corpse up shooting. It stays down until this
            // PC's own respawn replaces the actor, then follows the host again.
            {
                uint32_t lhc = kernel::R32(a + 0x18);
                bool here_dead = lhc >= 0x80000000u && lhc < 0x87FFFF00u && kernel::G<float>(lhc + 0x10) <= 0.01f;
                static uint32_t dlog[kIds] = {};
                static puppet::Life life[kIds];   // / one death here per death on the host (puppet.h LifeStep)
                puppet::Do what = puppet::LifeStep(life[e.slot], Ms(), a, here_dead, (e.alive & 1) != 0, g_cfg_botauth);   // v45: bit 0 only (v44 sent bit 1 = 'shots ride along' and every dead bot read as alive here: no copy ever died)
                if (what == puppet::Do::Fallback) {   // no local respawn within 10 s: follow the host again (old path), logged
                    if (Ms() - dlog[e.slot] > 3000) { dlog[e.slot] = Ms(); LOGR("bots: bot %d dead here 10 s while the host's is alive: following the host again", e.slot); }
                } else if (what != puppet::Do::Follow) {
                    if (g_bf_due[e.slot] > 0) { g_bf_lost += uint32_t(g_bf_due[e.slot]); g_bf_due[e.slot] = 0; }
                    if (ent[bs] && (e.alive & 2)) { g_bf_have[e.slot] = true; g_bf_seen[e.slot] = e.pad_[1]; }
                    if (Ms() - dlog[e.slot] > 3000) { dlog[e.slot] = Ms(); LOGR("bots: bot %d corpse kept still (here %s, host %s)", e.slot, here_dead ? "dead" : "alive", (e.alive & 1) ? "alive" : "dead"); }
                    if (what == puppet::Do::AskKill) g_bot_hostkill |= 1u << e.slot;   // the engine's death (falls, lies, respawns by the game's own rules)
                    else if (what == puppet::Do::WaitHost && !g_cfg_botauth && e.hp_max > 0.f && lhc >= 0x80000000u && lhc < 0x87FFFF00u) { kernel::G<float>(lhc + 0x14) = e.hp_max; kernel::G<float>(lhc + 0x10) = e.hp; }   // botauth=0: the old hp 0 write
                    continue;
                }
            }
            if (ent[bs] && (e.alive & 2)) BotFireRx(e.slot, a, e.pad_[1], e.pad_[0]);   // the host's shots + target for this copy
            float cur_pos[3]; std::memcpy(cur_pos, kernel::HostPtr(a + 0x4C), 12);
            float dx = cur_pos[0] - e.m[9], dy = cur_pos[1] - e.m[10], dz = cur_pos[2] - e.m[11];
            applied++; worst = std::max(worst, std::sqrt(dx * dx + dy * dy + dz * dz));
            if (g_test_motion) { const float* R = &kernel::G<float>(a + 0x28); float d = R[6] * e.m[6] + R[7] * e.m[7] + R[8] * e.m[8];
                if (std::isfinite(d)) { float ang = std::acos(std::max(-1.f, std::min(1.f, d))) * 57.29578f; g_face_sum += ang; g_face_n++; g_face_big += ang > 20.f; g_face_max = std::max(g_face_max, ang); } }
            { bool turn = g_cfg_botface > 0 && g_cfg_botsmooth && g_cfg_botvel >= 2;
              if (turn || g_test_motion) { FaceTgt& ft = g_face_tgt[e.slot]; if (ft.act != a) ft.last = 0; ft.act = a; ft.ms = Ms() | 1u; std::memcpy(ft.r, e.m, 36); }   // turned every frame in VelSet / FaceWrite (testmotion: also the measure's target)
              if (!turn) std::memcpy(kernel::HostPtr(a + 0x28), e.m, 36); }
            static uint32_t bot_snap[kIds] = {};
            if (!g_cfg_botsmooth && dx * dx + dy * dy + dz * dz > 0.3f * 0.3f && Ms() - bot_snap[e.slot] >= 100) {   // with botsmooth the position is BotSmooth()'s, every frame
                bot_snap[e.slot] = Ms();
                std::memcpy(g_tp[e.slot].pos, e.m + 9, 12);
                g_tp[e.slot].ctrl = a;
            }
            uint32_t hc = kernel::R32(a + 0x18);
            if (hc >= 0x80000000u && hc < 0x87FFFF00u && e.hp_max > 0.f) {
                float& cur = kernel::G<float>(hc + 0x10);
                kernel::G<float>(hc + 0x14) = e.hp_max;
                if (std::fabs(cur - e.hp) > 0.01f && (!g_cfg_botauth || e.hp > 0.01f)) cur = e.hp;
            }
        }
        if (report) { rep_ms = Ms(); if (uint32_t pn = g_pup_nohit.exchange(0)) LOGR("pup: %u hit(s) on puppet copies took no health here (their owner's PC takes it)", pn); if (uint32_t nh = g_bot_nohit.exchange(0)) LOGR("bots: %u hit(s) on bot copies took no health here (the host owns bot health)", nh);
            { uint32_t rq = g_hit_req_tx.exchange(0), cd = g_hit_copy_drop.exchange(0); if (rq || cd) LOGR("bots: hits: %u of my hit(s) on bots asked of the host, %u hit(s) by bot copies dropped here (the host's bots do the damage)", rq, cd); } LOGR("bots: host sync: %d bots in the host's packet, %d followed here, furthest %.2f m from the host's position", int(bp.count), applied, double(worst));
            { static uint32_t ls = 0, lf = 0, lo = 0; if (g_bf_said != ls || g_bf_fired != lf || g_bf_own != lo) { ls = g_bf_said; lf = g_bf_fired; lo = g_bf_own;
                LOGR("bots: shots: the host's bots fired %u, their copies here fired %u for them (%u given up: copy down or gun not ready), %u pull(s) of the copies' own AI refused, %u shot(s) by the copies' own AI (old way); targets: %u given to a copy's brain, same already %u of %u checks; own pulls let through %u, pulls by this PC %u",
                     g_bf_said, g_bf_fired, g_bf_lost, g_bf_blocked, g_bf_own, g_bf_tset, g_bf_tsame, g_bf_tsame + g_bf_tdiff, g_bf_let, g_bf_pulled); } } }
    }
}
// (v35): snapshot interpolation for every copy this PC does not own: the host's bots (on a client) and the human puppets in seats 5-8 (on
// every PC). The logic is net/puppet.h (Interp + Step): each copy keeps its
// owner's last snapshots in the OWNER's clock (BotPacket.ms / StatePacket.pad_[1..2]), is DRAWN 100 ms in the past (lerp between the two snapshots
// around that time), carried on at most 150 ms past the newest one, and moved there through the engine's set-position EVERY FRAME, never faster
// than 1.25 x the owner's speed + 1 m/s (so the copy's own AI never decides where it is: position is the owner's only). A hard set only for a new
// life (500 ms after the copy came alive here: the engine's own spawn is left alone first), a snapshot that jumps > 3 m (teleport), or > 3 m off.
// Dead copies are not moved. dev botsmooth=0 = the old 0.3 m snaps. testmotion=1 logs the numbers (suite DS + check_desync.py read them).
// dev watchpos=1 (12/05, DS5: a standing copy went back to an old place after every hard set): a hardware write breakpoint on a copy's position x
// (creature + 0x4C) for 600 ms after an "over 3 m off AGAIN" hard set; every write is recorded with the recompiled game function it came from
// (X86FuncMappings: host code address -> guest function) and logged afterwards. Game thread only. Never on in a release run.
namespace watchpos {
struct Hit { uintptr_t rip; uint32_t fn, off; float v[3]; uint32_t n; uint32_t ret[6]; uint32_t esp; };
void* g_ctxp = nullptr;   // the game thread's guest CPU context (from the state hook): its esp finds the guest return addresses at a trap
Hit g_hit[48]; int g_hits = 0; uint32_t g_total = 0;
std::vector<std::pair<uintptr_t, uint32_t>> g_h2g;
uintptr_t g_addr = 0, g_dll_lo = 0, g_exe_lo = 0; uint32_t g_until = 0; int g_slot = -1; bool g_veh = false;
constexpr DWORD kArm = 0xE0D57A01;
LONG CALLBACK Veh(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode; CONTEXT* c = ep->ContextRecord;
    if (code == kArm) {
        uintptr_t a = ep->ExceptionRecord->NumberParameters ? uintptr_t(ep->ExceptionRecord->ExceptionInformation[0]) : 0;
        c->Dr0 = a; c->Dr6 = 0;
        c->Dr7 = a ? ((c->Dr7 & ~0xF0003ull) | 0x1ull | (0x1ull << 16) | (0x3ull << 18)) : (c->Dr7 & ~0xF0003ull);
        c->ContextFlags |= CONTEXT_DEBUG_REGISTERS;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && (c->Dr6 & 1) && g_addr) {
        uintptr_t rip = uintptr_t(c->Rip); g_total++;
        int k = 0; for (; k < g_hits; k++) if (g_hit[k].rip == rip) break;
        if (k < 48) {
            if (k == g_hits) { g_hits++; g_hit[k] = Hit{}; g_hit[k].rip = rip;
                auto it = std::upper_bound(g_h2g.begin(), g_h2g.end(), std::make_pair(rip, 0xFFFFFFFFu));
                if (it != g_h2g.begin() && rip - (it - 1)->first < 0x20000) { g_hit[k].fn = (it - 1)->second; g_hit[k].off = uint32_t(rip - (it - 1)->first); } }
            g_hit[k].n++; std::memcpy(g_hit[k].v, reinterpret_cast<const void*>(g_addr), 12);
            if (g_ctxp) {   // the newest guest stack: code addresses in the first 64 words (return addresses of the callers, nearest first; a stale one may be among them)
                uint32_t esp = static_cast<const X86Context*>(g_ctxp)->esp; g_hit[k].esp = esp; int r = 0; std::memset(g_hit[k].ret, 0, sizeof(g_hit[k].ret));
                if (esp >= 0x10000u && esp < 0xFFFFF000u) for (int w = 0; w < 96 && r < 6; w++) { uint32_t v; std::memcpy(&v, kernel::HostPtr(esp + 4 * w), 4); if (v >= 0x11000u && v < 0x3C5358u) g_hit[k].ret[r++] = v; }
            }
        }
        c->Dr6 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
void Set(uintptr_t a) { ULONG_PTR arg[1] = {a}; RaiseException(kArm, 0, 1, arg); }
void Arm(int slot, uint32_t act) {
    if (!g_veh) {
        g_veh = true; AddVectoredExceptionHandler(1, Veh);
        HMODULE m = GetModuleHandleW(L"RDR.dll"); g_dll_lo = uintptr_t(m); g_exe_lo = uintptr_t(GetModuleHandleW(nullptr));
        auto* mp = m ? reinterpret_cast<const X86FuncMapping*>(GetProcAddress(m, "X86FuncMappings")) : nullptr;
        auto* hi = m ? reinterpret_cast<const uint32_t*>(GetProcAddress(m, "X86CodeEnd")) : nullptr;
        if (mp && hi) { uint32_t prev = 0; for (int i = 0; i < 60000 && mp[i].guest > prev && mp[i].guest < *hi && mp[i].host; i++) { g_h2g.emplace_back(uintptr_t(mp[i].host), mp[i].guest); prev = mp[i].guest; } }
        std::sort(g_h2g.begin(), g_h2g.end());
        LOGR("watchpos: ready, %u game functions mapped (game code at %p, runtime at %p)", unsigned(g_h2g.size()), (void*)g_dll_lo, (void*)g_exe_lo);
    }
    g_hits = 0; g_total = 0; g_slot = slot; g_until = Ms() + 600;
    g_addr = uintptr_t(kernel::HostPtr(act + 0x4C)); Set(g_addr);
    LOGR("watchpos: watching slot %d creature %08X position for 600 ms", slot, act);
}
void Tick() {
    if (!g_addr || int32_t(Ms() - g_until) < 0) return;
    Set(0); g_addr = 0;
    LOGR("watchpos: slot %d: %u write(s) to the position in 600 ms from %d place(s):", g_slot, g_total, g_hits);
    for (int k = 0; k < g_hits; k++) {
        const Hit& h = g_hit[k];
        if (h.fn) LOGR("watchpos:   game function %08X (+%X host bytes): %u write(s), last left it at %.2f %.2f %.2f; guest stack %08X holds code addresses %08X %08X %08X %08X %08X %08X", h.fn, h.off, h.n, double(h.v[0]), double(h.v[1]), double(h.v[2]), h.esp, h.ret[0], h.ret[1], h.ret[2], h.ret[3], h.ret[4], h.ret[5]);
        else LOGR("watchpos:   %s +%llX: %u write(s), last left it at %.2f %.2f %.2f", h.rip >= g_exe_lo && h.rip - g_exe_lo < 0x4000000 ? "runtime" : "other code", (unsigned long long)(h.rip >= g_exe_lo && h.rip - g_exe_lo < 0x4000000 ? h.rip - g_exe_lo : h.rip), h.n, double(h.v[0]), double(h.v[1]), double(h.v[2]));
    }
}
}  // namespace watchpos
void BotSmooth() {
    g_fr_mask = g_fr_seen = g_fr_watch = 0;   // G11: this call's slots (a call that returns early follows nobody)
    g_face_follow = 0;
    if (g_cfg_watchpos) watchpos::Tick();
    if (!g_enabled || (!g_bot_mask && !g_pup_mask) || input::GetScreen() != input::Screen::Play) { LegsSweep(true); return; }   // nobody is followed
    LegsSweep(false);   // a body whose legs were not given a speed for 200 ms has its own back (the net under LegsOff below)
    { uint32_t ps = g_multi_since.load(); if (!ps || Ms() - ps < 1000) return; }
    static uint32_t last_frame = 0; uint32_t now = Ms();
    if (now == last_frame) return;
    uint32_t fdt = last_frame ? now - last_frame : 16; last_frame = now;
    bool client = g_local != g_host_slot;
    BotPacket bp{}; uint32_t rx_ms = 0;
    if (client && g_bot_mask) { std::lock_guard lk(g_lock); bp = g_bot_rx; rx_ms = g_bot_rx_ms; }
    static puppet::Copy cp[kIds];
    static puppet::Metrics M; static uint32_t m_log = 0, m_resync = 0; static int m_big_slot = -1;
    { static int last_host = -1; if (last_host != g_host_slot) { last_host = g_host_slot; for (auto& c : cp) c = puppet::Copy{}; } }   // another host: its packet numbers and clock are new
    for (int s = 0; s < kMaxSlots; s++) {
        bool pup = PupSlot(s) && s != g_local;
        if (!pup && !(client && BotSlot(s))) continue;
        uint32_t a = g_bot_act[s];
        if (!InG(a)) { cp[s] = puppet::Copy{}; g_leg_act[s] = 0; continue; }
        { uint32_t n = kernel::R32(0x67592C); bool live = false; for (uint32_t k = 0; k < n && k < 16; k++) if (kernel::R32(0x675930 + 4 * k) == a) live = true; if (!live) { cp[s] = puppet::Copy{}; g_leg_act[s] = 0; continue; } }
        puppet::In in; in.now = now; in.fdt = fdt; in.act = a; in.smooth = g_cfg_botsmooth;
        float hostf[3] = {}; bool have_hf = false;
        if (pup) {
            StatePacket rs; uint32_t rms;
            { std::lock_guard lk(g_lock); rs = g_remote_states[s]; rms = g_state_msv[s]; }
            if (!rms || now - rms > 1500) { cp[s] = puppet::Copy{}; LegsOff(a); g_leg_act[s] = 0; continue; }
            in.owner_alive = !(rs.hp_max > 0.f && rs.hp <= 0.01f); in.have_snap = true; in.seq = rs.seq; in.arr = rms; std::memcpy(&in.t16, &rs.pad_[1], 2); std::memcpy(in.snap_pos, rs.m + 9, 12);
            std::memcpy(hostf, rs.m + 6, 12); have_hf = true;
            if (((g_cfg_botface > 0 && g_cfg_botsmooth && g_cfg_botvel >= 2) || g_test_motion) && in.owner_alive) {   // a person's copy turns to its owner's facing like a bot copy (the STATE comes every frame)
                FaceTgt& ft = g_face_tgt[s]; if (ft.act != a) ft.last = 0; ft.act = a; ft.ms = rms | 1u; std::memcpy(ft.r, rs.m, 36); }
        } else {
            if (!rx_ms || now - rx_ms > 1000) { cp[s] = puppet::Copy{}; LegsOff(a); g_leg_act[s] = 0; continue; }
            const BotEntry* e = nullptr;
            for (int i = 0; i < bp.count && i < kMaxSlots; i++) if (bp.e[i].slot == s) e = &bp.e[i];
            if (!e) in.owner_alive = false;   // not in the host's packet: no actor there (dead and taken away): nothing to follow, not moved
            else { in.owner_alive = (e->alive & 1) != 0; in.have_snap = true; in.seq = bp.seq; in.arr = rx_ms; in.t16 = bp.ms; std::memcpy(in.snap_pos, e->m + 9, 12); std::memcpy(hostf, e->m + 6, 12); have_hf = true; }
        }
        uint32_t lhc = kernel::R32(a + 0x18);
        in.here_dead = InG(lhc) && kernel::G<float>(lhc + 0x10) <= 0.01f;
        std::memcpy(in.cur, kernel::HostPtr(a + 0x4C), 12);
        if (g_fr_in_pre && g_test_motion && have_hf && !in.here_dead && in.owner_alive) {   // which way the copy faces in this picture (the matrix row the body step calls forward)
            static float lastf[kIds][3]; static uint32_t lastf_act[kIds] = {}, lastf_frame[kIds] = {};
            float f[3]; std::memcpy(f, kernel::HostPtr(a + 0x28 + 0x18), 12);
            float d = f[0] * hostf[0] + f[1] * hostf[1] + f[2] * hostf[2];
            if (std::isfinite(d)) {
                float ang = std::acos(std::max(-1.f, std::min(1.f, d))) * 57.29578f; g_dface_sum += ang; g_dface_n++; g_dface_big += ang > 20.f;
                if (lastf_act[s] == a && lastf_frame[s] + 1 == g_fr_frame) { float t = f[0] * lastf[s][0] + f[1] * lastf[s][1] + f[2] * lastf[s][2]; if (std::isfinite(t) && t < 0.9659f) g_dface_flick++; }   // over 15 degrees in one frame
                std::memcpy(lastf[s], f, 12); lastf_act[s] = a; lastf_frame[s] = g_fr_frame;
            }
        }
        if (g_fr_in_pre) {   // G11 botframe: the copy's place is where it was DRAWN last frame (right after our move); its own AI's step since then never shows
            g_fr_seen |= 1u << s;
            const FrDrawn& dw = g_fr_drawn[s];
            if (dw.act == a && dw.frame + 1 == g_fr_frame) {
                float e = puppet::Dist(in.cur, dw.p);
                if (std::isfinite(e)) { g_fr_eng_sum += e; g_fr_eng_n++; g_fr_eng_max = std::max(g_fr_eng_max, e); }
                // (testmotion): the legs, read from what the ENGINE did with the copy this frame (its own step since it was drawn, x and z), against the
                // speed its owner had: an owner that stood while the engine walked its copy over 1 m/s = on the spot; an owner over 1.5 m/s whose copy the
                // engine moved under half of that = a glide. (Not the body's velocity fields: VelSet writes those itself.)
                float ex = in.cur[0] - dw.p[0], ez = in.cur[2] - dw.p[2], eh = std::sqrt(ex * ex + ez * ez);
                // v54: only on frames of 8-34 ms. The engine takes its step in ITS frame time, the speed here is over the wall-clock frame: on a long frame
                // (v53 gate, testhitch: every third frame) the same step read as "under half the owner's speed" by construction (exactly 1 frame in 3).
                if (g_leg_act[s] == a && std::isfinite(eh) && eh < 1.f && !in.here_dead && in.owner_alive && fdt >= 8 && fdt <= 34) {
                    float ov = std::sqrt(g_leg_v[s][0] * g_leg_v[s][0] + g_leg_v[s][1] * g_leg_v[s][1]), es = eh * 1000.f / float(std::max<uint32_t>(fdt, 1u));
                    if (ov == 0.f) { g_fr_still_n++; if (es > 1.f) g_fr_spot_n++; }
                    else if (ov > 1.5f) { g_fr_move_n++; if (es < 0.5f * ov) g_fr_glide_n++; }
                }
                std::memcpy(in.cur, dw.p, 12);
            }
        }
        if (!std::isfinite(in.cur[0]) || !std::isfinite(in.cur[1]) || !std::isfinite(in.cur[2])) continue;
        uint32_t rs0 = cp[s].ip.resync;
        float set[3];
        uint32_t big0 = M.big;
        bool was_hard = false;
        bool go = puppet::Step(cp[s], in, M, set, &was_hard);
        if (!was_hard && !puppet::Later(cp[s].quiet_until, now)) g_fr_watch |= 1u << s;   // G11: the drawn-place numbers (DrawnWatch) count this copy this frame
        if (!go && g_fr_in_pre && cp[s].have_out && puppet::Dist(cp[s].out, in.cur) < 0.005f) {   // G11 botframe: Step keeps the copy where it was drawn (its target
            // moved < 5 mm, or it waits): the copy's own AI step of THIS frame is in its place now (in.cur is last frame's drawn place), so it is taken back too
            float at[3]; std::memcpy(at, kernel::HostPtr(a + 0x4C), 12);
            float dd = puppet::Dist(at, cp[s].out);
            if (std::isfinite(dd) && dd > 0.005f && dd < puppet::kSnapM) { std::memcpy(set, cp[s].out, 12); go = true; g_fr_hold_n++; }
        }
        if (M.big != big0) m_big_slot = s;
        if (was_hard && g_cfg_watchpos && M.cause == 4 && !watchpos::g_addr && Ms() - watchpos::g_until > 1500) watchpos::Arm(s, a);
        if (was_hard && g_test_motion) { static const char* why[] = {"?", "new life", "the owner's snapshot jumped", "over 3 m off", "over 3 m off AGAIN (the last hard set did not hold)"};
            LOGR("bots: hard set slot %d (%s): %s, %.2f m off, %u ms into its life here, %d ms after its last hard set, at (%.1f %.1f %.1f) -> (%.1f %.1f %.1f), owner speed %.1f m/s", s, pup ? "puppet" : "bot", why[M.cause >= 1 && M.cause <= 4 ? M.cause : 0], double(M.cause_d), M.cause_life, M.cause_since == 0xFFFFFFFFu ? -1 : int(M.cause_since),
                 double(in.cur[0]), double(in.cur[1]), double(in.cur[2]), double(set[0]), double(set[1]), double(set[2]), double(std::sqrt(g_tp[s].vel[0] * g_tp[s].vel[0] + g_tp[s].vel[2] * g_tp[s].vel[2]))); }
        m_resync += cp[s].ip.resync - rs0;
        {   // the owner's drawn velocity (two frames of the interpolated point), written into the copy's body every frame it is followed
            static float ptg[kIds][3]; static uint32_t ptg_ms[kIds] = {}, ptg_act[kIds] = {};
            float tg[3], v = 0.f;
            bool follow = in.smooth && !in.here_dead && in.owner_alive && !puppet::Later(cp[s].settle_until, now) && puppet::At(cp[s].ip, now, tg, &v);
            if (follow) {
                g_face_follow |= 1u << s;
                uint32_t dtm = now - ptg_ms[s];
                if (ptg_act[s] == a && dtm > 0 && dtm < 100 && puppet::Dist(tg, ptg[s]) < 1.f) {
                    float vx = (tg[0] - ptg[s][0]) * 1000.f / float(dtm), vz = (tg[2] - ptg[s][2]) * 1000.f / float(dtm), m = std::sqrt(vx * vx + vz * vz);
                    if (m > 12.f) { vx *= 12.f / m; vz *= 12.f / m; }
                    if (m < 0.15f) vx = vz = 0.f;
                    g_tp[s].vel[0] = vx; g_tp[s].vel[1] = 0.f; g_tp[s].vel[2] = vz; g_tp[s].vel_act = a;
                    g_leg_v[s][0] = vx; g_leg_v[s][1] = vz; g_leg_act[s] = a;
                } else g_leg_act[s] = 0;
                std::memcpy(ptg[s], tg, 12); ptg_ms[s] = now; ptg_act[s] = a;
            } else { ptg_act[s] = 0; g_leg_act[s] = 0; LegsOff(a); }   // not followed this frame (down, just spawned, no snapshot): its legs are its own
        }
        if (!go) continue;
        g_tp[s].soft = !was_hard; g_tp[s].copy = true;
        std::memcpy(g_tp[s].pos, set, 12); g_tp[s].ctrl = a;   // run by the state machine hook this frame (TakeTeleport); both are the game thread
        if (g_fr_in_pre) g_fr_mask |= 1u << s;   // G11 botframe: run right away by the pre-render pass (level_pick.cpp CopiesBeforeRender), before the picture
    }
    if (g_test_motion && now - m_log > 10000) {
        if (m_log) LOGR("bots: motion (%s): %u bot-frames, %u jump(s), %u step(s) over 0.3 m, %u hard set(s), worst step %.2f m, furthest from the host %.2f m, %u clock resync(s), %u hard set(s) the engine took late (spawn hold), %u respawn placement(s) by the engine (set back next frame), %u give-way(s) (the engine pushed back 3 frames running), hard sets by cause: %u new life, %u snapshot jump, %u over 3 m off, %u again inside 3 s, last step over 0.3 m: %.2f m (%.2f m from the last hard set, %u ms after it, slot %d, %u ms into its life here, %.2f m from where it was set)",
                        g_cfg_botsmooth ? "interp 100 ms" : "old snaps", M.frames, M.jumps, M.big, M.hard, double(M.worst), double(M.off), m_resync, M.late, M.place, M.yield, M.h_new, M.h_snap, M.h_far, M.h_again, double(M.big_st), double(M.big_hd), M.big_hms, m_big_slot, M.big_life, double(M.big_out));
        m_log = now; M = puppet::Metrics{}; m_resync = 0;
    }
}
// G2: life and death of this PC's copies of seat 1-4 people (every frame, my port's pad hook: it runs while my player and the copies are down,
// the look hook of a dead controller does not). The owner's hp in its STATE is the only thing that kills a copy: one engine death per death there.
// G6: the weapon types a player owns (bit per type of its inventory) and the one in hand; false = no inventory to read
static bool OwnedMask(uint32_t player, uint64_t* mask, int* cur) {
    uint32_t inv = InG(player) ? kernel::R32(player + 0x80) : 0;
    if (!InG(inv)) return false;
    uint32_t own = kernel::R32(inv + 8); unsigned n = kernel::G<uint16_t>(inv + 0x0C);
    if (!InG(own) || n == 0 || n > 64) return false;
    uint64_t m = 0; for (unsigned t = 0; t < n; t++) if (kernel::G<uint8_t>(own + t)) m |= 1ull << t;
    *mask = m; *cur = -1;
    uint32_t parts = kernel::R32(player + 0xC), arms = InG(parts) ? kernel::R32(parts + 0x80) : 0;
    if (InG(arms)) { uint32_t c = kernel::R32(arms + 0x48); if (c < n) *cur = int(c); }
    return true;
}
static void CopyNeverDry(uint32_t player) {   // G6: every gun a copy owns has an unlimited reserve (its owner's PC counts the real ammo)
    uint32_t inv = InG(player) ? kernel::R32(player + 0x80) : 0;
    if (!InG(inv)) return;
    uint32_t arr = kernel::R32(inv), own = kernel::R32(inv + 8); unsigned n = kernel::G<uint16_t>(inv + 0x0C);
    if (!InG(arr) || !InG(own) || n == 0 || n > 64) return;
    for (unsigned t = 0; t < n; t++) {
        if (!kernel::G<uint8_t>(own + t)) continue;
        uint32_t item = kernel::R32(arr + 4 * t);
        if (!InG(item)) continue;
        for (int g = 0; g < 2; g++) { uint32_t gun = kernel::R32(item + 4 * g), rsv = InG(gun) ? kernel::R32(gun + 0x28) : 0; if (InG(rsv) && kernel::G<int32_t>(rsv + 8) >= 0) kernel::G<int32_t>(rsv + 8) = -1; }
    }
}
// A copy of a person may be touched (engine death, weapon give) only while the arena stands: a match of this session, not the front end, not a load,
// and its controller still in the engine's actor table. Leaving the arena keeps the Play screen for about a second while the actors are freed: a kill
// order run on a freed copy crashed the joined player when the host left the match (v47 gate, UIC10: hp read back as 4e24, exception in TakeDamage).
static bool CopyStands(uint32_t c) {
    if (g_sess != 2 || g_gs_frontend.load() || g_gs_loading.load() || c < 0x80000000u || c >= 0x87FFF000u) return false;
    { uint32_t n = kernel::R32(0x67592C); bool in = false;   // the engine's actor table (count, then pointers): the same test as ActorLive further down
      if (n > (Actors9() ? 9u : 8u)) return false;   // (a dedicated server holds 9: the house + 8 fighters)
      for (uint32_t i = 0; i < n; i++) if (kernel::R32(0x675930 + 4 * i) == c) in = true;
      if (!in) return false; }
    uint32_t hc = kernel::R32(c + 0x18);
    if (!InG(hc)) return false;
    float hp = kernel::G<float>(hc + 0x10);
    return std::isfinite(hp) && hp > -1.0e6f && hp < 1.0e6f;
}
static void CopyArms(int s, uint32_t c, uint32_t now) {   // G6, game thread: the copy of person s owns what its owner owns
    static uint32_t dry_ms[kNativeHumans] = {}, give_ms[kNativeHumans] = {}, tries_c[kNativeHumans] = {}; static uint8_t tries[kNativeHumans][64] = {};
    if (now - dry_ms[s] > 500) { dry_ms[s] = now; CopyNeverDry(c); }
    uint32_t am = g_arm_ms[s].load();
    if (!am || now - am > 5000 || now - give_ms[s] < 300 || g_copy_give_slot.load() >= 0) return;
    if (tries_c[s] != c) { tries_c[s] = c; std::memset(tries[s], 0, sizeof(tries[s])); }
    uint64_t want = uint64_t(g_arm_lo[s].load()) | (uint64_t(g_arm_hi[s].load()) << 32), have = 0; int cur = -1;
    if (!OwnedMask(c, &have, &cur)) return;
    uint32_t inv = kernel::R32(c + 0x80); unsigned n = InG(inv) ? kernel::G<uint16_t>(inv + 0x0C) : 0;   // (OwnedMask passed: n is 1..64)
    if (n == 0 || n > 64) return;
    if (n < 64) want &= (1ull << n) - 1;   // a type from the wire the copy's inventory has no place for is never given (the give call is the engine's, unchecked)
    for (int t = 0; t < 64; t++) if ((have >> t) & 1ull) tries[s][t] = 0;   // 3 tries in a row for a type that will not stick, not 3 for the life of the controller (a respawn that empties the inventory starts again)
    uint64_t miss = want & ~have;
    for (int t = 0; t < 64 && miss; t++) if (((miss >> t) & 1ull) && tries[s][t] < 3) {
        tries[s][t]++; give_ms[s] = now; g_copy_give_type = t; g_copy_give_slot = s;
        return;
    }
}
void HumCopyLife() {
    if (!g_cfg_humauth || !g_enabled || g_puppet || g_local >= kNativeHumans || input::GetScreen() != input::Screen::Play) { g_hum_wake = 0; return; }
    { uint32_t ps = g_multi_since.load(); if (!ps || Ms() - ps < 1000) { g_hum_wake = 0; return; } }
    static puppet::Life life[kNativeHumans]; static uint32_t lg[kNativeHumans] = {}, woke_ms[kNativeHumans] = {};
    uint32_t now = Ms(), wake = 0;
    for (int s = 0; s < kNativeHumans; s++) {
        if (s == g_local || BotSlot(s) || PupSlot(s) || !IsRemote(s)) continue;
        uint32_t c = CtrlOfSlot(s), hc = InG(c) && CopyStands(c) ? kernel::R32(c + 0x18) : 0;
        if (!InG(hc) || g_left[s].load()) { g_hum_kill &= ~(1u << s); continue; }   // (no order outlives the copy it was for)
        StatePacket rs; uint32_t rms;
        { std::lock_guard lk(g_lock); rs = g_remote_states[s]; rms = g_state_msv[s]; }
        if (!rms || now - rms > 1500 || !(rs.hp_max > 0.f)) continue;   // no word from its owner lately: the engine's own rules
        bool owner_dead = rs.hp <= 0.01f, here_dead = kernel::G<float>(hc + 0x10) <= 0.01f;
        puppet::Do what = puppet::LifeStep(life[s], now, c, here_dead, !owner_dead, true);
        if (g_cfg_humarms && !here_dead) CopyArms(s, c, now);
        if (what == puppet::Do::AskKill) g_hum_kill |= 1u << s;
        else if (what == puppet::Do::Fallback && now - lg[s] > 3000) { lg[s] = now; LOGR("humans: the copy of slot %d (%s) has lain here 10 s while its owner is up", s, NameOf(s).c_str()); }
        if (here_dead && !owner_dead) {   // its owner is up, the copy still lies here: the game's respawn waits for a button on the copy's pad
            wake |= 1u << s;
            if (!woke_ms[s]) { woke_ms[s] = now | 1u; LOGR("humans: slot %d (%s) is up on its owner's PC, its copy lies here: the respawn button is held on the copy's pad", s, NameOf(s).c_str()); }
        } else if (!here_dead && woke_ms[s]) { LOGR("humans: the copy of slot %d (%s) is up again here, %u ms after its owner", s, NameOf(s).c_str(), now - woke_ms[s]); woke_ms[s] = 0; }
        else if (here_dead && owner_dead) woke_ms[s] = 0;
    }
    g_hum_wake = wake;
    static uint32_t rep_ms = 0;
    if (now - rep_ms > 5000) {
        rep_ms = now;
        uint32_t tx = g_hum_tx.exchange(0), nh = g_hum_nohit.exchange(0), dr = g_hum_drop.exchange(0);
        if (tx || nh || dr) LOGR("humans: hits: %u of my hit(s) on people's copies sent to their owners, %u hit(s) on people's copies took no health here, %u hit(s) by people's copies dropped here (their own PC sends them)", tx, nh, dr);
    }
}
void DeathWatch(int port) {
    if (port == LocalPort()) g_hitdepth = 0;   // once a frame, outside any hit: a TakeHit that never came back through the hook must not name the next damage
    BotTick();
    if (port == LocalPort() && g_test_hitch > 0 && input::GetScreen() == input::Screen::Play) {   // test: uneven frames like a busy PC (every third frame takes testhitch ms longer)
        static uint32_t hn = 0; static bool said = false;
        if (!said) { said = true; LOGR("test: testhitch %d: every third frame of this game takes %d ms longer", g_test_hitch, g_test_hitch); }
        if (++hn % 3 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(g_test_hitch));
    }
    if (port == LocalPort()) { if (g_cfg_botframe <= 0) BotSmooth(); LocoDiag(); HumCopyLife(); }   // G11: with botframe BotSmooth runs before the render (BotFramePre)
    if (port == LocalPort() && input::GetScreen() != input::Screen::Play) g_bp_dead = false;   // menus: the test pad is not held down
    if (port != LocalPort() || input::GetScreen() != input::Screen::Play) return;
    static bool dead = false;
    static uint32_t last_tx = 0;
    uint32_t ctrl = g_ctrl[port];
    if (ctrl && g_last_local_state.magic && Ms() - g_look_ms[port] > 400) {
        uint32_t hc = kernel::R32(ctrl + 0x18);
        if (hc >= 0x80000000u && hc < 0x87FFFF00u && kernel::G<float>(hc + 0x10) <= 0.01f) {
            if (!dead) {
                dead = true; g_bp_dead = true;
                g_own_dmg = 0.f; g_hit_in = 0.f;   // reported hits that were still waiting are not kept for my next life
                LOGR("net death: local player's controller stopped with hp %.1f", double(kernel::G<float>(hc + 0x10)));
                if (g_local == g_host_slot && !HouseHere()) SendKill(g_local, KillerOf(g_local, g_last_local_state.m[9], g_last_local_state.m[11]));   // (the house's own death is nobody's kill)
            }
            if (Ms() - last_tx > 100 && !HouseHere()) {   // keep telling the others we are at 0 (the house has no copy anywhere)
                last_tx = Ms();
                StatePacket s = g_last_local_state;
                s.hp = 0.f; s.seq = ++g_state_seq_g;
                Tx(&s, sizeof(s));
                g_local_hp = 0.f;
            }
        }
    } else if (Ms() - g_look_ms[port] < 200) { dead = false; g_bp_dead = false; }
    if (g_local == g_host_slot && !g_puppet) {   // the host: a remote player's reported hp reached 0 -> the kill
        static float prev_rhp[4] = {};
        static uint32_t at[4] = {};
        for (int o = 0; o < 4; o++) {
            if (o == g_local || !IsRemote(o)) continue;
            StatePacket rs;
            { std::lock_guard lock(g_lock); rs = g_remote_states[o]; }
            if (rs.hp_max > 0.f && prev_rhp[o] > 0.f && rs.hp <= 0.01f && Ms() - at[o] > 1500) {
                at[o] = Ms();
                SendKill(o, KillerOf(o, rs.m[9], rs.m[11]));
            }
            prev_rhp[o] = rs.hp_max > 0.f ? rs.hp : 0.f;
        }
    }
}
}  // namespace
uint32_t CoopPlayer() { return g_ctrl[0]; }

static void PoseSend(uint32_t player);   // v60 point 12 (defined beside TakePoseCmd)
void OnPlayerLook(uint32_t player) {
    uint32_t pad = kernel::R32(player + kPlayerPad);
    if (!pad) return;
    int port = int(kernel::R32(pad + kPadPort));
    if (port < 0 || port > 3) return;
    if (g_ctrl[port] != player) {
        g_ctrl[port] = player;
        if (port < 2) g_ctrl_for_scan[port] = player;
        LOGR("net ctrl: port %d = %08X", port, player);
        std::string ptrs;
        for (uint32_t o = 0; o < 0x100; o += 4) {
            uint32_t v = kernel::R32(player + o);
            if (v >= 0x80000000u && v < 0x88000000u) {
                char t[32];
                std::snprintf(t, sizeof(t), " +%X=%08X", o, v);
                ptrs += t;
            }
        }
        LOGR("net: port %d player controller %08X, pointers:%s", port, player, ptrs.c_str());
    }
#if RDR_PLAYTEST_CHEATS
    if (!g_enabled) { if (port == 0 && OfflineCheats()) OfflineTick(player); return; }
#else
    if (!g_enabled) return;
#endif
    if (g_probe && port == 0 && Ms() - g_probe_ms > 1000) {
        // online.txt probe=1: once a second, which controller fields changed (finding health and the like)
        g_probe_ms = Ms();
        for (int p = 0; p < 2; p++)
            if (g_ctrl[p]) {
                ProbeDiff(p, 0, g_ctrl[p], 0xC00);
                static const uint32_t offs[] = {0x4, 0x18, 0x1C, 0x20, 0x24, 0x80};
                for (int i = 0; i < 6; i++) {
                    uint32_t ptr = kernel::R32(g_ctrl[p] + offs[i]);
                    if (ptr < 0x80000000u || ptr >= 0x87FFFE00u) continue;
                    static uint32_t dumped[4][8];
                    if (dumped[p][i] != ptr) {
                        dumped[p][i] = ptr;
                        std::string o;
                        for (uint32_t k = 0; k < 0x40; k += 4) {
                            char t[40];
                            float f = kernel::G<float>(ptr + k);
                            std::snprintf(t, sizeof(t), " +%X:%08X(%g)", k, kernel::R32(ptr + k), double(f));
                            o += t;
                        }
                        LOGR("net dump port %d ctrl+%X -> %08X:%s", p, offs[i], ptr, o.c_str());
                    }
                    ProbeDiff(p, 2 + i, ptr, 0x200);
                }
                {   // weapon / inventory chain (PS2 notes: ctrl+0xC -> +0x90 -> +0x58): ammo counters
                    uint32_t parts = kernel::R32(g_ctrl[p] + 0xC);
                    uint32_t c[6] = {parts, 0, 0, 0, 0, 0};
                    if (parts >= 0x80000000u && parts < 0x87FFFE00u) { c[1] = kernel::R32(parts + 0x90); c[2] = kernel::R32(parts + 0x94); c[3] = kernel::R32(parts + 0x98); }
                    if (c[1] >= 0x80000000u && c[1] < 0x87FFFE00u) { c[4] = kernel::R32(c[1] + 0x58); c[5] = kernel::R32(c[1] + 0x54); }
                    for (int i = 0; i < 6; i++) if (c[i] >= 0x80000000u && c[i] < 0x87FFFA00u) { static uint32_t lastc[4][6]; if (lastc[p][i] != c[i]) { lastc[p][i] = c[i]; LOGR("net chain %d: %08X", i, c[i]); } ProbeDiff(p, 8 + i, c[i], 0x400); }
                }
            }
    }
    using kernel::G;
    constexpr uint32_t kXform = 0x28, kPos = 0x4C, kPosCopy = 0x910, kBodyHeading = 0x8EC, kLookHeading = 0xA0C,
                       kLookYaw = 0x67C, kLookPitch = 0x680;
    constexpr uint32_t kMoverPos[] = {0x150, 0x160, 0x1EC};
    if (port == LocalPort()) {
        static uint32_t hello_ms = 0;
        if (Ms() - hello_ms > 1000) {
            hello_ms = Ms();
            std::string nm = g_name.empty() ? "P" + std::to_string(g_local + 1) : g_name;
            nm = ChatClean(nm.c_str(), kChatName - 1);
            HelloPacket hp{};
            hp.magic = kHelloMagic;
            hp.slot = uint8_t(g_local);
            hp.sid = g_my_sid;
            if (g_local == g_host_slot && g_enabled && [] { uint32_t a = 0; for (int i = 0; i < kMaxSlots; i++) a |= g_adm_flags[i]; return a; }()) AdminSendState();
            hp.version = kVersion;
            hp.data = DataHash();
            std::memcpy(hp.name, nm.c_str(), nm.size());
            Tx(&hp, sizeof(hp));
        }
        StatePacket st{};
        st.magic = kStateMagic;
        g_look_ms[port] = Ms();
        st.seq = ++g_state_seq_g;
        st.slot = uint8_t(g_local);   // (the house's STATE: every PC drops id 8 in a STATE, it is sent only so the send path stays one)
        st.sid = g_my_sid;
        st.pad_[0] = (Ms() - g_last_attacker_ms[g_local] < 20000 && g_last_attacker[g_local] >= 0) ? uint8_t(g_last_attacker[g_local] + 1) : 0;
        if (g_cfg_pupfire) st.pad_[0] = uint8_t((st.pad_[0] & kShotBits) | ((g_my_shots & kShotBits) << 4));   // G9: my shot count rides the high half
        { uint16_t t16 = uint16_t(Ms()); std::memcpy(&st.pad_[1], &t16, 2); }   // my clock for the others' interpolation
        std::memcpy(st.m, kernel::HostPtr(player + kXform), sizeof(st.m));
        std::memcpy(g_look_pos, &st.m[9], sizeof(g_look_pos));   // G8: rides my next pad sample
        st.body_heading = G<float>(player + kBodyHeading);
        std::memcpy(st.heading, kernel::HostPtr(player + kBodyHeading), sizeof(st.heading));
        st.look_heading = G<float>(player + kLookHeading);
        st.look_yaw = G<float>(player + kLookYaw);
        st.look_pitch = G<float>(player + kLookPitch);
        uint32_t hc = kernel::R32(player + 0x18);
        if (hc >= 0x80000000u && hc < 0x87FFFF00u) {
            float& hcur = G<float>(hc + 0x10);
            float& hmax = G<float>(hc + 0x14);
            static float prev_hp = -1.f;
            if (g_rule_hp > 0.f && hmax > 0.f && hmax != g_rule_hp) {
                bool full = hcur >= hmax - 0.01f;
                hmax = g_rule_hp;
                if (full) hcur = g_rule_hp;
                if (hcur > hmax) hcur = hmax;
                prev_hp = hcur;
            }
            // dmg=X is applied in the native TakeDamage hook (DamageScale): writing hp 0 here skipped the native Die, the local player froze instead of falling (Deck 11/30)
            AmmoTick(player);
            PowersTick(player, hc, hcur, hmax, prev_hp);
            MeterTick();
            {   // P12: god mode through the health object's own flag ([health+0x18] != 0 skips the damage in every game mode; the cheat bit 6 only counts in story mode)
                static bool god_was = false;
                bool god = (g_adm_local.load() & 1u) != 0;
                if (god) kernel::G<uint8_t>(hc + 0x18) = 1;
                else if (god_was) kernel::G<uint8_t>(hc + 0x18) = 0;
                god_was = god;
            }
            {   // host admin actions on this player
                int act = g_adm_action.exchange(0);
                if (act == 2 && hmax > 0.f) { hcur = hmax; prev_hp = hcur; LOGR("admin: healed to %.0f", double(hcur)); }
                else if (act == 3) { g_own_dmg.store(hmax * 100.f + 1000.f); LOGR("admin: killed (native TakeDamage)"); }
            }
            prev_hp = hcur;
            st.hp = hcur;
            st.hp_max = hmax;
            g_local_hp = st.hp;
            if (!g_match_start) g_match_start = Ms();
            if (g_probe && g_match_start && Ms() - g_match_start > 8000) {
                static bool dumped = false;
                if (!dumped) {
                    dumped = true;
                    LOGR("probe session @652138 (players@+554=%u, map players@+558=%u, 0x652E54=%u, 0x652E20=%u, GameMode=%u)", kernel::R32(0x652138 + 0x554), kernel::R32(0x652138 + 0x558), kernel::R32(0x652E54), kernel::R32(0x652E20), kernel::R32(0x652E30));
                    for (uint32_t o = 0; o < 0x560; o += 16) {
                        uint8_t* b = &kernel::G<uint8_t>(0x652138 + o);
                        bool nz = false; for (int i = 0; i < 16; i++) nz |= b[i] != 0;
                        if (nz) LOGR("  s+%03X: %02X %02X %02X %02X %02X %02X %02X %02X  %02X %02X %02X %02X %02X %02X %02X %02X", o, b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15]);
                    }
                }
            }
            g_local_pos[0] = st.m[9]; g_local_pos[1] = st.m[10]; g_local_pos[2] = st.m[11];
            g_local_hpmax = st.hp_max;
            if (g_local == g_host_slot && g_last_kill.magic && Ms() - g_last_kill_ms < 2500) {  // resend the last death a few times (UDP)
                static uint32_t rs = 0;
                if (Ms() - rs > 250) { rs = Ms(); for (int k = 0; k < 4; k++) if (g_kill_ring[k].magic && Ms() - g_kill_ring_ms[k] < 2500) Tx(&g_kill_ring[k], sizeof(KillPacket)); }
            }
        } else {
            st.hp = st.hp_max = -1.f;
        }
        if (g_hptest && hc >= 0x80000000u && hc < 0x87FFFF00u) {
            static uint32_t hp_ms = 0;
            if (Ms() - hp_ms > 3000) {
                hp_ms = Ms();
                float& cur = G<float>(hc + 0x10);
                if (cur > 0.f) cur = cur > 20.f ? cur - 20.f : 0.f;
                st.hp = cur;
            }
        }
        if (g_ambush) {
            static std::vector<uint32_t> acopies; static bool ascanned = false;
            // 12/07 (v49 gate, suite_sy dpvp DP3): the address list is for ONE life of ONE level. It was scanned once and used for ever: after the server's next map
            // every frame added the step to whatever objects sat at those addresses now (a null matrix pointer in the player's own aim target became a float; the
            // game died in Arms::Fire). A new player controller = a new list, scanned 3 s after it appeared; no list, no write.
            { static uint32_t a_player = 0, a_ms = 0;
              if (player != a_player) { a_player = player; a_ms = Ms(); acopies.clear(); ascanned = false; LOGR("net ambush: new player controller %08X: the position copies are scanned again in 3 s", player); }
              if (Ms() - a_ms < 3000) goto ambush_done; }
            for (int o = 0; o < (OwnRec0() ? kMaxSlots : 4); o++) {
                float* H; float* op;
                if (OwnRec0()) {   // test (suite_sy dpvp): in a server's room the other person is a puppet here; the shooter's own word (its last STATE: place + the heading its shots fly along) says where its line of fire is
                    static float hs_[9], ps_[3]; StatePacket rs; uint32_t rms;
                    if (o == g_local || !PupSlot(o)) continue;
                    { std::lock_guard lk(g_lock); rs = g_remote_states[o]; rms = g_state_msv[o]; }
                    if (!rms || Ms() - rms > 1500) continue;
                    std::memcpy(hs_, rs.heading, sizeof hs_); std::memcpy(ps_, rs.m + 9, sizeof ps_); H = hs_; op = ps_;
                } else { if (o == g_local || !g_ctrl[o] || !IsRemote(o)) continue; H = &G<float>(g_ctrl[o] + kBodyHeading); op = &G<float>(g_ctrl[o] + kPos); }
                int am = g_ambush < 0 ? -g_ambush : g_ambush; float sg = g_ambush < 0 ? -1.f : 1.f;
                int row = am == 2 ? 0 : am == 3 ? 1 : 2;
                float fx = sg * H[row * 3], fz = sg * H[row * 3 + 2];
                float fl = std::sqrt(fx * fx + fz * fz);
                if (fl < 0.01f) break;
                float tgt[3] = {op[0] + (g_amb_dist * fx - g_amb_side * fz) / fl, st.m[10], op[2] + (g_amb_dist * fz + g_amb_side * fx) / fl};
                float* me = &G<float>(player + kPos);
                if (!ascanned) {
                    ascanned = true;
                    uint32_t parts0 = kernel::R32(player + kPlayerParts);
                    uint32_t mover0 = parts0 ? kernel::R32(parts0 + kPartsMover) : 0;
                    float want[2][3] = {{me[0], me[1], me[2]}, {0, 0, 0}};
                    if (mover0) std::memcpy(want[1], kernel::HostPtr(mover0 + 0x150), 12);
                    for (int f = 0; f < 2; f++)
                        for (uint32_t va = 0x80000000u; va < 0x87FFFFF0u && acopies.size() < 80; va += 4) {
                            float* v = &G<float>(va);
                            if (std::fabs(v[0] - want[f][0]) < 0.02f && std::fabs(v[2] - want[f][2]) < 0.02f &&
                                std::fabs(v[1] - want[f][1]) < 0.05f) acopies.push_back(va);
                        }
                    LOGR("net ambush: %zu position copies", acopies.size());
                }
                float add[3] = {tgt[0] - me[0], 0.f, tgt[2] - me[2]};
                float dd = std::sqrt(add[0] * add[0] + add[2] * add[2]);
                static uint32_t am_ms = 0;
                if (Ms() - am_ms > 1500) { am_ms = Ms(); LOGR("net ambush: shooter (%.2f %.2f) fwd (%.2f %.2f) me (%.2f %.2f) off %.2f", op[0], op[2], fx / fl, fz / fl, me[0], me[2], dd); }
                if (dd > 0.05f)
                    for (uint32_t va : acopies)
                        for (int i = 0; i < 3; i += 2) G<float>(va + 4 * i) += add[i];
                break;
            }
            ambush_done:;
        }
        if (g_duel) {
            int pick = -1; uint32_t pick_a = 0;   // dev duelbot=1 (suite_ds DS6): go for the nearest living bot copy instead of a human, so a joined player's hits on bots get tested
            if (g_duel_bot) { float best = 1e9f; for (int o = 0; o < kMaxSlots; o++) { if (!BotSlot(o) || PupSlot(o)) continue; uint32_t a = g_bot_act[o], hc = InG(a) ? kernel::R32(a + 0x18) : 0; if (!InG(hc) || kernel::G<float>(hc + 0x10) <= 0.01f) continue;
                float* q = &G<float>(a + kPos); float ex = q[0] - st.m[9], ez = q[2] - st.m[11], d2 = ex * ex + ez * ez; if (std::isfinite(d2) && d2 < best) { best = d2; pick = o; pick_a = a; } } }
            for (int o = 0; o < (pick >= 0 ? 1 : 4); o++) {
                if (pick < 0 && (o == g_local || !g_ctrl[o] || !IsRemote(o))) continue;
                float* op = &G<float>((pick >= 0 ? pick_a : g_ctrl[o]) + kPos);
                float dx = op[0] - st.m[9], dz = op[2] - st.m[11];
                // heading error from the observed motion (the stick moves camera-relative; the body/transform rows lag)
                static float pvx = 0, pvz = 0; static uint32_t pms = 0; static float fx0 = 0, fz0 = 0;
                if (Ms() - pms >= 250) {
                    float mvx = st.m[9] - pvx, mvz = st.m[11] - pvz;
                    if (pms && std::sqrt(mvx * mvx + mvz * mvz) > 0.25f) { fx0 = mvx; fz0 = mvz; }
                    pvx = st.m[9]; pvz = st.m[11]; pms = Ms();
                }
                float fx = fx0, fz = fz0;
                float fl = std::sqrt(fx * fx + fz * fz), dl = std::sqrt(dx * dx + dz * dz);
                static uint32_t dbg_ms = 0;
                if (Ms() - dbg_ms > 3000) { dbg_ms = Ms(); LOGR("net duel dbg: o=%d f=(%.2f %.2f) d=(%.2f %.2f) m6..8=%.2f %.2f %.2f", o, fx, fz, dx, dz, st.m[6], st.m[7], st.m[8]); }
                if (dl > 0.01f && fl < 0.01f) { g_duel_err = 0.f; g_duel_dist = dl; g_duel_valid = true; }
                if (fl > 0.01f && dl > 0.01f) {
                    g_duel_err = std::atan2((fx * dz - fz * dx), (fx * dx + fz * dz));
                    g_duel_dist = dl;
                    g_duel_valid = true;
                }
                g_duel_dx = dx; g_duel_dz = dz; g_duel_bh = st.body_heading;
                {
                    // heading matrix rows: pick the row (duelconv: 1 = row 2, 2 = row 0, 3 = row 1) as the facing vector
                    uint32_t hb = player + kBodyHeading + 12u * uint32_t(g_duel_conv == 2 ? 0 : g_duel_conv == 3 ? 1 : 2);
                    g_duel_fx = G<float>(hb); g_duel_fz = G<float>(hb + 8);
                    static uint32_t hl = 0;
                    if (Ms() - hl > 2000) { hl = Ms(); float* M = &G<float>(player + kBodyHeading); LOGR("net duel heading matrix: %.2f %.2f %.2f / %.2f %.2f %.2f / %.2f %.2f %.2f", M[0], M[1], M[2], M[3], M[4], M[5], M[6], M[7], M[8]); }
                }
                break;
            }
        }
        if (g_duel && g_duel_face && g_duel_dist < 7.0f) {
            float dl = std::sqrt(g_duel_dx * g_duel_dx + g_duel_dz * g_duel_dz);
            if (dl > 0.01f) {
                float nx = g_duel_dx / dl, nz = g_duel_dz / dl;
                float* M = &G<float>(player + kBodyHeading);
                if (g_duel_conv == 2) { M[6] = nx; M[8] = nz; M[0] = nz; M[2] = -nx; }   // row 2 is forward
                else { M[0] = nx; M[2] = nz; M[6] = -nz; M[8] = nx; }                      // row 0 is forward
                M[1] = M[3] = M[5] = M[7] = 0.f; M[4] = 1.f;
                std::memcpy(st.heading, M, sizeof(st.heading));
            }
        }
        static uint32_t me_ms = 0;
        if (g_puppet) {
            StatePacket rs;
            { std::lock_guard lock(g_lock); rs = g_remote_states[g_remote]; }
            if (g_state_msv[g_remote] && Ms() - g_state_msv[g_remote] < 1500) CoopPuppetSet(rs.m);
        }
        if (g_probe_actors) FlagProbe();
        if (g_probe_actors) { static uint32_t pa = 0; if (Ms() - pa > 6000) { pa = Ms(); CoopProbe(); } }
        if (Ms() - me_ms > 1500) {
            me_ms = Ms();
            LOGR("net me: P%d at (%.2f %.2f %.2f) hp %.1f duel err %.2f dist %.1f | body %.3f look %.3f yaw %.3f pitch %.3f fwd (%.2f %.2f)", port + 1, st.m[9], st.m[10], st.m[11], st.hp, g_duel_err, g_duel_dist, st.body_heading, st.look_heading, st.look_yaw, st.look_pitch, st.m[6], st.m[8]);
        }
        static float last_hp = -2.f;
        if (st.hp != last_hp) {
            LOGR("net hp: local P%d health %.1f / %.1f", port + 1, st.hp, st.hp_max);
            last_hp = st.hp;
        }
        g_last_local_state = st;
        if (g_cfg_mouselook && OldPeer()) st.m[10] += 0.03f;
        Tx(&st, sizeof(st));
        if (g_cfg_humarms && g_local < kNativeHumans && !g_puppet) {   // G6: what I own, for my copies on the other PCs
            static uint32_t arm_ms = 0, arm_seq = 0; static uint64_t arm_last = ~0ull;
            uint64_t m; int cur;
            if (OwnedMask(player, &m, &cur) && (m != arm_last || Ms() - arm_ms > 1000)) {
                arm_ms = Ms(); arm_last = m;
                ArmsPacket ap{}; ap.magic = kArmsMagic; ap.slot = uint8_t(g_local); ap.cur = uint8_t(cur < 0 ? 255 : cur); ap.lo = uint32_t(m); ap.hi = uint32_t(m >> 32); ap.seq = ++arm_seq;
                Tx(&ap, sizeof(ap));
            }
        }
        if (g_cfg_posesync > 0 && !g_puppet && g_local >= 0 && g_local < kMaxSlots && input::GetScreen() == input::Screen::Play) PoseSend(player);
        return;
    }
    if (!IsRemote(port)) return;
    uint32_t st_ms = g_state_msv[port];
    if (!st_ms || Ms() - st_ms > 1000) return;
    StatePacket st;
    {
        std::lock_guard lock(g_lock);
        st = g_remote_states[port];
    }
    if (g_sync && st.hp_max > 0.f) {
        uint32_t hc = kernel::R32(player + 0x18);
        // G2: the copy's health only while both are up: its death is the engine's own (HumCopyLife -> TakeBotKill), a copy that is down is never given health
        bool hum_skip = g_cfg_humauth && hc >= 0x80000000u && hc < 0x87FFFF00u && (st.hp <= 0.01f || G<float>(hc + 0x10) <= 0.01f);
        if (hc >= 0x80000000u && hc < 0x87FFFF00u && !hum_skip) {
            float& cur = G<float>(hc + 0x10);
            if (std::fabs(cur - st.hp) > 0.01f) {
                static float last_log[4] = {};
                if (last_log[port] != st.hp) {
                    LOGR("net hp: remote P%d copy %.1f -> owner says %.1f / %.1f", port + 1, cur, st.hp, st.hp_max);
                    last_log[port] = st.hp;
                }
                cur = st.hp;
            }
        }
    }
    float* pos = &G<float>(player + kPos);
    float d[3] = {st.m[9] - pos[0], st.m[10] - pos[1], st.m[11] - pos[2]};
    float dist = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    g_drift = dist;
    if (dist > g_drift_max) g_drift_max = dist;
    static uint32_t log_ms = 0;
    if (Ms() - log_ms > 2000) {
        log_ms = Ms();
        LOGR("net sync: P%d local (%.2f %.2f %.2f) owner (%.2f %.2f %.2f) drift %.3f m%s", port + 1, pos[0], pos[1],
             pos[2], st.m[9], st.m[10], st.m[11], dist, g_sync ? "" : " (sync off)");
    }
    static bool scanned_a[4] = {};
    static std::vector<uint32_t> copies_a[4];
    static uint32_t scan_ctrl[4] = {};
    static int scan_epoch[4] = {};
    if (scan_ctrl[port] != player || scan_epoch[port] != g_scan_epoch.load()) {   // new controller or left the match: the old copies are stale
        if (scanned_a[port]) LOGR("net scan: reset for port %d (controller %08X -> %08X)", port, scan_ctrl[port], player);
        scan_ctrl[port] = player; scan_epoch[port] = g_scan_epoch.load();
        scanned_a[port] = false; copies_a[port].clear();
    }
    bool& scanned = scanned_a[port];
    std::vector<uint32_t>& copies = copies_a[port];  // every copy of the position the scan found (both frames)
    if (dist > 0.3f && !scanned && !g_setpos) {
        // one-shot: every copy of this player's position in guest RAM, in the controller's frame and the mover's
        scanned = true;
        uint32_t parts0 = kernel::R32(player + kPlayerParts);
        uint32_t mover0 = parts0 ? kernel::R32(parts0 + kPartsMover) : 0;
        float want[2][3] = {{pos[0], pos[1], pos[2]}, {0, 0, 0}};
        if (mover0) std::memcpy(want[1], kernel::HostPtr(mover0 + 0x150), 12);
        LOGR("net scan: controller %08X mover %08X pos (%.3f %.3f %.3f) mover pos (%.3f %.3f %.3f)", player, mover0,
             want[0][0], want[0][1], want[0][2], want[1][0], want[1][1], want[1][2]);
        for (int f = 0; f < 2; f++) {
            int hits = 0;
            std::string out;
            for (uint32_t va = 0x80000000u; va < 0x87FFFFF0u && hits < 40; va += 4) {
                float* v = &G<float>(va);
                if (std::fabs(v[0] - want[f][0]) < 0.02f && std::fabs(v[2] - want[f][2]) < 0.02f &&
                    std::fabs(v[1] - want[f][1]) < 0.05f) {
                    char t[24];
                    std::snprintf(t, sizeof(t), " %08X", va);
                    out += t;
                    hits++;
                    copies.push_back(va | uint32_t(f));   // bit 0 = frame (controller / mover)
                }
            }
            LOGR("net scan frame %d: %d hits:%s", f, hits, out.c_str());
        }
        // who points at each position copy outside the controller and mover: a dword V with H-0x800 <= V <= H
        uint32_t parts_lo = parts0, ctrl_lo = player;
        for (uint32_t va = 0x80000000u; va < 0x80000000u; va += 4) {
            float* v = &G<float>(va);
            bool hit = std::fabs(v[0] - want[0][0]) < 0.02f && std::fabs(v[2] - want[0][2]) < 0.02f;
            if (!hit) continue;
            if (va >= ctrl_lo && va < ctrl_lo + 0x3000) continue;
            if (mover0 && va >= mover0 && va < mover0 + 0x400) continue;
            std::string refs;
            int n = 0;
            for (uint32_t r = 0x80000000u; r < 0x87FFFFF0u && n < 12; r += 4) {
                uint32_t ptr = kernel::R32(r);
                if (ptr > va || va - ptr > 0x800) continue;
                char t[96];
                const char* where = r >= ctrl_lo && r < ctrl_lo + 0x3000 ? "ctrl" :
                                    (parts_lo && r >= parts_lo && r < parts_lo + 0x400) ? "parts" :
                                    (mover0 && r >= mover0 && r < mover0 + 0x400) ? "mover" : "mem";
                uint32_t rel = where[0] == 'c' ? r - ctrl_lo : where[0] == 'p' ? r - parts_lo : where[0] == 'm' && where[1] == 'o' ? r - mover0 : r;
                std::snprintf(t, sizeof(t), " [%s+%X -> %08X +%X]", where, rel, ptr, va - ptr);
                refs += t;
                n++;
            }
            LOGR("net scan refs to %08X:%s", va, refs.c_str());
        }
    }
    // run 30 trace (testmotion=1 only): what moved a copy in the frames before a zig-zag. Per copy a ring of the last 8 frames: the step seen, the correction our
    // hook queued the frame before (kind 0 none / 1 over the deadband / 2 far / 3 newest), the distance from the timeline then, the frame time, the owner's speed
    struct G8Tr { float sx, sz, cx, cz, rl, ov; int kind; uint32_t dt; };
    static G8Tr g8_ring[kNativeHumans][8] = {}; static uint32_t g8_ri[kNativeHumans] = {}, g8_dump_ms = 0, g8_dumps = 0;
    static float g8_corr[kNativeHumans][3] = {}, g8_rl[kNativeHumans] = {}; static int g8_kind[kNativeHumans] = {};
    static uint32_t g8_fdt[kNativeHumans] = {}; static float g8_step[kNativeHumans] = {};   // G8: this copy's last frame time + step (measured every frame below; the correction's speed cap reads them)
    {   // G8 numbers (testmotion=1), EVERY copy-frame (12/06: they used to sit after the "under 2 cm" return below, so a copy that stood on its owner was
        // never counted and its last place was not updated: the next counted step spanned several frames). Per frame: the step, the frame time, the jump rule
        // (over 0.3 m AND faster than 12 m/s over its frame, frame time capped at 100 ms), the owner's speed (from its STATE packets, on its own clock, over
        // >= 100 ms) = "moving" over 1 m/s, and a back-step = the copy steps more than 1 cm against its owner's motion while it moves (two movers fighting)
        static float last_p[kNativeHumans][3], own_ref[kNativeHumans][3], own_v[kNativeHumans][2];
        static float last_s[kNativeHumans][2], last_sl[kNativeHumans] = {};
        static uint32_t last_c[kNativeHumans] = {}, last_ms[kNativeHumans] = {}, own_seq[kNativeHumans] = {}; static uint16_t own_t[kNativeHumans] = {};
        static uint32_t jl_ms = 0, frames = 0, moving = 0, jumps = 0, mjumps = 0, backs = 0, sets = 0, moves = 0, worst_dt = 0; static float worst = 0.f, worst_m = 0.f;
        uint32_t now = Ms();
        {   // the owner's speed
            uint16_t t16; std::memcpy(&t16, &st.pad_[1], 2);
            if (own_seq[port] == 0 || last_c[port] != player) { own_seq[port] = st.seq; own_t[port] = t16; std::memcpy(own_ref[port], &st.m[9], 12); own_v[port][0] = own_v[port][1] = 0.f; }
            else if (st.seq != own_seq[port]) {
                uint16_t dt16 = uint16_t(t16 - own_t[port]);
                if (dt16 > 1000) { own_seq[port] = st.seq; own_t[port] = t16; std::memcpy(own_ref[port], &st.m[9], 12); own_v[port][0] = own_v[port][1] = 0.f; }
                else if (dt16 >= 100) {
                    own_v[port][0] = (st.m[9] - own_ref[port][0]) * 1000.f / float(dt16); own_v[port][1] = (st.m[11] - own_ref[port][2]) * 1000.f / float(dt16);
                    own_seq[port] = st.seq; own_t[port] = t16; std::memcpy(own_ref[port], &st.m[9], 12);
                }
            }
        }
        if (last_c[port] == player && last_ms[port]) {
            uint32_t dt = now - last_ms[port]; float dts = float(std::min<uint32_t>(std::max<uint32_t>(dt, 1u), 100u)) / 1000.f;
            float sx = pos[0] - last_p[port][0], sz = pos[2] - last_p[port][2], step = std::sqrt(sx * sx + sz * sz);
            float ov = std::sqrt(own_v[port][0] * own_v[port][0] + own_v[port][1] * own_v[port][1]);
            bool mov = ov > 1.f && ov < 30.f;   // (over 30 m/s = the owner was put somewhere new, not running)
            frames++; worst_dt = std::max(worst_dt, dt); g8_fdt[port] = dt; g8_step[port] = step;
            if (step < 5.f) {   // (over 5 m = a new life / teleport, not a step)
                bool jump = step > 0.3f && step / dts > 12.f;
                if (jump) jumps++;
                worst = std::max(worst, step);
                if (mov) {
                    moving++; if (jump) mjumps++; worst_m = std::max(worst_m, step);
                    // run 28: a back-step = this frame's step points AGAINST the copy's own step of the frame before (both over 1 cm): a zig-zag, what two movers
                    // fighting over one body look like. The first count compared the step with the owner's speed from its newest STATE: the copy is shown about
                    // 100 ms behind its owner, so every real turn of the owner counted ~6-9 frames (rig 12/07: 17-33 in the first 10 s of EVERY variant, the
                    // set-position control too, 0 after). A real reversal of the owner is one such frame at most.
                    bool back = step > 0.01f && last_sl[port] > 0.01f && sx * last_s[port][0] + sz * last_s[port][1] < 0.f;
                    if (back) backs++;
                    g8_ring[port][g8_ri[port]++ & 7] = G8Tr{sx, sz, g8_corr[port][0], g8_corr[port][2], g8_rl[port], ov, g8_kind[port], dt};
                    if (back && g_test_motion && g8_dumps < 16 && now - g8_dump_ms > 4000) {
                        g8_dump_ms = now; g8_dumps++;
                        std::string t;
                        for (uint32_t k = 0; k < 8; k++) {
                            const G8Tr& e = g8_ring[port][(g8_ri[port] + k) & 7]; char b[112];
                            std::snprintf(b, sizeof(b), " | step %+.3f %+.3f corr%d %+.3f %+.3f off %.3f dt %u ov %.1f", double(e.sx), double(e.sz), e.kind, double(e.cx), double(e.cz), double(e.rl), e.dt, double(e.ov));
                            t += b;
                        }
                        LOGR("humans: G8 trace P%d (8 frames up to a zig-zag; step = seen this frame, corr = queued the frame before)%s", port + 1, t.c_str());
                    }
                }
            }
        }
        if (last_c[port] == player && last_ms[port]) { last_s[port][0] = pos[0] - last_p[port][0]; last_s[port][1] = pos[2] - last_p[port][2]; last_sl[port] = std::sqrt(last_s[port][0] * last_s[port][0] + last_s[port][1] * last_s[port][1]); } else last_sl[port] = 0.f;
        last_c[port] = player; last_ms[port] = now; std::memcpy(last_p[port], pos, 12);
        if (g_hum_move_n) { moves += g_hum_move_n; g_hum_move_n = 0; } if (g_hum_set_n) { sets += g_hum_set_n; g_hum_set_n = 0; }
        if (g_test_motion && now - jl_ms > 10000) {
            if (jl_ms) LOGR("humans: motion (%s): %u copy-frames (%u moving), %u jump(s) over 0.3 m and 12 m/s in a frame (%u while moving), %u back-step(s), worst step %.2f m (moving %.2f m), %u engine translate(s), %u set-position snap(s), %.1f fps, worst frame %u ms",
                            g_cfg_hummove ? (g_cfg_g8target == 2 ? "translate v48" : g_cfg_g8target ? "one mover" : "one mover newest target") : "old set-position", frames, moving, jumps, mjumps, backs, double(worst), double(worst_m), moves, sets, frames * 1000.0 / double(now - jl_ms), worst_dt);
            jl_ms = now; frames = moving = jumps = mjumps = backs = sets = moves = worst_dt = 0; worst = worst_m = 0.f;
        }
    }
    // the owner's facing, also while the copy stands on its owner: a mouse turn is not in the replayed stick
    auto face = [&] {
        std::memcpy(kernel::HostPtr(player + kXform), st.m, 9 * sizeof(float));
        std::memcpy(kernel::HostPtr(player + kBodyHeading), st.heading, sizeof(st.heading));
        // look_heading is left alone: the field is a pointer to the heading the aim turns (mouse.cpp TurnableHeading), and the owner's address means nothing here
        if (g_cfg_humauth) { G<float>(player + kLookYaw) = st.look_yaw; G<float>(player + kLookPitch) = st.look_pitch; }   // G2: the owner's aim up / down (sent since v1, never applied: the copy's vertical aim came from the replayed stick only)
    };
    if (g_sync && dist < 0.02f && g_cfg_mouselook) face();
    if (!g_sync || dist < 0.02f) return;
    // a big error snaps, a small one closes a third each frame
    float k = dist > 3.0f ? 1.0f : 0.35f;
    float add[3] = {d[0] * k, d[1] * k, d[2] * k};
    uint32_t parts = kernel::R32(player + kPlayerParts);
    uint32_t mover = parts ? kernel::R32(parts + kPartsMover) : 0;
    static uint32_t last_snap[4] = {};
    static uint32_t bound_ctrl[4] = {}, bound_ms[4] = {};   // a controller that was bound a moment ago is still being built by the engine (a reload crashed writing through it): no engine snap until it settled
    if (bound_ctrl[port] != player) { bound_ctrl[port] = player; bound_ms[port] = Ms(); }
    bool settled_ctrl = Ms() - bound_ms[port] >= 2000;
    if (g_cfg_hummove && g_setpos && settled_ctrl && g_cfg_g8target == 2) {   // dev g8target=2: v47/v48's hummove=1 exactly (a third of the error toward the newest STATE each frame, all of it over 3 m): the baseline on the same exe
        float kk = dist > 3.0f ? 1.0f : 0.35f;
        float tg[3] = {pos[0] + d[0] * kk, pos[1] + d[1] * kk, pos[2] + d[2] * kk};
        std::memcpy(g_tp[port].pos, tg, 12); g_tp[port].copy = true; g_tp[port].soft = false; g_tp[port].rel = false;
        g_tp[port].ctrl = player; ++g_hum_move_n;
    } else if (g_cfg_hummove && g_setpos && settled_ctrl) {
        // G8 one mover (12/06): a seat 1-4 copy is walked by its owner's replayed pad (dives, rolls, gait: it cannot be taken away), so the pad OWNS the place.
        // The network corrects only real divergence, on the SAME timeline: the place the owner had after the frame of the sample just played (the next
        // sample in the queue carries it; without one, the last two played extrapolated by one frame), never the newest STATE (that is the queue's length
        // ahead: chasing it moved the copy a second time = back-steps on every stop and turn, G8-STATIC-READ s2). Only the part over a 5 cm deadband is
        // translated, at most as far as 's speed allows in this frame. The newest STATE stays the target only over 3 m or when no sample played for 1 s.
        // dev g8target=0 = the newest STATE with the same deadband + cap (the cause, for the proof); g8align=0 = the place of the sample played (one frame older).
        static uint32_t g8_ms = 0, n_corr = 0, n_new = 0, n_in = 0, n_res = 0; static double sum_res = 0, sum_alt = 0;
        uint32_t now = Ms(), fdt = g8_fdt[port] ? g8_fdt[port] : 16u;   // (the frame time measured every frame: a frame that returned early before this branch is not a long frame)
        float dts = float(std::min<uint32_t>(std::max<uint32_t>(fdt, 1u), 100u)) / 1000.f;
        float cur[3], prev[3], nxt[3]; bool nxt_ok; uint32_t pn, pms;
        {
            std::lock_guard lock(g_lock);
            std::memcpy(cur, g_play_cur[port], 12); std::memcpy(prev, g_play_prev[port], 12); std::memcpy(nxt, g_play_next[port], 12);
            nxt_ok = g_play_next_ok[port]; pn = g_play_n[port]; pms = g_play_ms[port];
        }
        nxt_ok = nxt_ok && !(nxt[0] == 0.f && nxt[1] == 0.f && nxt[2] == 0.f);
        bool line_ok = pn >= 1 && now - pms < 1000;
        float al[3], old_[3];   // al = the aligned place (g8align 1), old_ = the sample played (g8align 0)
        for (int i = 0; i < 3; i++) { old_[i] = cur[i]; al[i] = nxt_ok ? nxt[i] : pn >= 2 ? cur[i] + (cur[i] - prev[i]) : cur[i]; }
        const float* tgt = g_cfg_g8align ? al : old_;
        bool use_new = g_cfg_g8target == 0 || !line_ok;
        float r[3];
        if (use_new) for (int i = 0; i < 3; i++) r[i] = d[i];
        else for (int i = 0; i < 3; i++) r[i] = tgt[i] - pos[i];
        float rl = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
        g8_kind[port] = 0; g8_corr[port][0] = g8_corr[port][1] = g8_corr[port][2] = 0.f; g8_rl[port] = rl;
        bool far_off = use_new ? dist > 3.0f : rl > 3.0f;   // over 3 m off the timeline (or off the newest STATE when there is none): a real divergence the pad will not close
        if (line_ok) {   // numbers: how far off the copy is from each timeline (the right alignment is the smaller one while running)
            const float* alt = g_cfg_g8align ? old_ : al;
            float ax = alt[0] - pos[0], ay = alt[1] - pos[1], az = alt[2] - pos[2], ta[3] = {tgt[0] - pos[0], tgt[1] - pos[1], tgt[2] - pos[2]};
            sum_res += std::sqrt(ta[0] * ta[0] + ta[1] * ta[1] + ta[2] * ta[2]); sum_alt += std::sqrt(ax * ax + ay * ay + az * az); n_res++;
        }
        if (far_off) {   // far off (a new life, a stall): the whole way, the newest STATE (absolute)
            float tg[3] = {pos[0] + d[0], pos[1] + d[1], pos[2] + d[2]};
            std::memcpy(g_tp[port].pos, tg, 12); g_tp[port].copy = true; g_tp[port].soft = false; g_tp[port].rel = false; g_tp[port].ctrl = player; ++g_hum_move_n; n_new++;
        } else if (use_new && g_cfg_g8target != 0) {   // no timeline (no sample for 1 s): the old way toward the newest STATE, a third a frame
            float tg[3] = {d[0] * 0.35f, d[1] * 0.35f, d[2] * 0.35f};
            std::memcpy(g_tp[port].pos, tg, 12); g_tp[port].copy = true; g_tp[port].soft = false; g_tp[port].rel = true; g_tp[port].ctrl = player; ++g_hum_move_n; n_new++;
        } else if (rl > kG8Deadband) {   // real divergence: the part over the deadband. a frame may move a copy 0.28 m or 11 m/s over the frame, whichever is more,
            // and the pad moves it too: the correction gets what is left after the copy's own last step (else correction + run = a counted jump), at least 2 cm
            float gain = g_cfg_g8tau > 0 ? 1.f - std::exp(-dts * 1000.f / float(g_cfg_g8tau)) : 1.f;   // run 30: a steady drift (a copy sliding along a wall differently than its owner) meets a steady pull: no step back
            float want = (rl - kG8Deadband) * gain, cap = std::max(0.02f, std::max(0.28f, 11.f * dts) - g8_step[port]), mv = std::min(want, cap), s = mv / rl;
            float tg[3] = {r[0] * s, r[1] * s, r[2] * s};   // a STEP from where the copy is when the state hook takes it (the pad's motion after this hook is kept)
            std::memcpy(g_tp[port].pos, tg, 12); g_tp[port].copy = true; g_tp[port].soft = false; g_tp[port].rel = true; g_tp[port].ctrl = player; ++g_hum_move_n; n_corr++; g8_kind[port] = 1; std::memcpy(g8_corr[port], tg, 12);
        } else n_in++;
        if (g_test_motion && now - g8_ms > 10000) {
            if (g8_ms) LOGR("humans: G8 one mover (target %s, align %s): %u correction(s) over the %.0f cm deadband, %u frame(s) inside it, %u toward the newest state (over 3 m / no sample for 1 s); off the timeline: mean %.3f m (the other alignment %.3f m)",
                            g_cfg_g8target ? "played sample" : "NEWEST STATE", g_cfg_g8align ? "next" : "played", n_corr, double(kG8Deadband * 100.f), n_in, n_new, n_res ? sum_res / n_res : 0.0, n_res ? sum_alt / n_res : 0.0);
            g8_ms = now; n_corr = n_new = n_in = n_res = 0; sum_res = sum_alt = 0;
        }
    } else if (g_setpos && dist > g_setpos_thr && settled_ctrl && Ms() - last_snap[port] >= 60) {   // an error above the threshold: the engine's own set-position (queued for the game thread's state machine hook)
        static uint32_t last_log = 0;
        last_snap[port] = Ms();
        std::memcpy(g_tp[port].pos, &st.m[9], 12); g_tp[port].rel = false;
        g_tp[port].ctrl = player; ++g_hum_set_n;
        if (Ms() - last_log > 3000) { last_log = Ms(); LOGR("net setpos: P%d snap %.2f m via the engine (controller %08X)", port + 1, dist, player); }
    } else if (!copies.empty()) {
        // brute force: the delta into every copy the scan found (controller, history, mover, camera target, scene node)
        float mref[3] = {0, 0, 0};
        if (mover) std::memcpy(mref, kernel::HostPtr(mover + 0x150), 12);
        const float* cref = &G<float>(player + kPos);
        int bad = 0;
        for (uint32_t tagged : copies) {
            uint32_t va = tagged & ~1u; int f = int(tagged & 1u);
            const float* ref = f ? mref : cref;
            float* v = &G<float>(va);
            if (!(std::fabs(v[0] - ref[0]) < 0.5f && std::fabs(v[2] - ref[2]) < 0.5f && std::fabs(v[1] - ref[1]) < 1.0f)) { bad++; continue; }   // no longer a position copy
            for (int i = 0; i < 3; i++) v[i] += add[i];
        }
        static uint32_t badlog = 0;
        if (bad && Ms() - badlog > 5000) { badlog = Ms(); LOGR("net scan: %d stale copies skipped on port %d", bad, port); }
    } else {
        // The small blend also writes the three position copies inside the player's mover object ([parts+0x74] + 0x150 / 0x160 / 0x1EC). Those offsets are
        // only right for the full-size walking mover (0x300 bytes, back pointers to the parts object at +0x18 and +0x104). A copy can have a SHORT mover
        // behind the same pointer (same vtable, 0x160 bytes: seen for the 4th native seat's copy after a kill / rejoin / NEW MATCH on every other PC):
        // the same writes then land in the next heap objects: +0x160 is the next object's first dword, +0x1EC was a slot of the copy's weapon list, and
        // a null slot became a small float (the blend step). The copy's next camera update wrote through it: crash at 0x13F305 in CameraInputs, host and
        // clients at the same moment (12/01: v21 gate UIL5, the rerun, and suite_ui UIH with the guest memory captured). So the mover is written only
        // when it has the walking mover's layout. ini moverguard=0 (dev) = the old blind writes, for the before/after proof.
        bool mover_ok = false;
        if (mover >= 0x80000000u && mover < 0x87FFF000u) {
            mover_ok = !g_mover_guard || (kernel::R32(mover + 0x18) == parts && kernel::R32(mover + 0x104) == parts);
            static uint32_t skip_ctrl[kNativeHumans] = {}, skip_ms[kNativeHumans] = {};   // by native port
            if (!mover_ok && (skip_ctrl[port] != player || Ms() - skip_ms[port] > 30000)) {
                skip_ctrl[port] = player; skip_ms[port] = Ms();
                LOGR("net sync: P%d has a short mover (%08X: +18 %08X +104 %08X, parts %08X): the small blend is not written into it", port + 1, mover, kernel::R32(mover + 0x18), kernel::R32(mover + 0x104), parts);
            }
        }
        for (int i = 0; i < 3; i++) {
            G<float>(player + kPos + 4 * i) += add[i];
            G<float>(player + kPosCopy + 4 * i) += add[i];
            if (mover_ok)
                for (uint32_t o : kMoverPos) G<float>(mover + o + 4 * i) += add[i];
        }
    }
    face();
}
}  // namespace net

namespace net {
// The HUD lays itself out for the number of players (a game variable set at level start: 0 = one player, 1 = two, 2 = three
// or four): the two-player layout stretches the HUD's height by 1.7 because the split views are half as tall. Our local view
// is the whole screen, so the one-player layout is the right one. The variable is found by its writer in the HUD init
// (mov [v],0 / jmp / mov [v],1 / jmp / mov [v],2), so every release of the game works.
static void ForceOnePlayerHud() {
    static uint32_t var = 0;
    static bool scanned = false;
    if (!scanned) {
        scanned = true;
        const uint32_t lo = 0x11000, n = 0x2F0000;  // inside .text on every release
        const uint8_t* t = static_cast<const uint8_t*>(kernel::HostPtr(lo));
        for (uint32_t i = 0; i + 34 < n; i++) {
            if (t[i] != 0xC7 || t[i + 1] != 0x05 || t[i + 6] || t[i + 7] || t[i + 8] || t[i + 9]) continue;
            if (t[i + 10] != 0xEB || t[i + 12] != 0xC7 || t[i + 13] != 0x05 || t[i + 18] != 1 || t[i + 22] != 0xEB) continue;
            if (t[i + 24] != 0xC7 || t[i + 25] != 0x05 || t[i + 30] != 2) continue;
            if (std::memcmp(t + i + 2, t + i + 14, 4) || std::memcmp(t + i + 2, t + i + 26, 4)) continue;
            std::memcpy(&var, t + i + 2, 4);
            break;
        }
        LOGR("net hud: layout variable %08X%s", var, var ? "" : " (not found, HUD left as the game lays it out)");
    }
    if (!var) return;
    uint32_t& mode = kernel::G<uint32_t>(var);
    static uint32_t last = 99;
    if (mode != 0) {
        if (mode != last) LOGR("net hud: layout %u -> 0 (one-player layout on the full view)", mode);
        last = mode;
        mode = 0;
    }
}
}  // namespace net

namespace net {
// Each instance shows its own player's view on the whole screen: the split screen viewport of the local player is
// stretched to full screen, the others shrink to a corner pixel. Viewport +0x1C: x, y, width, height as screen shares.
void AdjustViewport(uint32_t viewport) {
    if (g_probe) {
        static int calls = 0;
        float* q = &kernel::G<float>(viewport + 0x1C);
        static uint32_t seenvp[16] = {}; static int nseen = 0;
        { bool f = false; for (int i = 0; i < nseen; i++) if (seenvp[i] == viewport) f = true; if (!f && nseen < 16) { seenvp[nseen++] = viewport; LOGR("net vp: NEW viewport %08X camera %08X share (%.3f %.3f %.3f %.3f) at call %d", viewport, kernel::R32(viewport + 0x30), double(q[0]), double(q[1]), double(q[2]), double(q[3]), calls); } }
        if (calls++ < 12 || calls % 600 == 0) LOGR("net vp: call %d viewport %08X camera %08X share (%.3f %.3f %.3f %.3f)", calls, viewport, kernel::R32(viewport + 0x30), double(q[0]), double(q[1]), double(q[2]), double(q[3]));
    }
    if (g_enabled && g_coop) {   // campaign co-op, one view: the second controller's viewport (the 3rd one ever drawn: front end, ctrl0, ctrl1) is shrunk to a pixel so it does not cover ctrl0's picture
        static uint32_t order[8] = {}; static int n = 0;
        bool f = false; for (int i = 0; i < n; i++) if (order[i] == viewport) f = true;
        if (!f && n < 8) order[n++] = viewport;
        float* q = &kernel::G<float>(viewport + 0x1C);
        if (g_coopvp == 2 && n >= 3 && (viewport == order[1] || viewport == order[2])) { q[0] = 0; q[1] = viewport == order[1] ? 0.f : 0.5f; q[2] = 1; q[3] = 0.5f; return; }   // debug: both views, ctrl0 on top
        if (n >= 3 && viewport == order[g_coopvp == 1 ? 1 : 2]) { q[0] = 0; q[1] = 0; q[2] = 0.004f; q[3] = 0.004f; return; }
    }
    if (!g_enabled || !g_fullview) return;
    if (g_hudfix) ForceOnePlayerHud();
    float* sh = &kernel::G<float>(viewport + 0x1C);
    static uint32_t known[8] = {};
    static int slot_of[8] = {};
    static const float kFull[4] = {0, 0, 1, 1}, kHidden[4] = {0, 0, 0.004f, 0.004f};
    bool ours = !std::memcmp(sh, kFull, 16) || !std::memcmp(sh, kHidden, 16);
    int slot = -1;
    for (int i = 0; i < 8; i++)
        if (known[i] == viewport) slot = slot_of[i];
    if (!ours) {
        // the game's own shares: full screen is no split, else the quadrant names the player
        if (sh[2] > 0.9f && sh[3] > 0.9f) return;
        bool two = sh[2] > 0.6f;  // two players split top and bottom, four in quarters
        slot = two ? (sh[1] > 0.3f ? 1 : 0) : (sh[1] > 0.3f ? 2 : 0) + (sh[0] > 0.3f ? 1 : 0);
        int free_i = 0;
        for (int i = 0; i < 8; i++)
            if (known[i] == viewport || !known[i]) { free_i = i; break; }
        known[free_i] = viewport;
        slot_of[free_i] = slot;
        static int logged = 0;
        if (logged++ < 8)
            LOGR("net view: viewport %08X share (%.3f %.3f %.3f %.3f) = P%d%s", viewport, sh[0], sh[1], sh[2], sh[3],
                 slot + 1, slot == LocalPort() ? " (local: full screen)" : " (hidden)");
    }
    if (slot < 0) return;
    if (slot == LocalPort()) g_cam = kernel::R32(viewport + 0x30);
    if (g_probe && slot == LocalPort()) {
        static uint32_t pm = 0;
        if (Ms() - pm > 4000) {
            pm = Ms();
            uint32_t cam = kernel::R32(viewport + 0x30);
            LOGR("probe cam: viewport %08X camera %08X player pos (%.2f %.2f %.2f)", viewport, cam, double(g_local_pos[0]), double(g_local_pos[1]), double(g_local_pos[2]));
            if (cam >= 0x80000000u && cam < 0x87FFFF00u) {
                for (int o = 0; o < 0x120; o += 16) {
                    float* f = &kernel::G<float>(cam + o);
                    LOGR("  cam+%03X: %9.3f %9.3f %9.3f %9.3f", o, double(f[0]), double(f[1]), double(f[2]), double(f[3]));
                }
            }
        }
    }
    std::memcpy(sh, slot == LocalPort() ? kFull : kHidden, 16);
}
}  // namespace net

namespace net {
// the game's own cheat getter (hud.cpp): the host's admin powers force cheat bits 6 (invulnerable) and 10 (infinite dead eye) on this instance's player
bool AdminCheat(uint32_t player, uint32_t bit) {
    if (!g_enabled && !OfflineCheats()) return false;
    uint32_t f = g_adm_local.load();
    if (!f) return false;
    static uint32_t logged = 0;
    if (bit == 6 || bit == 10) {
        uint32_t key = (player << 8) | bit;
        if (!(logged & 1) || key != logged >> 1) { }
    }
    if (bit == 6) return (f & 1u) != 0 && int(player) == LocalPort();
    if (bit == 10) return (f & 2u) != 0 && int(player) == LocalPort();
    return false;
}
}  // namespace net


namespace net {
// Which swui menu page is up. Pages are identified by the names of their widgets (logged once per distinct set).
void OnPage(uint32_t page) {
    if (!g_enabled && !g_menu_on) return;
    uint32_t cnt = kernel::R32(page + 0x298);
    if (cnt == 0 || cnt > 200) return;
    uint32_t sig = 2166136261u;
    std::string names;
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t w = kernel::R32(page + 0x40 + i * 4);
        if (!w) continue;
        const char* nm = static_cast<const char*>(kernel::HostPtr(w + 0x28));
        for (const char* c = nm; *c; c++) sig = (sig ^ uint8_t(*c)) * 16777619u;
        if (names.size() < 400) { names += nm; names += ','; }
    }
    if (sig == 0xDF126121u) g_charpage_ms = Ms();   // the Showdown character page
    static uint32_t seen[64] = {}; static int ns = 0;
    for (int i = 0; i < ns; i++) if (seen[i] == sig) return;
    if (ns < 64) seen[ns++] = sig;
    LOGR("page: sig %08X widgets(%u): %s", sig, cnt, names.c_str());
}
}  // namespace net

namespace net {
// dev tool: whole-RAM diff while this instance's stand bot fires; candidates are small ints that keep falling by a few per stage
void AmmoScanTick() {
    static int stage = 0; static uint32_t t_next = 0;
    static std::vector<int32_t> snap; static std::vector<uint32_t> cand;
    const uint32_t base = 0x80000000u, words = 0x08000000u / 4;
    if (!g_match_start || Ms() - g_match_start < 20000 || Ms() < t_next) return;
    int32_t* ram = &kernel::G<int32_t>(base);
    if (stage == 0) { snap.assign(ram, ram + words); stage = 1; t_next = Ms() + 6000; LOGR("ammoscan: snapshot taken"); return; }
    if (stage == 1) {
        for (uint32_t i = 0; i < words; i++) { int32_t o = snap[i], c = ram[i]; if (o > 0 && o <= 1000 && c >= 0 && o - c >= 3 && o - c <= 90) cand.push_back(i); }
        LOGR("ammoscan: %zu candidates after stage 1", cand.size());
        stage = 2; t_next = Ms() + 6000; snap.assign(ram, ram + words); return;
    }
    if (stage >= 2 && stage <= 4) {
        std::vector<uint32_t> keep;
        for (uint32_t i : cand) { int32_t o = snap[i], c = ram[i]; if (o > 0 && c >= 0 && o - c >= 3 && o - c <= 90) keep.push_back(i); }
        cand.swap(keep);
        LOGR("ammoscan: %zu candidates after stage %d", cand.size(), stage);
        snap.assign(ram, ram + words);
        stage++; t_next = Ms() + 6000;
        if (stage == 5) {
            int n = 0;
            for (uint32_t i : cand) {
                if (n++ >= 60) break;
                uint32_t addr = base + i * 4;
                LOGR("ammoscan: cand %08X = %d", addr, ram[i]);
                int hits = 0;
                for (uint32_t r = 0; r < words && hits < 10; r++) {
                    uint32_t v = uint32_t(ram[r]);
                    if (v <= addr && addr - v <= 0x600 && v >= 0x80000000u && (base + r * 4) != addr) { LOGR("ammoscan:   %08X holds %08X (+%X)", base + r * 4, v, addr - v); hits++; }
                }
            }
            for (int pt = 0; pt < 2; pt++) if (g_ctrl_for_scan[pt]) { uint32_t c = g_ctrl_for_scan[pt]; uint32_t parts = kernel::R32(c + 0xC); LOGR("ammoscan: ctrl%d %08X parts %08X +90 %08X +94 %08X +98 %08X", pt, c, parts, kernel::R32(parts + 0x90), kernel::R32(parts + 0x94), kernel::R32(parts + 0x98)); }
        }
    }
}

// the Showdown level name for CommitSession: archive prefixes in the poster order (indices past the verified ones are best guesses)
bool LevelOverride(char* out, size_t cap, char suffix) {
    static const char* kArch[14] = {"hng", "fort", "gun", "bridge", "perf", "coach", "shernit", "ranch", "core", "ghost", "flash", "mans", "int", "colseum"};
    int sel = g_level_sel.load();
    if (sel < 1 || sel > 14) return false;
    std::snprintf(out, cap, "lvl_%s%c", kArch[sel - 1], suffix);
    return true;
}

// the state machine hook (level_pick.cpp) asks every step: a host-requested rematch reloads the level in this process
void RematchLoading() { g_gs_frontend = false; g_gs_loading = true; MacroStartRematch(); }   // the load blocks this thread: the menu knows from now on that an arena is coming (a leave in the first seconds of the load sent no quit request)
void ResetMatchCounters(bool keep_scores) {
    {
        std::lock_guard lock(g_lock);
        for (int i = 0; i < kMaxSlots; i++) { if (!keep_scores) { g_kills[i] = g_deaths[i] = 0; g_kill_seen[i] = 0; } g_remote_states[i] = StatePacket{}; }
    }
    if (!keep_scores) { g_winner = -1; g_match_start = 0; g_reported = false; }
    g_clk_have = false; g_host_winner = -1;   // G7: the last match's word is not this one's
    g_local_hp = g_local_hpmax = -1.f;
}
void ResetMatchCounters() { ResetMatchCounters(false); }
bool KeepScoresOnRematch() { return g_keep_scores.load(); }
void SetKeepScores(bool k) { g_keep_scores = k; }
bool JipEnabled() { return g_cfg_jip; }
bool RematchPending() { return g_rematch.load() > 0; }
void NoteTeardownEsp(uint32_t esp) { g_hang_esp = esp; }
bool SoundStopFix() { return g_sound_fix; }
bool TakeRematchSession(uint32_t* mask, uint32_t* bots) {
    uint32_t m = g_rematch_mask.exchange(0);
    if (!m || !g_rematch_rebuild) return false;
    *mask = m; *bots = g_rematch_bots.load();
    LOGR("rematch: new session, players mask %X, bots %u", m, *bots);
    return true;
}
bool TakeRematch() {
    int r = g_rematch.exchange(0);
    if (r <= 0) return false;
    g_level_sel = r;
    { bool keep = g_keep_scores.exchange(false); if (keep) LOGR("rematch: same map again, the scores stay (a player joined)"); ResetMatchCounters(keep); }
    g_rematch_transit = true;
    g_rematch_busy = Ms();
    g_rematch_gen = g_gen.load();
    LOGR("rematch: reloading the level (map %d)", r - 1);
    return true;
}
// the front end is up for some seconds between two matches. Who left in that time (or whose host did) has no session: the level load crashed every game of the room
bool RematchStillOn() {
    if (g_enabled && g_gen.load() == g_rematch_gen) return true;
    g_rematch_mask = 0; g_rematch_transit = false; g_rematch_busy = 0;
    LOGR("rematch: the room was left between the matches, the game stays at the front end");
    return false;
}

// menu-less match start (state machine hook, front end): the host's START carries a player mask; every instance builds the session itself
// which player is this pointer: 0-3 a human controller or a bot actor, -1 nothing known
// R9.6 probe actors9: hits / downs / respawns of the 9th actor (table index 8), by actor index (it plays no slot)
static int g_a9_last[16]; static float g_a9_hp[16]; static uint32_t g_a9_act[16]; static int g_a9_hits_on = 0, g_a9_hits_by = 0, g_a9_downs = 0, g_a9_kills = 0, g_a9_ups = 0;
static int ActorIndex(uint32_t p) { uint32_t n = kernel::R32(0x67592C); for (uint32_t i = 0; p && i < n && i < 16; i++) if (kernel::R32(0x675930 + 4 * i) == p) return int(i); return -1; }
static void Actors9Hit(uint32_t victim, uint32_t a7) {
    int vi = ActorIndex(victim), ai = ActorIndex(a7);
    if (vi >= 0 && vi < 16 && ai >= 0) g_a9_last[vi] = ai;
    if (vi != 8 && ai != 8) return;
    if (vi == 8) g_a9_hits_on++; else g_a9_hits_by++;
    static int n = 0; if (n++ < 40) LOGR("probe actors9: hit on actor %d by actor %d (victim %08X attacker %08X)", vi, ai, victim, a7);
}
static void Actors9Tick(bool play) {
    static uint32_t said = 0;
    if (!play) { for (int i = 0; i < 16; i++) { g_a9_act[i] = 0; g_a9_last[i] = -1; } return; }
    uint32_t n = kernel::R32(0x67592C);
    for (uint32_t i = 0; i < n && i < 16; i++) {
        uint32_t a = kernel::R32(0x675930 + 4 * i), hc = a >= 0x80000000u && a < 0x87FFF000u ? kernel::R32(a + 0x18) : 0;
        if (hc < 0x80000000u || hc >= 0x87FFFF00u) continue;
        float hp = kernel::G<float>(hc + 0x10);
        if (g_a9_act[i] != a) { g_a9_act[i] = a; g_a9_hp[i] = hp; if (i == 8) LOGR("probe actors9: actor 8 = %08X in play, hp %.0f", a, double(hp)); continue; }
        if (g_a9_hp[i] > 0.f && hp <= 0.f) {
            int k = g_a9_last[i];
            if (i == 8) { g_a9_downs++; LOGR("probe actors9: actor 8 down (last hit by actor %d), %d time(s)", k, g_a9_downs); }
            else if (k == 8) { g_a9_kills++; LOGR("probe actors9: actor %u down, last hit by actor 8 (kill by actor 8 #%d)", i, g_a9_kills); }
        }
        if (i == 8 && g_a9_hp[i] <= 0.f && hp > 0.f) { g_a9_ups++; LOGR("probe actors9: actor 8 back up (respawn #%d), hp %.0f", g_a9_ups, double(hp)); }
        g_a9_hp[i] = hp;
    }
    if (Ms() - said > 30000) { said = Ms(); LOGR("probe actors9: %u actors; actor 8: hits taken %d, hits dealt %d, downs %d, kills %d, respawns %d", n, g_a9_hits_on, g_a9_hits_by, g_a9_downs, g_a9_kills, g_a9_ups); }
}
// R9.6 probe srvpark (dedicated server): the server's own body, moved off its spawn point (the game thread's state hook runs MoveCreature), then put down once
static std::atomic<uint32_t> g_park_ctrl{0}; static float g_park_p[3], g_park_from[3]; static int g_park_state = 0;   // 0 not yet this level, 1 queued, 2 done, 4 moved but NOT down yet (tried again)
static int g_park_tries = 0;
static uint32_t g_park_ms = 0;
static std::atomic<uint32_t> g_move_ctrl{0}; static float g_move_p[3];   // one probe move for the state hook (level_pick.cpp: MoveCreature)
static int SlotOfPtr(uint32_t p) {
    if (!p) return -1;
    for (int i = 0; i < kMaxSlots; i++) if ((CtrlOfSlot(i) == p) || ((BotSlot(i) || PupSlot(i)) && g_bot_act[i] == p)) return i;
    return -1;
}
// a human puppet is a stand-in for a remote player on this PC: its local AI copy must never hurt anybody (the owner's own PC and the shooter's PC decide hits)
// The TakeHit that is running now (game thread; LogHit pushes, HitDone pops). The game's TakeHit (0x1394B0) calls the base routine 0x91500, which scales the
// damage by the victim's own factors and THEN calls Health::TakeDamage (0x272090) with the final number (default.xbe 0x91520-0x915E5). So the hit packets of
// are sent from the TakeDamage hook (DamageScale), with the damage the game was about to subtract, and only when the game really got that far.
// (SYNC-AUDIT G4): what the hit that runs now is: 0 a bullet (or unknown), 1 an explosion's blast, 2 a burn (the TakeHit hook reads it from the radius
// query's hit record: flags 4 / 8 at +0xC). Dynamite, fire bottles and melee all reach the same TakeHit with the thrower's controller as the attacker (read in
// the game: 0x14F7E0 -> radius query 0x14E170 -> creature hit callback 0x88050 -> TakeHit at 0x891A7 / burn at 0x885FD, attacker = projectile owner, vtable + 0x3C),
// so they ride the same hit packets as bullets; the kind is only named in the log (testblast=1) and counted, for the rig's proof.
int g_hit_kind = 0; uint32_t g_hit_req_blast = 0;
void HitKind(int k) { g_hit_kind = k; }
int TestBlast() { return g_test_blast; }
static void TxHit(int as, int vs, float dm);
// G2: the seat 1-4 person whose copy on this PC holds this health (-1 = none: my own player, a bot, a puppet, or not a player at all)
static int HumCopySlot(uint32_t hc) {
    if (!g_cfg_humauth || g_local >= kNativeHumans) return -1;   // on a seat 5-8 player's PC every other seat is a puppet (covers it)
    for (int i = 0; i < kNativeHumans; i++) {
        if (i == g_local || BotSlot(i) || PupSlot(i) || !IsRemote(i)) continue;
        uint32_t c = CtrlOfSlot(i);
        if (InG(c) && kernel::R32(c + 0x18) == hc) return i;
    }
    return -1;
}
float DamageScale(uint32_t hc, float dmg) {   // TakeDamage hook: the room's dmg=X for every player and bot health (native Die still runs at hp <= 0)
    if (!g_enabled || hc < 0x80000000u) return 1.f;
    const HitCtx* hx = g_hitdepth > 0 && g_hitdepth <= 8 ? &g_hitctx[g_hitdepth - 1] : nullptr;
    bool real = std::isfinite(dmg) && dmg > 0.f;
    bool up = hc < 0x87FFFF00u && kernel::G<float>(hc + 0x10) > 0.01f;   // a hit on a body that is already down is nobody's business
    if (g_bot_hostkill_hc.load() == hc) { g_bot_hostkill_hc = 0; return 1.f; }   // / the death the owner ordered passes (TakeBotKill)
    if (g_local != g_host_slot && g_bot_mask && (g_cfg_botauth || g_cfg_bothit)) {
        for (int i = 0; i < kMaxSlots; i++) {
            uint32_t b = g_bot_act[i];
            if (!b || !BotSlot(i) || PupSlot(i) || kernel::R32(b + 0x18) != hc) continue;
            if (g_cfg_bothit && real && up && hx && hx->vs == i && hx->as == g_local) { TxHit(g_local, i, dmg); ++g_hit_req_tx;  if (g_hit_kind) { ++g_hit_req_blast; static int n = 0; if (g_test_blast && n++ < 300) LOGR("bots: my %s hit bot %d here: %.1f asked of the host (#%u)", g_hit_kind == 1 ? "explosion" : "fire", i, double(dmg), g_hit_req_blast); } }   // my hit on a copy of the host's bot: asked of the host
            if (!g_cfg_botauth) break;
            ++g_bot_nohit; return 0.f;   // a client's copy of a bot loses no health here
        }
    }
    if (g_cfg_pupauth && g_pup_mask)   // a human puppet's copy loses no health here either: its owner's PC takes the hit (HitPacket from LogHit) and its hp comes back in the owner's state
        for (int i = 0; i < kMaxSlots; i++) { uint32_t b = g_bot_act[i]; if (b && PupSlot(i) && i != g_local && kernel::R32(b + 0x18) == hc) {
            // its owner takes the hit: sent from here with the number TakeDamage got (TakeHit's own argument is 0 on these paths, rig 12/05)
            if (real && up && hx && hx->vs == i && hx->as >= 0 && hx->as != i && (hx->as == g_local || (g_local == g_host_slot && BotSlot(hx->as) && !PupSlot(hx->as)))) { TxHit(hx->as, i, dmg); if (hx->as != g_local) ++g_hit_bot_tx; }   // v49: the host's bot hit a puppet: counted in the 5 s line like a hit on a seat 1-4 copy (a v48 server printed none, gate DS6)
            ++g_pup_nohit; return 0.f; } }
    if (g_local == g_host_slot && g_cfg_botauth && real && up && hx && BotSlot(hx->as) && hx->vs >= 0 && hx->vs != g_local && !BotSlot(hx->vs) && !PupSlot(hx->vs)) {
        uint32_t c = CtrlOfSlot(hx->vs);   // the host's bot hit its copy of a joined player in seats 1-4: that player's own PC takes the health off
        if (InG(c) && kernel::R32(c + 0x18) == hc) { TxHit(hx->as, hx->vs, dmg); ++g_hit_bot_tx; }
    }
    if (int hs = HumCopySlot(hc); hs >= 0) {   // G2: a copy of a seat 1-4 person loses no health here; MY hit on it is its owner's to take (the bot's hit above is already sent)
        if (real && up && hx && hx->vs == hs && hx->as == g_local) {
            TxHit(g_local, hs, dmg); uint32_t k = ++g_hum_tx;
            static int n = 0; if (n++ < 200) LOGR("humans: my hit on the copy of slot %d (%s): %.1f sent to its owner (#%u)", hs, NameOf(hs).c_str(), double(dmg), k);
        }
        ++g_hum_nohit; return 0.f;
    }
    if (g_rule_dmg == 1.f) return 1.f;
    // only the health this PC owns: my player, and the bots on the host (remote copies are overwritten by their owner's STATE / BOTS)
    uint32_t me = LocalController();
    if (me && kernel::R32(me + 0x18) == hc) return g_rule_dmg;
    if (g_local == g_host_slot)
        for (int i = 0; i < kMaxSlots; i++) { uint32_t b = g_bot_act[i]; if (b && BotSlot(i) && kernel::R32(b + 0x18) == hc) return g_rule_dmg; }
    return 1.f;
}
// whose copy is this health: a remote human's player on this PC (the Die hook names it in the log)
static int RemoteHumanOfHealth(uint32_t hc) {
    for (int i = 0; i < kMaxSlots; i++) {
        if (i == g_local || BotSlot(i)) continue;
        uint32_t c = CtrlOfSlot(i);
        if (c >= 0x80000000u && c < 0x87FFF000u && kernel::R32(c + 0x18) == hc) return i;
    }
    return -1;
}
int TestNoAim() { return g_test_noaim; }
void LogNativeDie(uint32_t hc) {
    uint32_t me = LocalController();
    if (me && kernel::R32(me + 0x18) == hc) { LOGR("health: native Die (local player slot %d, dmg x%.2f)", g_local, double(g_rule_dmg)); return; }
    for (int i = 0; i < kMaxSlots; i++) { uint32_t b = g_bot_act[i]; if (b && kernel::R32(b + 0x18) == hc) { LOGR(PupSlot(i) ? "health: native Die (puppet %d)" : "health: native Die (bot %d)", i); return; } }
    { int s = RemoteHumanOfHealth(hc); if (s >= 0) LOGR("health: native Die (copy of slot %d, %s; hp %.1f, flags %X, shield %u)", s, NameOf(s).c_str(), double(kernel::G<float>(hc + 0x10)), g_adm_flags[s], unsigned(kernel::G<uint8_t>(hc + 0x18))); }
}
float TakeOwnDamage(uint32_t player, uint32_t* hc) {
    if (g_own_dmg.load() <= 0.f || !player || player != LocalController()) return 0.f;
    uint32_t h = kernel::R32(player + 0x18);
    if (h < 0x80000000u || h >= 0x87FFFF00u) return 0.f;
    *hc = h;
    return g_own_dmg.exchange(0.f);
}
// TakeHit hook, before the game counts the hit: is this hit somebody else's to decide? (true = its damage is dropped here)
//  - the attacker is a human puppet (seats 5-8): its AI copy never hurts anybody, the owner's shots are reported by the owner's PC (as before);
//  - on a client the attacker is a copy of the host's bot: only the host's bot hurts (its hits arrive as HitPackets);
//  - on the host a joined player's replayed copy hit a bot: that player's own PC reports the hit (bothit), counting the replay too would count it twice.
bool HitDropped(uint32_t victim, uint32_t a7) {
    if (!g_pup_mask && !g_bot_mask && !g_cfg_humauth) return false;
    int as = SlotOfPtr(a7);
    if (as < 0) return false;
    if (PupSlot(as)) return true;
    if (g_cfg_botauth && g_local != g_host_slot && BotSlot(as)) { ++g_hit_copy_drop; return true; }
    if (g_cfg_bothit && g_local == g_host_slot && as != g_local && !BotSlot(as)) { int vs = SlotOfPtr(victim); if (vs >= 0 && BotSlot(vs) && !PupSlot(vs)) { ++g_hit_replay_drop; return true; } }
    // G2: the attacker is this PC's copy of a seat 1-4 person: that person's own PC reports the hits it lands on anybody (people, bots, puppets)
    if (g_cfg_humauth && g_local < kNativeHumans && as != g_local && as < kNativeHumans && !BotSlot(as) && !PupSlot(as) && IsRemote(as) && SlotOfPtr(victim) >= 0) { ++g_hum_drop; return true; }
    return false;
}
void HitDone() { if (g_hitdepth > 0) g_hitdepth--; g_hit_kind = 0; }   // TakeHit hook, after the game's own TakeHit returned
static void TxHit(int as, int vs, float dm) {   // twice against loss; the receiver drops the second by its id
    static uint32_t hid = (Ms() << 12) ^ g_my_sid;   // not from 1: a rejoined sender's first ids would match the ones the receiver still remembers
    HitPacket hp{}; hp.magic = kHitMagic; hp.src = uint8_t(as); hp.victim = uint8_t(vs); hp.dmg = std::min(dm, 100000.f); if (!++hid) ++hid; hp.id = hid;
    Tx(&hp, sizeof(hp)); Tx(&hp, sizeof(hp));
}
void LogHit(uint32_t victim, uint32_t dmg_bits, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6, uint32_t a7) {
    if (Actors9()) Actors9Hit(victim, a7);
    int vs = SlotOfPtr(victim), as = SlotOfPtr(a7);
    float dm; std::memcpy(&dm, &dmg_bits, 4);
    {   // who hits whom in the TakeHit that starts now (the TakeDamage hook sends the hit packets of bots: DamageScale); HitDone pops it
        bool ok = vs >= 0 && as >= 0 && as != vs;   // not dm: TakeHit's argument is 0 on these paths (rig 12/05: every hit logged 0.0); the real number is TakeDamage's (DamageScale checks it)
        if (g_hitdepth >= 0 && g_hitdepth < 8) g_hitctx[g_hitdepth] = HitCtx{ok ? vs : -1, ok ? as : -1};
        g_hitdepth++;
    }
    if (!g_cfg_pupauth && vs >= 0 && PupSlot(vs) && std::isfinite(dm) && dm > 0.f && as >= 0 && as != vs && (as == g_local || (g_local == g_host_slot && BotSlot(as)))) TxHit(as, vs, dm);   // a hit on a human puppet: its owner takes the damage (as before: the number TakeHit was given)
    if (vs >= 0 && dm > 0.f && as >= 0 && as != vs) { g_last_attacker[vs] = as; g_last_attacker_ms[vs] = Ms(); }
    static int n = 0;
    if (n++ >= 60) return;
    auto in = [](uint32_t p) { return p >= 0x80000000u && p < 0x87FFF000u; };
    float dmg; std::memcpy(&dmg, &dmg_bits, 4);
    uint32_t a3o = in(a3) ? kernel::R32(a3 + 8) : 0, a7o = in(a7) ? kernel::R32(a7 + 8) : 0, a7w = in(a7) ? kernel::R32(a7 + 0x20) : 0;
    uint32_t a3oo = in(a3o) ? kernel::R32(a3o + 8) : 0;
    LOGR("hit: victim %08X(slot %d) dmg %.1f a2 %X a3 %08X(%d) [a3+8] %08X(%d) a4 %X a5 %X a6 %X a7 %08X(%d) [a7+8] %08X(%d) [a7+20] %08X [[a3+8]+8] %08X(%d)",
         victim, SlotOfPtr(victim), double(dmg), a2, a3, SlotOfPtr(a3), a3o, SlotOfPtr(a3o), a4, a5, a6, a7, SlotOfPtr(a7), a7o, SlotOfPtr(a7o), a7w, a3oo, SlotOfPtr(a3oo));
}
std::string OwnedWeapons(uint32_t player) {   // "owned [0,2,9] of 30, current 2" = the weapon type ids the player owns
    auto in = [](uint32_t p) { return p >= 0x80000000u && p < 0x87FFF000u; };
    uint32_t inv = kernel::R32(player + 0x80);
    if (!in(inv)) return "?";
    uint32_t own = kernel::R32(inv + 8);
    unsigned n = kernel::G<uint16_t>(inv + 0x0C);
    if (!in(own) || n > 64) return "?";
    std::string o;
    for (unsigned t = 0; t < n; t++) if (kernel::G<uint8_t>(own + t)) o += (o.empty() ? "" : ",") + std::to_string(t);
    uint32_t parts = kernel::R32(player + 0xC), cur = 0xFFFF;
    if (in(parts)) { uint32_t b = kernel::R32(parts + 0x80); if (in(b)) cur = kernel::R32(b + 0x48); }
    return "owned [" + o + "] of " + std::to_string(n) + ", current " + std::to_string(cur);
}
// P8: the game's dev switch registry asks "is <name> set" (sub_000833D0); online answers come from the room rules
// host-owned pickups: the game thread side lives in game/level_pick.cpp (spawn/take hooks); this is the wire + roles
// the Power ups rule is a per-match constant: frozen when the level loads (ARCHITECTURE-REVIEW row 17); a relay rules change in between waits for the next map
static int PU() { return g_pu_match >= 0 ? g_pu_match : g_rule_powerups; }
bool PickHost() { return g_enabled && PU() > 0 && g_local == g_host_slot; }
bool PickClient() { return g_enabled && PU() > 0 && g_local != g_host_slot; }
int PickLocalSlot() { return g_local; }
int PickRole(uint32_t ctrl, int* slot) {
    // 0 = this PC runs the native take for the controller (host: the host's own player + the bots), 1 = the local player of a client (asks the host),
    // 2 = suppressed (remote players and, on a client, every bot: their takes arrive as TAKEN events)
    // a client's own player is ITS port 0 (the other slots are permuted puppets), so the local controller is tested first
    uint32_t lc = LocalController();
    int s = (lc && ctrl == lc) ? g_local : SlotOfPtr(ctrl); if (slot) *slot = s;
    if (!g_enabled || PU() == 0) return 0;
    if (g_local == g_host_slot) { if (s < 0) return 0; return (s == g_local || BotSlot(s)) ? 0 : 2; }
    return (lc && ctrl == lc) ? 1 : 2;
}
bool PickPop(PickEv* e) {
    PickPacket p;
    { std::lock_guard lk(g_pk_lock); if (g_pkq.empty()) return false; p = g_pkq.front(); g_pkq.pop_front(); }
    e->cmd = p.cmd; e->slot = p.slot; e->src = p.src; e->rank = p.rank; e->suit = p.suit; e->id = p.id; e->recycled = p.recycled; e->type = p.type;
    std::memcpy(e->pos, p.pos, 12); e->a3 = p.a3; e->a4 = p.a4; e->a5 = p.a5; e->e0 = p.e0; e->e1 = p.e1;
    e->hasvel = p.hasvel; std::memcpy(e->vel, p.vel, 12); std::memcpy(e->wpos, p.wpos, 12); std::memcpy(e->rot, p.rot, 36);
    return true;
}
void PickSend(const PickEv& e, int reps) {
    PickPacket p{};
    p.magic = kPickMagic; p.cmd = e.cmd; p.slot = e.slot; p.src = uint8_t(g_local); p.rank = e.rank; p.suit = e.suit; p.id = e.id; p.recycled = e.recycled; p.type = e.type;
    std::memcpy(p.pos, e.pos, 12); p.a3 = e.a3; p.a4 = e.a4; p.a5 = e.a5; p.e0 = e.e0; p.e1 = e.e1; p.hasvel = e.hasvel; std::memcpy(p.vel, e.vel, 12); std::memcpy(p.wpos, e.wpos, 12); std::memcpy(p.rot, e.rot, 36);
    for (int i = 0; i < reps; i++) Tx(&p, sizeof(p));   // UDP: events repeat, the receiver drops duplicates by id
}
uint32_t PokerCtrlOfSlot(int s) {   // the native controller / actor that plays slot s on THIS pc (a client's own player is its port 0)
    if (s < 0 || s >= kMaxSlots) return 0;
    if (s == g_local) return LocalController();
    if (BotSlot(s)) return g_bot_act[s];
    return CtrlOfSlot(s);
}
bool PokerPop(PokerState* o) {
    PokerPacket p;
    { std::lock_guard lk(g_pk_lock); if (!g_pok_new) return false; p = g_pok_rx; g_pok_new = false; }
    o->seq = p.seq; o->lvl = p.lvl; o->round = p.round; o->ncomm = p.ncomm; o->hmask = p.hmask; o->winmask = p.winmask; o->pot = p.pot;
    std::memcpy(o->comm, p.comm, sizeof(o->comm)); std::memcpy(o->hole, p.hole, sizeof(o->hole));
    return true;
}
void PokerReset() { std::lock_guard lk(g_pk_lock); g_pok_new = false; g_pok_rx = PokerPacket{}; }
void PokerSend(const PokerState& st, int reps) {
    PokerPacket p{}; p.magic = kPokerMagic; p.seq = st.seq; p.lvl = st.lvl; p.src = uint8_t(g_local); p.ncomm = st.ncomm; p.hmask = st.hmask; p.winmask = st.winmask; p.round = st.round; p.pot = st.pot;
    std::memcpy(p.comm, st.comm, sizeof(p.comm)); std::memcpy(p.hole, st.hole, sizeof(p.hole));
    for (int i = 0; i < reps; i++) Tx(&p, sizeof(p));
}
void PowerUpsIndexEarly() {
    if (!g_enabled) { g_pu_match = -1; return; }
    g_pu_match = g_rule_powerups;   // frozen for this match
    if (g_pu_match <= 0) return;
    uint32_t prof = kernel::R32(0x6585C0);
    if (prof >= 0x10000u && prof < 0x8000000u) { kernel::W32(prof + 0x20, uint32_t(g_pu_match)); LOGR("rules: profile Power ups index %d set before the level's poker init (frozen for this match)", g_pu_match); }
}
static int g_match_humans = 1;
void NoteMatchHumans(int n) { g_match_humans = n; LOGR("match: %d human player(s)", n); }
int MatchHumans() { return g_match_humans; }
int PickTakeDrop() { uint32_t m = g_pk_dropmask.load(); if (!m) return -1; int s = __builtin_ctz(m); g_pk_dropmask &= ~(1u << s); return s; }
int PickTestSecs() { return g_pktest; }
int PickTestSpawn() { return g_test_spawn; }
uint32_t PickCtrlOfSlot(int s) { return CtrlOfSlot(s); }
uint32_t PickDropCtrl(int s) { return s >= 0 && s < kMaxSlots && (BotSlot(s) || PupSlot(s)) ? g_bot_act[s] : CtrlOfSlot(s); }   // whose body drops: a bot's / puppet's AI actor, else the player's controller
static int g_drop_n[8];
bool PickupsOff() { return g_enabled && PU() == 0; }
void DropSeed(uint32_t ctrl, uint32_t* old_seed) {
    // the game rolls the dropped pickup's type with its LCG (0x652A70): seed it from (victim slot, drop number) so every screen rolls the same card
    int s = SlotOfPtr(ctrl); int n = g_drop_n[(s < 0 ? 7 : s) & 7]++;
    *old_seed = kernel::R32(0x652A70);
    kernel::W32(0x652A70, 0x9E3779B1u * uint32_t(s + 2) ^ 0x85EBCA6Bu * uint32_t(n + 1));
    LOGR("kill drop: slot %d #%d seed %08X", s, n, kernel::R32(0x652A70));
}
int DevSwitch(const char* nm) {
    if (!g_enabled || !nm) return -1;
    int r = -1;
    if (!std::strcmp(nm, "unlockmulti")) r = 1;                                  // every Showdown character and map, for a friend with a fresh save
    else if (!std::strcmp(nm, "nopowerups")) {                                    // asked once per level load: the room's Power ups rule decides (0 off, 1 on, 2 poker pot)
        r = PU() == 0 ? 1 : 0;
        std::memset(g_drop_n, 0, sizeof(g_drop_n));                                   // every screen counts its kill drops from zero
        uint32_t prof = kernel::R32(0x6585C0);
        if (prof >= 0x10000u && prof < 0x8000000u && kernel::R32(prof + 8) == 2) {      // native "Duel" game mode: nobody respawns and our hook bypasses its win test = a stuck match (ABILITIES-RE C-X1)
            LOGR("rules: profile game mode was 2 (native Duel): forced to 0, our rules own the match");
            kernel::W32(prof + 8, 0);
        }
        if (prof >= 0x10000u && prof < 0x8000000u && PU() > 0) { kernel::W32(prof + 0x20, uint32_t(PU())); LOGR("rules: profile Power ups index set to %d", PU()); }   // profile "Power ups" index: 2 = poker pot
    }
    else if (!std::strcmp(nm, "noslowmultiduel")) r = 1;                          // a script-started duel never slows time for one screen only (ABILITIES-RE 3.3)
    else if (!std::strcmp(nm, "friendlyfire")) r = g_rule_ff;
    else if (!std::strcmp(nm, "sharehealth")) r = g_rule_share;
    if (r >= 0) { static int n = 0; if (n++ < 12) LOGR("devswitch: %s -> %d", nm, r); }
    return r;
}
int MaxSlots() { return kMaxSlots; }
int RuleTeams() { return g_rule_teams; }
const char* CharacterCode(int slot) { int i = slot == g_local ? g_cfg_char : (slot >= 0 && slot < kMaxSlots ? g_peer_char[slot] : -1); return i >= 0 && i < NumChars() && !CharOff(i) ? CharCode(i) : nullptr; }
int TakeGiveWeapon() { return g_give_weapon.exchange(-1); }
// v60 point 12 : crouched = byte [ctrl+0xDB] (set only by Crouch 0x8FE10 / Stand 0x8FF10, thiscall ctrl, no args);
// rolling = the creature's roll slot [[actor+0x90]+0x64] is running (+8 != 1), its mode at +0x1A0 (9..16), started by 0x2242A0(mover, mode) (thiscall, ret 4);
// a dive: mover [actor+0x78] +0x28 set, kind at +0x2C (0x224B50(mover, kind)). actor = [ctrl+0xC].
static bool hp_alive(uint32_t c) { uint32_t hc = kernel::R32(c + 0x18); return InG(hc) && hc < 0x87FFFF00u && kernel::G<float>(hc + 0x10) > 0.01f; }
static void PoseRead(uint32_t c, uint8_t* crouch, uint32_t* roll_mode, uint32_t* dive_kind) {
    *crouch = 0; *roll_mode = 0; *dive_kind = 0;
    if (!InG(c)) return;
    *crouch = kernel::G<uint8_t>(c + 0xDB) ? 1 : 0;
    uint32_t act = kernel::R32(c + 0xC); if (!InG(act)) return;
    uint32_t sm = kernel::R32(act + 0x90);
    if (InG(sm) && !kernel::G<uint8_t>(sm + 0x7C)) { uint32_t rs = kernel::R32(sm + 0x64); if (InG(rs) && kernel::R32(rs + 8) != 1) { uint32_t m = kernel::R32(rs + 0x1A0); *roll_mode = m >= 9 && m <= 16 ? m : 0; } }
    uint32_t mv = kernel::R32(act + 0x78);
    if (InG(mv) && kernel::R32(mv + 0x28)) { uint32_t k = kernel::R32(mv + 0x2C); *dive_kind = k >= 1 && k <= 8 ? k : 0; }
}
static void PoseSend(uint32_t player) {
    static uint32_t last_ms = 0, rep_ms = 0, seq = 0; static int reps = 0; static uint8_t last_flags = 0xFF, rseq = 0, rkind = 0; static uint32_t was_roll = 0, was_dive = 0;
    uint8_t cr; uint32_t rm, dk; PoseRead(player, &cr, &rm, &dk);
    bool ev = false;
    if (rm && !was_roll) { rkind = uint8_t(rm); ++rseq; ev = true; ++g_pose_own_roll; }
    else if (dk && !was_dive && !rm) { rkind = uint8_t(0x80 | dk); ++rseq; ev = true; ++g_pose_own_roll; }
    was_roll = rm; was_dive = dk;
    if (cr != last_flags && last_flags != 0xFF && cr) ++g_pose_own_cr;
    if (cr != last_flags || ev) { reps = 3; last_flags = cr; }
    uint32_t now = Ms();
    if (!(reps > 0 && now - rep_ms >= 50) && now - last_ms < 1000) return;
    if (reps > 0) { --reps; rep_ms = now; }
    last_ms = now;
    PosePacket pp{}; pp.magic = kPoseMagic; pp.slot = uint8_t(g_local); pp.flags = cr; pp.roll_seq = rseq; pp.roll_kind = rkind; pp.seq = ++seq;
    Tx(&pp, sizeof(pp)); ++g_pose_tx;
    if (ev) { static int n = 0; if (n++ < 60) LOGR("pose: my %s kind %u sent (#%u)", rkind & 0x80 ? "dive" : "roll", unsigned(rkind & 0x7F), unsigned(rseq)); }
}
// state hook, once a frame: one engine call for crouch / stand / roll of a copy (or the rig's own test move), *tag goes back to PoseDone with the result
bool TakePoseCmd(uint32_t* ecx, uint32_t* fn, int32_t* arg, int* tag) {
    if (g_cfg_posesync <= 0 || !g_enabled || g_puppet || input::GetScreen() != input::Screen::Play) return false;
    uint32_t now = Ms();
    {   static uint32_t lg = 0;
        if (now - lg > 10000) { lg = now;
            if (g_pose_tx || g_pose_rx) LOGR("pose: sent %u (own crouches %u, rolls %u), got %u; copies: crouch matches %u of %u frames (%.1f %%), crouch calls ok %u refused %u, stand ok %u refused %u, rolls asked %u started %u refused %u late %u",
                g_pose_tx, g_pose_own_cr, g_pose_own_roll, g_pose_rx, g_pose_match, g_pose_frames, g_pose_frames ? 100.0 * g_pose_match / g_pose_frames : 0.0, g_pose_cr_ok, g_pose_cr_no, g_pose_st_ok, g_pose_st_no, g_pose_roll_ask, g_pose_roll_ok, g_pose_roll_no, g_pose_roll_late); } }
    if (g_test_pose > 0) {   // rig: my own player crouches / stands every 3 s and rolls every 5 s (the owner side then sees and sends it like a person's own move)
        static uint32_t tc = 0, tr = 0, tme = 0; static int mi = 0; uint32_t me = LocalController();
        if (me != tme) { tme = me; tc = now; tr = now; }   // a new match / life: 3 s before the first test move (a Crouch in the new level's first frame crashed)
        if (InG(me) && hp_alive(me) && now - tc > 0) {
            if (!tc) tc = now; if (!tr) tr = now + 1500;
            if (now - tc > 3000) { tc = now; *ecx = me; *fn = kernel::G<uint8_t>(me + 0xDB) ? 0x8FF10u : 0x8FE10u; *arg = -1; *tag = 100; return true; }
            uint32_t act = kernel::R32(me + 0xC), mv = InG(act) ? kernel::R32(act + 0x78) : 0;
            if (InG(mv) && int32_t(now - tr) > 5000) { static const int32_t km[4] = {0xA, 0xB, 0xC, 0xF}; tr = now; *ecx = mv; *fn = 0x2242A0u; *arg = km[mi++ & 3]; *tag = 101; return true; }
        }
    }
    int pick = -1; int op = 0;
    for (int s = 0; s < kMaxSlots; s++) {
        // the AI-class copies of people: seats 5-8 puppets, and in a house room every other person (native seat, AI class 0x3D9C30); never bots, never player-class copies
        if (s == g_local || !(PupSlot(s) || !BotSlot(s))) continue;   // only people send pose packets (freshness below), so a slot with none is skipped
        uint32_t c = CtrlOfSlot(s);
        uint32_t pm = g_pose_ms[s].load();
        if (!InG(c) || kernel::R32(c) != 0x3D9C30u || !pm || now - pm > 1500 || !hp_alive(c)) { g_pose_mine[s] = false; continue; }
        uint32_t w = g_pose_word[s].load(); uint8_t want = w & 1u, rq = uint8_t(w >> 8); uint32_t rk = (w >> 16) & 0xFFu;
        if (c != g_pose_ctrl[s]) { g_pose_ctrl[s] = c; g_pose_quiet[s] = now + 3000; g_pose_rseq_done[s] = rq; g_pose_roll_ms[s] = 0; }   // a new copy (match / life): 3 s quiet, no old roll
        if (int32_t(now - g_pose_quiet[s]) < 0) continue;
        uint8_t have = kernel::G<uint8_t>(c + 0xDB) ? 1 : 0;
        ++g_pose_frames; if (have == want) ++g_pose_match;
        if (rq != g_pose_rseq_done[s]) { g_pose_rseq_done[s] = rq; if (rk) { g_pose_roll_kind[s] = rk; g_pose_roll_ms[s] = now | 1u; ++g_pose_roll_ask; } }
        if (pick >= 0) continue;
        if (g_pose_roll_ms[s]) {
            if (now - g_pose_roll_ms[s] > 400) { g_pose_roll_ms[s] = 0; ++g_pose_roll_late; }
            else { pick = s; op = 3; continue; }
        }
        if (have != want && now - g_pose_try_ms[s] > 150) { pick = s; op = want ? 1 : 2; }
    }
    if (pick < 0) return false;
    uint32_t c = CtrlOfSlot(pick);
    g_pose_try_ms[pick] = now;
    if (op == 1) { *ecx = c; *fn = 0x8FE10u; *arg = -1; }
    else if (op == 2) { *ecx = c; *fn = 0x8FF10u; *arg = -1; }
    else {
        uint32_t act = kernel::R32(c + 0xC), mv = InG(act) ? kernel::R32(act + 0x78) : 0;
        if (!InG(mv)) { g_pose_roll_ms[pick] = 0; ++g_pose_roll_no; return false; }
        uint32_t k = g_pose_roll_kind[pick];
        *ecx = mv; if (k & 0x80u) { *fn = 0x224B50u; *arg = int32_t(k & 0x7Fu); } else { *fn = 0x2242A0u; *arg = int32_t(k); }
    }
    *tag = pick * 4 + op;
    return true;
}
void PoseDone(int tag, uint32_t eax) {
    bool ok = (eax & 0xFFu) != 0;
    if (tag >= 100) { static int n = 0; if (n++ < 40) LOGR("pose test: my own %s returned %u", tag == 100 ? "crouch/stand" : "roll", unsigned(eax & 0xFFu)); return; }
    int s = tag / 4, op = tag % 4; if (s < 0 || s >= kMaxSlots) return;
    static int n = 0;
    uint32_t pc = CtrlOfSlot(s);
    if (op == 1) { ok = InG(pc) && kernel::G<uint8_t>(pc + 0xDB); ok ? ++g_pose_cr_ok : ++g_pose_cr_no; g_pose_mine[s] = ok; if (n++ < 60) LOGR("pose: copy %d crouch %s", s, ok ? "ok" : "refused"); }
    else if (op == 2) { ok = InG(pc) && !kernel::G<uint8_t>(pc + 0xDB); ok ? ++g_pose_st_ok : ++g_pose_st_no; if (n++ < 60) LOGR("pose: copy %d stand %s", s, ok ? "ok" : "refused"); }
    else if (op == 3) { if (g_pose_roll_kind[s] & 0x80u) { g_pose_roll_ms[s] = 0; ok ? ++g_pose_roll_ok : ++g_pose_roll_no; if (n++ < 60) LOGR("pose: copy %d dive kind %u returned %u", s, unsigned(g_pose_roll_kind[s] & 0x7Fu), unsigned(eax & 0xFFu)); return; }
        if (ok) { g_pose_roll_ms[s] = 0; ++g_pose_roll_ok; if (n++ < 60) LOGR("pose: copy %d %s kind %u started", s, g_pose_roll_kind[s] & 0x80u ? "dive" : "roll", unsigned(g_pose_roll_kind[s] & 0x7Fu)); } }
}
bool TakeCopyGive(uint32_t* ctrl, int* type) {   // G6, state hook: the next weapon a copy of a seat 1-4 person gets because its owner owns it
    int s = g_copy_give_slot.exchange(-1), t = g_copy_give_type.exchange(-1);
    if (s < 0 || s >= kNativeHumans || t < 0 || !IsRemote(s)) return false;
    uint32_t c = CtrlOfSlot(s);
    if (!InG(c) || !CopyStands(c)) return false;
    *ctrl = c; *type = t;
    return true;
}
void CopyGiveDone(uint32_t ctrl, int type) {
    for (int s = 0; s < kNativeHumans; s++) if (CtrlOfSlot(s) == ctrl) { LOGR("humans: the copy of slot %d (%s) got weapon type %d its owner owns; %s", s, NameOf(s).c_str(), type, OwnedWeapons(ctrl).c_str()); return; }
}
void HookAlive() { if (!g_hook_alive.exchange(true)) LOGR("hooks: the state machine hook is running (the game code is linked with our RDR.lib)"); }
bool HooksOk() { return g_hook_alive.load(); }
// P7: engine set-position (sub_001EB490) requests: the sync code queues them, the state machine hook (which has a guest context) runs them
// v40 (bots slid instead of running): the engine's set-position (0x1EB490) ends in the body's reset
// (0xCE140: every velocity, force and contact of the physics body [[actor+0xC]+0x10] set to zero). called it on every copy every frame, so a
// copy's body never had a speed and the game's gait code (walk / run are picked from the speed) played the standing pose while we dragged it.
// A per-frame step now only MOVES the body: the same delta is added to the actor's position and to the body's position copies, nothing is reset.
// botvel=2 (default) also holds the body's speed at its owner's drawn speed (VelSet). botvel=0 = the old engine call (the before of the proof).
namespace {
std::atomic<uint32_t> g_soft_sets{0}, g_soft_refused{0}, g_vel_sets{0};
bool SoftSet(uint32_t a, const float pos[3], const float vel[3]) {
    uint32_t parts = kernel::R32(a + 0xC); if (!InG(parts)) return false;
    uint32_t M = kernel::R32(parts + 0x10); if (!InG(M) || !InG(M + 0x300)) return false;
    if (kernel::R32(M + 0x34) != a + 0x28) { g_soft_refused++; return false; }   // not the body layout this was read from: the engine call does it
    float* cur = &kernel::G<float>(a + 0x4C);
    float d[3] = {pos[0] - cur[0], pos[1] - cur[1], pos[2] - cur[2]};
    if (!(std::fabs(d[0]) < 1.f && std::fabs(d[1]) < 1.f && std::fabs(d[2]) < 1.f)) { g_soft_refused++; return false; }
    static const uint32_t kPosCopies[] = {0x5C, 0x8C, 0x1C8, 0x1E0, 0x1EC, 0x1F8};   // the body's matrix + last matrix (pos at +0x24) and its four position vectors (all filled from the actor's in 0xCE140)
    for (uint32_t o : kPosCopies) { float* v = &kernel::G<float>(M + o); if (std::fabs(v[0] - cur[0]) < 2.f && std::fabs(v[1] - cur[1]) < 2.f && std::fabs(v[2] - cur[2]) < 2.f) for (int k = 0; k < 3; k++) v[k] += d[k]; }
    for (int k = 0; k < 3; k++) cur[k] = pos[k];
    g_soft_sets++;
    return true;
}
// the copy's body speed = its owner's drawn speed (x, z; the height is the body's own: it still falls), every frame, also 0 while the owner stands
// (left to itself the copy's own AI ran on the spot). The game's gait code picks stand / walk / run from this.
struct LegBody { uint32_t a = 0, M = 0, ms = 0; };
LegBody g_legs[16]; std::atomic<uint32_t> g_legs_sets{0}, g_legs_off{0};
void LegsOffBody(LegBody& L);
static const uint32_t kBodyVel[] = {0xE4, 0xF0, 0xFC, 0x154};   // rig 12/05 (loco_probe): on the host a running bot holds its velocity in these four vectors; the engine's reset zeroes them
// / one step of a followed copy's turn toward its owner's newest facing, in the BODY's matrix B+0x68 (BodyStep copies it over the creature's at
// the start of every step) and the creature's own rows, at most kFaceRate a second; the copy's own turn speed B+0x10C is zeroed. M = its body (checked by the caller).
void FaceWrite(uint32_t a, uint32_t M) {
    {
        FaceTgt* ft = nullptr; uint32_t now = Ms();
        for (auto& t : g_face_tgt) if (t.act == a && t.ms && now - t.ms < 500) { ft = &t; break; }
        if (ft && InG(M + 0x110)) {
            float* B = &kernel::G<float>(M + 0x68); float* C = &kernel::G<float>(a + 0x28); const float* T = ft->r;
            bool fin = true; for (int k = 0; k < 9; k++) if (!std::isfinite(B[k]) || !std::isfinite(T[k])) fin = false;
            float bl = std::sqrt(B[6] * B[6] + B[8] * B[8]), tl = std::sqrt(T[6] * T[6] + T[8] * T[8]);
            if (fin && bl > 0.1f && tl > 0.1f) {
                const float kFaceRate = float(g_cfg_facerate) * 0.0174533f;   // radians a second (540 degrees: 1080)
                uint32_t dms = ft->last ? now - ft->last : 1000; ft->last = now;
                float step = kFaceRate * 0.001f * float(std::min<uint32_t>(dms, 100));
                float dot = (B[6] * T[6] + B[8] * T[8]) / (bl * tl), crs = (B[6] * T[8] - B[8] * T[6]) / (bl * tl);
                float ang = std::atan2(crs, dot);   // signed, in the (x, z) plane of the rows
                if (dms >= 500 || std::fabs(ang) <= step) { std::memcpy(B, T, 36); g_face_sets++; }   // there (or a new life / the first frame): the owner's whole 3x3
                else {   // one step of the turn: every row turned by the same angle about the up axis
                    float t = ang > 0.f ? step : -step, c = std::cos(t), sn = std::sin(t);
                    for (int row = 0; row < 3; row++) { float x = B[row * 3], z = B[row * 3 + 2]; B[row * 3] = x * c - z * sn; B[row * 3 + 2] = x * sn + z * c; }
                    g_face_steps++;
                }
                std::memcpy(C, B, 36);
                kernel::G<float>(M + 0x10C) = 0.f;   // the copy's own turn speed (its AI's throttle B+0xC4 builds it again: a fraction of a degree until the next frame)
            }
        }
    }
}
void VelSet(uint32_t a, const float vel[3]) {
    if (g_cfg_botvel < 2) return;
    uint32_t parts = kernel::R32(a + 0xC); if (!InG(parts)) return;
    uint32_t M = kernel::R32(parts + 0x10); if (!InG(M) || !InG(M + 0x300) || kernel::R32(M + 0x34) != a + 0x28) return;
    for (uint32_t o : kBodyVel) { float* v = &kernel::G<float>(M + o); v[0] = vel[0]; v[2] = vel[2]; }
    g_vel_sets++;
    if (g_cfg_botface > 0) FaceWrite(a, M);   // the facing, before the legs (they are measured along it)
    if (g_cfg_botlegs > 0) {   // the legs. BodyStep: E4 = -DC x (matrix row +0x18) + E0 x (matrix row +0), matrix = [B+0x34] = the creature's (checked above)
        const float* R = &kernel::G<float>(a + 0x28);
        float f = vel[0] * R[6] + vel[2] * R[8], r = vel[0] * R[0] + vel[2] * R[2];
        if (std::isfinite(f) && std::isfinite(r)) {
            kernel::G<float>(M + 0x12C) = -f; kernel::G<float>(M + 0x134) = r; *static_cast<uint8_t*>(kernel::HostPtr(M + 0x138)) = 1;
            LegBody* slot = nullptr; uint32_t now = Ms();
            for (auto& L : g_legs) if (L.a == a && L.M == M) { slot = &L; break; }
            if (!slot) for (auto& L : g_legs) if (!L.M) { slot = &L; break; }
            if (!slot) { slot = &g_legs[0]; for (auto& L : g_legs) if (now - L.ms > now - slot->ms) slot = &L; LegsOffBody(*slot); }
            slot->a = a; slot->M = M; slot->ms = now; g_legs_sets++;
        }
    }
}
// the switch goes off the moment a copy is not followed (dead here or on its owner's PC, its owner silent, the match over): its legs are its own again.
// A body is only written when it is still that creature's (creature -> parts -> body -> back to the creature's matrix) and the creature is in the actor list.
bool LegBodyOk(uint32_t a, uint32_t M) {
    if (!InG(a) || !InG(M) || !InG(M + 0x300)) return false;
    uint32_t parts = kernel::R32(a + 0xC);
    if (!InG(parts) || kernel::R32(parts + 0x10) != M || kernel::R32(M + 0x34) != a + 0x28) return false;
    uint32_t n = kernel::R32(0x67592C); for (uint32_t k = 0; k < n && k < 16; k++) if (kernel::R32(0x675930 + 4 * k) == a) return true;
    return false;
}
void LegsOffBody(LegBody& L) {
    if (L.M && LegBodyOk(L.a, L.M)) { *static_cast<uint8_t*>(kernel::HostPtr(L.M + 0x138)) = 0; kernel::G<float>(L.M + 0x12C) = 0.f; kernel::G<float>(L.M + 0x134) = 0.f; g_legs_off++; }
    L = LegBody{};
}
void LegsOff(uint32_t a) { if (a) for (auto& L : g_legs) if (L.M && L.a == a) LegsOffBody(L); }
void LegsSweep(bool all) { uint32_t now = Ms(); for (auto& L : g_legs) if (L.M && (all || now - L.ms > 200)) LegsOffBody(L); }
// dev testloco=1: what the body of every bot / copy holds (to read which numbers are its speed): every 300 ms the real speed and the non-zero floats of the body
void LocoDiag() {
    if (!g_test_loco) return;
    static uint32_t last = 0; static float pp[kIds][3]; static uint32_t pa[kIds];
    uint32_t now = Ms(); if (now - last < 300) return; float dt = float(now - last) / 1000.f; last = now;
    for (int s = 0; s < kMaxSlots; s++) {
        uint32_t a = g_bot_act[s]; if (!InG(a)) { pa[s] = 0; continue; }
        { uint32_t n = kernel::R32(0x67592C); bool live = false; for (uint32_t k = 0; k < n && k < 16; k++) if (kernel::R32(0x675930 + 4 * k) == a) live = true; if (!live) { pa[s] = 0; continue; } }
        float p[3]; std::memcpy(p, kernel::HostPtr(a + 0x4C), 12);
        uint32_t parts = kernel::R32(a + 0xC), M = InG(parts) ? kernel::R32(parts + 0x10) : 0;
        if (pa[s] == a && InG(M) && InG(M + 0x300)) {
            float sp = std::sqrt((p[0] - pp[s][0]) * (p[0] - pp[s][0]) + (p[2] - pp[s][2]) * (p[2] - pp[s][2])) / dt;
            std::string o; char b[40];
            for (uint32_t off = 0x98; off < 0x1C8; off += 4) { float v = kernel::G<float>(M + off); if (std::isfinite(v) && std::fabs(v) > 0.02f && std::fabs(v) < 200.f) { std::snprintf(b, sizeof(b), " %X=%.2f", off, double(v)); o += b; } }
            for (uint32_t off = 0x204; off < 0x2C0; off += 4) { float v = kernel::G<float>(M + off); if (std::isfinite(v) && std::fabs(v) > 0.02f && std::fabs(v) < 200.f) { std::snprintf(b, sizeof(b), " %X=%.2f", off, double(v)); o += b; } }
            { uint32_t src = kernel::R32(M + 0x34); float sx = 0, sy = 0, sz = 0; if (InG(src) && InG(src + 0x30)) { sx = kernel::G<float>(src + 0x24); sy = kernel::G<float>(src + 0x28); sz = kernel::G<float>(src + 0x2C); }
              uint32_t hc = kernel::R32(a + 0x18);
              std::snprintf(b, sizeof(b), " ");
              char w[260]; std::snprintf(w, sizeof(w), " | pos %.2f %.2f %.2f src %08X%s at %.2f %.2f %.2f home %.2f %.2f %.2f hp %.0f f114 %u f119 %u f139 %u st %08X %08X", double(p[0]), double(p[1]), double(p[2]), src, src == a + 0x28 ? "(own)" : "(OTHER)", double(sx), double(sy), double(sz),
                  double(kernel::G<float>(a + 0x5A0)), double(kernel::G<float>(a + 0x5A4)), double(kernel::G<float>(a + 0x5A8)), InG(hc) ? double(kernel::G<float>(hc + 0x10)) : -1.0, unsigned(kernel::R32(M + 0x114) & 0xFF), unsigned(kernel::R32(M + 0x118) >> 8 & 0xFF), unsigned(kernel::R32(M + 0x138) >> 8 & 0xFF), kernel::R32(a + 0x10), kernel::R32(a + 0x14));
              o = std::string(w) + o; }
            LOGR("loco: slot %d act %08X body %08X speed %.2f m/s dxz %.2f %.2f |%s", s, a, M, double(sp), double((p[0] - pp[s][0]) / dt), double((p[2] - pp[s][2]) / dt), o.c_str());
        }
        pa[s] = a; std::memcpy(pp[s], p, 12);
    }
    uint32_t ss = g_soft_sets.exchange(0), sr = g_soft_refused.exchange(0);
    static uint32_t acc_s = 0, acc_r = 0, lg = 0; acc_s += ss; acc_r += sr;
    if (now - lg > 10000) { lg = now; LOGR("loco: %u soft set(s) (body moved, not reset), %u refused (engine call instead), %u speed write(s), botvel %d, %u move(s) by the engine's creature translate, %u refused (botmove %d); legs (botlegs %d): %u frame(s) a copy's leg speeds were its owner's, %u switch-off(s)", acc_s, acc_r, g_vel_sets.exchange(0), g_cfg_botvel, g_move_calls.exchange(0), g_move_refused.exchange(0), g_cfg_botmove, g_cfg_botlegs, g_legs_sets.exchange(0), g_legs_off.exchange(0)); acc_s = acc_r = 0; }
}
}  // namespace
void SetWatchCtx(void* c) { watchpos::g_ctxp = c; }
bool g_tp_move = false;
bool TeleportMove() { bool v = g_tp_move; g_tp_move = false; return v; }   // the set just handed out is a copy's: move the creature the engine's way (game thread)
void TeleportMoved(bool ok) { if (ok) g_move_calls++; else g_move_refused++; }
void ClearTeleports() { for (auto& t : g_tp) { t.ctrl = 0; t.rel = false; } }
// G11 botframe (see g_cfg_botframe): the frame's first viewport projection (fov.cpp -> level_pick.cpp CopiesBeforeRender, game thread, guest context).
// true = this frame's pass: BotSmooth has just run here (after every body step of this frame, before the picture); *mask = the slots whose move it queued,
// for the caller to run now through TakeTeleport + MoveCreature. false = not on / not this frame's first projection.
bool BotFramePre(uint32_t* mask) {
    *mask = 0;
    if (g_cfg_botframe <= 0 || g_fr_pre == g_fr_frame || std::this_thread::get_id() != g_fr_tid) return false;   // (a loader thread's projection: never)
    g_fr_pre = g_fr_frame;
    g_fr_in_pre = true; BotSmooth(); g_fr_in_pre = false;
    *mask = g_fr_mask; g_fr_pre_n++;
    return true;
}
// after the pass's moves: where each followed copy is now = where it is drawn (BotSmooth reads it next frame instead of its engine-stepped place)
void BotFrameDrawn() {
    for (int s = 0; s < kMaxSlots; s++) {
        FrDrawn& dw = g_fr_drawn[s];
        uint32_t a = g_bot_act[s];
        if (!((g_fr_seen >> s) & 1) || !InG(a)) { dw.act = 0; continue; }
        if (((g_face_follow >> s) & 1) && g_cfg_botface > 0 && g_cfg_botvel >= 2) {   // the facing once more right before the picture (whatever the copy's own AI turned in this frame's body step)
            uint32_t parts = kernel::R32(a + 0xC), M = InG(parts) ? kernel::R32(parts + 0x10) : 0u;
            if (InG(M) && InG(M + 0x300) && kernel::R32(M + 0x34) == a + 0x28) { FaceWrite(a, M); g_pface_writes++; }
        }
        if (g_test_motion && ((g_face_follow >> s) & 1)) {   // testmotion: the copy's facing as it goes into the picture (after every write of ours) against its owner's newest
            const FaceTgt& ft = g_face_tgt[s]; const float* f = &kernel::G<float>(a + 0x28 + 0x18);
            if (ft.act == a && ft.ms && Ms() - ft.ms < 500) {
                float d = f[0] * ft.r[6] + f[1] * ft.r[7] + f[2] * ft.r[8];
                if (std::isfinite(d)) { float ang = std::acos(std::max(-1.f, std::min(1.f, d))) * 57.29578f; g_pface_sum += ang; g_pface_n++; g_pface_big += ang > 20.f; g_pface_180 += ang > 90.f; g_pface_max = std::max(g_pface_max, ang); if (PupSlot(s)) { g_pface_pup_sum += ang; g_pface_pup_n++; } }
            }
        }
        std::memcpy(dw.p, kernel::HostPtr(a + 0x4C), 12);
        dw.act = (std::isfinite(dw.p[0]) && std::isfinite(dw.p[1]) && std::isfinite(dw.p[2])) ? a : 0u; dw.frame = g_fr_frame;
    }
    g_fr_seen = 0;
}
// testmotion, both botframe values: the followed copies' place at the frame's first projection = what the picture shows (v49: our state-hook place + the
// engine's own step of this frame; botframe=1: our place). Same thresholds as puppet::Step's numbers (a step over 0.3 m faster than kJumpSpeed over the longer
// of its two frames; a jump = over 0.15 m and 15 m/s), hard sets and the quiet windows after spawns / deaths left out. One line every 10 s.
void DrawnWatch() {
    static uint32_t ran = 0;
    if (!g_test_motion || ran == g_fr_frame || std::this_thread::get_id() != g_fr_tid) return;   // the frame's first projection only
    ran = g_fr_frame;
    static float body_off = 0.f;
    static float last[kIds][3]; static uint32_t last_act[kIds] = {}, last_frame[kIds] = {};
    static uint32_t prev_ms = 0, prev_dt = 16, log_ms = 0, n = 0, jumps = 0, big = 0; static float worst = 0.f;
    uint32_t now = Ms(); uint32_t dt = prev_ms ? now - prev_ms : 16; prev_ms = now;
    const float mdt = float(std::max<uint32_t>(std::max(dt, prev_dt), 1u)); prev_dt = dt;
    for (int s = 0; s < kMaxSlots; s++) {
        uint32_t a = g_bot_act[s];
        if (!((g_fr_watch >> s) & 1) || !InG(a)) { last_act[s] = 0; continue; }
        float p[3]; std::memcpy(p, kernel::HostPtr(a + 0x4C), 12);
        if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) { last_act[s] = 0; continue; }
        {   // a second read of the place, from the body: its own matrix's translation (B+0x8C, the body copies it over the creature's matrix when it has no
            // parent B+0x98; STATIC read 12/07, rdr-g11c/re/agent): our move must have moved it too, else the picture could still be elsewhere
            uint32_t P = kernel::R32(a + 0xC), B = InG(P) ? kernel::R32(P + 0x10) : 0u;
            if (InG(B) && !kernel::R32(B + 0x98)) { float q[3]; std::memcpy(q, kernel::HostPtr(B + 0x8C), 12); float o = puppet::Dist(p, q); if (std::isfinite(o)) body_off = std::max(body_off, o); }
        }
        if (last_act[s] == a && last_frame[s] + 1 == g_fr_frame) {
            float st = puppet::Dist(p, last[s]);
            n++; worst = std::max(worst, st);
            if (st > 0.3f && st * 1000.f / mdt > puppet::kJumpSpeed) big++;
            if (st > 0.15f && st * 1000.f / mdt > 15.f) jumps++;
        }
        std::memcpy(last[s], p, 12); last_act[s] = a; last_frame[s] = g_fr_frame;
    }
    if (now - log_ms > 10000) {
        if (log_ms) LOGR("bots: drawn (G11, botframe %d): %u copy-frame(s) at the picture, %u jump(s), %u step(s) over 0.3 m, worst step %.2f m; %u pre-render pass(es), %u frame(s) with no render (moved in the state hook), %u hold(s) (a still copy put back where it was drawn); the engine's own step taken back: mean %.3f m, max %.2f m (%u copy-frames); body matrix off the place: max %.3f m (refused moves: the 'loco:' line); legs (D104, botlegs %d): %u of %u still copy-frame(s) the engine walked on the spot, %u of %u moving copy-frame(s) it moved under half the owner's speed",
                         g_cfg_botframe, n, jumps, big, double(worst), g_fr_pre_n.exchange(0), g_fr_late_n.exchange(0), g_fr_hold_n.exchange(0),
                         g_fr_eng_n ? g_fr_eng_sum / g_fr_eng_n : 0.0, double(g_fr_eng_max), g_fr_eng_n, double(body_off), g_cfg_botlegs, g_fr_spot_n, g_fr_still_n, g_fr_glide_n, g_fr_move_n);
        if (log_ms && g_face_n) LOGR("bots: facing: %u write(s) of the host's facing into a copy, the copy was %.1f degrees off on average, %u over 20 degrees, worst %.0f", g_face_n, g_face_sum / g_face_n, g_face_big, double(g_face_max));
        if (log_ms && g_dface_n) LOGR("bots: facing at the picture: %u copy-frame(s), %.1f degrees off the host's newest facing on average, %u over 20 degrees, %u turn(s) of over 15 degrees between two pictures (D106, botface %d: %u time(s) the owner's facing was reached, %u step(s) of a turn)", g_dface_n, g_dface_sum / g_dface_n, g_dface_big, g_dface_flick, g_cfg_botface, g_face_sets.exchange(0), g_face_steps.exchange(0));
        if (log_ms && (g_pface_n || g_pface_writes)) LOGR("bots: facing into the picture (botface %d, facerate %d): %u copy-frame(s), %.1f degrees off the owner's newest facing on average, %u over 20 degrees, %u over 90, worst %.0f; people's copies %u frame(s) %.1f degrees; %u pre-render facing write(s)",
                                                          g_cfg_botface, g_cfg_facerate, g_pface_n, g_pface_n ? g_pface_sum / g_pface_n : 0.0, g_pface_big, g_pface_180, double(g_pface_max), g_pface_pup_n, g_pface_pup_n ? g_pface_pup_sum / g_pface_pup_n : 0.0, g_pface_writes);
        g_pface_sum = g_pface_pup_sum = 0; g_pface_n = g_pface_big = g_pface_180 = g_pface_pup_n = g_pface_writes = 0; g_pface_max = 0.f;
        g_dface_sum = 0; g_dface_n = g_dface_big = g_dface_flick = 0;
        g_face_sum = 0; g_face_n = g_face_big = 0; g_face_max = 0.f; g_fr_still_n = g_fr_spot_n = g_fr_move_n = g_fr_glide_n = 0;
        log_ms = now; n = jumps = big = 0; worst = 0.f; body_off = 0.f; g_fr_eng_sum = 0; g_fr_eng_n = 0; g_fr_eng_max = 0.f;
    }
}
// the state hook, once a frame, before its moves: a frame whose render ran no projection gets BotSmooth here and its moves from the hook (after the
// picture, like v49's moves; v49 ran BotSmooth itself earlier, in the pad hook)
void BotFrameEnd() {
    g_fr_tid = std::this_thread::get_id();
    if (g_cfg_botframe > 0 && g_fr_pre != g_fr_frame) {
        for (auto& dw : g_fr_drawn) dw.act = 0;
        BotSmooth(); g_fr_late_n++;
    }
    g_fr_frame++;
}
bool TakeTeleport(int port, uint32_t* ctrl, float pos[3]) {
    if (port < 0 || port >= kMaxSlots) return false;
    uint32_t c = g_tp[port].ctrl.exchange(0);
    bool rel = g_tp[port].rel; g_tp[port].rel = false;   // (cleared every frame: a G8 step never outlives its frame)
    if (uint32_t va = g_tp[port].vel_act) { g_tp[port].vel_act = 0; if (!c || c == va) VelSet(va, g_tp[port].vel); }   // this frame's body speed of a copy, with or without a step
    if (!c) return false;
    *ctrl = c; std::memcpy(pos, g_tp[port].pos, 12);
    if (rel) {   // G8: a step from wherever the copy is now
        if (c < 0x80000000u || c >= 0x87FFF000u) { g_tp[port].soft = g_tp[port].copy = false; return false; }
        for (int i = 0; i < 3; i++) pos[i] += kernel::G<float>(c + 0x4C + 4 * i);
    }
    bool soft = g_tp[port].soft; g_tp[port].soft = false;
    bool copy = g_tp[port].copy; g_tp[port].copy = false;
    g_tp_move = copy && g_cfg_botmove > 0;   // the state hook moves the whole creature (engine translate); its fallback is the old set-position
    if (g_tp_move) return true;
    if (soft && g_cfg_botvel > 0 && SoftSet(c, pos, g_tp[port].vel)) return false;   // done here, the engine's set-position (a full reset of the body) is not called
    return true;
}
// (g_test_mount declared above) ini testmount=1: every ~10 s ask the game to mount the nearest horse (P9 step 1)
bool TestMount() { return g_test_mount; }
bool ProbeActors() { return g_probe_actors; }
uint32_t LocalController() { return g_puppet ? CtrlOfSlot(0) : CtrlOfSlot(g_local); }
void SetBotMask(uint32_t m, uint32_t pup) {
    g_bot_mask = m & ~pup; g_pup_mask = pup; m = g_bot_mask;
    // v44: "left" is a mark on a HUMAN seat (its cowboy is taken out, its death is not a kill). It was only cleared when this PC went offline, so a bot that took
    // the seat of a player who left (at the next map, or at once with the refill) kept the mark: HandleKill dropped every kill of that bot (no feed line, no score).
    for (int i = 0; i < kMaxSlots; i++) if (((g_bot_mask >> i) & 1) && g_left[i].exchange(false)) LOGR("session: slot %d is a computer player now: the 'left' mark of the player who sat there is cleared", i);
    for (int i = 0; i < kMaxSlots; i++) g_bot_prev_hp[i] = 0.f;
    for (int i = 0; i < kMaxSlots; i++) { g_bot_base[i] = 0.f; g_bot_prev_hp[i] = 0.f; g_bot_gone_ms[i] = 0; g_bot_act[i] = 0; g_bot_hit_in[i] = 0.f; g_bot_hit_src[i] = -1; }
    for (int i = 0; i < kMaxSlots; i++) { g_bf_have[i] = false; g_bf_due[i] = 0; g_bf_tgt[i] = 0; g_bf_tpl[i].have = false; g_bf_gun[i] = 0; }   // (the host's count g_bf_host goes on: a copy takes its first value as the start)
    g_bot_hostkill = 0; g_bot_hostkill_hc = 0; g_hit_in = 0.f; g_own_dmg = 0.f;   // nothing asked in the match before reaches this one's bots or my new player
    LOGR("bots: bot slots mask %X difficulty %d", m, g_rule_botdiff);
}
bool TakeDirectStart(uint32_t* mask, uint32_t* bots) {
    uint32_t m = g_direct_mask.exchange(0);
    if (!m) return false;
    if (!g_enabled) { LOGR("direct start: the room was left meanwhile, no map is loaded"); return false; }   // LeaveSession has closed the session already (hosting on this PC it still waits for its relay)
    g_exit_menu = 0;   // a leave asked in an earlier room must not close this match
    *mask = m;
    *bots = g_direct_bots.load();
    ResetMatchCounters();
    LOGR("direct start: mask %X, bots %u, map index %d", m, g_direct_bots.load(), g_level_sel.load() - 1);
    return true;
}
bool DirectStartPending() { return g_direct_mask.load() != 0; }
}  // namespace net

// ---- match authority: the framework owns the match (docs/GAME-MP-TEARDOWN.md, section "Ownership") ----
namespace net {
// The native Showdown rules (bounty limit, fight timer, duel wins: one test, sub_0006D1E0) and the native pause are
// switched off while a session runs a Showdown match: our rules (kills_to_win / time_limit / lives / rotation) end it.
void FormatRuleBanner(char* buf, int n) {
    // the match-start banner from OUR rules (the host's settings), never the template's "first to $3000"
    std::string m = g_mode_name.empty() ? std::string("Match") : g_mode_name;
    int pu = g_pu_match >= 0 ? g_pu_match : g_rule_powerups;
    std::string r;
    if (g_rule_lives > 0) r = std::to_string(g_rule_lives) + (g_rule_lives == 1 ? " life each" : " lives each");
    else if (g_rule_kills > 0) r = std::string(g_rule_teams == 2 ? "First team to " : "First to ") + std::to_string(g_rule_kills) + " kills";
    else r = "Most kills";
    if (g_rule_time > 0) r += ", " + std::to_string(g_rule_time) + " min";
    if (pu == 2) r += ", poker"; else if (pu == 1) r += ", power-ups";
    std::snprintf(buf, size_t(n), "%s: %s", m.c_str(), r.c_str());
}
// native poker centre banner ("Player 3 completed hand" / "Two Pair") -> one line in our right-side feed with the framework name
void PokerFeed(const char* l1, const char* l2) {
    std::string a = l1 ? l1 : "", b = l2 ? l2 : "";
    int p = 0; size_t k = a.find("Player ");
    if (k == 0 && std::sscanf(a.c_str() + 7, "%d", &p) == 1 && p >= 1 && p <= kMaxSlots) {
        size_t sp = a.find(' ', 7); a = NameOf(p - 1) + (sp == std::string::npos ? "" : a.substr(sp));
    }
    if (b.compare(0, 5, "hand_") == 0) {   // string key -> readable hand name ("hand_flush_heart" -> "Flush")
        b = b.substr(5);
        for (const char* su : {"_heart", "_spade", "_club", "_diamond"}) { size_t q = b.find(su); if (q != std::string::npos) b.erase(q); }
        for (auto& c : b) if (c == '_') c = ' ';
        if (!b.empty()) b[0] = char(std::toupper((unsigned char)b[0]));
    } else b.clear();   // the 2nd banner's line 2 is a power string key, not for players
    std::string t = ChatClean(a.c_str(), 60); if (!b.empty()) t += " - " + ChatClean(b.c_str(), 30);
    if (b.empty() && a.size() >= 8 && a.compare(a.size() - 8, 8, " has won") == 0) {   // the 2nd banner ("<name> has won") stays off the feed; the hand name line and the power-up stay
        LOGR("poker banner -> not shown (D62): %s", t.c_str());
        return;
    }
    FeedLine_(t);
    LOGR("poker banner -> feed: %s", t.c_str());
}
uint32_t PokerTestStep() {   // suite (ini testpoker=<slot>[:<sec>[:<every>]], slot 8 = every actor): mask of the slots whose actor completes a forced Straight flush now
    static uint32_t done_for = 0, last = 0;
    if (g_test_poker_slot < 0 || !g_host || !g_match_start) return 0;
    uint32_t now = Ms();
    if (now - g_match_start < uint32_t(g_test_poker_sec) * 1000u) return 0;
    if (done_for == g_match_start && (g_test_poker_every <= 0 || now - last < uint32_t(g_test_poker_every) * 1000u)) return 0;
    if (done_for != g_match_start && g_winner != -1) return 0;   // the first hand of a match only while it runs; the repeats go on through MATCH OVER
    done_for = g_match_start; last = now;
    return g_test_poker_slot >= 8 ? 0xFFu : (1u << g_test_poker_slot);
}
// the slot of a copy this PC does not own (a client's copy of a host bot, a seat 5-8 player's puppet), -1 = not such a copy
static int CopySlotOfActor(uint32_t a) {
    if (!a) return -1;
    for (int sl = 0; sl < kMaxSlots; sl++) {
        if (g_bot_act[sl] != a) continue;
        if (PupSlot(sl)) return g_cfg_pupauth ? sl : -1;
        if (BotSlot(sl)) return g_cfg_botauth && g_local != g_host_slot ? sl : -1;
    }
    return -1;
}
void RespawnOwnership(uint32_t svc) {   // hook on the engine's respawn service (game thread), before it runs: team t at 0x67597C + t * 0x148 (count, members at +0x104), timers at svc + 0x10 + t * 0x20, delay at svc + 0xC
    if (!g_cfg_botlife || !g_enabled || g_sess != 2 || kernel::R32(0x652E30) != 1 || svc < 0x10000u || svc >= 0x87FFF000u) return;   // the service object is a global of the game image, not a heap object
    float delay = kernel::G<float>(svc + 0xC);
    { static uint32_t said = 0; if (said != svc) { said = svc; LOGR("bots: life: respawn service %08X, delay %.1f s: copies come back when their owner does", svc, double(delay)); } }
    if (!(delay > 0.f && delay < 60.f)) return;
    for (uint32_t t = 0; t < 4; t++) {
        uint32_t tb = 0x67597Cu + t * 0x148u, n = kernel::R32(tb);
        if (n > 8) continue;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t a = kernel::R32(tb + 0x104 + 4 * i);
            int sl = CopySlotOfActor(InG(a) ? a : 0);
            if (sl < 0) continue;
            OwnLife& o = g_own_life[sl];
            uint32_t hc = kernel::R32(a + 0x18);
            if (!InG(hc)) continue;
            if (kernel::G<float>(hc + 0x10) > 0.f) { g_life_down[sl] = 0; continue; }   // alive here
            if (!g_life_down[sl]) g_life_down[sl] = Ms() | 1u;
            float& tm = kernel::G<float>(svc + 0x10 + t * 0x20 + i * 4);
            // v52: the copy of a PERSON in seats 5-8 who left the match (or went silent: its copy was taken out after 6 s). It is a computer member to the engine, so past the
            // 3 s delay the service gave it its health back and a spawn point EVERY frame, and the take-out put it down again every frame until the next map (v50 UI8 logs: 60 lines a
            // second on every PC). Its timer is held at 0: it stays down. A person who comes back sends again (o.ms fresh) and the lines below bring the copy up.
            if (PupSlot(sl) && (g_left[sl].load() || (o.ms && Ms() - o.ms > 6000))) {
                tm = 0.f;
                static uint32_t held[kIds] = {};
                if (held[sl] != g_life_down[sl]) { held[sl] = g_life_down[sl]; LOGR("bots: life slot %d: its owner left, its copy stays down (the respawn service's timer is held at 0)", sl); }
                continue;
            }
            if (!o.ms || Ms() - o.ms > 1500) continue;   // no word from its owner lately: the engine's own rule
            if (!o.alive) { tm = 0.f; continue; }   // the owner is down: its copy stays down
            if (tm <= delay) {   // the owner is up: the copy comes back in this step (a computer member respawns at once when its timer is past the delay)
                tm = delay + 1.f; g_life_forced[sl] = Ms() | 1u; g_life_n_back++;
                LOGR("bots: life slot %d: the owner is up, its copy comes back now (down here %u ms)", sl, Ms() - g_life_down[sl]);
            }
        }
    }
}
// hook on the engine's spawn point pick (sub_00137680(index, vec3* home, float* heading), called by the respawn sub_0013A810 with home = controller + 0x5A0):
// a copy comes back where its owner is. The respawn adds the vector at 0x6589B4 to the home it got, so that is taken off here.
void SpawnOverride(uint32_t ctrl, uint32_t home) {
    if (!g_cfg_botlife || !g_enabled || g_sess != 2) return;
    int sl = CopySlotOfActor(ctrl);
    if (sl < 0) return;
    OwnLife& o = g_own_life[sl];
    if (!o.ms || Ms() - o.ms > 1500 || !o.alive) return;
    float* h = &kernel::G<float>(home); float was[3] = {h[0], h[1], h[2]};
    for (int k = 0; k < 3; k++) h[k] = o.pos[k] - kernel::G<float>(0x6589B4 + 4 * k);
    g_life_n_place++;
    float dx = was[0] - h[0], dz = was[2] - h[2];
    LOGR("bots: life slot %d: comes back at its owner's place (%.1f %.1f %.1f); the spawn point picked here was %.1f m from it%s", sl, double(o.pos[0]), double(o.pos[1]), double(o.pos[2]), double(std::sqrt(dx * dx + dz * dz)), g_life_forced[sl] && uint32_t((Ms() | 1u) - g_life_forced[sl]) < 500u ? "" : " (a respawn by this PC's own timer)");
}
bool DeadEyeSlowAllowed() { return !g_enabled || g_de_native; }   // online no PC ever writes the global time scale (0x406528)
int DeadEyeTestStep() {   // suite: 1 = enter the native Dead Eye state now, 2 = leave it
    static uint32_t t0 = 0; static int phase = 0;
    if (g_test_de != 1 || !g_match_start) return 0;
    if (!t0) t0 = Ms();
    uint32_t el = Ms() - t0;
    if (phase == 0 && el > 8000) { phase = 1; return 1; }
    if (phase == 1 && el > 14000) { phase = 2; return 2; }
    return 0;
}
bool OwnsMatch() { return g_authority && g_enabled && kernel::R32(0x652E30) == 1; }   // GameMode 1 = Showdown
// a leave tore the session down but the arena is still up (the quit request was not taken yet: MATCH OVER countdown, a slow frame). Without this the
// game's own match-end test came back for that time, ended the 8-actor match its own way (MultiToMultiWin) and the front end load after it crashed in the
// game's allocator 0x5D650 (v27 gate UIW2, v20 run 2: 3 of 7 forced runs). The test stays off until the front end is reached.
bool LeavingArena() {
    static uint32_t logged = 0; uint32_t la = g_leave_arena_ms.load();
    if (!la || kernel::R32(0x652E30) != 1) return false;
    if (logged != la) { logged = la; LOGR("rules: the native match-end test stays off while the leave waits for the arena to close"); }
    return true;
}
void NativeEndBlocked() {
    static uint32_t n = 0;
    if (n++ == 0) LOGR("rules: the native match-end test is off for this session (bounty limit %d, mode %u): the framework's rules end the match", int(kernel::R32(0x6585C8)), kernel::R32(0x6585C0) >= 0x10000 && kernel::R32(0x6585C0) < 0x8000000 ? kernel::R32(kernel::R32(0x6585C0) + 8) : 99u);
}
bool ExitAnyMode() { return g_exit_any.load(); }
int TakeExitToMenu() { uint32_t v = uint32_t(g_exit_menu.exchange(0)); if (g_test_hang == 2) return 0; return v && Ms() - v < 60000; }   // an old request is dropped, never acted on later
// an actor pointer we remembered is only good while the game still lists it (0x675930[], count 0x67592C): after a level
// reload the old controllers are freed memory
static bool ActorLive(uint32_t a) {
    if (a < 0x80000000u || a >= 0x87FFF000u) return false;
    uint32_t n = kernel::R32(0x67592C);
    if (n > (Actors9() ? 9u : 8u)) return false;
    for (uint32_t i = 0; i < n; i++) if (kernel::R32(0x675930 + 4 * i) == a) return true;
    return false;
}
void GameThreadProgress() {
    uint32_t now = Ms(); g_game_work_ms.store(now, std::memory_order_relaxed);
    if (g_test_slowload > 0 && g_sess != 0) {   // dev: only inside a long blocking stretch of the game thread (300 ms without a step = a load, never a frame of play)
        static uint32_t spent = 0, step_seen = 0;
        uint32_t st = g_game_step_ms.load();
        if (st != step_seen) { step_seen = st; if (spent) LOGR("test: testslowload held this load %u ms", spent); spent = 0; }
        if (Since(now, st) > 300 && spent < uint32_t(g_test_slowload) * 1000u) { Sleep(1000); spent += 1000; g_game_work_ms.store(Ms(), std::memory_order_relaxed); }   // (a load has about 80 texture locks after its first 300 ms: 1 s each reaches the 40-60 s the proofs ask for; 250 ms gave 20 s at most, helper run 12/16)
    }
}   // d3d8.cpp Lock2DSurface
// game thread, every state machine step
void GameStep(bool frontend, bool loading) {
    g_gs_frontend = frontend; g_gs_loading = loading;
    g_game_step_ms = Ms();
    if (!g_game_thread) DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_game_thread, THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
    if (g_test_hang == 6 && g_sess == 2 && g_play_since.load() && Ms() - g_play_since.load() > 15000) { LOGR("test: testhang=6, the game thread hangs in a match"); for (;;) Sleep(1000); }
    if (frontend) { g_exit_menu = 0; g_exit_any = false; }   // already at the front end: nothing to leave (a stale request must not close the NEXT match)
    static bool pause_held = false;
    bool play = !frontend && !loading;
    if (play) { if (!g_play_since.load()) g_play_since = Ms(); } else g_play_since = 0;
    if (Actors9() && OwnsMatch()) Actors9Tick(play);
    if (g_testgoto && g_sess == 2) {   // R9.6 probe, a joined test PC: stand on the given point once (the server's spawn point), then say what is near it
        static int done = 0; static uint32_t at = 0;
        if (!play) done = 0;
        else if (!done && g_play_since.load() && Ms() - g_play_since.load() > 12000) { uint32_t c = CtrlOfSlot(g_local); if (ActorLive(c)) { std::memcpy(g_move_p, g_testgoto_p, 12); g_move_ctrl = c; done = 1; at = Ms(); LOGR("probe srvpark: my player sent to %.1f %.1f %.1f (the server's spawn point)", double(g_testgoto_p[0]), double(g_testgoto_p[1]), double(g_testgoto_p[2])); } }
        else if (done == 1 && Ms() - at > 1500) {
            done = 2;
            uint32_t n = kernel::R32(0x67592C); int nearby = 0;
            for (uint32_t i = 0; i < n && i < 16; i++) {
                uint32_t a = kernel::R32(0x675930 + 4 * i); if (a < 0x80000000u || a >= 0x87FFF000u) continue;
                float p[3]; std::memcpy(p, kernel::HostPtr(a + 0x4C), 12);
                float d = std::sqrt((p[0] - g_testgoto_p[0]) * (p[0] - g_testgoto_p[0]) + (p[2] - g_testgoto_p[2]) * (p[2] - g_testgoto_p[2]));
                int st = SlotOfPtr(a); char nm[kChatName + 1] = {}; if (st >= 0 && st < kIds) { std::lock_guard rl(g_roster_lock); std::memcpy(nm, g_names[st], kChatName); }
                LOGR("probe srvpark: actor %u %08X%s seat %d '%s' at %.1f %.1f %.1f, %.1f m from the point", i, a, a == CtrlOfSlot(g_local) ? " (me)" : a == CtrlOfSlot(g_host_slot) ? " (the server's seat)" : "", st, st == g_local ? g_name.c_str() : nm, double(p[0]), double(p[1]), double(p[2]), double(d));
                if (a != CtrlOfSlot(g_local) && d < 2.f) nearby++;
            }
            LOGR("probe srvpark: %u actors in this PC's table, %d other(s) within 2 m of the server's spawn point; host id %d (%s)", n, nearby, g_host_slot, g_host_slot == kHouse ? "a dedicated server, no seat" : "a seat");
        }
    }
    if (g_dedicated && g_host && !HouseHere() && g_sess == 2) {   // dev house=0 (the control of suite_sv9): where the server's own cowboy stands, once a level (same words as the park's line)
        static bool said = false; uint32_t c = CtrlOfSlot(g_local);
        if (!play) said = false;
        if (play && ActorLive(c) && !g_match_start) { g_match_start = Ms(); LOGR("server: the match clock starts (house=0)"); }
        else if (!said && g_play_since.load() && Ms() - g_play_since.load() > 1000 && ActorLive(c)) { said = true; float p[3]; std::memcpy(p, kernel::HostPtr(c + 0x4C), 12); LOGR("probe srvpark: server body %08X at its spawn %.2f %.2f %.2f (house=0: it sits in seat %d, not parked)", c, double(p[0]), double(p[1]), double(p[2]), g_local + 1); }
    }
    if ((g_srvpark || HouseHere()) && g_sess == 2) {   // the house (the server's record 0) leaves the spawn point and lies down once
        // (v53): the house is parked and put down only when the ARENA is in play. `play` (not the front end, not loading) is already true in the two
        // pre-match states (00568B10 / 004239E0, the banner), and there the engine takes no damage at all: the human player's update 0x14A0B0 (0x14A9C0) sets the
        // global byte 0x67BE08 = "this player is not in play yet", and Health::TakeDamage 0x272090 (0x2720D3) returns without touching the health while it is set.
        // On a restart on the SAME map (a person joined or left mid-match) the house's controller of the last load is valid again at once, so the park ran 1 s into
        // the banner: the native kill was refused, hp was written 0, and a house that is down by its number but was never killed by the game stalled every bot of
        // that match (The Saloon + the test PC's server 12/12: 0-7 bot shots in 90-310 s in 4 of 4 such matches, 79-205 a minute in the 190 others).
        static uint32_t arena_since = 0;
        bool arena = play && input::GetScreen() == input::Screen::Play;
        if (!arena) arena_since = 0; else if (!arena_since) arena_since = Ms() | 1u;
        if (!play) { g_park_state = 0; g_park_tries = 0; }
        else if (g_park_state == 4 && arena && Ms() - g_park_ms > 500) {   // moved, but the game did not take the kill: the same place again, and the kill with it
            uint32_t c = CtrlOfSlot(g_local);
            if (ActorLive(c)) { g_park_state = 1; g_park_ms = Ms(); g_park_ctrl = c; std::memcpy(g_move_p, g_park_p, 12); g_move_ctrl = c; }
        }
        else if (g_park_state == 0 && arena && arena_since && Ms() - arena_since > 1000) {
            uint32_t c = CtrlOfSlot(g_local);
            if (ActorLive(c)) {
                std::memcpy(g_park_from, kernel::HostPtr(c + 0x4C), 12);
                g_park_p[0] = g_park_from[0] + g_srvpark_d[0]; g_park_p[1] = g_park_from[1]; g_park_p[2] = g_park_from[2] + g_srvpark_d[1];
                g_park_state = 1; g_park_ms = Ms(); g_park_ctrl = c; std::memcpy(g_move_p, g_park_p, 12); g_move_ctrl = c;
                LOGR("probe srvpark: server body %08X at its spawn %.2f %.2f %.2f, parking at %.2f %.2f %.2f", c, double(g_park_from[0]), double(g_park_from[1]), double(g_park_from[2]), double(g_park_p[0]), double(g_park_p[1]), double(g_park_p[2]));
                uint32_t n = kernel::R32(0x67592C);
                for (uint32_t i = 0; i < n && i < 16; i++) { uint32_t a = kernel::R32(0x675930 + 4 * i); if (a == c || a < 0x80000000u || a >= 0x87FFF000u) continue;
                    float p[3]; std::memcpy(p, kernel::HostPtr(a + 0x4C), 12); LOGR("probe srvpark: actor %u at %.1f %.1f %.1f (its spawn), %.1f m from the park point", i, double(p[0]), double(p[1]), double(p[2]), double(std::sqrt((p[0] - g_park_p[0]) * (p[0] - g_park_p[0]) + (p[2] - g_park_p[2]) * (p[2] - g_park_p[2])))); }
            }
        } else if (g_park_state == 2) {
            static uint32_t last = 0; uint32_t c = CtrlOfSlot(g_local);
            if (ActorLive(c) && Ms() - g_park_ms > 3000 && Ms() - last > 30000) { last = Ms(); float p[3]; std::memcpy(p, kernel::HostPtr(c + 0x4C), 12); uint32_t hc = kernel::R32(c + 0x18);
                LOGR("probe srvpark: server body at %.2f %.2f %.2f (dy %.2f since parked), hp %.0f", double(p[0]), double(p[1]), double(p[2]), double(p[1] - g_park_p[1]), hc >= 0x80000000u && hc < 0x87FFFF00u ? double(kernel::G<float>(hc + 0x10)) : -1.0); }
        }
    }
    if (g_rematch_busy.load() && ((g_multi_since.load() && Since(Ms(), g_multi_since.load()) > 500 && Since(Ms(), g_rematch_busy.load()) > 6000) || Since(Ms(), g_rematch_busy.load()) > 90000)) g_rematch_busy = 0;   // the next map is in play (or the reload never got there)
    { bool multi = kernel::R32(0x65A80C) == kernel::R32(0x65A81C) && kernel::R32(0x65A81C) != 0; if (multi) { if (!g_multi_since.load()) g_multi_since = Ms(); } else g_multi_since = 0; }
    if (OwnsMatch() && play) {
        if (!pause_held) LOGR("pause: the native pause is off for this session (the match never stops; Start / Esc opens the online pause menu)");
        pause_held = true;
        kernel::G<uint8_t>(0x65A935) = 0;              // "pause allowed": the Start handler (sub_00070990) returns before it opens the page
        if (kernel::G<uint8_t>(0x65A934)) { kernel::G<uint8_t>(0x65A934) = 0; LOGR("pause: cleared a native pause that was up"); }
    } else if (pause_held) {
        pause_held = false;
        if (play && !kernel::G<uint8_t>(0x65A935)) kernel::G<uint8_t>(0x65A935) = 1;   // back offline in a level: the game's pause works again
    }
    {   // once per level: the native team tables (0x675968 + t * 0x148: +0x14 member count, +0x118 members), for the log
        static bool dumped = false;
        if (!play) dumped = false;
        else if (!dumped && g_enabled && kernel::R32(0x652E30) == 1) {
            dumped = true;
            for (uint32_t t = 0; t < 4; t++) {
                uint32_t tm = 0x675968 + t * 0x148, n = kernel::R32(tm + 0x14);
                char b[200]; int o = std::snprintf(b, sizeof(b), "teams: team %u count %u members", t, n);
                for (uint32_t k = 0; k < n && k < 4; k++) { uint32_t m = kernel::R32(tm + 0x118 + 4 * k); o += std::snprintf(b + o, sizeof(b) - size_t(o), " %08X(vt %08X)", m, m >= 0x80000000u && m < 0x87FFF000u ? kernel::R32(m) : 0u); }
                LOGR("%s", b);
            }
        }
    }
    if (!OwnsMatch() || !play) return;
    static uint32_t tick = 0;
    if (++tick % 120 == 0) {   // the money the native bounty rule counts: banked money at [[actor+0x5D8]+0xC]
        int top = 0, who = -1, limit = int(kernel::R32(0x6585C8));
        for (int i = 0; i < kMaxSlots; i++) {
            uint32_t a = BotSlot(i) ? g_bot_act[i] : CtrlOfSlot(i);
            if (!ActorLive(a)) continue;
            uint32_t w = kernel::R32(a + 0x5D8);
            if (w < 0x652000u || w >= 0x654000u) continue;   // the wallet is a static per-slot record (0x652EE8 + slot * 0x114): anything else is not a wallet
            int m = int(kernel::R32(w + 0xC));
            if (m > top) { top = m; who = i; }
        }
        static int logged_top = -1; static bool passed = false;
        if (top / 500 != logged_top / 500) { logged_top = top; LOGR("rules: native money top %d (slot %d), native bounty limit %d", top, who, limit); }
        if (top < limit) passed = false;
        else if (!passed && limit > 0) { passed = true; LOGR("rules: native bounty limit %d passed (slot %d has %d): ignored, the match goes on", limit, who, top); }
    }
    // the park puts the house down; this is the fallback after 8 s (it should never log). (v53 gate, SV2): it never runs while the park is still trying
    // (state 4: a refused native kill is tried again every 0.5 s; this write of hp 0 came 16 ms after the first refused try and the 'native' retry then found a
    // body already at 0), and never outside play (an hp 0 written in the pre-match banner is what left the bots without a fight).
    if (HouseHere() && g_sess == 2 && g_park_state != 4 && input::GetScreen() == input::Screen::Play && !(g_park_state < 2 && g_play_since.load() && Ms() - g_play_since.load() < 8000)) {
          // nobody sits at a server. Its own cowboy is taken out the same way and stays down (no pad)
        uint32_t c = CtrlOfSlot(g_local);
        uint32_t hc = ActorLive(c) ? kernel::R32(c + 0x18) : 0;
        if (hc && !g_match_start) { g_match_start = Ms(); LOGR("server: the match clock starts (a server has no player whose health could start it)"); }   // the clock ran from the local player's first health reading: on a server that never came, so a time limit never ended a match (rig 12/06, suite_sy dend)
        if (hc >= 0x80000000u && hc < 0x87FFFF00u && kernel::G<float>(hc + 0x10) > 0.f) {
            kernel::G<float>(hc + 0x10) = 0.f;
            static uint32_t said_ms = 0; static int n = 0; n++;
            if (Ms() - said_ms > 20000) { said_ms = Ms(); LOGR("server: the house (record 0) was alive again and is put down (fallback), %d time(s)", n); }
        }
    }
    for (int i = 0; i < kMaxSlots; i++) {   // a player who left: its cowboy is taken out (health 0) and stays down, its pad is silent so it never respawns
        if (!g_left[i].load() || i == g_local || BotSlot(i)) continue;
        uint32_t c = CtrlOfSlot(i);
        if (!ActorLive(c)) continue;
        uint32_t hc = kernel::R32(c + 0x18);
        if (hc < 0x80000000u || hc >= 0x87FFFF00u) continue;
        static bool said[kIds] = {};
        if (kernel::G<float>(hc + 0x10) > 0.f) { kernel::G<float>(hc + 0x10) = 0.f; said[i] = false; }
        static uint32_t said_ms[kIds] = {}, again[kIds] = {};   // v51: this line was written every frame when something gave the health back each frame (v52: the respawn service, held now for seats 5-8: RespawnOwnership)
        if (!said[i]) ++again[i];
        if (!said[i] && Ms() - said_ms[i] > 20000) { said_ms[i] = Ms(); LOGR("session: slot %d left: its cowboy is taken out (%u time(s) since this game started)", i, again[i]); }
        said[i] = true;
    }
}
}  // namespace net

// ---- host admin CHEATS: flag bits in the same g_adm_flags[kIds] path as god mode, every slot 1-8 ----
// bit 5 NO CLIP (fly through walls: the engine set-position every frame, left stick / WASD moves along the camera, D-pad up/Space rises, D-pad down/C sinks)
// bit 6 ONE-HIT KILLS (TakeHit hook: that slot's hits do 100000 damage; god mode still protects)  bit 7 SPEED x2 (the native step doubled through set-position)
// bit 8 SUPER JUMP (D-pad up / Space: a ~4 m arc)  bit 9 FREEZE (no moving, the slot's shots do no damage; bots too, held by the host)
// actions: cmd 5 BRING the target to the host (host position in flags[0..2]), cmd 6 the host GOES to the target (host-local)
namespace net {
std::atomic<int> g_bring_pending{0}; float g_bring_pos[3] = {};   // cmd 5 received (or the host's GO TO): move my player here
namespace {
TpReq g_ctp[kMaxSlots + 1];                    // cheat teleports: [0..7] = bot slots (host), [8] = my player
std::atomic<uint16_t> g_cheat_btn{0}; std::atomic<int16_t> g_cheat_lx{0}, g_cheat_ly{0};   // my pad this frame (FilterPad, game thread)
std::atomic<uint16_t> g_test_hold_btn{0}; std::atomic<int16_t> g_test_hold_ly{0}; std::atomic<uint32_t> g_test_hold_until{0};   // autotest hold:BTN:LY:MS
std::atomic<uint32_t> g_bot_kill_req{0};       // host: bot slots an admin KILL asked for (native TakeDamage in the state hook)
bool InG(uint32_t p) { return p >= 0x80000000u && p < 0x87FFF000u; }
}  // namespace (the probe moves are called from level_pick.cpp)
// R9.6 probes: the state hook (level_pick.cpp, guest context) takes the one queued probe move, runs MoveCreature, then reports here
bool TakeProbeMove(uint32_t* ctrl, float p[3]) { uint32_t c = g_move_ctrl.exchange(0); if (!c) return false; *ctrl = c; std::memcpy(p, g_move_p, 12); return true; }
// srvpark: the body is where it should be: the health object to put down once with the native TakeDamage (0 = nothing to do)
uint32_t ProbeMoved(uint32_t ctrl, bool ok) {
    float p[3]; std::memcpy(p, kernel::HostPtr(ctrl + 0x4C), 12);
    if (!((g_srvpark || HouseHere()) && g_park_state == 1 && ctrl == g_park_ctrl.load())) { LOGR("probe srvpark: my player moved (%s), now at %.2f %.2f %.2f", ok ? "MoveCreature" : "set-position", double(p[0]), double(p[1]), double(p[2])); return 0; }
    g_park_state = 2; g_park_ms = Ms();
    uint32_t hc = kernel::R32(ctrl + 0x18);
    LOGR("probe srvpark: server body moved (%s) to %.2f %.2f %.2f", ok ? "MoveCreature" : "MoveCreature refused, set-position", double(p[0]), double(p[1]), double(p[2]));
    return hc >= 0x80000000u && hc < 0x87FFFF00u ? hc : 0;
}
void ProbeDown(uint32_t hc) {
    float hp = kernel::G<float>(hc + 0x10);
    float p[3]; uint32_t c = g_park_ctrl.load(); std::memcpy(p, kernel::HostPtr(c + 0x4C), 12);
    if (hp > 0.f && ++g_park_tries <= 40) {   // the game refused the kill. NOT written 0 (a house that is down by its number only stalls the bots): tried again in 0.5 s, up to 20 s
        g_park_state = 4; g_park_ms = Ms();
        if (g_park_tries <= 3 || g_park_tries % 10 == 0)
            LOGR("server: body at %.2f %.2f %.2f NOT down yet (native TakeDamage left %.0f; the game's damage switches: 67BE08 %u, 67BE09 %u, health +18 %u, +1C %X; screen %d): try %d, again in 0.5 s",
                 double(p[0]), double(p[1]), double(p[2]), double(hp), unsigned(kernel::G<uint8_t>(0x67BE08)), unsigned(kernel::G<uint8_t>(0x67BE09)), unsigned(kernel::G<uint8_t>(hc + 0x18)), kernel::R32(hc + 0x1C), int(input::GetScreen()), g_park_tries);
        return;
    }
    if (hp > 0.f) kernel::G<float>(hc + 0x10) = 0.f;   // 20 s of refusals: the old last resort, said loudly (the gate fails on this line)
    LOGR("server: body parked at %.2f %.2f %.2f, hp 0 (native TakeDamage left %.0f%s)%s", double(p[0]), double(p[1]), double(p[2]), double(hp), hp > 0.f ? ", written 0" : "", g_park_tries > 0 && hp <= 0.f ? " after a refused try" : "");
}
namespace {
void QueueTp(int i, uint32_t ctrl, const float p[3]) { std::memcpy(g_ctp[i].pos, p, 12); g_ctp[i].ctrl = ctrl; }
}  // namespace
uint32_t CheatFlags(int slot) { return slot >= 0 && slot < kMaxSlots ? g_adm_flags[slot] : 0u; }
bool TakeCheatTp(int i, uint32_t* ctrl, float pos[3]) {
    if (i < 0 || i > kMaxSlots) return false;
    uint32_t c = g_ctp[i].ctrl.exchange(0);
    if (!c) return false;
    *ctrl = c; std::memcpy(pos, g_ctp[i].pos, 12);
    return true;
}
// host, state hook: health joined players asked to take off a bot (HitPacket use 3). Returns the damage (0 = nothing left) and the bot's health object;
// the caller runs the native TakeDamage, so the room's dmg rule, the death and the kill credit are the game's and BotTick's as for any other hit on the host.
float TakeBotHit(uint32_t* hc) {
    if (g_local != g_host_slot) return 0.f;
    for (int i = 0; i < kMaxSlots; i++) {
        if (g_bot_hit_in[i].load() <= 0.f) continue;
        float d = g_bot_hit_in[i].exchange(0.f);
        uint32_t b = g_bot_act[i];
        if (d <= 0.f || !BotSlot(i) || PupSlot(i) || !InG(b)) continue;
        uint32_t h = kernel::R32(b + 0x18);
        if (!InG(h) || kernel::G<float>(h + 0x10) <= 0.01f) continue;   // already dead here: a late request counts for nothing
        int src = g_bot_hit_src[i].load();
        if (src >= 0 && src < kMaxSlots) { g_last_attacker[i] = src; g_last_attacker_ms[i] = Ms(); }
        ++g_hit_req_rx;
        *hc = h; return d;
    }
    return 0.f;
}
// the Dead Eye meter of a controller: {cur, max, total gained} (ABILITIES-RE 1.1), 0 = none
static uint32_t MeterOf(uint32_t ctrl) {
    uint32_t a = InG(ctrl) ? kernel::R32(ctrl + 0x354) : 0;
    uint32_t t = InG(a) ? kernel::R32(a + 0x4C8 + 4) : 0;
    return InG(t) ? t : 0;
}
void KillCreditNative(uint32_t ctrl, uint32_t victim) {   // hook on sub_00138850 (game thread): the engine credits a kill
    if (g_kc_ours) return;
    g_kc_native[g_kc_native_i++ & 7] = {ctrl, victim, Ms()};
    if (g_test_meter && ctrl == LocalController()) LOGR("dead eye: the game's own kill credit for my player (victim %08X)", victim);
}
bool TakeKillCredit(uint32_t* ctrl, uint32_t* victim) {   // game thread, state hook: the next kill of my player that the engine has not credited here
    for (;;) {
        uint32_t m = g_kc_mask.load();
        if (!m) return false;
        int v = 0; while (!((m >> v) & 1u)) v++;
        g_kc_mask &= ~(1u << v);
        if (g_sess != 2 || kernel::R32(0x652E30) != 1) continue;   // Showdown only
        uint32_t me = LocalController();
        uint32_t va = (BotSlot(v) || PupSlot(v)) && g_bot_act[v] ? g_bot_act[v] : CtrlOfSlot(v);
        if (!ActorLive(me) || !ActorLive(va) || me == va) { LOGR("dead eye: kill of slot %d not credited (my player %08X, its actor %08X: not in the level)", v, me, va); continue; }
        uint32_t vt = kernel::R32(me), fn = vt >= 0x3B0000u && vt < 0x420000u ? kernel::R32(vt + 0xD4) : 0;   // the class table is in the game image, the function in its code
        if (fn < 0x10000u || fn >= 0x3B0000u) { LOGR("dead eye: kill credit: no credit function on my player (%08X)", fn); continue; }
        bool native = false;
        for (auto& n : g_kc_native) if (n.ctrl == me && n.victim == va && n.ms && Ms() - n.ms < 5000u) { native = true; n.ms = 0; break; }
        if (native) { g_kc_skipped++; if (g_test_meter) LOGR("dead eye: kill of slot %d was credited by the game itself here: nothing added", v); continue; }
        uint32_t t = MeterOf(me);
        g_kc_before = t ? kernel::G<float>(t) : -1.f; g_kc_ours = true;
        *ctrl = me; *victim = va;
        return true;
    }
}
void KillCreditDone() {
    g_kc_ours = false; g_kc_given++;
    uint32_t t = MeterOf(LocalController());
    static int n = 0;
    if (n++ < 40 || g_test_meter) LOGR("dead eye: kill credit given to the engine for my player: meter %.2f -> %.2f of %.2f (%d given, %d the game did itself)", double(g_kc_before), t ? double(kernel::G<float>(t)) : -1.0, t ? double(kernel::G<float>(t + 4)) : -1.0, g_kc_given, g_kc_skipped);
}
// test (ini testmeter=1): the local meter and the Dead Eye state byte, logged when they change; testdeadeye=2 presses the Dead Eye button (BotPad) while a tank is there
namespace {
void MeterTick() {
    static float last = -9.f; static uint32_t on_was = 0, press_ms = 0; static int n = 0;
    uint32_t on = kernel::R32(0x675EA8) & 0xFFu;
    if (on != on_was) { uint32_t t = MeterOf(LocalController()); if (n++ < 60 || g_test_meter) LOGR("dead eye: state %s (meter %.2f)", on ? "ON" : "off", t ? double(kernel::G<float>(t)) : -1.0); on_was = on; }
    if (!g_test_meter && g_test_de != 2) return;
    uint32_t t = MeterOf(LocalController());
    float cur = t ? kernel::G<float>(t) : -1.f;
    if (g_test_meter && last < -8.f) LOGR("dead eye: the game's kill bonuses: kill %.3f, back shot %.3f, quick kill %.3f, stealth kill %.3f", double(kernel::G<float>(0x4048F4)), double(kernel::G<float>(0x4048F0)), double(kernel::G<float>(0x4048F8)), double(kernel::G<float>(0x4048FC)));
    if (g_test_meter && std::fabs(cur - last) > 0.004f) { LOGR("dead eye: meter %.2f -> %.2f of %.2f (total gained %.2f)", double(last), double(cur), t ? double(kernel::G<float>(t + 4)) : -1.0, t ? double(kernel::G<float>(t + 8)) : -1.0); last = cur; }
    if (g_test_de == 2) {   // a 300 ms press every 9 s while a tank is there and the state is off
        if (!on && cur >= 1.0f && Ms() - press_ms > 9000u) { press_ms = Ms(); LOGR("dead eye test: pressing the Dead Eye button (meter %.2f)", double(cur)); }
        g_de_press = press_ms && Ms() - press_ms < 300u;
    }
}
}
bool TakeBotKill(uint32_t* hc) {
    g_bot_hostkill_hc = 0;   // the pass for the last host-ordered death ends here, used or not (this is called again right after each kill)
    if (g_test_credit > 0 && g_host && g_sess == 2 && input::GetScreen() == input::Screen::Play) {   // suite DE: a kill of the joined player that does not depend on the autopilot's aim
        static uint32_t last = 0;
        if (!last) last = Ms();
        if (Ms() - last > uint32_t(g_test_credit) * 1000u) {
            last = Ms();
            int who = -1, b = -1;
            for (int sl = 0; sl < kMaxSlots && who < 0; sl++) if (sl != g_local && !BotSlot(sl) && QuietMs(sl) < 1500 && !g_left[sl].load()) who = sl;
            for (int sl = 0; sl < kMaxSlots && b < 0; sl++) { uint32_t a = BotSlot(sl) ? g_bot_act[sl] : 0, h = ActorLive(a) ? kernel::R32(a + 0x18) : 0; if (InG(h) && kernel::G<float>(h + 0x10) > 0.f) b = sl; }
            if (who >= 0 && b >= 0) { g_last_attacker[b] = who; g_last_attacker_ms[b] = Ms(); g_bot_kill_req |= 1u << b; LOGR("test: bot %d is killed now and the kill goes to slot %d (testcredit)", b, who); }
        }
    }
    if (int ts = g_test_copydie_slot; ts >= 0 && ts < kMaxSlots && ts != g_local && !BotSlot(ts)) {   // dev test: the copy of a remote human dies here, its owner does not
        static uint32_t done_for = 0;
        uint32_t ms0 = g_multi_since.load();
        if (ms0 && ms0 != done_for && Ms() - ms0 > uint32_t(g_test_copydie_sec) * 1000u) {
            uint32_t c = CtrlOfSlot(ts), h = InG(c) ? kernel::R32(c + 0x18) : 0;
            if (InG(h) && kernel::G<float>(h + 0x10) > 0.01f) { done_for = ms0; *hc = h; g_bot_hostkill_hc = h; LOGR("test: testcopydie: the engine's death runs for the copy of slot %d (%s) here, its owner is alive", ts, NameOf(ts).c_str()); return true; }
        }
    }
    if (uint32_t hk = g_bot_hostkill.load()) {   // client: the host's bot died -> the engine's death for the copy here
        for (int i = 0; i < kMaxSlots; i++) if ((hk >> i) & 1u) {
            g_bot_hostkill &= ~(1u << i);
            uint32_t b = g_bot_act[i];
            if ((!BotSlot(i) && !PupSlot(i)) || !InG(b)) continue;
            uint32_t h = kernel::R32(b + 0x18);
            if (!InG(h) || kernel::G<float>(h + 0x10) <= 0.01f) continue;
            g_bot_hostkill_hc = h; *hc = h;
            LegsOff(b);   // a body that is about to fall is not carried on at its owner's last speed
            if (PupSlot(i)) LOGR("pup: slot %d died on its owner's PC: the engine's death runs for the copy here (hp here was %.0f)", i, double(kernel::G<float>(h + 0x10)));
            else LOGR("bots: bot %d died on the host: the engine's death runs for the copy here (hp here was %.0f)", i, double(kernel::G<float>(h + 0x10)));
            return true;
        }
    }
    if (uint32_t hk = g_hum_kill.load()) {   // G2: a seat 1-4 person died on its own PC -> the engine's death for its copy here
        for (int i = 0; i < kNativeHumans; i++) if ((hk >> i) & 1u) {
            g_hum_kill &= ~(1u << i);
            if (i == g_local || BotSlot(i) || PupSlot(i) || !IsRemote(i)) continue;
            uint32_t c = CtrlOfSlot(i), h = InG(c) && CopyStands(c) ? kernel::R32(c + 0x18) : 0;
            if (!InG(h)) { static uint32_t sg = 0; if (Ms() - sg > 5000) { sg = Ms(); LOGR("humans: a death order for the copy of slot %d is dropped: the arena is closing or the copy is gone", i); } continue; }
            if (kernel::G<float>(h + 0x10) <= 0.01f) continue;
            g_bot_hostkill_hc = h; *hc = h;
            LOGR("humans: slot %d (%s) died on its own PC: the engine's death runs for its copy here (hp here was %.0f)", i, NameOf(i).c_str(), double(kernel::G<float>(h + 0x10)));
            return true;
        }
    }
    uint32_t m = g_bot_kill_req.load();
    for (int i = 0; i < kMaxSlots; i++) if ((m >> i) & 1u) {
        g_bot_kill_req &= ~(1u << i);
        uint32_t b = g_bot_act[i];
        if (!BotSlot(i) || !InG(b)) continue;
        uint32_t h = kernel::R32(b + 0x18);
        if (!InG(h)) continue;
        *hc = h; LOGR("admin: KILL bot slot %d (native TakeDamage)", i); return true;
    }
    return false;
}
void CheatPad(input::Pad& p) {   // FilterPad, my port, game thread: remember the sticks, take the cheat buttons away from the game
    if (Ms() < g_test_hold_until.load()) { p.buttons |= g_test_hold_btn.load(); if (g_test_hold_ly.load()) p.ly = g_test_hold_ly.load(); }
    g_cheat_btn = p.buttons; g_cheat_lx = p.lx; g_cheat_ly = p.ly;
    uint32_t f = g_adm_local.load();
    if (f & (1u << 9)) { p.lx = p.ly = 0; }                       // frozen: no walking
    if (f & ((1u << 5) | (1u << 8))) p.buttons &= uint16_t(~3u);   // no clip / super jump own D-pad up + down
}
void AutoTestHold(uint16_t btn, int16_t ly, uint32_t ms) { g_test_hold_btn = btn; g_test_hold_ly = ly; g_test_hold_until = Ms() + ms; LOGR("autotest: hold buttons %X ly %d for %u ms", btn, ly, ms); }
void LogLocalPos(const char* why) {
    uint32_t c = LocalController();
    if (!InG(c)) { LOGR("autotest: pos (%s) no controller", why); return; }
    const float* p = &kernel::G<float>(c + 0x4C);
    LOGR("autotest: pos (%s) %.2f %.2f %.2f", why, double(p[0]), double(p[1]), double(p[2]));
    for (int i = 0; i < kMaxSlots; i++) if (BotSlot(i) && InG(g_bot_act[i])) { const float* q = &kernel::G<float>(g_bot_act[i] + 0x4C); LOGR("autotest: botpos (%s) slot %d %.2f %.2f %.2f", why, i, double(q[0]), double(q[1]), double(q[2])); }
}
// TakeHit hook (every PC): one-hit kills / frozen shooters, by the attacker's slot flags
uint32_t CheatHit(uint32_t attacker, uint32_t dmg_bits) {
    if (!g_enabled && !OfflineCheats()) return dmg_bits;
    int as = g_enabled ? SlotOfPtr(attacker) : (attacker && attacker == LocalController() ? g_local : -1);
    if (as < 0) return dmg_bits;
    uint32_t f = g_adm_flags[as];
    float d; std::memcpy(&d, &dmg_bits, 4);
    if (!std::isfinite(d) || d <= 0.f) return dmg_bits;
    static uint32_t lg = 0;
    if (f & (1u << 9)) { if (Ms() - lg > 2000) { lg = Ms(); LOGR("cheat: frozen slot %d hit for %.1f -> 0", as, double(d)); } return 0; }
    if (f & (1u << 6)) { float k = 100000.f; std::memcpy(&dmg_bits, &k, 4); if (Ms() - lg > 500) { lg = Ms(); LOGR("cheat: one-hit kill: slot %d hit for %.1f -> 100000", as, double(d)); } }
    return dmg_bits;
}
// state machine hook, game thread, in a level: my player's movement cheats + the host's bot cheats (queues set-positions the hook runs next)
// one actor's "last ground" and the test for "80 m under it" (the local player on every PC, the bots on the host)
struct FallNet {
    uint32_t c = 0, ms = 0, st_ms = 0, res_ms = 0; float py = 0.f, sy = 0.f, safe[3] = {}; bool have = false;
    bool Step(uint32_t ctrl, const float* p, bool held, uint32_t now, uint32_t ms0, float q[3]) {
        if (ctrl != c || ms0 != ms) { c = ctrl; ms = ms0; have = false; py = sy = p[1]; st_ms = now; }
        float dy = p[1] - py; py = p[1];
        if (std::fabs(dy) > 20.f && now - res_ms > 1000) { have = false; sy = p[1]; st_ms = now; }      // a teleport (respawn, bring, a duel): the old ground says nothing about this place
        if (held || std::fabs(p[1] - sy) > 0.05f) { sy = p[1]; st_ms = now; }
        else if (now - st_ms > 500) { std::memcpy(safe, p, 12); have = true; }                          // stood still in height for 0.5 s with nothing holding it: ground
        if (!(have && !held && p[1] < safe[1] - 80.f && now - res_ms > 2000)) return false;
        res_ms = now; q[0] = safe[0]; q[1] = safe[1] + 0.3f; q[2] = safe[2]; py = sy = q[1]; st_ms = now;
        return true;
    }
};
#if RDR_PLAYTEST_CHEATS
// PLAYTEST CHEATS offline: game speed = the global time scale 0x406528 (POWERS-RE 1), skipped while Dead Eye (0x675EA8) or a story script (0x652E24) owns the clock;
// run speed = RunSpeedStep (the native walk/run, no set-position)
void RunSpeedStep(uint32_t c, float mult);
void SpeedStep() {
    static float gs_was = 1.f;
    float gs = kGameSpd[g_gspd_idx.load() % 3];
    bool busy = (kernel::G<uint8_t>(0x675EA8) & 1u) || kernel::R32(0x652E24) != 0;
    if (gs != gs_was) LOGR("cheats (offline): game speed %.2f (clock %s)", double(gs), busy ? "busy: dead eye / script" : "free");
    if (gs != 1.f) { if (!busy && kernel::G<float>(0x406528) != gs) { kernel::G<float>(0x406528) = gs; g_gspd_dirty = true; } }
    else if (gs_was != 1.f && !busy) { kernel::G<float>(0x406528) = 1.f; g_gspd_dirty = false; }
    gs_was = gs;
    if (input::GetScreen() == input::Screen::Play) RunSpeedStep(LocalController(), kRunMult[g_run_idx.load() & 3]);
}
#endif
bool OfflineCheatsHook() { return OfflineCheats(); }
#if RDR_PLAYTEST_CHEATS
// Run speed: the native walk/run keeps going (no engine set-position); each frame the player's own horizontal step is stretched by
// (mult - 1). Writing only the controller + mover copies does not stick (the game rewrites them from another copy, rig 12/05), so like the
// online blend's RAM scan (MULTIPLAYER.md 3.3) every copy of the position is found once (controller frame + mover frame) and all get the step;
// a copy that no longer sits on its reference is skipped, and a new scan runs for a new controller or when most copies went stale.
// Height stays native. Off while no clip / freeze own the position, and on a jump of over 1.5 m in one frame (a teleport / respawn).
void RunSpeedStep(uint32_t c, float mult) {
    static float was = 1.f; static uint32_t pc = 0, scanned_for = 0; static float prev[3] = {}; static uint32_t nlog = 0; static double sum_n = 0, sum_x = 0;
    static std::vector<uint32_t> copies; static int stale_frames = 0;
    if (mult != was) { was = mult; LOGR("cheats (offline): run speed x%.2f (controller %08X)", double(mult), c); }
    if (!(c >= 0x80000000u && c < 0x87FFF000u)) { pc = 0; return; }
    float* p = &kernel::G<float>(c + 0x4C);
    if (c != pc || mult == 1.f || (g_adm_local.load() & ((1u << 5) | (1u << 9)))) { pc = c; std::memcpy(prev, p, 12); return; }
    float dx = p[0] - prev[0], dz = p[2] - prev[2];
    float d2 = dx * dx + dz * dz;
    if (d2 > 1.5f * 1.5f || d2 < 1e-8f) { std::memcpy(prev, p, 12); return; }
    uint32_t parts = kernel::R32(c + kPlayerParts), mover = parts ? kernel::R32(parts + kPartsMover) : 0;
    bool mover_ok = mover >= 0x80000000u && mover < 0x87FFF000u && kernel::R32(mover + 0x18) == parts && kernel::R32(mover + 0x104) == parts;
    float cref[3], mref[3] = {0, 0, 0};
    std::memcpy(cref, p, 12); if (mover_ok) std::memcpy(mref, kernel::HostPtr(mover + 0x150), 12);
    if (scanned_for != c || stale_frames > 30) {
        uint32_t t0 = Ms(); copies.clear(); scanned_for = c; stale_frames = 0;
        for (int f = 0; f < (mover_ok ? 2 : 1); f++) {
            const float* w = f ? mref : cref; int hits = 0;
            for (uint32_t va = 0x80000000u; va < 0x87FFFFF0u && hits < 40; va += 4) {
                const float* v = &kernel::G<float>(va);
                if (std::fabs(v[0] - w[0]) < 0.02f && std::fabs(v[2] - w[2]) < 0.02f && std::fabs(v[1] - w[1]) < 0.05f) { copies.push_back(va | uint32_t(f)); hits++; }
            }
        }
        std::string out; for (uint32_t t : copies) { char b[16]; std::snprintf(b, sizeof(b), " %08X", t); out += b; }
        LOGR("cheats (offline): run speed scan %u ms, %zu position copies (controller %08X mover %08X):%s", Ms() - t0, copies.size(), c, mover, out.c_str());
    }
    float ax = dx * (mult - 1.f), az = dz * (mult - 1.f);
    int bad = 0;
    for (uint32_t t : copies) {
        uint32_t va = t & ~1u; const float* ref = (t & 1u) ? mref : cref; float* v = &kernel::G<float>(va);
        if (!(std::fabs(v[0] - ref[0]) < 0.5f && std::fabs(v[2] - ref[2]) < 0.5f && std::fabs(v[1] - ref[1]) < 1.0f)) { bad++; continue; }
        v[0] += ax; v[2] += az;
    }
    stale_frames = (copies.empty() || bad * 2 > int(copies.size())) ? stale_frames + 1 : 0;
    std::memcpy(prev, p, 12);
    sum_n += std::sqrt(double(d2)); sum_x += std::sqrt(double(ax * ax + az * az));
    if (++nlog % 300 == 0) LOGR("cheats (offline): run x%.2f native %.2f m + extra %.2f m (%zu copies, %d stale)", double(mult), sum_n, sum_x, copies.size(), bad);
}
#endif
void CheatsStep() {
#if RDR_PLAYTEST_CHEATS
    if (!g_enabled) SpeedStep();   // playtest cheats offline: run speed + game speed
    else if (g_gspd_dirty.exchange(false)) {   // D58b: a game speed left on offline never plays online
        float ts = kernel::G<float>(0x406528);
        if (ts == 0.5f || ts == 1.5f) kernel::G<float>(0x406528) = 1.f;
        LOGR("cheats (offline): time scale %.2f -> 1.00, online session", double(ts));
    }
#endif
    if ((!g_enabled && !OfflineCheats()) || input::GetScreen() != input::Screen::Play) return;
    static uint32_t last_ms = 0; uint32_t now = Ms();
    float dt = last_ms ? std::min(0.1f, float(now - last_ms) / 1000.f) : 0.016f; last_ms = now;
    uint32_t f = g_adm_local.load(), c = LocalController();
    static uint32_t was = 0, lg = 0, was_c = 0, was_play = 0;
    // in the first frames of a match the new cowboy's position is not set yet (seen: x = 3.5e13). No clip / Freeze wrote that back as a
    // set-position and the game crashed 55 ms into the match. No movement power touches a cowboy before its position has been sane for 1.5 s.
    static uint32_t settle_ms = 0; static bool recap = false;   // recap: a new cowboy, No clip / Freeze take ITS spot as their start
    if (c != was_c || g_play_since.load() != was_play) { was_c = c; was_play = g_play_since.load(); recap = true; settle_ms = now; }
    {
        const float* p0 = InG(c) ? &kernel::G<float>(c + 0x4C) : nullptr;
        bool sane = p0 && std::isfinite(p0[0]) && std::isfinite(p0[1]) && std::isfinite(p0[2]) && std::fabs(p0[0]) < 100000.f && std::fabs(p0[1]) < 100000.f && std::fabs(p0[2]) < 100000.f;
        if (!sane) settle_ms = now;
    }
    bool settled = now - settle_ms > 1500;   // a new cowboy (next match, new map): No clip / Freeze start from where IT stands, never from the old one's spot
    if (f != was) {
        uint32_t ch = f ^ was;
        static const char* nm[10] = {"god", "dead eye", "infinite ammo", "slow-mo", "max health", "no clip", "one-hit kills", "speed x2", "super jump", "freeze"};
        for (int b = 0; b < 10; b++) if ((ch >> b) & 1u) LOGR("cheat: %s %s (slot %d)", nm[b], (f >> b) & 1u ? "ON" : "OFF", g_local);
    }
    static float fly[3], frz[3], last[3]; static bool have_last = false;
    static float jt = -1.f, jy0 = 0.f; static bool jprev = false;
    if (InG(c) && settled) {
        float* p = &kernel::G<float>(c + 0x4C);
        struct RecapDone { bool& r; ~RecapDone() { r = false; } } recap_done{recap};   // taken once, at the end of this settled pass
        uint16_t btn = g_cheat_btn.load();
        bool up = (btn & 1u) || (!g_typing && input::AsyncDown(VK_SPACE)), dn = (btn & 2u) || (!g_typing && input::AsyncDown('C'));
        float lx = g_cheat_lx.load() / 32767.f, ly = g_cheat_ly.load() / 32767.f;
        if (std::fabs(lx) < 0.2f) lx = 0.f; if (std::fabs(ly) < 0.2f) ly = 0.f;
        // camera back row (+0x1C) -> flat forward, right row (+0x04)
        float fx = 0, fz = 1, rx = 1, rz = 0;
        if (InG(g_cam)) { const float* cm = &kernel::G<float>(g_cam + 4); float bx = cm[6], bz = cm[8], n = std::sqrt(bx * bx + bz * bz); if (n > 0.01f) { fx = -bx / n; fz = -bz / n; rx = cm[0]; rz = cm[2]; float rn = std::sqrt(rx * rx + rz * rz); if (rn > 0.01f) { rx /= rn; rz /= rn; } } }
        if (f & (1u << 9)) {   // FREEZE
            if (!(was & (1u << 9)) || recap) std::memcpy(frz, p, 12);
            QueueTp(kMaxSlots, c, frz);
        } else if (f & (1u << 5)) {   // NO CLIP
            if (!(was & (1u << 5)) || recap) { std::memcpy(fly, p, 12); LOGR("cheat: no clip from %.2f %.2f %.2f", double(p[0]), double(p[1]), double(p[2])); }
            float sp = (f & (1u << 7)) ? 16.f : 8.f;
            fly[0] += (fx * ly + rx * lx) * sp * dt; fly[2] += (fz * ly + rz * lx) * sp * dt;
            if (up) fly[1] += sp * dt; if (dn) fly[1] -= sp * dt;
            QueueTp(kMaxSlots, c, fly);
            if (now - lg > 1500) { lg = now; LOGR("cheat: no clip at %.2f %.2f %.2f", double(fly[0]), double(fly[1]), double(fly[2])); }
        } else {
            float tgt[3] = {p[0], p[1], p[2]}; bool move = false;
            static uint32_t sp_ms = 0; static float sp_from[3]; static bool sp_have = false;
            if (f & (1u << 7)) {   // SPEED x2: every 150 ms the native distance walked since the last boost once more (a set-position every frame stops the walk)
                if (!sp_have) { std::memcpy(sp_from, p, 12); sp_ms = now; sp_have = true; }
                else if (now - sp_ms >= 150) {
                    float dx = p[0] - sp_from[0], dz = p[2] - sp_from[2], d2 = dx * dx + dz * dz;
                    if (d2 > 1e-4f && d2 < 9.0f) { tgt[0] += dx; tgt[2] += dz; move = true; static uint32_t sl = 0; if (now - sl > 2000) { sl = now; LOGR("cheat: speed x2 boost %.2f m", double(std::sqrt(d2))); } }
                    std::memcpy(sp_from, tgt, 12); sp_ms = now;
                }
            } else sp_have = false;
            if (f & (1u << 8)) {   // SUPER JUMP: an arc of our own (vy 14 m/s, g 25 m/s2: ~3.9 m, 1.1 s)
                if (up && !jprev && jt < 0.f) { jt = 0.f; jy0 = p[1]; LOGR("cheat: super jump from y %.2f", double(jy0)); }
                if (jt >= 0.f) {
                    jt += dt; float y = jy0 + 14.f * jt - 12.5f * jt * jt;
                    if (y <= jy0 || jt > 1.2f) jt = -1.f; else { tgt[1] = y; move = true; static float top = 0; if (y - jy0 > top) top = y - jy0; if (jt > 0.5f && jt - dt <= 0.5f) LOGR("cheat: super jump height %.2f m", double(y - jy0)); }
                }
            } else jt = -1.f;
            jprev = up;
            if (move) QueueTp(kMaxSlots, c, tgt);
            std::memcpy(last, tgt, 12); have_last = true;
        }
        {   // FALL NET (every player, every PC, its own player): 80 m under the last ground it stood on = out of the world -> back to that ground.
            // v25 gate CH10: a player left the map with no clip, switched it off and fell for good (god mode: the pit at -1000 m does not kill; the copy on the host died there).
            static FallNet fn; static uint32_t tdone = 0;
            uint32_t ms0 = g_multi_since.load();
            bool held = (f & ((1u << 9) | (1u << 5))) != 0 || jt >= 0.f;
            float q[3];
            if (fn.Step(c, p, held, now, ms0, q)) {
                LOGR("safety: fell out of the world (y %.1f, %.0f m under the last ground) -> back to %.2f %.2f %.2f", double(p[1]), double(fn.safe[1] - p[1]), double(q[0]), double(q[1]), double(q[2]));
                QueueTp(kMaxSlots, c, q);
            }
            if (g_test_fall_sec > 0 && fn.have && !held && ms0 && tdone != ms0 && now - ms0 > uint32_t(g_test_fall_sec) * 1000u) {   // dev: put my player 15 m under its ground once per match
                tdone = ms0; float t[3] = {fn.safe[0], fn.safe[1] - 15.f, fn.safe[2]};
                LOGR("test: testfall: my player goes 15 m under the ground at %.2f %.2f %.2f", double(fn.safe[0]), double(fn.safe[1]), double(fn.safe[2]));
                QueueTp(kMaxSlots, c, t); fn.py = t[1];
            }
        }
        if (f & ((1u << 9) | (1u << 5))) { std::memcpy(last, p, 12); }
        if (int b = g_bring_pending.exchange(0)) { (void)b; float q[3] = {g_bring_pos[0] + 0.6f * float(g_local % 4) - 0.9f, g_bring_pos[1], g_bring_pos[2] + 0.6f * float(g_local / 4)}; QueueTp(kMaxSlots, c, q); std::memcpy(fly, q, 12); std::memcpy(frz, q, 12); LOGR("cheat: brought to the host at %.2f %.2f %.2f", double(q[0]), double(q[1]), double(q[2])); }
    }
    was = f;
    {   // god mode covers a remote player's COPY on this PC too (every PC has the flags): hits here are also sent to the owner, who ignores them, but the engine
        // subtracted them from the copy as well and one hit bigger than its health ran the native death here while the owner stood (v25 gate CH10, 12/01)
        static uint32_t cwas[kIds] = {};
        for (int i = 0; i < kMaxSlots; i++) {
            if (i == g_local || BotSlot(i)) { cwas[i] = 0; continue; }
            uint32_t cc = CtrlOfSlot(i), cf = g_adm_flags[i], hc = InG(cc) ? kernel::R32(cc + 0x18) : 0;
            if (!InG(hc)) { cwas[i] = 0; continue; }
            if ((cf | cwas[i]) & 1u) kernel::G<uint8_t>(hc + 0x18) = (cf & 1u) ? 1 : 0;
            if ((cf ^ cwas[i]) & 1u) LOGR("cheat: copy of slot %d god %s", i, (cf & 1u) ? "ON" : "OFF");
            cwas[i] = cf;
        }
    }
    if (g_local != g_host_slot) return;
    static uint32_t bwas[kIds] = {}; static float bfz[kIds][3];
    for (int i = 0; i < kMaxSlots; i++) {   // the host owns the bots: god + freeze on bot seats
        uint32_t b = g_bot_act[i], bf = BotSlot(i) ? (g_adm_flags[i] | (g_test_god >= 2 ? 1u : 0u)) : 0u;   // dev testgod=2 (suite_sv9 idle): every bot of this host is immortal = bots in the room and no kill
        if (!BotSlot(i) || !InG(b) || !settled) { bwas[i] = 0; continue; }   // (not in a match's first 1.5 s, a bot's position is not set yet either)
        { const float* bp0 = &kernel::G<float>(b + 0x4C); if (!(std::isfinite(bp0[0]) && std::isfinite(bp0[1]) && std::isfinite(bp0[2]) && std::fabs(bp0[0]) < 100000.f && std::fabs(bp0[1]) < 100000.f && std::fabs(bp0[2]) < 100000.f)) { bwas[i] = 0; continue; } }
        uint32_t hc = kernel::R32(b + 0x18);
        if (InG(hc) && ((bf | bwas[i]) & 1u)) kernel::G<uint8_t>(hc + 0x18) = (bf & 1u) ? 1 : 0;
        if (bf & (1u << 9)) { if (!(bwas[i] & (1u << 9))) { std::memcpy(bfz[i], &kernel::G<float>(b + 0x4C), 12); LOGR("cheat: bot slot %d frozen at %.2f %.2f %.2f", i, double(bfz[i][0]), double(bfz[i][1]), double(bfz[i][2])); } QueueTp(i, b, bfz[i]); }
        if ((bf ^ bwas[i]) & 1u) LOGR("cheat: bot slot %d god %s", i, (bf & 1u) ? "ON" : "OFF");
        bwas[i] = bf;
        {   // for the host's bots (v27: a bot set down by BRING at a spot without floor fell out of the world, run6/ch_v27.log)
            static FallNet bn[kIds]; float q[3]; const float* bp = &kernel::G<float>(b + 0x4C);
            if (bn[i].Step(b, bp, (bf & (1u << 9)) != 0, now, g_multi_since.load(), q)) {
                LOGR("safety: bot slot %d fell out of the world (y %.1f) -> back to %.2f %.2f %.2f", i, double(bp[1]), double(q[0]), double(q[1]), double(q[2]));
                QueueTp(i, b, q);
            }
        }
    }
}
// cmd 5 / 6 on the host
void AdminTeleport(int target, bool bring) {
    if (g_local != g_host_slot) return;
    uint32_t me = LocalController();
    if (!InG(me)) return;
    const float* hp = &kernel::G<float>(me + 0x4C);
    if (bring) {
        static uint32_t aid = 9000; aid++;
        AdminPacket ap{}; ap.magic = kAdminMagic; ap.src = uint8_t(g_host_slot); ap.cmd = 5; ap.target = uint8_t(target); ap.id = aid;
        std::memcpy(&ap.flags[0], hp, 12);
        for (int k = 0; k < 6; k++) Tx(&ap, sizeof(ap));
        for (int i = 0; i < kMaxSlots; i++) if ((target == 255 || target == i) && BotSlot(i) && InG(g_bot_act[i])) {   // bots: the host moves them itself
            float q[3] = {hp[0] + 0.6f * float(i % 4) - 0.9f, hp[1], hp[2] + 0.6f * float(i / 4) + 0.6f};
            QueueTp(i, g_bot_act[i], q);
            LOGR("admin: BRING bot slot %d to %.2f %.2f %.2f", i, double(q[0]), double(q[1]), double(q[2]));
        }
        LOGR("admin: BRING %s to the host at %.2f %.2f %.2f", target == 255 ? "everybody" : NameOf(target).c_str(), double(hp[0]), double(hp[1]), double(hp[2]));
    } else {
        if (target == 255 || target == g_local) return;
        uint32_t a = BotSlot(target) ? g_bot_act[target] : CtrlOfSlot(target);
        if (!InG(a)) { LOGR("admin: GO TO slot %d: no actor", target); return; }
        float q[3]; std::memcpy(q, &kernel::G<float>(a + 0x4C), 12); q[2] += 0.8f;
        g_bring_pos[0] = q[0] + 0.9f - 0.6f * float(g_local % 4); g_bring_pos[1] = q[1]; g_bring_pos[2] = q[2] - 0.6f * float(g_local / 4);   // CheatsStep adds the slot offset back
        g_bring_pending = 1;
        LOGR("admin: GO TO slot %d at %.2f %.2f %.2f", target, double(q[0]), double(q[1]), double(q[2]));
    }
}
void AdminBotAction(int target, int cmd) {   // host: heal / kill on bot seats (bots read no admin packets: the host owns them)
    for (int i = 0; i < kMaxSlots; i++) if ((target == 255 || target == i) && BotSlot(i) && InG(g_bot_act[i])) {
        uint32_t hc = kernel::R32(g_bot_act[i] + 0x18);
        if (!InG(hc)) continue;
        if (cmd == 2) { kernel::G<float>(hc + 0x10) = kernel::G<float>(hc + 0x14); LOGR("admin: HEAL bot slot %d to %.0f", i, double(kernel::G<float>(hc + 0x10))); }
        else if (cmd == 3) g_bot_kill_req |= 1u << i;
    }
}
}  // namespace net
