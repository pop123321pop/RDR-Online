// Playtest dev tools (rdr-online.ini: devtools=1). They work in every mode, offline and single player included.
//   F3  rewind the local player to where it stood about 5 seconds ago (press again to go further back)
//   F4  save a numbered waypoint (position, heading, level, time) to logs\waypoints.txt
// The player's transform is sampled 10 times a second into a ring. A rewind skips samples taken while falling, so
// after dropping through the floor it lands on solid ground. The move itself is the engine's own set-position
// (sub_001EB490) and set-heading (sub_001EB4C0), called from the state machine hook (game thread).
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "imgui.h"
#include "app/app.h"
#include "core/log.h"
#include "net/net.h"
#include "xdk/hle.h"

namespace devtools {
namespace {
constexpr uint32_t kPlayerPad = 0x894, kPadPort = 0x4, kXform = 0x28, kPos = 0x4C;   // +0x28: 3x3 rotation (rows right, up, forward) then the position
constexpr uint32_t kCurrentLevelName = 0x652E70;
constexpr int kRing = 600;            // 60 s at 10 Hz
constexpr uint32_t kStepMs = 5000;    // one press = 5 s back

struct Sample { uint32_t ms; float p[3]; float heading; bool falling; };
std::mutex g_lock;
Sample g_ring[kRing];
int g_head = 0, g_count = 0;          // g_head = next write
uint32_t g_ctrl0 = 0;                 // port 0 controller (offline / single player)
uint32_t g_last_sample = 0;
bool g_on = false;

struct Pending { bool on; uint32_t ctrl; float p[3]; float heading; };
Pending g_pending{};
uint32_t g_last_rewind_ms = 0;
int g_chain = 0;                      // presses in a row: each goes 5 s further

std::string g_popup;
uint32_t g_popup_ms = 0;
int g_wp_next = -1;

uint32_t Ms() {
    return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
bool Ptr(uint32_t p) { return p >= 0x80000000u && p < 0x87FFF000u; }
void Popup(const std::string& s) { g_popup = s; g_popup_ms = Ms(); LOGR("devtools: popup '%s' (samples %d)", s.c_str(), g_count); }
uint32_t Controller() {
    uint32_t c = net::Enabled() ? net::LocalController() : 0;
    return Ptr(c) ? c : g_ctrl0;
}
// facing as an angle around the up axis, from the forward row of the creature's transform
float Heading(uint32_t ctrl) {
    const float* m = &kernel::G<float>(ctrl + kXform);
    return std::atan2(m[6], m[8]);
}
Sample& At(int back) { return g_ring[((g_head - 1 - back) % kRing + kRing) % kRing]; }   // 0 = newest

std::filesystem::path WaypointFile() { return app::ExeDir() / "logs" / "waypoints.txt"; }
int NextWaypoint() {
    if (g_wp_next >= 0) return g_wp_next;
    int last = 0;
    std::ifstream f(WaypointFile());
    std::string line;
    while (std::getline(f, line)) {
        int n = 0;
        if (std::sscanf(line.c_str(), "WAYPOINT %d", &n) == 1 && n > last) last = n;
    }
    g_wp_next = last + 1;
    return g_wp_next;
}

void Rewind() {
    std::lock_guard lk(g_lock);
    uint32_t now = Ms();
    uint32_t ctrl = Controller();
    if (!Ptr(ctrl) || g_count == 0) { Popup("REWIND: no player yet"); return; }
    g_chain = (now - g_last_rewind_ms < 4000) ? g_chain + 1 : 1;
    g_last_rewind_ms = now;
    // samples newer than the last rewind target were dropped then, so 5 s back from "now" is always one more step
    uint32_t want = now - kStepMs;
    int pick = -1;
    for (int i = 0; i < g_count; i++) {
        const Sample& s = At(i);
        if (int32_t(want - s.ms) < 0) continue;      // too new
        if (s.falling) continue;                     // in the air: keep looking further back
        pick = i;
        break;
    }
    if (pick < 0) {   // nothing old enough on solid ground: the oldest solid sample there is
        for (int i = g_count - 1; i >= 0; i--) if (!At(i).falling) { pick = i; break; }
    }
    if (pick < 0) { Popup("REWIND: no solid ground in the last minute"); return; }
    Sample s = At(pick);
    g_pending.on = true; g_pending.ctrl = ctrl; std::memcpy(g_pending.p, s.p, sizeof(s.p)); g_pending.heading = s.heading;
    float back_s = float(now - s.ms) / 1000.f;
    // drop everything newer than the target and re-stamp what is left, so the next press goes another 5 s back
    uint32_t shift = now - s.ms;
    g_head = ((g_head - pick) % kRing + kRing) % kRing;
    g_count -= pick;
    for (int i = 0; i < g_count; i++) At(i).ms += shift;
    g_last_sample = now + 400;                       // let the move land before sampling again
    char b[96];
    if (g_chain <= 1) std::snprintf(b, sizeof(b), "REWOUND 5 s");
    else std::snprintf(b, sizeof(b), "REWOUND %d s", 5 * g_chain);
    Popup(b);
    LOGR("devtools: rewind to (%.2f %.2f %.2f) heading %.2f, sample %.1f s old, press %d", double(s.p[0]), double(s.p[1]), double(s.p[2]), double(s.heading), double(back_s), g_chain);
}

void Waypoint() {
    uint32_t ctrl = Controller();
    if (!Ptr(ctrl)) { Popup("WAYPOINT: no player yet"); return; }
    float p[3]; std::memcpy(p, kernel::HostPtr(ctrl + kPos), 12);
    float heading = Heading(ctrl);
    char level[40] = {};
    std::strncpy(level, static_cast<const char*>(kernel::HostPtr(kCurrentLevelName)), sizeof(level) - 1);
    for (char& c : level) if (c && (c < 0x21 || c > 0x7E)) c = '_';
    int n = NextWaypoint();
    std::time_t t = std::time(nullptr);
    std::tm tmv{};
    localtime_s(&tmv, &t);
    char when[32];
    std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tmv);
    std::error_code ec;
    std::filesystem::create_directories(WaypointFile().parent_path(), ec);
    std::ofstream f(WaypointFile(), std::ios::app);
    char line[256];
    std::snprintf(line, sizeof(line), "WAYPOINT %d  x %.2f  y %.2f  z %.2f  heading %.3f  level %s  time %s\n", n, double(p[0]), double(p[1]), double(p[2]), double(heading), level[0] ? level : "?", when);
    f << line;
    f.flush();
    if (!f) { Popup("WAYPOINT: could not write logs\\waypoints.txt"); LOGR("devtools: waypoint write failed"); return; }
    g_wp_next = n + 1;
    Popup("WAYPOINT " + std::to_string(n) + " saved");
    LOGR("devtools: waypoint %d at (%.2f %.2f %.2f) heading %.3f level %s", n, double(p[0]), double(p[1]), double(p[2]), double(heading), level);
}
}  // namespace

void Enable(bool on) {
    if (on && !g_on) LOGR("devtools: on (F3 = rewind 5 s, F4 = save waypoint to logs\\waypoints.txt)");
    g_on = on;
}
bool On() { return g_on; }

// game thread, from the player look hook: every human controller passes here each frame while it is alive
void OnPlayerLook(uint32_t player) {
    if (!g_on || !Ptr(player)) return;
    uint32_t pad = kernel::R32(player + kPlayerPad);
    if (pad < 0x10000u || pad >= 0x87FFF000u) return;   // the pad records are static data (0x4041A0 + n * 0x38)
    if (kernel::R32(pad + kPadPort) == 0) g_ctrl0 = player;
    if (player != Controller()) return;
    uint32_t now = Ms();
    if (int32_t(now - g_last_sample) < 100) return;
    std::lock_guard lk(g_lock);
    g_last_sample = now;
    Sample s{};
    s.ms = now;
    std::memcpy(s.p, kernel::HostPtr(player + kPos), 12);
    s.heading = Heading(player);
    if (!std::isfinite(s.p[0]) || !std::isfinite(s.p[1]) || !std::isfinite(s.p[2])) return;
    // falling = dropping faster than 2.5 m/s now, or more than 2 m lower than a second ago (stairs and slopes stay under both)
    if (g_count > 0) {
        const Sample& prev = At(0);
        float dt = float(now - prev.ms) / 1000.f;
        if (dt > 0.f && dt < 1.f && (prev.p[1] - s.p[1]) / dt > 2.5f) s.falling = true;
        if (std::fabs(prev.p[0] - s.p[0]) + std::fabs(prev.p[2] - s.p[2]) > 30.f) { g_count = 0; }   // a level change or respawn far away: old samples belong to another place
        if (g_count >= 10) { const Sample& old = At(9); if (now - old.ms < 1500 && old.p[1] - s.p[1] > 2.f) s.falling = true; }
        if (s.falling) for (int i = 0; i < 3 && i < g_count; i++) At(i).falling = true;   // the last 0.3 s before a fall is the edge of the hole
    }
    g_ring[g_head] = s;
    g_head = (g_head + 1) % kRing;
    if (g_count < kRing) g_count++;
}

// a level load: the old level's positions mean nothing in the new one
void OnLevelLoad() {
    std::lock_guard lk(g_lock);
    g_count = 0; g_head = 0; g_ctrl0 = 0; g_pending.on = false;
}

// game thread, state machine hook: a rewind that is due
bool TakeTeleport(uint32_t* ctrl, float pos[3], float* heading) {
    if (!g_on) return false;
    std::lock_guard lk(g_lock);
    if (!g_pending.on) return false;
    g_pending.on = false;
    if (!Ptr(g_pending.ctrl) || g_pending.ctrl != Controller()) return false;
    *ctrl = g_pending.ctrl; std::memcpy(pos, g_pending.p, 12); *heading = g_pending.heading;
    return true;
}

// test hook (autotest verbs "f3" / "f4"): the same as the keys
void Press(int key) {
    if (!g_on) return;
    if (key == 3) Rewind();
    else if (key == 4) Waypoint();
    else if (key == 5) {   // test only: lift the player 12 m, as if it fell out of the level, to prove a rewind lands on solid ground
        std::lock_guard lk(g_lock);
        uint32_t ctrl = Controller();
        if (!Ptr(ctrl)) return;
        g_pending.on = true; g_pending.ctrl = ctrl;
        std::memcpy(g_pending.p, kernel::HostPtr(ctrl + kPos), 12);
        g_pending.p[1] += 12.f;
        g_pending.heading = Heading(ctrl);
        LOGR("devtools: test drop from (%.2f %.2f %.2f)", double(g_pending.p[0]), double(g_pending.p[1]), double(g_pending.p[2]));
    }
}

// window thread: F3 / F4 belong to the dev tools while they are on
bool Message(uint32_t msg, uintptr_t wp, intptr_t lp) {
    if (!g_on) return false;
    if (wp != VK_F3 && wp != VK_F4) return false;
    if (msg == WM_KEYDOWN && !(lp & (1 << 30))) { if (wp == VK_F3) Rewind(); else Waypoint(); }
    return msg == WM_KEYDOWN || msg == WM_KEYUP;
}

// UI thread, every frame: the popup
void Draw() {
    if (!g_on || g_popup.empty()) return;
    uint32_t age = Ms() - g_popup_ms;
    if (age > 2500) { g_popup.clear(); return; }
    ImVec2 disp = ImGui::GetIO().DisplaySize;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    float size = ImGui::GetFontSize() * 2.6f;
    ImVec2 sz = font->CalcTextSizeA(size, FLT_MAX, 0.f, g_popup.c_str());
    ImVec2 p((disp.x - sz.x) / 2, disp.y * 0.18f);
    int a = age > 2000 ? int(255 * (2500 - age) / 500) : 255;
    dl->AddRectFilled(ImVec2(p.x - 18, p.y - 10), ImVec2(p.x + sz.x + 18, p.y + sz.y + 10), IM_COL32(0, 0, 0, a * 200 / 255), 8);
    dl->AddText(font, size, p, IM_COL32(255, 214, 90, a), g_popup.c_str());
}
}  // namespace devtools
