// controllers through SDL, keyboard and raw mouse merged into the port PLAYER 1 to 4 give them
#include "core/input.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>
#include <string>
#include <fstream>
#include <filesystem>
#include <iterator>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <SDL3/SDL.h>

#include "app/app.h"
#include "app/game_settings.h"
#include "core/log.h"
#include "kernel/kernel.h"
#include "net/net.h"

namespace input {

namespace {

uint64_t NowMs() {
    auto since = std::chrono::steady_clock::now().time_since_epoch();
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(since).count()) + 1;
}

// Controllers

// a controller takes the lowest free port when it is plugged in and keeps it until it is unplugged
std::mutex g_lock;
bool g_sdl = false;
SDL_Gamepad* g_pads[4] = {};
// RDR-Online menu: button-DOWN events since the menu's last poll (MenuPadBits bits). The menu sampled the pad once a
// frame, so a tap shorter than one slow frame was lost. g_lock.
uint32_t g_pad_down = 0;
uint64_t g_pad_down_ms = 0;
std::atomic<uint64_t> g_key_down_ms[256];   // WM_KEYDOWN (not a repeat) per virtual key: when the last one came
std::atomic<uint32_t> g_key_down_n[256];    // ... and how many since the menu's last poll
constexpr uint64_t kTapKeepMs = 2000;       // a press nobody polled for this long is dropped (the menu was not up)
constexpr SDL_JoystickID kRigPadId = 0x7FFFFFF0;   // test rig: the "which" of its scripted button events
uint32_t MenuBitOf(int sdl_button) {
    switch (sdl_button) {
        case SDL_GAMEPAD_BUTTON_DPAD_UP: return 1;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return 2;
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return 4;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return 8;
        case SDL_GAMEPAD_BUTTON_SOUTH: return 16;
        case SDL_GAMEPAD_BUTTON_EAST: return 32;
        case SDL_GAMEPAD_BUTTON_WEST: return 64;
        case SDL_GAMEPAD_BUTTON_NORTH: return 128;
        case SDL_GAMEPAD_BUTTON_START: return 256;
        case SDL_GAMEPAD_BUTTON_BACK: return 512;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return 1024;
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return 2048;
    }
    return 0;
}

void AddPad(SDL_JoystickID id) {
    for (SDL_Gamepad* pad : g_pads) {
        if (pad && SDL_GetGamepadID(pad) == id) return;
    }
    SDL_Gamepad** slot = std::find(std::begin(g_pads), std::end(g_pads), nullptr);
    if (slot == std::end(g_pads)) return;
    *slot = SDL_OpenGamepad(id);
    const char* name = *slot ? SDL_GetGamepadName(*slot) : SDL_GetError();
    LOGI("input: controller %d %s: %s", int(slot - g_pads) + 1, *slot ? "plugged in" : "failed to open", name ? name : "");
}

void RemovePad(SDL_JoystickID id) {
    for (int i = 0; i < 4; i++) {
        if (!g_pads[i] || SDL_GetGamepadID(g_pads[i]) != id) continue;
        SDL_CloseGamepad(g_pads[i]);
        g_pads[i] = nullptr;
        LOGI("input: controller %d unplugged", i + 1);
    }
}

// once a millisecond at most, however many ports and threads read
void UpdatePads() {
    static uint64_t last = 0;
    uint64_t now = SDL_GetTicks();
    if (!g_sdl || now == last) return;
    last = now;
    SDL_PumpEvents();
    SDL_Event e;
    while (SDL_PeepEvents(&e, 1, SDL_GETEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) == 1) {
        if (e.type == SDL_EVENT_GAMEPAD_ADDED) AddPad(e.gdevice.which);
        else if (e.type == SDL_EVENT_GAMEPAD_REMOVED) RemovePad(e.gdevice.which);
        else if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
            if (uint32_t b = MenuBitOf(e.gbutton.button)) { g_pad_down |= b; g_pad_down_ms = NowMs(); }
        }
    }
}

// SDL's sticks have y down; not plain negation: -32768 has no positive
int16_t Flip(int value) { return int16_t(-1 - value); }

void ReadPad(SDL_Gamepad* pad, Pad& p) {
    p.connected = true;
    constexpr SDL_GamepadButton kButtons[] = {
        SDL_GAMEPAD_BUTTON_DPAD_UP,    SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_LEFT,
        SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_START,     SDL_GAMEPAD_BUTTON_BACK,
        SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK};
    for (int i = 0; i < 8; i++) p.buttons |= uint16_t(SDL_GetGamepadButton(pad, kButtons[i]) << i);
    // A B X Y black white
    constexpr SDL_GamepadButton kAnalog[] = {SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST,
                                             SDL_GAMEPAD_BUTTON_WEST,  SDL_GAMEPAD_BUTTON_NORTH,
                                             SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER};
    for (int i = 0; i < 6; i++) p.analog[i] = SDL_GetGamepadButton(pad, kAnalog[i]) ? 0xFF : 0;
    auto axis = [&](SDL_GamepadAxis a) { return int(SDL_GetGamepadAxis(pad, a)); };
    // 0 to 32767 into 0 to 255
    p.analog[6] = uint8_t(std::max(axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), 0) >> 7);
    p.analog[7] = uint8_t(std::max(axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER), 0) >> 7);
    p.lx = int16_t(axis(SDL_GAMEPAD_AXIS_LEFTX));
    p.ly = Flip(axis(SDL_GAMEPAD_AXIS_LEFTY));
    int rx = axis(SDL_GAMEPAD_AXIS_RIGHTX);
    p.rx = app::Rdr().invert_pad_x ? Flip(rx) : int16_t(rx);
    p.ry = Flip(axis(SDL_GAMEPAD_AXIS_RIGHTY));
}

// Shared state

std::atomic<bool> g_blocked{false};
std::atomic<bool> g_loading{false};
std::atomic<int> g_screen{int(Screen::Menu)};
std::atomic<bool> g_aiming{false};
HWND g_hwnd = nullptr;
std::atomic<int> g_dx{0};
std::atomic<int> g_dy{0};

// While the keyboard or mouse was used after the pad's last new press, the keyboard port's controller does not rumble.
// Only new pad presses count, so a drifting stick never takes over from the keyboard.
std::atomic<uint64_t> g_keyboard_ms{0};
std::atomic<uint64_t> g_pad_ms{0};
std::atomic<uint32_t> g_pad_held{0};
std::atomic<bool> g_rumbling{false};  // the keyboard port's motors were last set running

// A name being typed: the keys that type press no action and Enter and Backspace leave A and B alone; the game side
// keeps it on each frame it reads the typing
constexpr uint64_t kTextEntryMs = 100;
constexpr size_t kMaxTyped = 32;
std::atomic<uint64_t> g_text_entry_ms{0};
std::mutex g_typed_lock;
std::string g_typed;

bool TextEntry() { return NowMs() - g_text_entry_ms < kTextEntryMs; }

// a "press start" text showing, kept on by KeepStartPrompt
constexpr uint64_t kStartPromptMs = 100;
std::atomic<uint64_t> g_start_prompt_ms{0};

bool StartPrompt() { return NowMs() - g_start_prompt_ms < kStartPromptMs; }

bool TypesText(int vk) {
    return (vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9') || vk == VK_SPACE || vk == VK_BACK;
}

// ---- rigctl: TEST-RIG input channel. OFF unless rdr-online.ini has rigctl=1 (never in a shipped ini) ----
// While on, a thread polls <exe dir>\rig\cmd.txt for a short script (the verbs and timings of the rig's od.ps1) and
// presses VIRTUAL keys: the game takes input with its window in the background, and reads the REAL keyboard and mouse
// only while its window really is the foreground. The driver writes cmd.new and renames it to cmd.txt; an `id X` line
// is answered with rig\ack.txt = "X done" when the script has run. Virtual keys stay down across scripts until `up`.
std::atomic<bool> g_rig_on{false};
std::atomic<uint8_t> g_rig_keys[256];
std::atomic<int> g_rig_stick[4];        // `stick LX LY RX RY MS`: the sticks of a virtual controller on the keyboard's port
std::atomic<bool> g_rig_notap{false};   // rdr-online.ini rigtap=0: the menu samples the state only, as before v31 (the fail-before half of suite_ui UIT)
std::atomic<uint32_t> g_rig_pad{0};   // virtual pad buttons for the online menu (MenuPadBits bits): the pad-only UI walk
uint32_t RigPadBit(const std::string& n) {
    static const std::pair<const char*, uint32_t> kB[] = {{"UP", 1}, {"DOWN", 2}, {"LEFT", 4}, {"RIGHT", 8}, {"A", 16}, {"B", 32}, {"X", 64}, {"Y", 128}, {"START", 256}, {"BACK", 512}, {"LB", 1024}, {"RB", 2048}};
    for (auto [k, b] : kB) if (n == k) return b;
    return 0;
}

bool RigRealFocus() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

int RigVk(const std::string& name) {
    static const std::pair<const char*, int> kNames[] = {
        {"ENTER", VK_RETURN}, {"ESC", VK_ESCAPE}, {"UP", VK_UP}, {"DOWN", VK_DOWN}, {"LEFT", VK_LEFT},
        {"RIGHT", VK_RIGHT}, {"SPACE", VK_SPACE}, {"SHIFT", VK_SHIFT}, {"CTRL", VK_CONTROL}, {"ALT", VK_MENU},
        {"TAB", VK_TAB}, {"BACK", VK_BACK}, {"LMB", VK_LBUTTON}, {"RMB", VK_RBUTTON}, {"MMB", VK_MBUTTON}};
    for (auto [n, vk] : kNames) if (name == n) return vk;
    if (name.size() == 1 && std::isalnum(static_cast<unsigned char>(name[0]))) return std::toupper(static_cast<unsigned char>(name[0]));
    if (name.size() >= 2 && name[0] == 'F' && std::isdigit(static_cast<unsigned char>(name[1]))) {
        int n = std::atoi(name.c_str() + 1);
        return n >= 1 && n <= 12 ? VK_F1 + n - 1 : 0;
    }
    if (name.size() > 2 && name[0] == 'V' && name[1] == 'K') return std::atoi(name.c_str() + 2) & 0xFF;
    return 0;
}

void RigSet(int vk, bool down) {
    if (vk <= 0 || vk > 255) return;
    g_rig_keys[vk] = down;
    if (vk == VK_SHIFT) g_rig_keys[VK_LSHIFT] = down;
    if (vk == VK_CONTROL) g_rig_keys[VK_LCONTROL] = down;
    if (vk == VK_MENU) g_rig_keys[VK_LMENU] = down;
    g_keyboard_ms = NowMs();
    // the keys the window acts on itself (settings panel, devtools) come as key messages
    if (g_hwnd && vk >= 8) {
        LPARAM lp = 1 | (LPARAM(MapVirtualKeyW(UINT(vk), MAPVK_VK_TO_VSC)) << 16) | (down ? 0 : 0xC0000000);
        PostMessageW(g_hwnd, down ? WM_KEYDOWN : WM_KEYUP, WPARAM(vk), lp);
    }
}

void RigRun(const std::vector<std::string>& lines, const std::filesystem::path& ack) {
    std::string id;
    int steps = 0;
    for (const std::string& line : lines) {
        std::vector<std::string> a;
        size_t i = 0;
        while (i < line.size()) {
            while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i]))) i++;
            size_t j = i;
            while (j < line.size() && !std::isspace(static_cast<unsigned char>(line[j]))) j++;
            if (j > i) a.push_back(line.substr(i, j - i));
            i = j;
        }
        if (a.empty() || a[0][0] == '#') continue;
        auto num = [&](size_t k, int def) { return a.size() > k ? std::atoi(a[k].c_str()) : def; };
        const std::string& v = a[0];
        steps++;
        if (v == "id" && a.size() > 1) id = a[1];
        else if (v == "wait") Sleep(DWORD(num(1, 0)));
        else if (v == "down" && a.size() > 1) RigSet(RigVk(a[1]), true);
        else if (v == "up" && a.size() > 1) RigSet(RigVk(a[1]), false);
        else if (v == "release") { for (int k = 1; k < 256; k++) if (g_rig_keys[k]) RigSet(k, false); }
        else if (v == "key" && a.size() > 1) {
            std::vector<int> ks;
            size_t start = 0;
            while (start <= a[1].size()) {
                size_t comma = a[1].find(',', start);
                if (comma == std::string::npos) comma = a[1].size();
                ks.push_back(RigVk(a[1].substr(start, comma - start)));
                start = comma + 1;
            }
            for (int k : ks) RigSet(k, true);
            Sleep(DWORD(num(2, 120)));
            for (int k : ks) RigSet(k, false);
            Sleep(150);
        } else if (v == "char" && a.size() > 1) {   // char 33 [104 ...]: characters as the window gets them from a keyboard (WM_CHAR, character codes)
            for (size_t k = 1; k < a.size(); k++) { if (g_hwnd) PostMessageW(g_hwnd, WM_CHAR, WPARAM(std::atoi(a[k].c_str()) & 0x7F), 1); Sleep(60); }
            Sleep(120);
        } else if (v == "pad" && a.size() > 1) {   // pad A [ms]: one press of a virtual pad button, seen by the online menu like a real pad
            uint32_t b = RigPadBit(a[1]);
            if (!b) LOGI("rigctl: unknown pad button '%s'", a[1].c_str());
            // the press also goes through SDL's queue as a button-down event, the way a real pad's does (a tap of 1 ms must be taken: suite_ui UIT)
            static const SDL_GamepadButton kSdl[12] = {SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST, SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_START, SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER};
            if (b && g_sdl && !g_rig_notap) {
                SDL_Event e{};
                e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                e.gbutton.which = kRigPadId;
                for (int i = 0; i < 12; i++) if (b == (1u << i)) e.gbutton.button = uint8_t(kSdl[i]);
                e.gbutton.down = true;
                SDL_PushEvent(&e);
            }
            g_rig_pad |= b; Sleep(DWORD(num(2, 120))); g_rig_pad &= ~b; Sleep(150);
        } else if (v == "tap" && a.size() > 1) {
            for (int n = num(2, 1); n > 0; n--) { RigSet(RigVk(a[1]), true); Sleep(120); RigSet(RigVk(a[1]), false); Sleep(600); }
        } else if (v == "lmb") {
            for (int n = num(2, 1); n > 0; n--) { RigSet(VK_LBUTTON, true); Sleep(DWORD(num(1, 120))); RigSet(VK_LBUTTON, false); Sleep(300); }
        } else if (v == "mouse") {
            for (int n = num(3, 1); n > 0; n--) { g_dx += num(1, 0); g_dy += num(2, 0); g_keyboard_ms = NowMs(); Sleep(15); }
        } else if (v == "stick") {
            for (int k = 0; k < 4; k++) g_rig_stick[k] = num(size_t(k) + 1, 0);
            Sleep(DWORD(num(5, 500)));
            for (auto& axis : g_rig_stick) axis = 0;
        } else if (v == "aimfire") {
            RigSet(VK_RBUTTON, true); Sleep(700);
            for (int n = num(1, 1); n > 0; n--) { RigSet(VK_LBUTTON, true); Sleep(120); RigSet(VK_LBUTTON, false); Sleep(350); }
            RigSet(VK_RBUTTON, false);
        } else LOGI("rigctl: unknown step '%s'", line.c_str());
    }
    if (!id.empty()) {
        std::error_code ec;
        std::filesystem::path tmp = ack; tmp += ".new";
        { std::ofstream f(tmp, std::ios::trunc); f << id << " done " << steps << "\n"; }
        std::filesystem::rename(tmp, ack, ec);
    }
}

void RigThread() {
    std::error_code ec;
    std::filesystem::path dir = app::ExeDir() / "rig";
    std::filesystem::create_directories(dir, ec);
    std::filesystem::path cmd = dir / "cmd.txt", run = dir / "cmd.run", ack = dir / "ack.txt";
    for (;;) {
        Sleep(15);
        if (GetFileAttributesW(cmd.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        std::filesystem::rename(cmd, run, ec);
        if (ec) continue;
        std::vector<std::string> lines;
        {
            std::ifstream f(run);
            for (std::string line; std::getline(f, line);) lines.push_back(line);
        }
        std::filesystem::remove(run, ec);
        RigRun(lines, ack);
    }
}

void RigStart() {
    std::ifstream f(app::ExeDir() / "rdr-online.ini");
    bool on = false;
    for (std::string line; std::getline(f, line);) {
        line.erase(std::remove_if(line.begin(), line.end(), [](unsigned char c) { return std::isspace(c); }), line.end());
        if (line.rfind("rigctl=", 0) == 0) on = line != "rigctl=0";
        if (line == "rigtap=0") g_rig_notap = true;
    }
    if (!on || g_rig_on.exchange(true)) return;
    LOGI("rigctl: TEST-RIG input channel ON (rdr-online.ini rigctl=1): scripted keys from rig\\cmd.txt, input without focus");
    if (g_rig_notap) LOGI("rigctl: rigtap=0, the menu takes no button-down events (state sampling only, as before v31)");
    std::thread(RigThread).detach();
}

bool KeyboardLast() { return g_keyboard_ms > g_pad_ms; }
bool InPlay() { return Screen(g_screen.load()) == Screen::Play; }
bool Active() { return g_hwnd && (g_rig_on || GetForegroundWindow() == g_hwnd) && !g_blocked; }

// Windows asks for the cursor only when the mouse moves: a menu opening shows it at once
void RefreshCursor() {
    if (g_hwnd) PostMessageW(g_hwnd, WM_SETCURSOR, WPARAM(g_hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
}

// Bindable actions

// what an action presses: 0-7 analog A B X Y black white LT RT, 8-15 the buttons bits, 16-19 the move keys, 20 and 21
// the right stick up and down; the walk key slows the move keys; host keys press nothing on the pad
constexpr int kAnalogA = 0;
constexpr int kAnalogB = 1;
constexpr int kAnalogLeftTrigger = 6;
constexpr int kButtonTarget = 8;
constexpr int kDpadUp = 0;
constexpr int kDpadDown = 1;
constexpr int kDpadLeft = 2;
constexpr int kDpadRight = 3;
constexpr int kStart = 4;
constexpr int kMoveTarget = 16;
constexpr int kStickUpTarget = 20;
constexpr int kStickDownTarget = 21;
constexpr int kWalk = -1;
constexpr int kHostKey = -2;
constexpr float kStickMax = 32767.0f;
constexpr float kWalkSpeed = 0.4f;  // of a full stick while the walk key is held

struct Target {
    Action action;
    int button;
    KeyEvent event = KeyEvent::None;
    bool riding = false;  // presses only on a horse, where the on foot actions on its button press nothing
};

// The console pad's layout: A jump and dodge, B melee, X action, Y reload, black special move and zoom, white cycles
// weapons, the D-pad's sides step weapons, LT draws and targets, RT fires, the left thumb crouches and the right one
// starts Dead Eye. A duel draws with the right stick: back grabs, forward draws. On a horse A spurs and X dismounts.
constexpr Target kActions[] = {
    {{"move_forward", "MOVE FORWARD", "W"}, kMoveTarget},
    {{"move_back", "MOVE BACK", "S"}, kMoveTarget + 1},
    {{"strafe_left", "MOVE LEFT", "A"}, kMoveTarget + 2},
    {{"strafe_right", "MOVE RIGHT", "D"}, kMoveTarget + 3},
    {{"walk", "WALK", "Alt"}, kWalk},
    {{"jump", "JUMP / DODGE", "Space"}, kAnalogA},
    {{"crouch", "CROUCH", "C"}, kButtonTarget + 6},
    {{"action", "ACTION / SNEAK", "F"}, 2},
    {{"melee", "MELEE", "E"}, kAnalogB},
    {{"fire", "FIRE", "LMB"}, 7},
    {{"draw", "DRAW / TARGET", "RMB"}, kAnalogLeftTrigger},
    {{"reload", "RELOAD", "R"}, 3},
    {{"dead_eye", "DEAD EYE", "Q,MMB"}, kButtonTarget + 7},
    {{"special", "SPECIAL MOVE / ZOOM", "Z"}, 4},
    {{"cycle_weapons", "CYCLE WEAPONS", "Tab"}, 5},
    {{"next_weapon", "NEXT WEAPON", "Wheel Up"}, kButtonTarget + kDpadRight},
    {{"previous_weapon", "PREVIOUS WEAPON", "Wheel Down"}, kButtonTarget + kDpadLeft},
    {{"duel_grab", "GRAB", "Down"}, kStickDownTarget},
    {{"duel_draw", "DRAW", "Up"}, kStickUpTarget},
    {{"spur", "SPUR", "Space"}, kAnalogA, KeyEvent::None, true},
    {{"dismount", "DISMOUNT", "F"}, 2, KeyEvent::None, true},
    {{"pause", "PAUSE", "Escape"}, kButtonTarget + kStart},
    {{"back", "BACK", "Backspace"}, kButtonTarget + 5},
    {{"toggle_hud", "TOGGLE HUD", ""}, kHostKey, KeyEvent::HideHud},
    {{"toggle_textures", "TOGGLE TEXTURE REPLACEMENT", ""}, kHostKey, KeyEvent::ToggleTextures},
    {{"settings_panel", "SETTINGS PANEL", "F10"}, kHostKey, KeyEvent::SettingsPanel},
};
constexpr size_t kCount = std::size(kActions);
static_assert(kCount <= 32, "the keyboard activity mask holds an action a bit");

constexpr Section kSections[] = {{0, "ON FOOT"}, {9, "WEAPONS"}, {17, "DUEL"}, {19, "RIDING"}, {21, "GENERAL"}};

// on a horse an action presses when it is a riding one or no riding one shares its button
std::atomic<bool> g_riding{false};

bool Pressable(size_t action, bool riding) {
    if (kActions[action].riding) return riding;
    if (!riding) return true;
    return std::none_of(std::begin(kActions), std::end(kActions),
                        [&](const Target& t) { return t.riding && t.button == kActions[action].button; });
}

// Controller binds

// Each pad action is one of the console pad's controls, numbered as Target's, which is also its physical button by
// default; in play the physical button bound to it presses it. A riding action shares its on foot one's button, so
// they share a row. Toggle HUD has no control and no button by default.
struct PadAction {
    const char* id;
    const char* label;
    int button;
    KeyEvent event = KeyEvent::None;
};
constexpr PadAction kPadActions[] = {
    {"jump", "JUMP / DODGE / SPUR", kAnalogA},
    {"melee", "MELEE", kAnalogB},
    {"action", "ACTION / SNEAK / DISMOUNT", 2},
    {"reload", "RELOAD", 3},
    {"special", "SPECIAL MOVE / ZOOM", 4},
    {"cycle_weapons", "CYCLE WEAPONS", 5},
    {"draw", "DRAW / TARGET", kAnalogLeftTrigger},
    {"fire", "FIRE", 7},
    {"crouch", "CROUCH", kButtonTarget + 6},
    {"dead_eye", "DEAD EYE", kButtonTarget + 7},
    {"next_weapon", "NEXT WEAPON", kButtonTarget + kDpadRight},
    {"previous_weapon", "PREVIOUS WEAPON", kButtonTarget + kDpadLeft},
    {"pause", "PAUSE", kButtonTarget + kStart},
    {"back", "BACK", kButtonTarget + 5},
    {"toggle_hud", "TOGGLE HUD", -1, KeyEvent::HideHud},
};
constexpr size_t kPadCount = std::size(kPadActions);
// the physical buttons in Pad order: 0-7 analog, 8-15 the buttons bits
constexpr int kPadButtons = 16;
const char* const kPadNames[kPadButtons] = {
    "A",        "B",          "X",          "Y",           "RB",    "LB",   "LT", "RT",
    "D-PAD UP", "D-PAD DOWN", "D-PAD LEFT", "D-PAD RIGHT", "START", "BACK", "LS", "RS",
};
constexpr uint8_t kPadPressed = 30;  // XInput's trigger threshold
constexpr int kEventTarget = 32;     // an event's control: kEventTarget + the event
std::array<int, kPadCount> g_pad_binds{};  // each pad action's physical button, -1 none, under g_bind_lock
// what a physical button presses in play: the control plus one, -1 nothing, 0 its own (a control no action has)
std::array<std::atomic<int>, kPadButtons> g_pad_map{};
// per port, what each held physical button went down as: the control plus two, 1 nothing, 0 up
std::array<std::array<int, kPadButtons>, 4> g_pad_down_as{};
// per port: buttons held as the input came back (one that answered a bind) wait for release
std::array<std::atomic<bool>, 4> g_pad_settle{};

std::array<uint8_t, kPadButtons> RawButtons(const Pad& p) {
    std::array<uint8_t, kPadButtons> raw{};
    std::copy(std::begin(p.analog), std::end(p.analog), raw.begin());
    for (int b = kButtonTarget; b < kPadButtons; b++) raw[b] = (p.buttons >> (b - kButtonTarget) & 1) ? 0xFF : 0;
    return raw;
}

// what physical button b presses now: the control, -1 nothing; menus keep the stock buttons
int PadTarget(int b, bool play) {
    int mapped = g_pad_map[size_t(b)];
    if (!play || !mapped) return b;
    return mapped < 0 ? -1 : mapped - 1;
}

// a button presses what it went down as until it comes up, so one held as the pause menu opens or closes keeps it
void Rebind(Pad& p, int port) {
    std::array<uint8_t, kPadButtons> raw = RawButtons(p);
    p.buttons = 0;
    std::fill(std::begin(p.analog), std::end(p.analog), uint8_t(0));
    bool held = std::any_of(raw.begin(), raw.end(), [](uint8_t v) { return v > kPadPressed; });
    if (g_pad_settle[size_t(port)] && held) return;
    g_pad_settle[size_t(port)] = false;
    bool play = InPlay();
    auto& down_as = g_pad_down_as[size_t(port)];
    for (int b = 0; b < kPadButtons; b++) {
        bool down = raw[b] > kPadPressed;
        bool fresh = down && !down_as[b];
        if (!down) down_as[b] = 0;
        else if (fresh) down_as[b] = PadTarget(b, play) + 2;
        int c = down ? down_as[b] - 2 : PadTarget(b, play);
        if (c < 0) continue;
        if (c >= kEventTarget) {
            if (fresh && KeyEvent(c - kEventTarget) == KeyEvent::HideHud) app::HudHidden() = !app::HudHidden();
            continue;
        }
        if (c < kButtonTarget) p.analog[c] = std::max(p.analog[c], raw[b]);
        else if (down) p.buttons |= uint16_t(1u << (c - kButtonTarget));
    }
}

void ApplyPadBinds() {
    for (int b = 0; b < kPadButtons; b++) {
        bool stock = std::any_of(std::begin(kPadActions), std::end(kPadActions),
                                 [b](const PadAction& a) { return a.button == b; });
        g_pad_map[size_t(b)] = stock ? -1 : 0;
    }
    for (size_t i = 0; i < kPadCount; i++) {
        const PadAction& a = kPadActions[i];
        if (g_pad_binds[i] < 0) continue;
        int target = a.event != KeyEvent::None ? kEventTarget + int(a.event) : a.button;
        g_pad_map[size_t(g_pad_binds[i])] = target + 1;
    }
}

int PadButton(const std::string& name) {
    for (int b = 0; b < kPadButtons; b++) {
        if (_stricmp(kPadNames[b], name.c_str()) == 0) return b;
    }
    return -1;
}

// pad action i's button as saved, the stock one when none is
int SavedPadButton(const std::map<std::string, std::string>& pads, size_t i) {
    auto it = pads.find(kPadActions[i].id);
    if (it == pads.end()) return kPadActions[i].button;
    return it->second.empty() ? -1 : PadButton(it->second);
}

// An empty name is no button. A hand edited file may give two actions one button: the later one takes its stock
// button if that is free, else none.
void LoadPadBinds() {
    const auto& pads = app::Rdr().pad_buttons;
    std::array<bool, kPadButtons> taken{};
    std::vector<size_t> later;
    for (size_t i = 0; i < kPadCount; i++) {
        int b = SavedPadButton(pads, i);
        if (b >= 0 && taken[size_t(b)]) {
            later.push_back(i);
            continue;
        }
        g_pad_binds[i] = b;
        if (b >= 0) taken[size_t(b)] = true;
    }
    for (size_t i : later) {
        int b = kPadActions[i].button;
        g_pad_binds[i] = b >= 0 && !taken[size_t(b)] ? b : -1;
        if (g_pad_binds[i] >= 0) taken[size_t(b)] = true;
    }
    ApplyPadBinds();
}

// Key names

// the wheel binds as two keys, codes Windows leaves unassigned; a notch holds the actions bound to it for one tap
constexpr int kWheelUp = 0x0E;
constexpr int kWheelDown = 0x0F;
constexpr uint64_t kWheelTapMs = 80;
std::atomic<uint64_t> g_wheel_ms[2] = {};  // the last notch up, down

struct Name {
    int vk;
    const char* name;
};
constexpr Name kNames[] = {
    {VK_LBUTTON, "LMB"}, {VK_RBUTTON, "RMB"}, {VK_MBUTTON, "MMB"}, {VK_XBUTTON1, "Mouse4"}, {VK_XBUTTON2, "Mouse5"},
    {kWheelUp, "Wheel Up"}, {kWheelDown, "Wheel Down"},
    {VK_SPACE, "Space"}, {VK_RETURN, "Enter"}, {VK_ESCAPE, "Escape"}, {VK_BACK, "Backspace"}, {VK_TAB, "Tab"},
    {VK_SHIFT, "Shift"}, {VK_CONTROL, "Ctrl"}, {VK_MENU, "Alt"}, {VK_CAPITAL, "CapsLock"},
    {VK_UP, "Up"}, {VK_DOWN, "Down"}, {VK_LEFT, "Left"}, {VK_RIGHT, "Right"},
    {VK_INSERT, "Insert"}, {VK_DELETE, "Delete"}, {VK_HOME, "Home"}, {VK_END, "End"},
    {VK_PRIOR, "PageUp"}, {VK_NEXT, "PageDown"},
    {'A', "A"}, {'B', "B"}, {'C', "C"}, {'D', "D"}, {'E', "E"}, {'F', "F"}, {'G', "G"}, {'H', "H"}, {'I', "I"},
    {'J', "J"}, {'K', "K"}, {'L', "L"}, {'M', "M"}, {'N', "N"}, {'O', "O"}, {'P', "P"}, {'Q', "Q"}, {'R', "R"},
    {'S', "S"}, {'T', "T"}, {'U', "U"}, {'V', "V"}, {'W', "W"}, {'X', "X"}, {'Y', "Y"}, {'Z', "Z"},
    {'0', "0"}, {'1', "1"}, {'2', "2"}, {'3', "3"}, {'4', "4"}, {'5', "5"}, {'6', "6"}, {'7', "7"}, {'8', "8"},
    {'9', "9"},
    {VK_F1, "F1"}, {VK_F2, "F2"}, {VK_F4, "F4"}, {VK_F5, "F5"}, {VK_F6, "F6"}, {VK_F7, "F7"},
    {VK_F8, "F8"}, {VK_F9, "F9"}, {VK_F10, "F10"}, {VK_F11, "F11"}, {VK_F12, "F12"},
    {VK_NUMPAD0, "Numpad0"}, {VK_NUMPAD1, "Numpad1"}, {VK_NUMPAD2, "Numpad2"}, {VK_NUMPAD3, "Numpad3"},
    {VK_NUMPAD4, "Numpad4"}, {VK_NUMPAD5, "Numpad5"}, {VK_NUMPAD6, "Numpad6"}, {VK_NUMPAD7, "Numpad7"},
    {VK_NUMPAD8, "Numpad8"}, {VK_NUMPAD9, "Numpad9"}, {VK_ADD, "NumpadPlus"}, {VK_SUBTRACT, "NumpadMinus"},
    {VK_MULTIPLY, "NumpadStar"}, {VK_DIVIDE, "NumpadSlash"}, {VK_DECIMAL, "NumpadPeriod"},
    {VK_OEM_3, "Backtick"}, {VK_OEM_MINUS, "Minus"}, {VK_OEM_PLUS, "Equals"}, {VK_OEM_4, "LBracket"},
    {VK_OEM_6, "RBracket"}, {VK_OEM_5, "Backslash"}, {VK_OEM_1, "Semicolon"}, {VK_OEM_7, "Quote"},
    {VK_OEM_COMMA, "Comma"}, {VK_OEM_PERIOD, "Period"}, {VK_OEM_2, "Slash"},
};

// US layout scan codes of the keys that move with the layout: a bind names the US key at that position
struct Position {
    int vk;
    UINT scan;
};
constexpr Position kPositions[] = {
    {'1', 0x02}, {'2', 0x03}, {'3', 0x04}, {'4', 0x05}, {'5', 0x06}, {'6', 0x07}, {'7', 0x08}, {'8', 0x09},
    {'9', 0x0A}, {'0', 0x0B}, {VK_OEM_MINUS, 0x0C}, {VK_OEM_PLUS, 0x0D},
    {'Q', 0x10}, {'W', 0x11}, {'E', 0x12}, {'R', 0x13}, {'T', 0x14}, {'Y', 0x15}, {'U', 0x16}, {'I', 0x17},
    {'O', 0x18}, {'P', 0x19}, {VK_OEM_4, 0x1A}, {VK_OEM_6, 0x1B},
    {'A', 0x1E}, {'S', 0x1F}, {'D', 0x20}, {'F', 0x21}, {'G', 0x22}, {'H', 0x23}, {'J', 0x24}, {'K', 0x25},
    {'L', 0x26}, {VK_OEM_1, 0x27}, {VK_OEM_7, 0x28}, {VK_OEM_3, 0x29}, {VK_OEM_5, 0x2B},
    {'Z', 0x2C}, {'X', 0x2D}, {'C', 0x2E}, {'V', 0x2F}, {'B', 0x30}, {'N', 0x31}, {'M', 0x32},
    {VK_OEM_COMMA, 0x33}, {VK_OEM_PERIOD, 0x34}, {VK_OEM_2, 0x35},
};

std::mutex g_bind_lock;
std::array<std::vector<int>, kCount> g_binds;

int Vk(const std::string& name) {
    for (const Name& n : kNames) {
        if (_stricmp(n.name, name.c_str()) == 0) return n.vk;
    }
    return 0;
}

const char* NameOf(int vk) {
    for (const Name& n : kNames) {
        if (n.vk == vk) return n.name;
    }
    return nullptr;
}

UINT ScanOf(int vk) {
    for (const Position& p : kPositions) {
        if (p.vk == vk) return p.scan;
    }
    return 0;
}

// the keyboard layout the player types with, switched per window thread
HKL Layout() { return GetKeyboardLayout(GetWindowThreadProcessId(g_hwnd, nullptr)); }

// the key the current layout has at the bind's position
int LiveVk(int vk) {
    UINT scan = ScanOf(vk);
    if (!scan) return vk;
    UINT live = MapVirtualKeyExW(scan, MAPVK_VSC_TO_VK_EX, Layout());
    return live ? int(live) : vk;
}

// a key the window was sent, as the position bound to it
int PositionVk(int live) {
    if (NameOf(live) && !ScanOf(live)) return live;
    UINT scan = MapVirtualKeyExW(UINT(live), MAPVK_VK_TO_VSC, Layout());
    for (const Position& p : kPositions) {
        if (p.scan == scan) return p.vk;
    }
    return live;
}

// the key as the player's keyboard labels it
std::string Label(int vk) {
    int live = LiveVk(vk);
    if (live == vk) return NameOf(vk);
    bool alnum = (live >= 'A' && live <= 'Z') || (live >= '0' && live <= '9');
    if (alnum) return std::string(1, char(live));
    // the top bit flags a dead key
    UINT c = MapVirtualKeyExW(UINT(live), MAPVK_VK_TO_CHAR, Layout()) & 0x7FFF;
    // a comma would split the key list
    if (c == ',') return NameOf(VK_OEM_COMMA);
    if (c > ' ' && c < 0x7F) return std::string(1, char(c));
    return NameOf(vk);
}

std::vector<int> Parse(const std::string& list) {
    std::vector<int> out;
    size_t start = 0;
    while (start <= list.size()) {
        size_t comma = list.find(',', start);
        if (comma == std::string::npos) comma = list.size();
        if (int vk = Vk(list.substr(start, comma - start))) out.push_back(vk);
        start = comma + 1;
    }
    return out;
}

// the saved names, or the player's labels for the panel
std::string Join(const std::vector<int>& vks, bool labels = false) {
    std::string s;
    for (int vk : vks) {
        if (!s.empty()) s += ',';
        s += labels ? Label(vk) : NameOf(vk);
    }
    return s;
}

bool Mouse(int vk) {
    return vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON || vk == VK_XBUTTON1 || vk == VK_XBUTTON2 ||
           vk == kWheelUp || vk == kWheelDown;
}

bool Down(int vk) {
    if (vk == kWheelUp || vk == kWheelDown) return NowMs() - g_wheel_ms[vk == kWheelDown] < kWheelTapMs;
    int live = LiveVk(vk);
    if (g_rig_on && vk > 0 && vk < 256 && g_rig_keys[vk]) return true;
    return AsyncDown(live);
}

// vk as the window sends it, on the player's layout
bool Bound(KeyEvent event, int vk) {
    vk = PositionVk(vk);
    std::lock_guard lock(g_bind_lock);
    for (size_t i = 0; i < kCount; i++) {
        if (kActions[i].event != event) continue;
        if (std::find(g_binds[i].begin(), g_binds[i].end(), vk) != g_binds[i].end()) return true;
    }
    return false;
}

// Keyboard into the pad

// Keys held while the game had no focus (the focusing click, Escape closing the panel) wait for release. A click that
// opened or closed a menu must not reach the game: the mouse buttons wait for release.
std::atomic<bool> g_settle{false};
std::atomic<bool> g_settle_mouse{false};
std::atomic<uint32_t> g_keys_held{0};

bool AnyKeyDown(const std::array<std::vector<int>, kCount>& binds) {
    for (const auto& keys : binds) {
        if (std::any_of(keys.begin(), keys.end(), Down)) return true;
    }
    return Down(VK_RETURN) || Down(VK_BACK) || Down(VK_ESCAPE);
}

void UpdateMouseSettle() {
    if (!g_settle_mouse) return;
    bool held = Down(VK_LBUTTON) || Down(VK_RBUTTON) || Down(VK_MBUTTON) || Down(VK_XBUTTON1) || Down(VK_XBUTTON2);
    if (!held) g_settle_mouse = false;
}

// out of play the mouse buttons and the wheel work the menus, so they press no action there
bool ActionHeld(const std::vector<int>& keys, bool menu) {
    bool no_mouse = menu || g_settle_mouse;
    bool typing = menu && TextEntry();
    return std::any_of(keys.begin(), keys.end(), [&](int vk) {
        return Down(vk) && !(no_mouse && Mouse(vk)) && !(typing && TypesText(vk));
    });
}

// menus and pause menu: the pause key is B (the pause menu closes on B as on Start); a press keeps its first button
int RemapTarget(int b, bool fresh) {
    static bool back = false;
    if (b != kButtonTarget + kStart) return b;
    Screen screen = Screen(g_screen.load());
    if (fresh) back = screen == Screen::Menu || screen == Screen::Pause;
    return back ? kAnalogB : b;
}

// what the keys push the pad's sticks
struct Sticks {
    int move[4] = {};  // forward, back, left, right
    int look = 0;      // the right stick, up positive
    bool walk = false;
    bool aiming = false;  // on foot: the game moves forward and sideways by each stick axis on its own (sub_00149F40)
};

void PressTarget(int b, Pad& p, Sticks& s) {
    if (b == kWalk) s.walk = true;
    else if (b == kStickUpTarget) s.look++;
    else if (b == kStickDownTarget) s.look--;
    else if (b >= kMoveTarget) s.move[b - kMoveTarget] = 1;
    else if (b < kButtonTarget) p.analog[b] = 0xFF;
    else p.buttons |= uint16_t(1u << (b - kButtonTarget));
}

// Enter presses Start while a "press start" text shows as it goes down, else A, until it is let go
bool EnterStarts(bool enter) {
    static bool was = false;
    static bool start = false;
    if (enter && !was) start = StartPrompt();
    was = enter;
    return enter && start;
}

// Out of play Enter and a left click confirm (a click skips a movie too), Backspace and the right button back out,
// the arrows and the wheel move the selection, whatever the keys are bound to
void PressMenuKeys(Pad& p) {
    if (InPlay()) return;
    bool click = !g_settle_mouse;
    bool typing = TextEntry();
    bool enter = Down(VK_RETURN) && !typing;
    bool start = EnterStarts(enter);
    if ((enter && !start) || (click && Down(VK_LBUTTON))) p.analog[kAnalogA] = 0xFF;
    if (start) p.buttons |= uint16_t(1u << kStart);
    if ((Down(VK_BACK) && !typing) || (click && Down(VK_RBUTTON))) p.analog[kAnalogB] = 0xFF;
    constexpr std::pair<int, int> kKeys[] = {{VK_UP, kDpadUp},       {VK_DOWN, kDpadDown},     {VK_LEFT, kDpadLeft},
                                             {VK_RIGHT, kDpadRight}, {kWheelUp, kDpadUp},      {kWheelDown, kDpadDown}};
    for (auto [vk, bit] : kKeys) {
        if (Down(vk)) p.buttons |= uint16_t(1u << bit);
    }
}

// With the aim toggle on, in play a press of the draw key draws and holds until the next press
bool g_aim_latched = false;
bool g_aim_key_was = false;

bool ToggledAim(bool held) {
    bool press = held && !g_aim_key_was;
    g_aim_key_was = held;
    if (!app::Rdr().aim_toggle || !InPlay()) {
        g_aim_latched = false;
        return held;
    }
    if (press) g_aim_latched = !g_aim_latched;
    return g_aim_latched;
}

void NoteKeysHeld(uint32_t keys) {
    if (keys & ~g_keys_held.exchange(keys)) g_keyboard_ms = NowMs();
}

// the move keys as the left stick, the walk key slowing them; the duel's draw keys as the right stick
void ApplySticks(Pad& p, const Sticks& s) {
    int x = s.move[3] - s.move[2];
    int y = s.move[0] - s.move[1];
    float v = s.walk ? kWalkSpeed : 1.0f;
    // a diagonal keeps the stick's length, aiming each axis stays full
    if (x && y && !s.aiming) v *= 0.70710678f;
    if (x) p.lx = int16_t(float(x) * v * kStickMax);
    if (y) p.ly = int16_t(float(y) * v * kStickMax);
    if (s.look) p.ry = int16_t(std::clamp(s.look, -1, 1) * int(kStickMax));
}

void Keyboard(Pad& p) {
    std::array<std::vector<int>, kCount> binds;
    {
        std::lock_guard lock(g_bind_lock);
        binds = g_binds;
    }
    if (g_settle) {
        if (AnyKeyDown(binds)) return;
        g_settle = false;
    }
    UpdateMouseSettle();
    bool menu = !InPlay();
    bool riding = g_riding && !menu;
    Sticks sticks;
    sticks.aiming = g_aiming && !riding;
    uint32_t keys = 0;
    for (size_t i = 0; i < kCount; i++) {
        if (kActions[i].button == kHostKey || !Pressable(i, riding)) continue;
        bool held = ActionHeld(binds[i], menu);
        if (kActions[i].button == kAnalogLeftTrigger) held = ToggledAim(held);
        if (!held) continue;
        keys |= 1u << i;
        bool fresh = !(g_keys_held.load() & (1u << i));
        PressTarget(RemapTarget(kActions[i].button, fresh), p, sticks);
    }
    PressMenuKeys(p);
    NoteKeysHeld(keys);
    ApplySticks(p, sticks);
}

// the cursor stays inside the window in play
void Clip() {
    RECT r;
    RECT cur;
    GetClientRect(g_hwnd, &r);
    MapWindowPoints(g_hwnd, nullptr, reinterpret_cast<POINT*>(&r), 2);
    if (!GetClipCursor(&cur) || !EqualRect(&r, &cur)) ClipCursor(&r);
}

constexpr int kStickActive = 8000;  // a stick this far off centre counts as held

// the pad on the keyboard's port: a new press takes over from the keyboard
void NotePadHeld(const Pad& p) {
    // the mask: buttons bits 0 to 7, analog 8 to 15, the stick axes 16 to 19
    uint32_t held = p.buttons;
    for (int i = 0; i < 8; i++) held |= uint32_t(p.analog[i] > 30) << (8 + i);
    int bit = 16;
    for (int16_t axis : {p.lx, p.ly, p.rx, p.ry}) held |= uint32_t(std::abs(int(axis)) > kStickActive) << bit++;
    if (held & ~g_pad_held.exchange(held)) g_pad_ms = NowMs();
}

void SetMotors(int slot, uint16_t left, uint16_t right) {
    std::lock_guard lock(g_lock);
    if (slot >= 0 && slot < 4 && g_pads[slot]) SDL_RumbleGamepad(g_pads[slot], left, right, 0);
}

// the controller slot on a guest port, -1 for none
int PadSlot(int port) { return port >= 0 && port < app::kPlayers ? app::Rdr().players[port].pad : -1; }

}  // namespace

void Init() {
    if (g_sdl) return;  // started already for the game code window
    // WGI reads the triggers apart and HIDAPI takes PlayStation and Switch pads. Reads come from the guest's threads,
    // so SDL's own thread takes the device notices.
    SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_WGI, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
    SDL_SetHint(SDL_HINT_XINPUT_ENABLED, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_DIRECTINPUT, "0");
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        LOGE("input: SDL failed to start, no controllers: %s", SDL_GetError());
        return;
    }
    int v = SDL_GetVersion();
    LOGI("input: SDL %d.%d.%d", SDL_VERSIONNUM_MAJOR(v), SDL_VERSIONNUM_MINOR(v), SDL_VERSIONNUM_MICRO(v));
    std::lock_guard lock(g_lock);
    g_sdl = true;
    int count = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
        for (int i = 0; i < count; i++) AddPad(ids[i]);
        SDL_free(ids);
    }
}

void StartMouse(void* hwnd) {
    g_hwnd = static_cast<HWND>(hwnd);
    RAWINPUTDEVICE mouse{1, 2, 0, g_hwnd};  // generic desktop page, mouse usage
    RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
    RigStart();
}

bool RigOn() { return g_rig_on; }

bool RealFocus() { return RigRealFocus(); }

bool FgOurs() { return g_rig_on || RigRealFocus(); }

bool AsyncDown(int vk) {
    if (g_rig_on) {
        if (vk > 0 && vk < 256 && g_rig_keys[vk]) return true;
        if (!RigRealFocus()) return false;
    }
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

int KeyboardPort() {
    for (int port = 0; port < app::kPlayers; port++) {
        if (app::Rdr().players[port].keyboard) return port;
    }
    return -1;
}

int LookPort() { return std::max(KeyboardPort(), 0); }

bool PadConnected(int slot) {
    std::lock_guard lock(g_lock);
    UpdatePads();
    return slot >= 0 && slot < 4 && g_pads[slot];
}

Pad Poll(int port) {
    Pad p;
    int slot = PadSlot(port);
    {
        std::lock_guard lock(g_lock);
        UpdatePads();
        if (SDL_Gamepad* pad = slot >= 0 && slot < 4 ? g_pads[slot] : nullptr) {
            ReadPad(pad, p);
            Rebind(p, port);
        }
    }
    if (port == KeyboardPort()) {
        if (p.connected) NotePadHeld(p);
        // a motor the game left running when the keyboard took over, the game may not set it again
        if (g_rumbling && KeyboardLast()) {
            SetMotors(slot, 0, 0);
            g_rumbling = false;
        }
        p.connected = true;
        // the 250 ms port poller is no game update: only the game's threads press keys
        if (Active() && kernel::Current()) {
            Keyboard(p);
        }
        if (g_rig_on) {
            int16_t* axes[] = {&p.lx, &p.ly, &p.rx, &p.ry};
            for (int k = 0; k < 4; k++) if (int a = g_rig_stick[k]) *axes[k] = int16_t(a);
        }
    }
    if (g_blocked) p = Pad{.connected = p.connected};
    net::FilterPad(port, p);  // RDR-Online
    if (app::kGame.pad) app::kGame.pad(port, p);
    return p;
}

// RDR-Online in-game menu: raw pad state straight from SDL (any pad), independent of the game's bindings
// bits: 1 up 2 down 4 left 8 right 16 A 32 B 64 X 128 Y 256 start 512 back 1024 LB 2048 RB
uint32_t MenuPadBits() {
    std::lock_guard lock(g_lock);
    UpdatePads();
    uint32_t b = g_rig_on ? g_rig_pad.load() : 0;   // test rig: virtual pad buttons
    for (SDL_Gamepad* pad : g_pads) {
        if (!pad) continue;
        auto B = [&](SDL_GamepadButton x) { return SDL_GetGamepadButton(pad, x); };
        if (B(SDL_GAMEPAD_BUTTON_DPAD_UP)) b |= 1;
        if (B(SDL_GAMEPAD_BUTTON_DPAD_DOWN)) b |= 2;
        if (B(SDL_GAMEPAD_BUTTON_DPAD_LEFT)) b |= 4;
        if (B(SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) b |= 8;
        if (B(SDL_GAMEPAD_BUTTON_SOUTH)) b |= 16;
        if (B(SDL_GAMEPAD_BUTTON_EAST)) b |= 32;
        if (B(SDL_GAMEPAD_BUTTON_WEST)) b |= 64;
        if (B(SDL_GAMEPAD_BUTTON_NORTH)) b |= 128;
        if (B(SDL_GAMEPAD_BUTTON_START)) b |= 256;
        if (B(SDL_GAMEPAD_BUTTON_BACK)) b |= 512;
        if (B(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) b |= 1024;
        if (B(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) b |= 2048;
        int lx = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX), ly = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
        if (ly < -16000) b |= 1;
        if (ly > 16000) b |= 2;
        if (lx < -16000) b |= 4;
        if (lx > 16000) b |= 8;
    }
    return b;
}

// The menu's one poll per frame: the buttons held now, and in `pressed` every button that went DOWN since the last
// poll, however short the tap was. One consumer (online_menu.inc PollIn).
uint32_t MenuPadPoll(uint32_t* pressed) {
    uint32_t held = MenuPadBits();
    std::lock_guard lock(g_lock);
    uint32_t p = g_pad_down;
    if (p && NowMs() - g_pad_down_ms > kTapKeepMs) p = 0;
    g_pad_down = 0;
    if (g_rig_on && g_rig_notap) p = 0;
    *pressed = p;
    return held;
}

void NoteKeyDown(int vk) { if (vk > 0 && vk < 256) { g_key_down_ms[vk] = NowMs(); g_key_down_n[vk]++; } }

// how many key-down messages for this key arrived since the last call (taken once)
int TakeKeyDown(int vk) {
    if (vk <= 0 || vk > 255) return 0;
    uint32_t n = g_key_down_n[vk].exchange(0);
    if (!n || (g_rig_on && g_rig_notap)) return 0;
    return NowMs() - g_key_down_ms[vk].load() <= kTapKeepMs ? int(std::min<uint32_t>(n, 8)) : 0;
}

bool StartPromptNow() { return StartPrompt(); }  // RDR-Online: a "press start" text is showing

uint16_t HeldOnAnyController() {
    constexpr std::pair<SDL_GamepadButton, uint16_t> kFaceButtons[] = {
        {SDL_GAMEPAD_BUTTON_SOUTH, 0x1000}, {SDL_GAMEPAD_BUTTON_EAST, 0x2000},
        {SDL_GAMEPAD_BUTTON_WEST, 0x4000},  {SDL_GAMEPAD_BUTTON_NORTH, 0x8000}};
    std::lock_guard lock(g_lock);
    UpdatePads();
    uint16_t held = 0;
    for (SDL_Gamepad* pad : g_pads) {
        for (auto [button, mask] : kFaceButtons) {
            if (pad && SDL_GetGamepadButton(pad, button)) held |= mask;
        }
    }
    return held;
}

// the motors run until set again; the keyboard's port is still while the keyboard and mouse were used last
void Rumble(int port, uint16_t left, uint16_t right) {
    if (app::kGame.rumble) app::kGame.rumble(port, left, right);
    bool keyboard = port == KeyboardPort();
    if (keyboard && KeyboardLast()) {
        left = 0;
        right = 0;
    }
    if (keyboard) g_rumbling = left || right;
    uint32_t strength = app::Rdr().vibration_strength;
    left = uint16_t(std::min<uint32_t>(left * strength / 100, 0xFFFF));
    right = uint16_t(std::min<uint32_t>(right * strength / 100, 0xFFFF));
    SetMotors(PadSlot(port), left, right);
}

void SetBlocked(bool blocked) {
    if (g_blocked.exchange(blocked) != blocked) {
        ClipCursor(nullptr);
        g_settle = true;
        for (auto& settle : g_pad_settle) settle = true;
        RefreshCursor();
    }
}

void SetLoading(bool loading) {
    if (g_loading.exchange(loading) != loading) RefreshCursor();
}

void OnRawInput(void* handle) {
    RAWINPUT ri;
    UINT size = sizeof(ri);
    UINT read = GetRawInputData(static_cast<HRAWINPUT>(handle), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER));
    if (read == UINT(-1) || ri.header.dwType != RIM_TYPEMOUSE) return;
    const RAWMOUSE& m = ri.data.mouse;
    int notch = !(m.usButtonFlags & RI_MOUSE_WHEEL) ? 0 : SHORT(m.usButtonData) > 0 ? 1 : -1;
    // noted while the input is taken too, so a key capture sees the wheel
    if (notch && g_hwnd && GetForegroundWindow() == g_hwnd) g_wheel_ms[notch < 0] = NowMs();
    if (!Active()) return;
    if (InPlay()) Clip();
    else ClipCursor(nullptr);
    if (m.lLastX || m.lLastY || m.usButtonFlags) g_keyboard_ms = NowMs();
    if (m.usFlags & MOUSE_MOVE_ABSOLUTE) return;
    g_dx += m.lLastX;
    g_dy += m.lLastY;
}

bool CursorShown() { return g_blocked || (!InPlay() && !g_loading) || GetForegroundWindow() != g_hwnd; }

bool MenuCursorAt(float& x, float& y) {
    POINT p;
    RECT r;
    if (!Active() || InPlay() || g_loading) return false;
    if (g_rig_on && GetForegroundWindow() != g_hwnd) return false;  // rigctl: the real cursor is somebody else's
    if (!GetCursorPos(&p) || !ScreenToClient(g_hwnd, &p) || !GetClientRect(g_hwnd, &r)) return false;
    if (p.x < 0 || p.y < 0 || p.x >= r.right || p.y >= r.bottom) return false;
    x = float(p.x) / float(r.right);
    y = float(p.y) / float(r.bottom);
    return true;
}

Screen GetScreen() { return Screen(g_screen.load()); }

void SetScreen(Screen screen) {
    if (g_screen.exchange(int(screen)) == int(screen)) return;
    if (screen != Screen::Play) ClipCursor(nullptr);
    g_dx = 0;
    g_dy = 0;
    g_settle_mouse = true;
    RefreshCursor();
}

void SetAiming(bool on) { g_aiming = on; }

void KeepStartPrompt() { g_start_prompt_ms = NowMs(); }

void KeepTextEntry() {
    if (!TextEntry()) TakeTyped();  // a new name starts with nothing typed
    g_text_entry_ms = NowMs();
}

// the online menu's text field takes the window's characters while it is open
std::atomic<bool> g_menu_text{false};
std::string g_menu_typed;
void MenuText(bool want) { g_menu_text = want; }
std::string TakeMenuTyped() { std::lock_guard lock(g_typed_lock); return std::exchange(g_menu_typed, {}); }

void OnChar(uint32_t ch, bool repeat) {
    if (g_menu_text) { if (ch >= 32 && ch < 127) { std::lock_guard lock(g_typed_lock); if (g_menu_typed.size() < 256) g_menu_typed += char(ch); } return; }
    if (!TextEntry() || ch > 0x7F || (repeat && ch == '\r')) return;  // a held Enter's repeats end no name
    std::lock_guard lock(g_typed_lock);
    if (g_typed.size() < kMaxTyped) g_typed += char(ch);
}

std::string TakeTyped() {
    std::lock_guard lock(g_typed_lock);
    return std::exchange(g_typed, {});
}

void SetRiding(bool on) { g_riding = on; }

bool Aiming() { return g_aiming; }

bool TakeMouse(float& dx, float& dy) {
    int x = g_dx.exchange(0);
    int y = g_dy.exchange(0);
    if ((!x && !y) || !Active() || !InPlay()) return false;
    const app::RdrSettings& s = app::Rdr();
    bool aim = g_aiming;
    dx = float(s.invert_mouse_x ? -x : x) * (aim ? s.aim_horizontal_sensitivity : s.mouse_sensitivity);
    dy = float(s.invert_mouse ? -y : y) * (aim ? s.aim_vertical_sensitivity : s.mouse_vertical_sensitivity);
    return true;
}

bool KeyboardActive() { return KeyboardPort() >= 0 && g_keyboard_ms >= g_pad_ms; }

const Action* Actions(size_t* count) {
    static const auto list = [] {
        std::array<Action, kCount> a{};
        for (size_t i = 0; i < kCount; i++) a[i] = kActions[i].action;
        return a;
    }();
    *count = kCount;
    return list.data();
}

const Section* Sections(size_t* count) {
    *count = std::size(kSections);
    return kSections;
}

std::string Binding(size_t action) {
    std::lock_guard lock(g_bind_lock);
    return action < kCount ? Join(g_binds[action], true) : std::string();
}

static_assert(kPromptDpadLeft == kButtonTarget + kDpadLeft && kPromptStart == kButtonTarget + kStart);
static_assert(kPromptMoveForward == kMoveTarget && kPromptStickUp == kStickUpTarget && kPromptWalk == kWalk);

std::string PromptKey(PromptButton button) {
    if (!InPlay() && button == kPromptA) return "ENTER";
    if (!InPlay() && button == kPromptB) return "ESC";
    // the front end's Escape backs out as B
    if (GetScreen() == Screen::Menu && button == kPromptStart) return "ENTER";
    bool riding = g_riding && InPlay();
    for (size_t i = 0; i < kCount; i++) {
        if (kActions[i].button != int(button) || !Pressable(i, riding)) continue;
        std::string keys = Binding(i);
        std::string first = keys.substr(0, keys.find(','));
        if (first.empty()) continue;
        for (char& c : first) c = char(std::toupper(uint8_t(c)));
        return first;
    }
    return {};
}

namespace {

// the settings panel with no key would leave a keyboard player no way back into it
bool LockedOut(size_t action) { return kActions[action].event == KeyEvent::SettingsPanel; }

// host keys act on the window's key messages, which mouse buttons do not send
bool Bindable(size_t action, int vk) {
    if (vk && !NameOf(vk)) return false;
    return !(kActions[action].button == kHostKey && Mouse(vk));
}

std::atomic<uint64_t> g_capture_ms{0};  // PressedKey

}  // namespace

void Bind(size_t action, int vk, int slot) {
    if (action >= kCount || slot < 0 || slot > 1 || !Bindable(action, vk)) return;
    {
        std::lock_guard lock(g_bind_lock);
        std::vector<int>& keys = g_binds[action];
        int slots[2] = {keys.size() > 0 ? keys[0] : 0, keys.size() > 1 ? keys[1] : 0};
        if (vk && slots[1 - slot] == vk) slots[1 - slot] = 0;
        slots[slot] = vk;
        if (!slots[0] && !slots[1] && LockedOut(action)) return;
        keys.clear();
        for (int k : slots) {
            if (k) keys.push_back(k);
        }
        app::Rdr().keys[kActions[action].action.id] = Join(keys);
    }
    app::Save();
}

void ResetBindings() {
    app::Rdr().keys.clear();
    LoadBindings();
    app::Save();
}

void LoadBindings() {
    std::lock_guard lock(g_bind_lock);
    const auto& keys = app::Rdr().keys;
    for (size_t i = 0; i < kCount; i++) {
        auto it = keys.find(kActions[i].action.id);
        g_binds[i] = Parse(it != keys.end() ? it->second : kActions[i].action.defaults);
    }
    LoadPadBinds();
}

const Action* PadActions(size_t* count) {
    static const auto list = [] {
        std::array<Action, kPadCount> a{};
        for (size_t i = 0; i < kPadCount; i++) {
            int b = kPadActions[i].button;
            a[i] = {kPadActions[i].id, kPadActions[i].label, b >= 0 ? kPadNames[b] : ""};
        }
        return a;
    }();
    *count = kPadCount;
    return list.data();
}

std::string PadBinding(size_t action) {
    std::lock_guard lock(g_bind_lock);
    return action < kPadCount && g_pad_binds[action] >= 0 ? kPadNames[g_pad_binds[action]] : "";
}

void BindPad(size_t action, int button) {
    bool event = action < kPadCount && kPadActions[action].event != KeyEvent::None;
    if (action >= kPadCount || button < -1 || button >= kPadButtons || (button < 0 && !event)) return;
    {
        std::lock_guard lock(g_bind_lock);
        // the action that had the button takes this one's old button: buttons only change places. An event, which may
        // have none, comes off the button it has.
        int old = g_pad_binds[action];
        bool off = button < 0 || (old == button && event);
        for (int& b : g_pad_binds) {
            if (button >= 0 && b == button) b = old;
        }
        g_pad_binds[action] = off ? -1 : button;
        auto& saved = app::Rdr().pad_buttons;
        for (size_t i = 0; i < kPadCount; i++) {
            int b = g_pad_binds[i];
            if (b == kPadActions[i].button) saved.erase(kPadActions[i].id);
            else saved[kPadActions[i].id] = b >= 0 ? kPadNames[b] : "";
        }
        ApplyPadBinds();
    }
    app::Save();
}

void ResetPadBindings() {
    {
        std::lock_guard lock(g_bind_lock);
        app::Rdr().pad_buttons.clear();
        LoadPadBinds();
    }
    app::Save();
}

int PressedPadButton() {
    std::lock_guard lock(g_lock);
    UpdatePads();
    for (SDL_Gamepad* pad : g_pads) {
        if (!pad) continue;
        Pad p;
        ReadPad(pad, p);
        std::array<uint8_t, kPadButtons> raw = RawButtons(p);
        for (int b = 0; b < kPadButtons; b++) {
            if (raw[b] > kPadPressed) return b;
        }
    }
    return -1;
}

int PressedKey() {
    g_capture_ms = NowMs();
    for (const Name& n : kNames) {
        if (Down(n.vk)) return n.vk;
    }
    return 0;
}

// a key capture polled a moment ago: the key is its answer
bool HostKey(KeyEvent event, int vk) { return NowMs() - g_capture_ms > 250 && Bound(event, vk); }

}  // namespace input
